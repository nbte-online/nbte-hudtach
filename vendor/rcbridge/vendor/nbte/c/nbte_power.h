/* nbte_power.h - how often a background program wakes up and redraws, with parameters the owner can change or
 * switch off (header only, C and C++, integers only).
 *
 * The head unit runs iDrive, the maps and the sound on the same processor. A daemon that looks around ten times a
 * second while nothing happens takes that time from them. With this header a daemon runs at its working rate while
 * it has work, stays there for a moment afterwards, then slows down; and it writes or draws only what changed.
 *
 *     static struct nbte_power g_power;
 *     nbte_power_init(&g_power, "myapp", 120, 500, 5000);        // working and idle step, how long to stay awake
 *     while (!g_stop) {
 *         int busy = do_a_round();                               // 1 = something is on the screen or came in
 *         if (nbte_power_every(&g_power, &g_layout_ms, 1000))    // about once a second at either rate
 *             reload_layout();
 *         if (nbte_power_changed(&g_power, &g_text_seen, text, strlen(text)))
 *             write_whole(path, text);
 *         usleep(nbte_power_next(&g_power, busy) * 1000);
 *     }
 *
 * The owner's file NBTE_POWER_PATH (missing = the defaults of each app), read again about every 10 s:
 *
 *     background=eco            eco (default): slow down when idle; full: always the working rate
 *     redraw=changed            changed (default): skip what is the same; always: write and draw every round
 *     hudtach.background=full   the same key for one app, wins over the line for all, wherever it stands
 *     hudtach.idle_ms=1000      also active_ms and settle_ms; values out of range are cut to the nearest allowed one
 */
#ifndef NBTE_POWER_H
#define NBTE_POWER_H

#include "qnxmini.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NBTE_POWER_PATH
#define NBTE_POWER_PATH "/var/opt/nbte/power.conf"
#endif
#define NBTE_POWER_RELOAD_MS 10000
#define NBTE_POWER_STEP_MIN 10           /* a shorter step is a busy loop */
#define NBTE_POWER_STEP_MAX 10000        /* a longer one looks like a program that hangs */
#define NBTE_POWER_SETTLE_MAX 600000

struct nbte_power {
    char app[24];
    int own_active, own_idle, own_settle;   /* what the app asked for */
    int full;                               /* background=full: never slow down */
    int always;                             /* redraw=always: nothing is skipped */
    int active_ms, idle_ms, settle_ms;      /* in force now */
    int quiet_ms;                           /* how long there has been no work */
    int step_ms;                            /* the wait before this round */
    int reload_ms;
};

static inline int nbte_power_limit(long value, int low, int high)
{
    return value < low ? low : value > high ? high : (int)value;
}

static inline void nbte_power_set(struct nbte_power *p, const char *key, const char *value)
{
    if (!strcmp(key, "background"))
        p->full = !strcmp(value, "full");
    else if (!strcmp(key, "redraw"))
        p->always = !strcmp(value, "always");
    else if (value[0] < '0' || value[0] > '9')
        return;                             /* not a number: the app's own value stays */
    else if (!strcmp(key, "active_ms"))
        p->active_ms = nbte_power_limit(strtol(value, 0, 10), NBTE_POWER_STEP_MIN, NBTE_POWER_STEP_MAX);
    else if (!strcmp(key, "idle_ms"))
        p->idle_ms = nbte_power_limit(strtol(value, 0, 10), NBTE_POWER_STEP_MIN, NBTE_POWER_STEP_MAX);
    else if (!strcmp(key, "settle_ms"))
        p->settle_ms = nbte_power_limit(strtol(value, 0, 10), 0, NBTE_POWER_SETTLE_MAX);
}

/* One pass over "key=value" lines: the keys for all apps (own = 0) or those with this app's name in front (1). */
static inline void nbte_power_lines(struct nbte_power *p, const char *text, int own)
{
    size_t name = strlen(p->app);
    while (*text) {
        char line[80];
        size_t n = 0;
        for (; *text && *text != '\n'; text++)
            if (*text != ' ' && *text != '\t' && *text != '\r' && n < sizeof line - 1)
                line[n++] = *text;
        line[n] = 0;
        if (*text)
            text++;
        char *value = strchr(line, '=');
        if (line[0] == '#' || !value)
            continue;
        *value++ = 0;
        if (!own)
            nbte_power_set(p, line, value);
        else if (!strncmp(line, p->app, name) && line[name] == '.')
            nbte_power_set(p, line + name + 1, value);
    }
}

static inline void nbte_power_load(struct nbte_power *p)
{
    char text[1024];
    int fd = open(NBTE_POWER_PATH, O_RDONLY), n = 0;
    if (fd >= 0) {
        n = (int)read(fd, text, sizeof text - 1);
        close(fd);
    }
    text[n > 0 ? n : 0] = 0;
    p->full = p->always = 0;
    p->active_ms = p->own_active;
    p->idle_ms = p->own_idle;
    p->settle_ms = p->own_settle;
    nbte_power_lines(p, text, 0);
    nbte_power_lines(p, text, 1);
    if (p->idle_ms < p->active_ms)
        p->idle_ms = p->active_ms;
}

/* The app's own rates: active_ms while it works, idle_ms once it has had nothing to do for settle_ms. */
static inline void nbte_power_init(struct nbte_power *p, const char *app, int active_ms, int idle_ms, int settle_ms)
{
    memset(p, 0, sizeof *p);
    snprintf(p->app, sizeof p->app, "%s", app);
    p->own_active = active_ms;
    p->own_idle = idle_ms;
    p->own_settle = settle_ms;
    nbte_power_load(p);
}

/* How long to wait before the next round, in ms. busy: this round had work (or something is on the screen). */
static inline int nbte_power_next(struct nbte_power *p, int busy)
{
    if (busy)
        p->quiet_ms = 0;
    p->step_ms = p->full || p->quiet_ms < p->settle_ms ? p->active_ms : p->idle_ms;
    if (busy)
        p->step_ms = p->active_ms;          /* settle_ms=0: slow down at once, but not while there is work */
    if (p->quiet_ms < NBTE_POWER_SETTLE_MAX)
        p->quiet_ms += p->step_ms;
    p->reload_ms += p->step_ms;
    if (p->reload_ms >= NBTE_POWER_RELOAD_MS) {
        p->reload_ms = 0;
        nbte_power_load(p);
    }
    return p->step_ms;
}

/* 1 about every `period` ms, whatever the rate: for work that used to be counted in rounds. Call once a round. */
static inline int nbte_power_every(const struct nbte_power *p, int *waited, int period)
{
    *waited += p->step_ms;
    if (*waited < period)
        return 0;
    *waited = 0;
    return 1;
}

/* 1 when these bytes differ from the last ones given with this slot (0 = nothing yet), or with redraw=always. */
static inline int nbte_power_changed(const struct nbte_power *p, unsigned *slot, const void *bytes, size_t length)
{
    const unsigned char *b = (const unsigned char *)bytes;
    unsigned hash = 2166136261u;            /* FNV-1a */
    for (size_t i = 0; i < length; i++)
        hash = (hash ^ b[i]) * 16777619u;
    if (!hash)
        hash = 1;
    if (hash == *slot && !p->always)
        return 0;
    *slot = hash;
    return 1;
}

#ifdef __cplusplus
}
#endif
#endif
