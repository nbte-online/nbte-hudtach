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
#ifdef __cplusplus
extern "C" {
#endif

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

extern int ht_text_mode;             /* 1: 6WA texts (rpm + gear), see ht_batch_text */
extern int ht_instance;              /* HUDTerminal instance: 2 HUD (default), 0 cluster */

void ht_config_defaults(struct ht_config *c);

/* Where the owner moved each element, in HUD pixels from its default place (+x right, +y down). Kept in
 * /var/opt/hudtach/layout.conf (outside the plugin folder, so an update keeps it); the settings screen's sliders write
 * it, the daemon reads it again when it changes. Points are clamped to the picture (the 6WA drops a polygon with a
 * point at x < ~5). */
#define HT_LAYOUT_RANGE 40
#define HT_LAYOUT_BYTES 4096
int ht_option(const char *text, const char *name, const char *yes, const char *no, int fallback);
int ht_merge(const char *old_text, const char *updates, char *out, int capacity);

struct ht_layout {
    int bar_x, bar_y;                /* the rpm bar (HUD) / the segment comb (6WA) */
    int gear_x, gear_y;              /* the gear */
    int rpm_x, rpm_y;                /* the rpm digits */
    int gear_size, rpm_size;         /* percent of the designed size, HT_SIZE_MIN..HT_SIZE_MAX (100 = as designed) */
    int strip;                       /* 1: the bar alone, no gear and no rpm digits (key strip=0|1) */
};
#define HT_SIZE_MIN 50
#define HT_SIZE_MAX 200
extern struct ht_layout ht_layout;
void ht_layout_defaults(struct ht_layout *l);
/* key = bar_x ... rpm_y (a signed number, clamped to +-HT_LAYOUT_RANGE), gear_size / rpm_size (percent, clamped to
 * HT_SIZE_MIN..HT_SIZE_MAX) or strip (0 / 1). Returns 0, or -1 for an unknown key or no number. */
int ht_layout_set(struct ht_layout *l, const char *key, const char *value);
/* Parse a whole layout.conf text (key=value lines, # comments) over the defaults. */
void ht_layout_parse(struct ht_layout *l, const char *text);
/* The file text for l: one key=value line each. Returns the length. */
int ht_layout_format(const struct ht_layout *l, char *out, int capacity);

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
/* the gear glyph (gear 0 = none) and the rpm in thousands ("1.5"; "" or 0 = none) in the HUD's twin plane */
int ht_batch_gear(int gear, const char *rpm, char *out, int capacity);
int ht_batch_show(char *out, int capacity);                     /* nav area and both planes on, texts off */
int ht_batch_hide(char *out, int capacity);
/* 6WA: the gear digit (or nothing) in the nav distance text, rpm rounded to 100 in the unit text */
/* The selector as a gear value for ht_text_for (1..9 stay digits). CDS driving.gear on the car (2026-12-10):
   3 P, 2 R, 1 N, 4 D without a gear, 5..12 the gearbox's gear 1..8 (D, S and manual alike): shown as the digit,
   as a shift light does; D only while the gearbox gives no gear. */
#define HT_GEAR_P 20
#define HT_GEAR_R 21
#define HT_GEAR_N 22
#define HT_GEAR_D 23
int ht_cds_selector(int code);      /* the value above, 1..8 for 5..12, or 0 = not known */

/* What the gear shows, steadied: a digit is taken at once, anything else (P R N D, none) only after it was seen
   `hold` samples in a row - CDS sends a short N or D between two gears, which made the letter blink. */
struct ht_gear_hold {
    int shown, candidate, count;
};
int ht_gear_steady(struct ht_gear_hold *h, int gear, int hold);
void ht_text_for(const struct ht_config *c, int rpm, int gear, char distance[12], char unit[8]);
int ht_batch_text(const char *distance, const char *unit, int first, char *out, int capacity);
int ht_batch_text_hide(char *out, int capacity);
#define HT_SEGMENTS 10                /* 6WA bar blocks */
int ht_segments_for(const struct ht_config *c, int rpm);
int ht_batch_segments(const struct ht_config *c, int lit, int shift, char *out, int capacity);
int ht_batch_segments_add(const struct ht_config *c, int from, int lit, int shift, char *out, int capacity);

/* 6WB HUD (instance 2), comb look, drawn without a blink: the whole frame (comb, and the gear + rpm digits unless
   they are 0) goes into the hidden one of the two pictures (buffer 0 = plane 0x20, 1 = twin 0x1F), which is then
   shown, and only then the other hidden. first = 1: the nav texts emptied and hidden, the area shown. */
int ht_batch_frame(const struct ht_config *c, int buffer, int first, int lit, int shift, const char *gear,
                   const char *rpm, char *out, int capacity);
/* While a nav hint is on the HUD: a thin comb along the top of the twin picture, nothing else of ours; the plane
   (the hint's arrow) is left alone. HT_STRIP_TOP = the rows it takes, kept free by the hint.
   yield = 1: the plane and the twin emptied first (our frame goes, the hint comes); yield = 2: only the twin, the
   plane already holds the hint's arrow (nothing of ours was on the HUD: started during the hint). from >= 0 and lit >= from with
   the same shift: only the new teeth are added (nothing erased, no blink). */
#define HT_STRIP_TOP 10
int ht_batch_strip(const struct ht_config *c, int yield, int from, int lit, int shift, char *out, int capacity);
int ht_batch_strip_clear(char *out, int capacity);                /* the strip gone, the hint stays */

/* What the screen says about the display. A frame handed to hudsend proves nothing: on a car without that display
   hudsend waits HT_LINK_SETUP_S for it and ends with status 3. A session that outlives the wait has the display. */
#define HT_LINK_SETUP_S 10            /* hudsend -t */
struct ht_link {
    long started;                     /* unix time of the running session, 0 = none was started */
    int up, status;                   /* the display took a session; exit status of the last one that failed */
};
void ht_link_started(struct ht_link *link, long now);
void ht_link_ended(struct ht_link *link, int status, long now);
/* "waiting", "connecting", "ok", "no HUD on this car", ... for the display `name` ("HUD", "6WA", "Cluster"). */
void ht_link_text(struct ht_link *link, long now, const char *name, char *out, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
