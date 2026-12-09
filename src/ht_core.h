/* ht_core.h - HUD tachometer core: gear estimate from rpm and speed, HUD frames as hudsend stream batches.
 *
 * Pure functions (no I/O), shared by the QNX daemon and the host tests.
 *
 * HUD layout (HUDTerminal instance 2, the nav area's two 120 x 72 planes, both visible at once):
 *   plane 0x20  the rpm bar along the top: lit part from the left, the red zone marked dim from `redline`,
 *               the lit part turns orange from `shift` (the shift cue)
 *   plane 0x1F  the gear, one large glyph below the bar (redrawn only when it changes)
 * The HUD draws the speed itself, below the nav area.
 */
#ifndef HT_CORE_H
#define HT_CORE_H

#include "qnxmini.h"

#define HT_MAX_GEARS   10
#define HT_BAR_WIDTH   120
#define HT_BATCH_BYTES 4096

struct ht_config {
    int max_rpm;                     /* right end of the bar */
    int redline;                     /* red zone starts here */
    int shift;                       /* the bar turns orange from here */
    int gears;                       /* entries in rpm_per_kph */
    int rpm_per_kph[HT_MAX_GEARS];   /* engine rpm at 1 km/h in each gear, in tenths (558 = 55.8), 1st first */
    int tolerance;                   /* a gear matches when rpm/kph is within this many permille of its value */
};

void ht_config_defaults(struct ht_config *c);

/* Apply one key=value pair (max_rpm, redline, shift, gears = comma list, tolerance in percent).
 * Returns 0, or -1 for an unknown key or a bad value (the config stays as it was). */
int ht_config_set(struct ht_config *c, const char *key, const char *value);

/* Gear estimate with hysteresis: a new gear is reported after it matched `confirm` samples in a row. */
struct ht_gear {
    int shown;                       /* 0 = none (standing, clutch, between gears too long) */
    int candidate, count;
};

/* The gear rpm/kph matches right now: 1..gears, or 0. */
int ht_gear_match(const struct ht_config *c, int rpm, int kph);

/* Feed one sample; returns the gear to show (0 = none). */
int ht_gear_feed(struct ht_gear *g, const struct ht_config *c, int rpm, int kph);

/* What one bar frame looks like; frames that look the same are not sent again. */
/* The car's own data, as the plugin (hudtach_app.cpp) copies it from the HMI's Car Data Service into the state
 * file "cds": one line "rpm kph gear shift", -1 = no value yet. gear is CDS driving.gear: 1 N, 2 R, 3 P, 4 D,
 * 5..12 D1..D8 (gearbox gear + 4), 15 transient. Returns 1 when the line holds an rpm. */
struct ht_cds {
    int rpm, kph, gear, shift;
};
int ht_cds_parse(const char *line, struct ht_cds *out);
int ht_cds_gear(int code);                                      /* 1..8 for D1..D8, else 0 */

struct ht_bar {
    int lit;                         /* lit width, 0..HT_BAR_WIDTH */
    int red_from;                    /* x where the red zone starts */
    int shift;                       /* lit part orange */
};

struct ht_bar ht_bar_for(const struct ht_config *c, int rpm);

/* Batches: one line of space-separated hudsend messages (INST:FKT:HEX), no newline. Return the length, or -1
 * when it does not fit. */
int ht_batch_bar(const struct ht_bar *bar, char *out, int capacity);
int ht_batch_gear(int gear, char *out, int capacity);          /* gear 0 = empty plane */
int ht_batch_show(char *out, int capacity);                     /* nav area and both planes on, texts off */
int ht_batch_hide(char *out, int capacity);                     /* everything off, planes emptied */

#endif
