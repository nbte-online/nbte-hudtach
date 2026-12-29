/* hudtach.c - HUD tachometer: an rpm bar with a red zone and a shift cue, and the gear, in the HUD's nav area.
 *
 * The head unit reads engine rpm and road speed from the engine ECU over its own diagnostic link (HSFZ to the
 * central gateway, OBD PIDs 0C and 0D, read-only - the same path as RCBridge), estimates the gear from the
 * rpm / speed ratio and draws through one long-running `hudsend -s 2` session (a batch line per changed frame).
 *
 *   hudtach-qnx serve  [--state DIR] [--dir PLUGIN_DIR]   run (foreground; the HMI plugin spawns it detached)
 *   hudtach-qnx stop   [--state DIR]                      hides the tachometer, then ends the daemon
 *   hudtach-qnx status [--state DIR]                      print the screen text
 *
 * PLUGIN_DIR holds hudsend and the optional hudtach.conf (key=value):
 *   max_rpm=7000 redline=6500 shift=6000     bar end, red zone start, the bar turns orange from here
 *   gears=55.8,37.2,24.9,19.7,15.2,11.8,9.9,7.9   engine rpm at 1 km/h per gear, 1st first; tolerance=7 (percent)
 *   gateway=IP gw_port=6801 tester=F4         when gateway is missing: first Plugins/<any>/gateway-ip.txt
 *   display=hud|cluster|6wa                    hud = HUDTerminal instance 2 (default); cluster = instance 0 with the
 *                                              6WB planes; 6wa = instance 0, rpm and gear as the nav texts (the 6WA
 *                                              cluster has no instance 2 and mirrors only its nav texts onto the HUD).
 *                                              Unset: 6wa when PlayNav found a 6WA (/dev/shmem/playnav/displays)
 *   gw_sock=/path                              QNX io-pkt instance for the gateway (default: try each one found)
 *   samples=FILE                               tests: "rpm kph" per line instead of the car, the daemon ends at EOF
 *   sink=FILE                                  tests: append the batch lines to FILE instead of running hudsend
 *   nav=DIR                                    tests: PlayNav's state folder (default /dev/shmem/playnav)
 *   layout=FILE                                where the owner's element offsets live (default
 *                                              /var/opt/hudtach/layout.conf: bar_x=0 bar_y=0 gear_x=... rpm_y=..., see
 *                                              ht_layout; the settings screen writes it, read again within ~1 s)
 * State dir (default /dev/shmem/hudtach, RAM): hudtach.pid, screen.txt, hudtach.log, and the switch
 *   display  written at start: hud, cluster or 6wa (the settings screen reads it)
 *   preview  "UNTIL" (unix time): the settings screen is open, draw a sample frame (rpm near the red zone, gear 3)
 *            until then even without engine data, so the owner sees where the elements go
 *   yielded  written once the HUD is handed over to a nav hint: "10" = our strip keeps the top 10 rows of the
 *            picture (the hint leaves them and the twin picture to us), "0" = nothing of ours stays; removed again
 *            when the hint has gone
 * Nav hints win: while /dev/shmem/playnav/hud exists and PlayNav runs, the hint has the HUD. Before it draws, PlayNav
 * waits for "yielded": everything of ours still on its way has reached the HUD by then (the session is ended, which
 * sends what waits). The file holds "share" when PlayNav leaves the top rows to us: then a thin comb stays there
 * (6WB HUD, comb look), else nothing of ours is drawn.
 */
#include "ht_core.h"
#include "nbte_drive.h"
#include "nbte_power.h"
#include "rcb_net.h"
#include "hsfz.h"
#include <stdarg.h>

#define HT_VERSION "0.6.6"
#define TICK_MS 120                  /* one round while something of ours can be on the HUD */
#define IDLE_MS 500                  /* one round while nothing is: switched off, engine off, waiting for SPORT */
#define SETTLE_MS 5000
#define ENGINE_OFF_S 3               /* no rpm this long: hide */
#define FRAME_TICKS 2                /* 6WB HUD: a frame at most every this many ticks (~4 a second) */
#define RPM_TICKS 4                  /* the rpm digits change at most every this many ticks (~2 a second) */
#define GEAR_HOLD 5                  /* P R N D or no gear shows after this many ticks in a row (~0.6 s) */
#define LAYOUT_MS 1000               /* the layout file is read again this often */
#define LAYOUT_DEFAULT "/var/opt/hudtach/layout.conf"
#define RETRY_S 3                    /* hudsend ended: start it again after this long */
#define SIGNAL_TERMINATE 15
#define SIGNAL_PIPE 13
#define SIGNAL_HANGUP 1
#define ECU_ENGINE 0x12
#define PLAYNAV_DISPLAYS "/dev/shmem/playnav/displays"
#ifdef QNX_TARGET
#define IGNORE_SIGNAL ((qm_sighandler)1)   /* SIG_IGN on QNX */
#else
#define IGNORE_SIGNAL SIG_IGN
#endif

static char g_state[160] = "/dev/shmem/hudtach";
static char g_dir[200] = ".";
static char g_sink[200], g_samples[200], g_gateway[32], g_gw_sock[96];
static char g_layout_path[200] = LAYOUT_DEFAULT;
static char g_nav[160] = "/dev/shmem/playnav";  /* PlayNav's state folder: "hud" (its claim), playnav.pid */
static char g_layout_text[HT_LAYOUT_BYTES];          /* what the layout file held at the last read */
static unsigned g_gw_port = 6801, g_tester = 0xF4;
static struct ht_config g_config;
static Hsfz g_hsfz;
static volatile int g_stop;
static struct nbte_power g_power;        /* the pace of run_tach; the owner's file can change it */

static int g_child = -1, g_pipe = -1;    /* the hudsend session */
static long g_retry_at;
static int g_shown;                      /* our frame is on the HUD (show batch sent in this session) */
static int g_plane_ours;                 /* the HUD's pictures hold a frame of ours (any session): a nav hint that is
                                            already drawn owns them otherwise, and the yield leaves them alone */
static struct ht_bar g_shown_bar;
static int g_shown_gear = -1;
static char g_shown_rpm[8];             /* the rpm digits on the HUD at the last frame */
static char g_shown_text[24];            /* 6WA: distance + unit texts last sent */
static int g_shown_segments = -1, g_shown_shift = -1;   /* 6WA: the bar last sent */
static int g_buffer;                     /* 6WB HUD: the picture now shown, 0 plane / 1 twin */
static unsigned long g_tick, g_frame_tick, g_rpm_tick;   /* when the last frame / rpm digits went out */
static int g_yielded;                    /* the HUD is the hint's: 0 no, 1 nothing of ours, 2 our strip at the top */
static int g_strip_shown = -1, g_strip_shift = -1;      /* the strip last sent (-1 = none on the HUD) */
static unsigned long g_batches, g_restarts;
static char g_result[64];                /* why no session could be started; empty: g_link tells the state */
static struct ht_link g_link;

static int g_samples_fd = -1;
static char g_samples_buffer[8192];
static int g_samples_length, g_samples_at;

/* ---- helpers ------------------------------------------------------------------------------------------------ */
static void path_in_state(char *out, size_t capacity, const char *name)
{
    snprintf(out, capacity, "%s/%s", g_state, name);
}

static void log_line(const char *format, ...)
{
    char line[300], path[200];
    va_list ap;
    int n, fd;
    va_start(ap, format);
    n = vsnprintf(line, sizeof line - 1, format, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof line - 2)
        n = (int)sizeof line - 2;
    line[n++] = '\n';
    path_in_state(path, sizeof path, "hudtach.log");
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0 && lseek(fd, 0, SEEK_END) > 64 * 1024) {
        close(fd);
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
    if (fd >= 0) {
        write(fd, line, (size_t)n);
        close(fd);
    }
}

static int read_small(const char *path, char *out, int capacity)
{
    int fd = open(path, O_RDONLY), n;
    if (fd < 0)
        return -1;
    n = (int)read(fd, out, (size_t)capacity - 1);
    close(fd);
    if (n < 0)
        n = 0;
    out[n] = 0;
    return n;
}

/* /dev/shmem on QNX 6.5 has no rename(): overwrite in place with one write() and cut the tail. */
static void write_whole(const char *path, const char *text)
{
    size_t n = strlen(text);
    int fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0)
        return;
    write(fd, text, n);
    ftruncate(fd, (off_t)n);
    close(fd);
}

static void trim(char *s)
{
    int n = (int)strlen(s), i = 0;
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
    while (s[i] == ' ' || s[i] == '\t')
        i++;
    if (i)
        memmove(s, s + i, (size_t)(n - i + 1));
}

static int looks_like_ip(const char *s)
{
    int dots = 0, digits = 0;
    for (; *s; s++) {
        if (*s == '.') {
            if (!digits)
                return 0;
            dots++;
            digits = 0;
        } else if (*s >= '0' && *s <= '9') {
            if (++digits > 3)
                return 0;
        } else {
            return 0;
        }
    }
    return dots == 3 && digits;
}

static int g_enabled = 1, g_default_sport;
static int g_show_sport = 1;                 /* show=sport (default): on the display only in SPORT / SPORT+ / DSC OFF */
static char g_drive_path[160] = NBTE_DRIVE_PATH;   /* drive=: the plugin's copy of driving.mode (tests point it) */
static int g_drive_mode = NBTE_DRIVE_NONE;   /* what the car's switch says, for the screen */
static int g_sport_wait;                     /* the frame is hidden right now because the mode is not sport */
static int g_style_bar;                      /* style=bar: the 6WB HUD's solid bar + gear glyph (style=comb: default) */

static void load_config(void)
{
    char path[260], text[2048];
    char *line = text;
    ht_config_defaults(&g_config);
    if (read_small(PLAYNAV_DISPLAYS, text, sizeof text) > 0 && strstr(text, "6wa")) {
        ht_instance = 0;
        ht_text_mode = 1;
    }
    snprintf(path, sizeof path, "%s/hudtach.conf", g_dir);
    if (read_small(path, text, sizeof text) < 0)
        return;
    while (line && *line) {
        char *next = strchr(line, '\n'), *equals;
        if (next)
            *next++ = 0;
        equals = strchr(line, '=');
        if (equals && line[0] != '#') {
            char *key = line, *value = equals + 1;
            *equals = 0;
            trim(key);
            trim(value);
            if (!strcmp(key, "display") && (!strcmp(value, "hud") || !strcmp(value, "cluster")
                || !strcmp(value, "6wa"))) {
                ht_instance = strcmp(value, "hud") ? 0 : 2;
                ht_text_mode = !strcmp(value, "6wa");
            }
            else if (!strcmp(key, "gateway") && looks_like_ip(value))
                snprintf(g_gateway, sizeof g_gateway, "%s", value);
            else if (!strcmp(key, "gw_port"))
                g_gw_port = (unsigned)strtol(value, 0, 10);
            else if (!strcmp(key, "tester"))
                g_tester = (unsigned)strtol(value, 0, 16) & 0xFF;
            else if (!strcmp(key, "gw_sock"))
                snprintf(g_gw_sock, sizeof g_gw_sock, "%s", value);
            else if (!strcmp(key, "sink"))
                snprintf(g_sink, sizeof g_sink, "%s", value);
            else if (!strcmp(key, "samples"))
                snprintf(g_samples, sizeof g_samples, "%s", value);
            else if (!strcmp(key, "nav"))
                snprintf(g_nav, sizeof g_nav, "%s", value);
            else if (!strcmp(key, "layout"))
                snprintf(g_layout_path, sizeof g_layout_path, "%s", value);
            else if (!strcmp(key, "show") && (!strcmp(value, "always") || !strcmp(value, "sport")))
                g_show_sport = !strcmp(value, "sport");
            else if (!strcmp(key, "drive"))
                snprintf(g_drive_path, sizeof g_drive_path, "%s", value);
            else if (!strcmp(key, "style") && (!strcmp(value, "comb") || !strcmp(value, "bar")))
                g_style_bar = !strcmp(value, "bar");
            else if (ht_config_set(&g_config, key, value) < 0)
                log_line("hudtach.conf: ignored %s=%s", key, value);
        }
        line = next;
    }
}

/* Other plugins may keep the gateway address in <plugin>/gateway-ip.txt: reuse what the user set up there. */
static void find_gateway(void)
{
    static const char *const roots[] = { "/var/opt/hmi/data/ID5/Plugins", "/opt/hmi/ID5/data/rw/Plugins", 0 };
    int r;
    for (r = 0; roots[r] && !g_gateway[0]; r++) {
        DIR *d = opendir(roots[r]);
        void *ent;
        if (!d)
            continue;
        while ((ent = readdir(d)) && !g_gateway[0]) {
            const char *name = qm_dirent_name(ent);
            char path[256], text[64];
            if (name[0] == '.')
                continue;
            snprintf(path, sizeof path, "%s/%s/gateway-ip.txt", roots[r], name);
            if (read_small(path, text, sizeof text) <= 0)
                continue;
            trim(text);
            if (looks_like_ip(text))
                snprintf(g_gateway, sizeof g_gateway, "%s", text);
        }
        closedir(d);
    }
}

/* Default io-pkt instance ("") and every prefixed one (/P/dev/socket): the gateway may sit behind any of them. */
static int find_stacks(char socks[][96], int capacity)
{
    DIR *d;
    void *ent;
    int n = 0;
    socks[n++][0] = 0;
    d = opendir("/");
    if (!d)
        return n;
    while ((ent = readdir(d)) && n < capacity) {
        const char *name = qm_dirent_name(ent);
        char path[160];
        if (name[0] == '.' || !strcmp(name, "dev") || !strcmp(name, "proc") || !strcmp(name, "net"))
            continue;
        snprintf(path, sizeof path, "/%s/dev/socket", name);
        if (access(path, 0) == 0)
            snprintf(socks[n++], 96, "/%s", name);
    }
    closedir(d);
    return n;
}

/* ---- car data ----------------------------------------------------------------------------------------------- */
/* One OBD mode 01 PID from the engine ECU: data bytes into out, their count, or -1. Falls back to 22 F4 xx. */
static int read_pid(uint8_t pid, uint8_t *out, int capacity)
{
    uint8_t req[3], resp[32];
    int r;
    req[0] = 0x01;
    req[1] = pid;
    r = hsfz_request(&g_hsfz, ECU_ENGINE, req, 2, resp, sizeof resp);
    if (r >= 3 && resp[0] == 0x41 && resp[1] == pid && r - 2 <= capacity) {
        memcpy(out, resp + 2, (size_t)(r - 2));
        return r - 2;
    }
    if (r < 0)
        return -1;                       /* no answer: do not wait a second time */
    req[0] = 0x22;
    req[1] = 0xF4;
    req[2] = pid;
    r = hsfz_request(&g_hsfz, ECU_ENGINE, req, 3, resp, sizeof resp);
    if (r >= 4 && resp[0] == 0x62 && resp[1] == 0xF4 && resp[2] == pid && r - 3 <= capacity) {
        memcpy(out, resp + 3, (size_t)(r - 3));
        return r - 3;
    }
    return -1;
}

/* Next "rpm kph" line of the samples file; 0 at its end. */
static int next_sample(int *rpm, int *kph, int *cds_gear)
{
    for (;;) {
        char *end = memchr(g_samples_buffer + g_samples_at, '\n', (size_t)(g_samples_length - g_samples_at));
        if (end) {
            char *field = g_samples_buffer + g_samples_at, *after;
            *end = 0;
            *rpm = (int)strtol(field, &after, 10);
            *kph = after == field ? -1 : (int)strtol(after, &field, 10);
            if (field == after)
                *kph = -1;
            else {                           /* optional third field: CDS driving.gear */
                *cds_gear = (int)strtol(field, &after, 10);
                if (after == field)
                    *cds_gear = -1;
            }
            g_samples_at = (int)(end - g_samples_buffer) + 1;
            return 1;
        }
        memmove(g_samples_buffer, g_samples_buffer + g_samples_at, (size_t)(g_samples_length - g_samples_at));
        g_samples_length -= g_samples_at;
        g_samples_at = 0;
        {
            int n = g_samples_fd < 0 ? 0
                  : (int)read(g_samples_fd, g_samples_buffer + g_samples_length,
                              sizeof g_samples_buffer - 1 - (size_t)g_samples_length);
            if (n <= 0)
                return 0;
            g_samples_length += n;
        }
    }
}

static const char *g_source = "";         /* where the last values came from: CDS or ECU */

/* rpm, kph (-1 = not known) and CDS driving.gear (-1 = none) now: 1 read, 0 no data (engine off, gateway
 * unreachable); -1 samples ended. The plugin's copy of the HMI's car data (state file "cds") comes first; the
 * engine ECU over the gateway only when there is none. */
static int read_car(int *rpm, int *kph, int *cds_gear)
{
    uint8_t b[4];
    char line[80], path[200];
    struct ht_cds cds;
    *cds_gear = -1;
    if (g_samples[0]) {
        if (!next_sample(rpm, kph, cds_gear))
            return -1;
        g_source = "test";
        return *rpm >= 0 && *kph >= 0;
    }
    path_in_state(path, sizeof path, "cds");
    if (read_small(path, line, sizeof line) > 0 && ht_cds_parse(line, &cds)) {
        *rpm = cds.rpm;
        *kph = cds.kph;
        *cds_gear = cds.gear;
        g_source = "CDS";
        return 1;
    }
    g_source = "ECU";
    if (!g_gateway[0])
        return 0;
    if (read_pid(0x0C, b, sizeof b) < 2)
        return 0;
    *rpm = (b[0] * 256 + b[1]) / 4;
    if (read_pid(0x0D, b, sizeof b) < 1)
        return 0;
    *kph = b[0];
    return 1;
}

/* ---- the hudsend session ------------------------------------------------------------------------------------ */
#ifdef QNX_TARGET
static int start_session(void)
{
    static char program[260], name[] = "hudsend", t[] = "-t", seconds[] = "10", n[] = "-n",
                client[] = "nbte-hudtach", s[] = "-s", instance[] = "2", q[] = "-q";
    instance[0] = (char)('0' + ht_instance);
    static char env_path[] = "PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin";
    static char env_lib[] = "LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib:/opt/sys/lib";
    static char env_sock[80];
    char *argv[] = { name, t, seconds, n, client, s, instance, 0, 0 }, *envp[4];
    struct qm_inheritance inherit;
    const char *sock = getenv("SOCK");
    int fds[2], null_fd, fd_map[3], envc = 0;
    snprintf(program, sizeof program, "%s/hudsend", g_dir);
    if (ht_text_mode) {                      /* the 6WA answers ~4 messages a second: don't wait, or the bar lags */
        argv[5] = q;
        argv[6] = s;
        argv[7] = instance;
    }
    envp[envc++] = env_path;
    envp[envc++] = env_lib;
    if (sock && strlen(sock) < sizeof env_sock - 6) {
        snprintf(env_sock, sizeof env_sock, "SOCK=%s", sock);
        envp[envc++] = env_sock;
    }
    envp[envc] = 0;
    if (pipe(fds) < 0)
        return -1;
    null_fd = open("/dev/null", O_RDWR);
    fd_map[0] = fds[0];
    fd_map[1] = fd_map[2] = null_fd;
    memset(&inherit, 0, sizeof inherit);
    g_child = spawn(program, 3, fd_map, &inherit, argv, envp);
    close(fds[0]);
    if (null_fd >= 0)
        close(null_fd);
    if (g_child <= 0) {
        g_child = -1;
        close(fds[1]);
        return -1;
    }
    g_pipe = fds[1];
    return 0;
}

/* 1 while the session runs; reaps it once it has ended. */
static int session_alive(void)
{
    int status;
    if (g_child < 0)
        return 0;
    if (waitpid(g_child, &status, QM_WNOHANG) == g_child) {
        status = (status & 0x7F) ? -1 : (status >> 8) & 0xFF;
        log_line("hudsend ended (status %d)", status);
        ht_link_ended(&g_link, status, (long)time(0));
        g_shown = 0;                         /* a new session: draw everything again */
        g_child = -1;
        close(g_pipe);
        g_pipe = -1;
        return 0;
    }
    return 1;
}

static void end_session(void)
{
    int i, status;
    if (g_child < 0)
        return;
    write(g_pipe, "\n", 1);                  /* an empty line: hudsend sends what waits, then ends */
    close(g_pipe);
    g_pipe = -1;
    for (i = 0; i < 50 && waitpid(g_child, &status, QM_WNOHANG) != g_child; i++)
        usleep(100000);
    if (i == 50)
        kill(g_child, SIGNAL_TERMINATE);
    ht_link_ended(&g_link, 0, (long)time(0));
    g_child = -1;
}
#else
static int start_session(void) { return -1; }
static int session_alive(void) { return 0; }
static void end_session(void) {}
#endif

/* Hand one batch line over: 1 sent. */
static int send_line(const char *line)
{
    size_t n = strlen(line);
    if (g_sink[0]) {
        int fd = open(g_sink, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0)
            return 0;
        write(fd, line, n);
        write(fd, "\n", 1);
        close(fd);
        g_batches++;
        return 1;
    }
    if (!session_alive()) {
        g_shown = 0;
        if ((long)time(0) < g_retry_at)
            return 0;
        if (start_session() < 0) {
            snprintf(g_result, sizeof g_result, "cannot start hudsend");
            g_retry_at = (long)time(0) + RETRY_S;
            return 0;
        }
        g_restarts++;
        ht_link_started(&g_link, (long)time(0));
        log_line("hudsend session started (pid %d)", g_child);
    }
    if (write(g_pipe, line, n) != (ssize_t)n || write(g_pipe, "\n", 1) != 1) {
        if (session_alive())                 /* else its exit status tells more */
            snprintf(g_result, sizeof g_result, "hudsend stopped reading");
        g_retry_at = (long)time(0) + RETRY_S;
        return 0;
    }
    g_batches++;
    g_result[0] = 0;
    return 1;
}

/* Bring the HUD to `bar` and `gear` (show = 0: hide ours). Only what changed goes out, as one batch. */
static void draw_text(int show, int rpm, int gear)
{
    char line[2 * HT_BATCH_BYTES], distance[12], unit[8], both[24];
    int segments, shift, at = 0, n;
    if (!show) {
        if (g_shown && ht_batch_text_hide(line, sizeof line) > 0 && send_line(line)) {
            g_shown = 0;
            g_plane_ours = 0;
            end_session();                   /* a fresh session at the next frame: a HUD that restarted gets it all */
        }
        return;
    }
    ht_text_for(&g_config, rpm, gear, distance, unit);
    if (ht_layout.strip)
        distance[0] = unit[0] = 0;
    snprintf(both, sizeof both, "%s|%s", distance, unit);
    segments = ht_segments_for(&g_config, rpm);
    shift = rpm >= g_config.shift;
    line[0] = 0;
    if (g_shown && segments == g_shown_segments && shift == g_shown_shift && !strcmp(both, g_shown_text))
        return;
    /* Bar (picture 5) and gear + rpm digits (texts, picture 6) are redrawn apart, each only when it changed: the
       session runs hudsend -q, so a batch goes out at once and a newer one can't drop it while it waits. */
    if (g_shown && shift == g_shown_shift && segments >= g_shown_segments)   /* going up: draw over, no erase */
        n = ht_batch_segments_add(&g_config, g_shown_segments, segments, shift, line, (int)sizeof line);
    else
        n = ht_batch_segments(&g_config, segments, shift, line, (int)sizeof line);
    if (n < 0)
        return;
    at = n;
    if (!g_shown || strcmp(both, g_shown_text)) {
        if (at)
            line[at++] = ' ';
        n = ht_batch_text(distance, unit, !g_shown, line + at, (int)sizeof line - at);
        if (n < 0)
            return;
        at += n;
    }
    if (!at || !send_line(line))
        return;
    g_shown = 1;
    g_plane_ours = 1;
    g_shown_segments = segments;
    g_shown_shift = shift;
    snprintf(g_shown_text, sizeof g_shown_text, "%s", both);
}

static const char *g_shown_gear_text(void)
{
    static char gear[12];
    const char *bar = strchr(g_shown_text, '|');
    int n = bar ? (int)(bar - g_shown_text) : 0;
    if (n >= (int)sizeof gear)
        n = (int)sizeof gear - 1;
    memcpy(gear, g_shown_text, (size_t)n);
    gear[n] = 0;
    return gear;
}

/* 6WB HUD, comb look: the whole frame into the hidden picture, then swapped (no erase on the shown one, no blink).
 * At most a frame every FRAME_TICKS, the rpm digits at most every RPM_TICKS; the gear at once. */
static void draw_double(int show, int rpm, int gear)
{
    char line[3 * HT_BATCH_BYTES], distance[12], unit[8], both[24];
    int segments, shift, first = !g_shown, n;
    if (!show) {
        if (g_shown && ht_batch_text_hide(line, sizeof line) > 0 && send_line(line)) {
            g_shown = 0;
            g_plane_ours = 0;
            end_session();
        }
        return;
    }
    ht_text_for(&g_config, rpm, gear, distance, unit);
    if (ht_layout.strip)
        distance[0] = unit[0] = 0;
    else if (!distance[0])
        snprintf(distance, sizeof distance, "-");
    if (!first && g_tick - g_rpm_tick < RPM_TICKS) {   /* keep the digits already shown */
        char *bar = strchr(g_shown_text, '|');
        snprintf(unit, sizeof unit, "%s", bar ? bar + 1 : "");
    }
    snprintf(both, sizeof both, "%s|%s", distance, unit);
    segments = ht_segments_for(&g_config, rpm);
    shift = rpm >= g_config.shift;
    if (!first && segments == g_shown_segments && shift == g_shown_shift && !strcmp(both, g_shown_text))
        return;
    if (!first && g_tick - g_frame_tick < FRAME_TICKS && !strcmp(distance, g_shown_gear_text()))
        return;                              /* too soon, and the gear is the same: the next tick */
    n = ht_batch_frame(&g_config, !g_buffer, first, segments, shift, distance, unit, line, (int)sizeof line);
    if (n <= 0 || !send_line(line))
        return;
    if (first || strcmp(unit, strchr(g_shown_text, '|') ? strchr(g_shown_text, '|') + 1 : ""))
        g_rpm_tick = g_tick;
    g_buffer = !g_buffer;
    g_frame_tick = g_tick;
    g_shown = 1;
    g_plane_ours = 1;
    g_shown_segments = segments;
    g_shown_shift = shift;
    snprintf(g_shown_text, sizeof g_shown_text, "%s", both);
}

static void draw(int show, const struct ht_bar *bar, int gear, int rpm)
{
    char line[3 * HT_BATCH_BYTES], distance[12], unit[8];
    int at = 0, n;
    if (ht_text_mode && ht_instance == 2) {
        draw_double(show, rpm, gear);
        return;
    }
    if (ht_text_mode) {
        draw_text(show, rpm, gear);
        return;
    }
    if (!show) {
        if (g_shown && ht_batch_hide(line, sizeof line) > 0 && send_line(line)) {
            g_shown = 0;
            g_plane_ours = 0;
            end_session();
        }
        return;
    }
    line[0] = 0;
    if (!g_shown) {
        n = ht_batch_show(line, sizeof line);
        if (n < 0)
            return;
        at = n;
        g_shown_gear = -1;
        g_shown_bar.lit = -1;
    }
    if (bar->lit != g_shown_bar.lit || bar->shift != g_shown_bar.shift || bar->red_from != g_shown_bar.red_from) {
        if (at)
            line[at++] = ' ';
        n = ht_batch_bar(bar, line + at, (int)sizeof line - at);
        if (n < 0)
            return;
        at += n;
    }
    ht_text_for(&g_config, rpm, 0, distance, unit);   /* the rpm in thousands, "1.5" */
    if (ht_layout.strip) {
        gear = 0;
        unit[0] = 0;
    }
    if (gear != g_shown_gear || strcmp(unit, g_shown_rpm)) {
        if (at)
            line[at++] = ' ';
        n = ht_batch_gear(gear, unit, line + at, (int)sizeof line - at);
        if (n < 0)
            return;
        at += n;
    }
    if (!at || !send_line(line))
        return;
    g_shown = 1;
    g_plane_ours = 1;
    g_shown_bar = *bar;
    g_shown_gear = gear;
    snprintf(g_shown_rpm, sizeof g_shown_rpm, "%s", unit);
}

/* The line about the display: whether it takes our frames, and how many went out. */
static void display_line(char *out, size_t capacity)
{
    const char *name = ht_instance ? "HUD" : ht_text_mode ? "6WA" : "Cluster";
    char state[64];
    session_alive();                         /* a session that has ended says why */
    ht_link_text(&g_link, (long)time(0), name, state, sizeof state);
    if (g_result[0])
        snprintf(out, capacity, "%s: %s", name, g_result);
    else if (g_sink[0] || !strcmp(state, "ok"))
        snprintf(out, capacity, "%s: ok, %lu frames", name, g_batches);
    else
        snprintf(out, capacity, "%s: %s", name, state);
}

static void write_screen(int have, int rpm, int kph, int gear, int enabled, int busy)
{
    static unsigned written;             /* the text in screen.txt: the same one is not written again */
    char text[400], path[200], display[96];
    if (!enabled)
        snprintf(text, sizeof text, "Nothing on the HUD\n");
    else if (busy)
        snprintf(text, sizeof text, "Nav hint on the HUD, waiting\n");
    else if (g_sport_wait)
        snprintf(text, sizeof text, "Hidden until SPORT, now %s (%d)\n", nbte_drive_name(g_drive_mode), g_drive_mode);
    else if (!have) {
        /* the plugin writes the state file "cds" once the HMI's car data reach it; none = the plugin has not been
           loaded by the HMI yet (after an install iDrive must restart) or the HMI sends nothing */
        char cds[200];
        path_in_state(cds, sizeof cds, "cds");
        snprintf(text, sizeof text, "%s\n", g_samples[0] || g_gateway[0] || access(cds, 0) == 0
                 ? "Engine off / no data" : "No car data yet - restart iDrive");
    }
    else {
        char shown[12] = "-", unused[12];
        if (gear)
            ht_text_for(&g_config, 0, gear, shown, unused);   /* 1..9, or P R N D on a 6WA */
        snprintf(text, sizeof text, "%d rpm  %d km/h  gear %s  (%s)  mode %s (%d)\n", rpm, kph < 0 ? 0 : kph,
                 shown[0] ? shown : "-", g_source, nbte_drive_name(g_drive_mode), g_drive_mode);
    }
    display_line(display, sizeof display);
    snprintf(text + strlen(text), sizeof text - strlen(text), "%s\nTachometer: %s\n", display,
             enabled ? "on" : "off");     /* the third line is the button's label (T41) */
    path_in_state(path, sizeof path, "screen.txt");
    if (nbte_power_changed(&g_power, &written, text, strlen(text)))
        write_whole(path, text);
}

/* ---- commands ----------------------------------------------------------------------------------------------- */
static int running_pid(void)
{
    char path[200], text[32];
    int pid;
    path_in_state(path, sizeof path, "hudtach.pid");
    if (read_small(path, text, sizeof text) <= 0)
        return 0;
    pid = (int)strtol(text, 0, 10);
    return pid > 0 && kill(pid, 0) == 0 ? pid : 0;
}

static int cmd_stop(void)
{
    char path[200];
    int pid = running_pid(), i;
    if (!pid) {
        printf("not running\n");
        return 0;
    }
    kill(pid, SIGNAL_TERMINATE);
    for (i = 0; i < 100 && kill(pid, 0) == 0; i++)
        usleep(100000);
    path_in_state(path, sizeof path, "hudtach.pid");
    unlink(path);
    printf("stopped %d\n", pid);
    return 0;
}

static int cmd_status(void)
{
    char path[200], text[400];
    int running = running_pid() != 0;
    path_in_state(path, sizeof path, "screen.txt");
    if (read_small(path, text, sizeof text) < 0)
        snprintf(text, sizeof text, "never started\n");
    printf("%s%s", running ? "" : "(not running)\n", text);
    return running ? 0 : 1;
}

static void on_terminate(int signal_number)
{
    (void)signal_number;
    g_stop = 1;
}

/* Reads the layout file; when it changed, applies it and makes the next frame a full redraw. Returns 1 on a change. */
static int reload_layout(void)
{
    char text[sizeof g_layout_text];
    if (read_small(g_layout_path, text, sizeof text) < 0)
        text[0] = 0;
    if (!strcmp(text, g_layout_text))
        return 0;
    snprintf(g_layout_text, sizeof g_layout_text, "%s", text);
    ht_layout_parse(&ht_layout, text);
    g_show_sport = ht_option(text, "show", "sport", "always", g_default_sport);
    g_enabled = ht_option(text, "enabled", "1", "0", 1);
    log_line("layout: bar %d,%d gear %d,%d rpm %d,%d", ht_layout.bar_x, ht_layout.bar_y, ht_layout.gear_x,
             ht_layout.gear_y, ht_layout.rpm_x, ht_layout.rpm_y);
    g_shown_bar.lit = -1;                    /* HUD: bar and gear drawn again */
    g_shown_gear = -1;
    g_shown_segments = g_shown_shift = -1;   /* 6WA: the whole comb, not an add-on */
    g_shown_text[0] = 0;
    return 1;
}

/* ---- nav hints ---------------------------------------------------------------------------------------------- */
/* 1 while PlayNav has a hint on the HUD; *share = 1 when it leaves the top rows to our strip. A claim left behind
 * by a PlayNav that is no longer running does not count (it would keep the tachometer away for good). */
static int nav_busy(int *share)
{
    char text[32], path[200];
    int pid;
    *share = 0;
    snprintf(path, sizeof path, "%s/hud", g_nav);
    if (read_small(path, text, sizeof text) < 0)
        return 0;
    *share = !strncmp(text, "share", 5);
    snprintf(path, sizeof path, "%s/playnav.pid", g_nav);
    if (read_small(path, text, sizeof text) > 0 && (pid = (int)strtol(text, 0, 10)) > 0 && kill(pid, 0) != 0)
        return 0;
    return 1;
}

static void write_yielded(const char *text)
{
    char path[200];
    path_in_state(path, sizeof path, "yielded");
    if (text)
        write_whole(path, text);
    else
        unlink(path);
}

/* The hint is coming: our frame goes (or turns into the strip), everything sent so far reaches the HUD (the session
 * ends, which sends what waits), and only then PlayNav is told to draw. */
static void yield_to_hint(int strip, int show, int rpm)
{
    char line[2 * HT_BATCH_BYTES];
    int n = 0;
    strip = strip && show;
    if (strip) {
        g_strip_shown = ht_segments_for(&g_config, rpm);
        g_strip_shift = rpm >= g_config.shift;
        n = ht_batch_strip(&g_config, g_plane_ours ? 1 : 2, -1, g_strip_shown, g_strip_shift, line,
                           (int)sizeof line);
    } else if (g_shown) {
        n = ht_text_mode ? ht_batch_text_hide(line, sizeof line) : ht_batch_hide(line, sizeof line);
    }
    if (n > 0)
        send_line(line);
    end_session();
    g_shown = 0;
    g_plane_ours = 0;
    g_yielded = strip ? 2 : 1;
    if (!strip)
        g_strip_shown = -1;
    g_frame_tick = g_tick;
    write_yielded(strip ? "10\n" : "0\n");
    log_line("nav hint: %s", strip ? "our strip at the top" : "HUD handed over");
}

/* During the hint: the strip follows the rpm (new teeth added; fewer teeth = the strip drawn again). */
static void draw_strip(int show, int rpm)
{
    char line[2 * HT_BATCH_BYTES];
    int segments = ht_segments_for(&g_config, rpm), shift = rpm >= g_config.shift, n;
    if (!show) {
        if (g_strip_shown >= 0 && ht_batch_strip_clear(line, sizeof line) > 0 && send_line(line))
            g_strip_shown = -1;
        return;
    }
    if (segments == g_strip_shown && shift == g_strip_shift)
        return;
    if (g_strip_shown >= 0 && g_tick - g_frame_tick < FRAME_TICKS)
        return;
    n = ht_batch_strip(&g_config, 0, g_strip_shown >= 0 && shift == g_strip_shift ? g_strip_shown : -1, segments,
                       shift, line, (int)sizeof line);
    if (n <= 0 || !send_line(line))
        return;
    g_strip_shown = segments;
    g_strip_shift = shift;
    g_frame_tick = g_tick;
}

static void leave_hint(void)
{
    write_yielded(0);
    g_yielded = 0;
    g_shown = 0;                             /* the whole frame again, area on */
    g_strip_shown = -1;
    log_line("nav hint gone");
}

/* The settings screen is open: state file "preview" holds the unix time it stays on until. */
static int preview_on(void)
{
    char path[200], text[32];
    path_in_state(path, sizeof path, "preview");
    if (read_small(path, text, sizeof text) <= 0)
        return 0;
    return strtol(text, 0, 10) > (long)time(0);
}

static void start_tach(void)
{
    char path[200], socks[4][96];
    load_config();
    g_default_sport = g_show_sport;
    reload_layout();
    int display = ht_option(g_layout_text, "display", "hud", "cluster", -1);
    if (ht_option(g_layout_text, "display", "6wa", "hud", 0)) {
        ht_instance = 0;
        ht_text_mode = 1;
    } else if (display >= 0) {
        ht_instance = display ? 2 : 0;
        ht_text_mode = 0;
    }
    g_style_bar = ht_option(g_layout_text, "style", "bar", "comb", g_style_bar);
    if (ht_instance == 2 && !g_style_bar)
        ht_text_mode = 1;                    /* the 6WB HUD gets the car's look: comb, gear and rpm digits */
    path_in_state(path, sizeof path, "display");     /* the settings screen shows the rpm sliders on the 6WA only */
    write_whole(path, ht_instance == 2 ? "hud\n" : ht_text_mode ? "6wa\n" : "cluster\n");
    if (g_samples[0]) {
        g_samples_fd = open(g_samples, O_RDONLY);
    } else {
        find_gateway();
        hsfz_init(&g_hsfz, g_gateway[0] ? g_gateway : "0.0.0.0", g_gw_port, g_tester);
        g_hsfz.timeout_ms = 400;             /* a slow answer is a stale frame anyway */
        if (g_gw_sock[0])
            snprintf(socks[0], sizeof socks[0], "%s", g_gw_sock);
        hsfz_set_stacks(&g_hsfz, socks, g_gw_sock[0] ? 1 : find_stacks(socks, 4));
    }
    signal(SIGNAL_TERMINATE, on_terminate);
    signal(SIGNAL_HANGUP, IGNORE_SIGNAL);   /* started from a shell that goes away */
    signal(SIGNAL_PIPE, IGNORE_SIGNAL);     /* a dead hudsend shows up as a failed write */
    log_line("hudtach " HT_VERSION " start: gateway %s, max %d red %d shift %d, %d gears%s", g_gateway[0] ? g_gateway
             : "(none)", g_config.max_rpm, g_config.redline, g_config.shift, g_config.gears,
             g_sink[0] ? " (sink)" : "");
    write_screen(0, 0, 0, 0, g_enabled, 0);
    write_yielded(0);                        /* left over from a run that did not end cleanly */
}

static void draw_engine(int show, int preview, int have, int rpm, int gear)
{
    if (g_yielded)
        leave_hint();
    int draw_rpm = have ? rpm : 0, draw_gear = gear;
    struct ht_bar bar;
    if (preview && (!show || !have)) {   /* settings open, engine off: a sample frame to place things by */
        show = 1;
        draw_rpm = g_config.shift > 600 ? g_config.shift - 300 : g_config.shift;
        draw_gear = 3;
    }
    bar = ht_bar_for(&g_config, draw_rpm);
    if (show && !have && !preview && g_shown)
        bar = g_shown_bar;           /* one missed read: keep the frame */
    draw(show, &bar, draw_gear, draw_rpm);
}

static void run_tach(void)
{
    unsigned long ticks = 0;
    struct ht_gear gear_state = { 0, 0, 0 };
    struct ht_gear_hold hold = { 0, 0, 0 };
    long last_rpm = -100;                    /* nothing on the HUD until the engine runs */
    int layout_ms = 0;
    nbte_power_init(&g_power, "hudtach", TICK_MS, IDLE_MS, SETTLE_MS);
    while (!g_stop) {
        int enabled, share = 0, busy = nav_busy(&share), rpm = 0, kph = 0, have = 0, gear = 0;
        int cds_gear = -1, preview;
        g_tick = ++ticks;
        if (nbte_power_every(&g_power, &layout_ms, LAYOUT_MS))
            reload_layout();
        enabled = g_enabled;
        preview = enabled && !busy && preview_on();
        if (enabled || g_samples[0]) {
            have = read_car(&rpm, &kph, &cds_gear);
            if (have < 0)
                break;                       /* samples ended (tests) */
            if (have && rpm >= 300)
                last_rpm = (long)time(0);
            if (!have)
                gear = 0;
            else if (ht_text_mode && ht_cds_selector(cds_gear))
                gear = ht_cds_selector(cds_gear);    /* 6WA: P R N D, or the gearbox's gear 1..8 */
            else if (ht_cds_gear(cds_gear))
                gear = ht_cds_gear(cds_gear);    /* the gearbox's own gear (D1..D8) */
            else if (cds_gear >= 1 && cds_gear <= 4)
                gear = 0;                    /* N, R, P, or D without a gear: no digit */
            else
                gear = kph >= 0 ? ht_gear_feed(&gear_state, &g_config, rpm, kph) : 0;
            gear = ht_gear_steady(&hold, gear, GEAR_HOLD);
        }
        int show = enabled && (long)time(0) - last_rpm < ENGINE_OFF_S;
        int mode = nbte_drive_read_from(g_drive_path, 0);
        if (ht_cds_gear(cds_gear) && nbte_drive_is_calm(mode) && !preview)
            gear = HT_GEAR_D;                /* automatic outside Sport: "D", the gearbox's gear only in Sport */
        if (mode != g_drive_mode)
            log_line("drive mode %s (%d)", nbte_drive_name(mode), mode);
        g_drive_mode = mode;
        g_sport_wait = show && g_show_sport && nbte_drive_is_calm(mode) && !preview;    /* an unknown number: shown */
        if (g_sport_wait)
            show = 0;
        if (busy) {
            if (!g_yielded)
                yield_to_hint(share && ht_instance == 2 && ht_text_mode, show, have ? rpm : 0);
            else if (g_yielded == 2)
                draw_strip(show, have ? rpm : 0);
        } else {
            draw_engine(show, preview, have, rpm, gear);
        }
        write_screen(have > 0, rpm, kph, gear, enabled, busy);
        int wait_ms = nbte_power_next(&g_power, show || preview || busy);
        if (!g_samples[0] || !g_sink[0])
            usleep((unsigned)wait_ms * 1000u);
    }
}

static int cmd_serve(void)
{
    char path[200], text[32];
    int other;
    mkdir(g_state, 0775);
    other = running_pid();
    if (other && other != (int)getpid()) {
        printf("already running (pid %d)\n", other);
        return 0;
    }
    path_in_state(path, sizeof path, "hudtach.pid");
    snprintf(text, sizeof text, "%d\n", (int)getpid());
    write_whole(path, text);
    start_tach();
    run_tach();
    g_retry_at = 0;
    {
        int share;
        if (!nav_busy(&share))
            draw(0, &g_shown_bar, 0, 0);
        else if (g_strip_shown >= 0)
            draw_strip(0, 0);
    }
    end_session();
    write_yielded(0);
    if (!g_samples[0])
        hsfz_close(&g_hsfz);
    log_line("stopped: %lu frames, %lu hudsend sessions", g_batches, g_restarts);
    path_in_state(path, sizeof path, "hudtach.pid");
    unlink(path);
    return 0;
}

int main(int argc, char **argv)
{
    const char *command = argc > 1 ? argv[1] : "status";
    int i;
    for (i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--state") && i + 1 < argc) {
            snprintf(g_state, sizeof g_state, "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--dir") && i + 1 < argc) {
            snprintf(g_dir, sizeof g_dir, "%s", argv[++i]);
        } else {
            printf("unknown option %s\n", argv[i]);
            return 64;
        }
    }
    if (!strcmp(command, "serve"))
        return cmd_serve();
    if (!strcmp(command, "stop"))
        return cmd_stop();
    if (!strcmp(command, "status"))
        return cmd_status();
    printf("hudtach " HT_VERSION "\nusage: hudtach-qnx serve|stop|status [--state DIR] [--dir PLUGIN_DIR]\n");
    return 64;
}
