/* nbte_drive.h - the driving experience switch (COMFORT / SPORT / ECO PRO ...), shared in RAM between apps
 * (header only, C and C++).
 *
 * One publisher (a plugin that listens to the HMI's Car Data Service, see nbte_drive_cds.hpp) writes the mode to
 * /dev/shmem/nbte/drive; any app or daemon reads it with nbte_drive_read(). One line, replaced with one write():
 *
 *     v=1 seq=7 t=1765400000 mode=4 name=sport
 *
 *   mode  the mode in the numbers of CDS driving.mode ({"mode":N}); -1 while the car has sent none
 *   name  nbte_drive_name(mode): traction, comfort, basic, sport, sport_plus, dsc_off, eco, eco_plus, comfort_plus,
 *         or "unknown"
 *
 * The numbers are the ones the CarData property is known to carry on F-series cars: 1 traction, 2 comfort, 3 the basic
 * mode (shown as comfort), 4 sport, 5 sport+, 6 DSC off / race, 7 eco pro, 8 eco pro+, 9 comfort+. 0 (starting) and
 * 15 / 63 / 255 (the bus fields' "invalid") are not modes. driving.mode35up, which a car sends INSTEAD of driving.mode
 * depending on its coding, counts differently (there 3 is SPORT): nbte_drive_from_35up() brings it to the same numbers.
 * An app that hides something outside Sport asks nbte_drive_is_calm(), which is 0 for a number not listed here: what we
 * do not understand must not switch a thing off.
 * Integer arithmetic only, no float formatting (the unit's minimal C library).
 */
#ifndef NBTE_DRIVE_H
#define NBTE_DRIVE_H

#include "qnxmini.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NBTE_DRIVE_DIR  "/dev/shmem/nbte"
#define NBTE_DRIVE_PATH NBTE_DRIVE_DIR "/drive"

enum {
    NBTE_DRIVE_NONE = -1,
    NBTE_DRIVE_TRACTION = 1,
    NBTE_DRIVE_COMFORT = 2,
    NBTE_DRIVE_BASIC = 3,
    NBTE_DRIVE_SPORT = 4,
    NBTE_DRIVE_SPORT_PLUS = 5,
    NBTE_DRIVE_DSC_OFF = 6,
    NBTE_DRIVE_ECO = 7,
    NBTE_DRIVE_ECO_PLUS = 8,
    NBTE_DRIVE_COMFORT_PLUS = 9
};

struct nbte_drive {
    int mode;                            /* NBTE_DRIVE_..., _NONE when not known */
    unsigned long seq;
    long t;                              /* time(NULL) of the write */
};

static inline const char *nbte_drive_name(int mode)
{
    static const char *const names[] = {"none", "traction", "comfort", "basic", "sport", "sport_plus", "dsc_off", "eco",
                                        "eco_plus", "comfort_plus"};
    if (mode == NBTE_DRIVE_NONE)
        return names[0];
    return mode >= 1 && mode <= 9 ? names[mode] : "unknown";
}

/* SPORT, SPORT+ and DSC OFF: the modes a driver picks to drive hard (shift lights, a tachometer on the HUD). */
static inline int nbte_drive_is_sport(int mode)
{
    return mode == NBTE_DRIVE_SPORT || mode == NBTE_DRIVE_SPORT_PLUS || mode == NBTE_DRIVE_DSC_OFF;
}

/* A mode we know that is not one of the hard ones. 0 for "not known" and for a number without a name. */
static inline int nbte_drive_is_calm(int mode)
{
    return mode >= 1 && mode <= 9 && !nbte_drive_is_sport(mode);
}

/* The whole number after `key` in JSON ("\"mode\"") or key=value text ("mode="); 1 if found. */
static inline int nbte_drive_find_int(const char *text, const char *key, long *out)
{
    const char *at = text;
    size_t n = strlen(key);
    while (text && (at = strstr(at, key)) != 0) {
        const char *s = at + n;
        int word_start = at == text || at[-1] == ' ' || at[-1] == '{' || at[-1] == ',';
        while (*s == ' ' || *s == ':' || *s == '"')
            s++;
        if (word_start && ((*s >= '0' && *s <= '9') || (*s == '-' && s[1] >= '0' && s[1] <= '9'))) {
            int neg = *s == '-';
            long v = 0;
            if (neg)
                s++;
            for (; *s >= '0' && *s <= '9'; s++)
                if (v < 200000000L)      /* a 32-bit long holds t (10 digits) up to 1999999999 */
                    v = v * 10 + (*s - '0');
            *out = neg ? -v : v;
            return 1;
        }
        at += n;
    }
    return 0;
}

/* CDS driving.mode / driving.mode35up: {"mode":4}. 1 when a mode was found; "starting" and "invalid" are none. */
static inline int nbte_drive_from_cds(const char *json, struct nbte_drive *d)
{
    long v;
    if (!nbte_drive_find_int(json, "\"mode\"", &v) || v < 1 || v == 15 || v == 63 || v >= 255)
        return 0;
    d->mode = (int)v;
    return 1;
}

/* A value of driving.mode35up in the numbers of driving.mode. The head unit's own screens group its values so: 1-3 the
   sport side (3 SPORT, the one that can be configured), 4, 5 and 10 the comfort side, 7-9 the ECO PRO side. Any other
   becomes 100 + value, a number without a name, so that it is neither sport nor calm. */
static inline int nbte_drive_from_35up(int value)
{
    static const signed char modes[] = {
        0, NBTE_DRIVE_DSC_OFF, NBTE_DRIVE_SPORT_PLUS, NBTE_DRIVE_SPORT, NBTE_DRIVE_COMFORT, NBTE_DRIVE_COMFORT_PLUS, 0,
        NBTE_DRIVE_ECO, NBTE_DRIVE_ECO, NBTE_DRIVE_ECO, NBTE_DRIVE_BASIC};
    return value >= 1 && value <= 10 && modes[value] ? modes[value] : 100 + value;
}

/* A car carries the switch in ONE of the two properties; the other may still deliver a value that never moves, and
   deliver it again and again. So a property takes over only when its own value moves, or when nothing is known yet.
   seen: the last mode of each property, both NBTE_DRIVE_NONE at first. Returns the mode in force. */
static inline int nbte_drive_merge(int seen[2], int which, int mode, int current)
{
    int moved = seen[which] != NBTE_DRIVE_NONE && seen[which] != mode;
    seen[which] = mode;
    return moved || current == NBTE_DRIVE_NONE ? mode : current;
}

static inline int nbte_drive_format(const struct nbte_drive *d, char *out, size_t cap)
{
    int n = snprintf(out, cap, "v=1 seq=%lu t=%ld mode=%d name=%s", d->seq, d->t, d->mode, nbte_drive_name(d->mode));
    return n > 0 && (size_t)n < cap ? n : -1;
}

/* One line of the file; 1 when it is a v=1 line. */
static inline int nbte_drive_parse(const char *text, struct nbte_drive *d)
{
    long v;
    d->mode = NBTE_DRIVE_NONE;
    d->seq = 0;
    d->t = 0;
    if (!text || strncmp(text, "v=1", 3) || (text[3] != ' ' && text[3] != '\n' && text[3]))
        return 0;
    if (nbte_drive_find_int(text, "seq=", &v)) d->seq = (unsigned long)v;
    if (nbte_drive_find_int(text, "t=", &v)) d->t = v;
    if (nbte_drive_find_int(text, "mode=", &v)) d->mode = (int)v;
    return 1;
}

/* Publish to `path` (0: NBTE_DRIVE_PATH); seq and t are filled in. One write() + ftruncate(): /dev/shmem on QNX 6.5
   can't rename over a file. 0: ok. */
static inline int nbte_drive_write_to(const char *path, struct nbte_drive *d)
{
    char line[96];
    int fd, n, ok;
    if (!path) {
        path = NBTE_DRIVE_PATH;
        mkdir(NBTE_DRIVE_DIR, 0775);
    }
    d->seq++;
    d->t = (long)time(0);
    n = nbte_drive_format(d, line, sizeof line - 1);
    if (n < 0)
        return -1;
    line[n++] = '\n';
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0)
        return -1;
    ok = write(fd, line, (size_t)n) == n && ftruncate(fd, n) == 0;
    close(fd);
    return ok ? 0 : -1;
}

static inline int nbte_drive_write(struct nbte_drive *d)
{
    return nbte_drive_write_to(0, d);
}

/* Read `path` (0: NBTE_DRIVE_PATH): the mode, or NBTE_DRIVE_NONE when there is no file or it is older than
   max_age_s seconds (max_age_s <= 0: any age). The publisher rewrites it once a minute while it runs. */
static inline int nbte_drive_read_from(const char *path, long max_age_s)
{
    char text[128];
    struct nbte_drive d;
    long age;
    int fd = open(path ? path : NBTE_DRIVE_PATH, O_RDONLY), n;
    if (fd < 0)
        return NBTE_DRIVE_NONE;
    n = (int)read(fd, text, sizeof text - 1);
    close(fd);
    if (n <= 0)
        return NBTE_DRIVE_NONE;
    text[n] = 0;
    if (!nbte_drive_parse(text, &d))
        return NBTE_DRIVE_NONE;
    age = (long)time(0) - d.t;
    return max_age_s <= 0 || (age >= -5 && age <= max_age_s) ? d.mode : NBTE_DRIVE_NONE;
}

static inline int nbte_drive_read(long max_age_s)
{
    return nbte_drive_read_from(0, max_age_s);
}

#ifdef __cplusplus
}
#endif

#endif
