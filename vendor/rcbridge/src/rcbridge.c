/* rcbridge.c - "RaceChrono bridge": the head unit pretends to be a Wi-Fi ELM327 OBD adapter.
 *
 * Phone (RaceChrono / any OBD app, connection type "ELM327 Wi-Fi") --TCP 35000--> rcbridge --HSFZ 6801--> ZGW --> DME
 *
 * Read-only by construction: elm.c forwards only OBD read modes and UDS 19 / 22 / 3E (see elm_request_allowed).
 *
 *   rcbridge-qnx serve  [--conf FILE] [--state DIR]   run the server (foreground; the HMI screen spawns it detached)
 *   rcbridge-qnx stop   [--state DIR]                 stop a running server (pid file)
 *   rcbridge-qnx status [--state DIR]                 print the status file
 *
 * Config (key=value, all optional), default <state>/rcbridge.conf:
 *   gateway=169.254.199.120   ZGW address; when missing: first Plugins/<any>/gateway-ip.txt (other plugins may keep one there)
 *   gw_port=6801  listen_port=35000  tester=F4
 *   listen_sock=/path   gw_sock=/path    QNX io-pkt instance (SOCK) for the phone side / the car side;
 *                       without listen_sock the server listens on every io-pkt instance it finds, without gw_sock
 *                       it tries each instance when connecting to the gateway
 * State dir (default /var/opt/rcbridge): rcbridge.pid, status.txt (screen lines), rcbridge.log.
 */
#include "rcb_net.h"
#include "elm.h"
#include "hsfz.h"

#define RCB_VERSION "1.0.1"

#ifdef QNX_TARGET
#define RCB_ERRNO qm_errno
#define RCB_EAGAIN 11
#define RCB_EINTR 4
#define RCB_SET_ERRNO(e) (qm_errno = (e))
#else
#define RCB_ERRNO errno
#define RCB_EAGAIN EAGAIN
#define RCB_EINTR EINTR
#define RCB_SET_ERRNO(e) (errno = (e))
#endif

typedef struct {
    char gateway[32], listen_sock[96], gw_sock[96], gw_source[160];
    unsigned gw_port, listen_port, tester;
} Conf;

static char g_state[160] = "/var/opt/rcbridge";
static Conf g_conf;
static Elm g_elm;
static Hsfz g_hsfz;
static int g_client = -1;
static char g_phone[32];
static char g_server[64];
static long g_last_status;
static unsigned long g_sessions;

/* ---- small helpers ------------------------------------------------------------------------------------------ */
static void path_in_state(char *dst, size_t n, const char *name) { snprintf(dst, n, "%s/%s", g_state, name); }

static void logf_(const char *fmt, ...) {
    char line[300], path[200];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    path_in_state(path, sizeof path, "rcbridge.log");
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        if (lseek(fd, 0, SEEK_END) > 256 * 1024) {   /* keep it small: start over */
            close(fd);
            fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        }
        if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
    }
    write(2, line, (size_t)n);
}

static int read_small(const char *path, char *buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = (int)read(fd, buf, (size_t)cap - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

static void write_atomic(const char *path, const char *text) {
    char tmp[220];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    write(fd, text, strlen(text));
    close(fd);
    rename(tmp, path);
}

static void trim(char *s) {
    int n = (int)strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, (size_t)(n - i + 1));
}

static int looks_like_ip(const char *s) {
    int dots = 0, digits = 0;
    for (; *s; s++) {
        if (*s == '.') { if (!digits) return 0; dots++; digits = 0; }
        else if (*s >= '0' && *s <= '9') { if (++digits > 3) return 0; }
        else return 0;
    }
    return dots == 3 && digits;
}

/* ---- config ------------------------------------------------------------------------------------------------- */
static void conf_defaults(Conf *c) {
    memset(c, 0, sizeof *c);
    c->gw_port = 6801;
    c->listen_port = 35000;
    c->tester = 0xF4;
}

static void conf_load(Conf *c, const char *path) {
    char buf[2048];
    if (read_small(path, buf, sizeof buf) < 0) return;
    char *line = buf;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *eq = strchr(line, '=');
        if (eq && line[0] != '#') {
            *eq = 0;
            char *k = line, *v = eq + 1;
            trim(k);
            trim(v);
            if (!strcmp(k, "gateway") && looks_like_ip(v)) { snprintf(c->gateway, sizeof c->gateway, "%s", v); snprintf(c->gw_source, sizeof c->gw_source, "%s", path); }
            else if (!strcmp(k, "gw_port")) c->gw_port = (unsigned)strtol(v, 0, 10);
            else if (!strcmp(k, "listen_port")) c->listen_port = (unsigned)strtol(v, 0, 10);
            else if (!strcmp(k, "tester")) c->tester = (unsigned)strtol(v, 0, 16) & 0xFF;
            else if (!strcmp(k, "listen_sock")) snprintf(c->listen_sock, sizeof c->listen_sock, "%s", v);
            else if (!strcmp(k, "gw_sock")) snprintf(c->gw_sock, sizeof c->gw_sock, "%s", v);
        }
        line = next;
    }
}

/* Other plugins may keep the gateway address in <plugin>/gateway-ip.txt: reuse what the user set up there. */
static void conf_find_gateway(Conf *c) {
    static const char *const roots[] = {"/var/opt/hmi/data/ID5/Plugins", "/opt/hmi/ID5/data/rw/Plugins", 0};
    for (int r = 0; roots[r] && !c->gateway[0]; r++) {
        DIR *d = opendir(roots[r]);
        if (!d) continue;
        void *ent;
        while ((ent = readdir(d)) && !c->gateway[0]) {
            const char *name = qm_dirent_name(ent);
            if (name[0] == '.') continue;
            char path[256], buf[64];
            snprintf(path, sizeof path, "%s/%s/gateway-ip.txt", roots[r], name);
            if (read_small(path, buf, sizeof buf) <= 0) continue;
            trim(buf);
            if (looks_like_ip(buf)) {
                snprintf(c->gateway, sizeof c->gateway, "%s", buf);
                snprintf(c->gw_source, sizeof c->gw_source, "%s", path);
            }
        }
        closedir(d);
    }
}

static void use_sock(const char *sock) {           /* QNX: pick the io-pkt instance for the next socket() */
    if (!sock[0]) return;
    setenv("SOCK", sock, 1);
}

#define RCB_MAX_LISTEN 4

/* default io-pkt instance ("") + every prefixed one: QNX io-pkt started with prefix=/P serves /P/dev/socket */
static void find_stacks(char socks[][96], int *n) {
    socks[(*n)++][0] = 0;
    DIR *d = opendir("/");
    if (!d) return;
    void *ent;
    char path[160];
    while ((ent = readdir(d)) && *n < RCB_MAX_LISTEN) {
        const char *name = qm_dirent_name(ent);
        if (name[0] == '.' || !strcmp(name, "dev") || !strcmp(name, "proc") || !strcmp(name, "net")) continue;
        snprintf(path, sizeof path, "/%s/dev/socket", name);
        if (access(path, 0) == 0) snprintf(socks[(*n)++], 96, "/%s", name);
    }
    closedir(d);
}

static int open_listener(unsigned port) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) return -1;
    int one = 1;
    struct sockaddr_in a;
    rcb_sockaddr(&a, INADDR_ANY, port);
    if (setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 || bind(ls, (struct sockaddr *)&a, sizeof a) != 0 ||
        listen(ls, 2) != 0) {
        int e = RCB_ERRNO;
        close(ls);
        RCB_SET_ERRNO(e);
        return -1;
    }
    return ls;
}

/* ---- status file (the HMI screen shows its lines) ------------------------------------------------------------- */
static void write_status(int force) {
    long now = (long)time(0);
    if (!force && now == g_last_status) return;
    g_last_status = now;
    char text[1024], path[200], rpm[24] = "-", speed[24] = "-";
    if (g_elm.have_rpm) snprintf(rpm, sizeof rpm, "%u", (unsigned)((g_elm.rpm_raw[0] << 8 | g_elm.rpm_raw[1]) / 4));
    if (g_elm.have_speed) snprintf(speed, sizeof speed, "%u km/h", (unsigned)g_elm.speed_raw);
    snprintf(text, sizeof text,
             "Server: %s\n"
             "Phone: %s\n"
             "Car: %s\n"
             "RPM %s   Speed %s\n"
             "Requests %lu, answered %lu\n"
             "pid=%d time=%ld sessions=%lu last=%s\n",
             g_server, g_client >= 0 ? g_phone : "waiting for RaceChrono", g_hsfz.state, rpm, speed,
             g_elm.requests, g_elm.answered, (int)getpid(), now, g_sessions, g_elm.last[0] ? g_elm.last : "-");
    path_in_state(path, sizeof path, "status.txt");
    write_atomic(path, text);
}

/* ---- ELM output goes to the phone ---------------------------------------------------------------------------- */
static void to_phone(void *ctx, const char *t, size_t n) {
    (void)ctx;
    while (g_client >= 0 && n > 0) {
        ssize_t k = send(g_client, t, n, 0);
        if (k <= 0) { logf_("send to phone failed"); return; }
        t += k;
        n -= (size_t)k;
    }
}

static int counting_uds(void *ctx, unsigned ecu, const uint8_t *req, int n, uint8_t *resp, int cap) {
    int r = hsfz_request(ctx, ecu, req, n, resp, cap);
    write_status(0);
    return r;
}

/* ---- commands ------------------------------------------------------------------------------------------------ */
static int pid_running(int *pid_out) {
    char path[200], buf[32];
    path_in_state(path, sizeof path, "rcbridge.pid");
    if (read_small(path, buf, sizeof buf) <= 0) return 0;
    int pid = (int)strtol(buf, 0, 10);
    if (pid_out) *pid_out = pid;
    return pid > 0 && kill(pid, 0) == 0;
}

static int cmd_stop(void) {
    int pid = 0;
    char path[200];
    if (!pid_running(&pid)) {
        printf("not running\n");
        return 0;
    }
    kill(pid, 15);
    for (int i = 0; i < 30 && kill(pid, 0) == 0; i++) usleep(100000);
    path_in_state(path, sizeof path, "rcbridge.pid");
    unlink(path);
    path_in_state(path, sizeof path, "status.txt");
    write_atomic(path, "Server: stopped\nPhone: -\nCar: -\n \n \n");
    printf("stopped %d\n", pid);
    return 0;
}

static int cmd_status(void) {
    char path[200], buf[1024];
    path_in_state(path, sizeof path, "status.txt");
    int running = pid_running(0);
    if (read_small(path, buf, sizeof buf) < 0) snprintf(buf, sizeof buf, "Server: never started\n");
    printf("%s%s", running ? "" : "(not running)\n", buf);
    return running ? 0 : 1;
}

static void serve_client(int fd, const char *peer) {
    g_client = fd;
    g_sessions++;
    snprintf(g_phone, sizeof g_phone, "%s", peer);
    logf_("phone %s connected", peer);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    rcb_timeouts(fd, 1000);
    elm_init(&g_elm, counting_uds, &g_hsfz, to_phone, 0);
    write_status(1);
    char buf[256];
    for (;;) {
        ssize_t k = recv(fd, buf, sizeof buf, 0);
        if (k > 0) { elm_feed(&g_elm, buf, (size_t)k); continue; }
        if (k < 0 && (RCB_ERRNO == RCB_EAGAIN || RCB_ERRNO == RCB_EINTR)) {   /* idle second: refresh status */
            write_status(0);
            continue;
        }
        break;                                                              /* closed or error */
    }
    logf_("phone %s gone after %lu requests (%lu answered)", peer, g_elm.requests, g_elm.answered);
    close(fd);
    g_client = -1;
    hsfz_close(&g_hsfz);                                                    /* free the gateway between sessions */
    write_status(1);
}

static int cmd_serve(const char *conf_path) {
    char path[200], buf[32];
    mkdir(g_state, 0775);
    int other = 0;
    if (pid_running(&other) && other != (int)getpid()) {
        printf("already running (pid %d)\n", other);
        return 0;
    }
    path_in_state(path, sizeof path, "rcbridge.pid");
    snprintf(buf, sizeof buf, "%d\n", (int)getpid());
    write_atomic(path, buf);

    conf_defaults(&g_conf);
    conf_load(&g_conf, conf_path);
    conf_find_gateway(&g_conf);
    logf_("rcbridge " RCB_VERSION " start: gateway %s (%s), listen %u", g_conf.gateway[0] ? g_conf.gateway : "(none)",
          g_conf.gw_source[0] ? g_conf.gw_source : "-", g_conf.listen_port);
    hsfz_init(&g_hsfz, g_conf.gateway[0] ? g_conf.gateway : "0.0.0.0", g_conf.gw_port, g_conf.tester);
    if (!g_conf.gateway[0]) snprintf(g_hsfz.state, sizeof g_hsfz.state, "no gateway address set");
    elm_init(&g_elm, counting_uds, &g_hsfz, to_phone, 0);

    /* Phone side: listen_sock set -> that io-pkt instance only. Unset -> every instance found (the default one plus
     * each /<prefix>/dev/socket): Wi-Fi may sit on any of them (in the emulator the only network is on /idrive). */
    char socks[RCB_MAX_LISTEN][96];
    int nsocks = 0;
    if (g_conf.listen_sock[0]) snprintf(socks[nsocks++], sizeof socks[0], "%s", g_conf.listen_sock);
    else find_stacks(socks, &nsocks);
    const char *orig_sock = getenv("SOCK");
    char orig[96] = "";
    if (orig_sock) snprintf(orig, sizeof orig, "%s", orig_sock);
    struct pollfd pfd[RCB_MAX_LISTEN];
    int nl = 0, last_err = 0;
    char where[160] = "";
    for (int i = 0; i < nsocks; i++) {
        if (socks[i][0]) setenv("SOCK", socks[i], 1);
        else if (orig[0]) setenv("SOCK", orig, 1);
        else unsetenv("SOCK");
        int ls = open_listener(g_conf.listen_port);
        if (ls < 0) {
            last_err = RCB_ERRNO;
            logf_("listen on %s: errno %d", socks[i][0] ? socks[i] : "default stack", last_err);
            continue;
        }
        logf_("listening on %s port %u", socks[i][0] ? socks[i] : "default stack", g_conf.listen_port);
        size_t wl = strlen(where);
        snprintf(where + wl, sizeof where - wl, "%s%s", wl ? "," : "", socks[i][0] ? socks[i] : "default");
        pfd[nl].fd = ls;
        pfd[nl].events = RCB_POLLIN;
        pfd[nl].revents = 0;
        nl++;
    }
    if (orig[0]) setenv("SOCK", orig, 1); else unsetenv("SOCK");
    /* Car side: gw_sock set -> that instance. Unset -> try every instance at connect time, remember the one that works. */
    if (g_conf.gw_sock[0]) use_sock(g_conf.gw_sock);
    else {
        char gws[RCB_MAX_LISTEN][96];
        int ngw = 0;
        find_stacks(gws, &ngw);
        if (ngw > 1) hsfz_set_stacks(&g_hsfz, gws, ngw);
    }
    if (!nl) {
        snprintf(g_server, sizeof g_server, "cannot listen on port %u (errno %d)", g_conf.listen_port, last_err);
        logf_("%s", g_server);
        write_status(1);
        path_in_state(path, sizeof path, "rcbridge.pid");
        unlink(path);
        return 2;
    }
    logf_("phone side: %s", where);
    snprintf(g_server, sizeof g_server, "port %u, ELM327 Wi-Fi", g_conf.listen_port);
    write_status(1);
    for (;;) {
        int r = nl == 1 ? 1 : poll(pfd, (unsigned)nl, -1);
        if (r < 0) {
            if (RCB_ERRNO != RCB_EINTR) { logf_("poll failed, errno %d", RCB_ERRNO); usleep(500000); }
            continue;
        }
        for (int i = 0; i < nl; i++) {
            if (nl > 1 && !pfd[i].revents) continue;
            pfd[i].revents = 0;
            struct sockaddr_in peer;
            socklen_t pl = sizeof peer;
            int fd = accept(pfd[i].fd, (struct sockaddr *)&peer, &pl);
            if (fd < 0) {
                if (RCB_ERRNO == RCB_EINTR || RCB_ERRNO == RCB_EAGAIN) continue;
                logf_("accept failed, errno %d", RCB_ERRNO);
                usleep(500000);
                continue;
            }
            char peer_ip[20];
            rcb_ntoa(peer.sin_addr.s_addr, peer_ip, sizeof peer_ip);
            serve_client(fd, peer_ip);
        }
    }
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "status";
    char conf[200] = "";
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--state") && i + 1 < argc) snprintf(g_state, sizeof g_state, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--conf") && i + 1 < argc) snprintf(conf, sizeof conf, "%s", argv[++i]);
        else { printf("unknown option %s\n", argv[i]); return 64; }
    }
    if (!conf[0]) path_in_state(conf, sizeof conf, "rcbridge.conf");
    if (!strcmp(cmd, "serve")) return cmd_serve(conf);
    if (!strcmp(cmd, "stop")) return cmd_stop();
    if (!strcmp(cmd, "status")) return cmd_status();
    printf("rcbridge " RCB_VERSION "\nusage: rcbridge-qnx serve|stop|status [--state DIR] [--conf FILE]\n");
    return 64;
}
