/* ht_core.c - HUD tachometer core (see ht_core.h). */
#include "qnxmini.h"            /* strtol on both builds */
#include "ht_core.h"

/* HUDTerminal (FBlock 0x82) functions and the 6WB HUD handles, as in sdk/nbte/hudterm.py and nav.py. */
#define INST_HUD          2
#define SET_VISIBILITY    0x204
#define LINE_WIDTH        0x219
#define FILL_COLOR        0x21B
#define ADD_POLYGON       0x21D
#define REMOVE_ALL_ITEMS  0x220
#define H_AREA            0x17
#define H_DISTANCE        0x1B
#define H_UNIT            0x1C
#define H_TWIN            0x1F       /* the gear */
#define H_PLANE           0x20       /* the bar */

/* HUD palette, measured in the emulator: 2 orange, 3 dim red-brown, 4 white. */
#define COLOR_LIT    4
#define COLOR_SHIFT  2
#define ZONE_HEIGHT  4               /* the red zone: a thin orange strip under the bar line */

#define BAR_HEIGHT   12
#define GLYPH_X      44              /* gear glyph box: 32 x 48 below the bar */
#define GLYPH_Y      22
#define GLYPH_UNIT   4               /* glyphs are drawn on an 8 x 12 grid */

void ht_config_defaults(struct ht_config *c)
{
    /* ZF 8HP ratios x final drive 2.81 / tyre 1.98 m (F3x 430i): placeholders until measured on the car. */
    static const int defaults[] = { 558, 372, 249, 197, 152, 118, 99, 79 };
    int i;
    memset(c, 0, sizeof *c);
    c->max_rpm = 7000;
    c->redline = 6500;
    c->shift = 6000;
    c->gears = (int)(sizeof defaults / sizeof defaults[0]);
    for (i = 0; i < c->gears; i++)
        c->rpm_per_kph[i] = defaults[i];
    c->tolerance = 70;
}

/* "12.5" -> 125 (tenths; further decimals are dropped); -1 when it is not a plain positive decimal number. */
static long parse_tenths(const char *s, const char **end)
{
    long value = 0;
    int digits = 0, decimals = -1;
    for (; *s; s++) {
        if (*s >= '0' && *s <= '9') {
            if (decimals < 0 || decimals++ < 1)
                value = value * 10 + (*s - '0');
            if (++digits > 7)
                return -1;
        } else if (*s == '.' && decimals < 0) {
            decimals = 0;
        } else {
            break;
        }
    }
    *end = s;
    if (!digits)
        return -1;
    return decimals > 0 ? value : value * 10;
}

int ht_config_set(struct ht_config *c, const char *key, const char *value)
{
    const char *end;
    long number;
    if (!strcmp(key, "gears")) {
        int list[HT_MAX_GEARS], n = 0;
        long v;
        while (*value) {
            if (n == HT_MAX_GEARS || (v = parse_tenths(value, &end)) <= 0)
                return -1;
            list[n] = (int)v;
            if (n && list[n] >= list[n - 1])
                return -1;                   /* 1st gear first: each value smaller than the one before */
            n++;
            value = end;
            if (*value == ',')
                value++;
            else if (*value)
                return -1;
        }
        if (!n)
            return -1;
        memcpy(c->rpm_per_kph, list, sizeof list[0] * (size_t)n);
        c->gears = n;
        return 0;
    }
    number = parse_tenths(value, &end);
    if (number < 0 || *end)
        return -1;
    if (!strcmp(key, "tolerance") && number > 0 && number <= 200) {
        c->tolerance = (int)number;          /* percent in tenths = permille */
        return 0;
    }
    number /= 10;
    if (!strcmp(key, "max_rpm") && number >= 1000 && number <= 12000)
        c->max_rpm = (int)number;
    else if (!strcmp(key, "redline") && number >= 1000 && number <= 12000)
        c->redline = (int)number;
    else if (!strcmp(key, "shift") && number >= 1000 && number <= 12000)
        c->shift = (int)number;
    else
        return -1;
    return 0;
}

/* ---- gear ---------------------------------------------------------------------------------------------------- */

int ht_gear_match(const struct ht_config *c, int rpm, int kph)
{
    long best = -1;
    int i, gear = 0;
    if (kph < 5 || rpm < 600)
        return 0;
    for (i = 0; i < c->gears; i++) {
        long expected = (long)kph * c->rpm_per_kph[i];           /* rpm in tenths */
        long off = (long)rpm * 10 - expected;
        if (off < 0)
            off = -off;
        off = off * 1000 / expected;                            /* permille */
        if (best < 0 || off < best) {
            best = off;
            gear = i + 1;
        }
    }
    return best <= c->tolerance ? gear : 0;
}

#define CONFIRM_SAMPLES 2
#define LOSE_SAMPLES    6            /* no match this long (clutch, shifting, converter slip): show none */

int ht_gear_feed(struct ht_gear *g, const struct ht_config *c, int rpm, int kph)
{
    int now = ht_gear_match(c, rpm, kph);
    if (now == g->candidate) {
        if (g->count < 1000)
            g->count++;
    } else {
        g->candidate = now;
        g->count = 1;
    }
    if (now && g->count >= CONFIRM_SAMPLES)
        g->shown = now;
    else if (!now && (g->count >= LOSE_SAMPLES || kph < 5))
        g->shown = 0;
    return g->shown;
}

/* ---- frames -------------------------------------------------------------------------------------------------- */

struct ht_bar ht_bar_for(const struct ht_config *c, int rpm)
{
    struct ht_bar bar;
    if (rpm < 0)
        rpm = 0;
    if (rpm > c->max_rpm)
        rpm = c->max_rpm;
    bar.lit = (int)((long)rpm * HT_BAR_WIDTH / c->max_rpm);
    bar.lit &= ~1;                       /* 2 px steps: fewer frames for the same picture */
    bar.red_from = (int)((long)c->redline * HT_BAR_WIDTH / c->max_rpm);
    if (bar.red_from > HT_BAR_WIDTH)
        bar.red_from = HT_BAR_WIDTH;
    bar.shift = rpm >= c->shift;
    return bar;
}

struct line {
    char *out;
    int capacity, length, overflow;
};

static void put_message(struct line *l, unsigned function, const uint8_t *data, int n)
{
    static const char digits[] = "0123456789abcdef";
    char head[24];
    int i, need;
    snprintf(head, sizeof head, "%s%x:%x:", l->length ? " " : "", INST_HUD, function);
    need = (int)strlen(head) + 2 * n;
    if (l->overflow || l->length + need + 1 > l->capacity) {
        l->overflow = 1;
        return;
    }
    memcpy(l->out + l->length, head, strlen(head));
    l->length += (int)strlen(head);
    for (i = 0; i < n; i++) {
        l->out[l->length++] = digits[data[i] >> 4];
        l->out[l->length++] = digits[data[i] & 15];
    }
    l->out[l->length] = 0;
}

static void put_handle_byte(struct line *l, unsigned function, unsigned handle, unsigned value)
{
    uint8_t d[3] = { (uint8_t)(handle >> 8), (uint8_t)handle, (uint8_t)value };
    put_message(l, function, d, 3);
}

static void put_remove(struct line *l, unsigned handle)
{
    uint8_t d[2] = { (uint8_t)(handle >> 8), (uint8_t)handle };
    put_message(l, REMOVE_ALL_ITEMS, d, 2);
}

/* Filled polygon: [handle u16][0 u16][03 filled][n][n x (x s16, y s16)]. */
static void put_polygon(struct line *l, unsigned handle, const int (*points)[2], int n, int dx, int dy, int unit)
{
    uint8_t d[6 + 4 * 32];
    int i, at = 6;
    if (n > 32) {
        l->overflow = 1;
        return;
    }
    d[0] = (uint8_t)(handle >> 8);
    d[1] = (uint8_t)handle;
    d[2] = d[3] = 0;
    d[4] = 3;
    d[5] = (uint8_t)n;
    for (i = 0; i < n; i++) {
        int x = dx + points[i][0] * unit, y = dy + points[i][1] * unit;
        d[at++] = (uint8_t)((x >> 8) & 0xFF);
        d[at++] = (uint8_t)(x & 0xFF);
        d[at++] = (uint8_t)((y >> 8) & 0xFF);
        d[at++] = (uint8_t)(y & 0xFF);
    }
    put_message(l, ADD_POLYGON, d, at);
}

static void put_rect(struct line *l, unsigned handle, int x0, int y0, int x1, int y1)
{
    int points[4][2];
    points[0][0] = x0; points[0][1] = y0;
    points[1][0] = x1; points[1][1] = y0;
    points[2][0] = x1; points[2][1] = y1;
    points[3][0] = x0; points[3][1] = y1;
    put_polygon(l, handle, points, 4, 0, 0, 1);
}

static int done(struct line *l)
{
    return l->overflow ? -1 : l->length;
}

int ht_batch_bar(const struct ht_bar *bar, char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0 };
    out[0] = 0;
    put_remove(&l, H_PLANE);
    put_handle_byte(&l, LINE_WIDTH, H_PLANE, 0);
    if (bar->red_from < HT_BAR_WIDTH && bar->lit < HT_BAR_WIDTH) {
        put_handle_byte(&l, FILL_COLOR, H_PLANE, COLOR_SHIFT);
        put_rect(&l, H_PLANE, bar->red_from > bar->lit ? bar->red_from : bar->lit, BAR_HEIGHT - ZONE_HEIGHT, HT_BAR_WIDTH,
                 BAR_HEIGHT);
    }
    if (bar->lit > 0) {
        put_handle_byte(&l, FILL_COLOR, H_PLANE, bar->shift ? COLOR_SHIFT : COLOR_LIT);
        put_rect(&l, H_PLANE, 0, 0, bar->lit, BAR_HEIGHT);
    }
    return done(&l);
}

/* Gear glyphs: seven-segment digits on an 8 x 12 grid, stroke 2, each lit segment one filled rectangle (the HUD
 * fills a concave polygon's holes, so digits with holes cannot be one polygon). */
static const int g_segment[7][4] = {
    { 0, 0, 8, 2 },  { 6, 0, 8, 7 },  { 6, 5, 8, 12 }, { 0, 10, 8, 12 },  /* a top, b upper right, c lower right, d */
    { 0, 5, 2, 12 }, { 0, 0, 2, 7 },  { 0, 5, 8, 7 },                     /* e lower left, f upper left, g middle */
};
/* bit 0 = a ... bit 6 = g; 1 is drawn as a centred bar */
static const unsigned char g_digit[10] = { 0x3F, 0, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };

int ht_batch_gear(int gear, char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0 };
    int i;
    out[0] = 0;
    put_remove(&l, H_TWIN);
    if (gear > 0 && gear <= 9) {
        put_handle_byte(&l, LINE_WIDTH, H_TWIN, 0);
        put_handle_byte(&l, FILL_COLOR, H_TWIN, COLOR_LIT);
        if (gear == 1)
            put_rect(&l, H_TWIN, GLYPH_X + 3 * GLYPH_UNIT, GLYPH_Y, GLYPH_X + 5 * GLYPH_UNIT, GLYPH_Y + 12 * GLYPH_UNIT);
        for (i = 0; i < 7; i++)
            if (g_digit[gear] & (1u << i))
                put_rect(&l, H_TWIN, GLYPH_X + g_segment[i][0] * GLYPH_UNIT, GLYPH_Y + g_segment[i][1] * GLYPH_UNIT,
                         GLYPH_X + g_segment[i][2] * GLYPH_UNIT, GLYPH_Y + g_segment[i][3] * GLYPH_UNIT);
    }
    return done(&l);
}

int ht_batch_show(char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0 };
    out[0] = 0;
    put_handle_byte(&l, SET_VISIBILITY, H_DISTANCE, 0);
    put_handle_byte(&l, SET_VISIBILITY, H_UNIT, 0);
    put_handle_byte(&l, SET_VISIBILITY, H_PLANE, 1);
    put_handle_byte(&l, SET_VISIBILITY, H_TWIN, 1);
    put_handle_byte(&l, SET_VISIBILITY, H_AREA, 1);
    return done(&l);
}

int ht_batch_hide(char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0 };
    out[0] = 0;
    put_remove(&l, H_PLANE);
    put_remove(&l, H_TWIN);
    put_handle_byte(&l, SET_VISIBILITY, H_PLANE, 0);
    put_handle_byte(&l, SET_VISIBILITY, H_TWIN, 0);
    put_handle_byte(&l, SET_VISIBILITY, H_AREA, 0);
    return done(&l);
}

/* ---- car data service -------------------------------------------------------------------------------------- */
int ht_cds_parse(const char *line, struct ht_cds *out)
{
    int *fields[4], i;
    fields[0] = &out->rpm, fields[1] = &out->kph, fields[2] = &out->gear, fields[3] = &out->shift;
    for (i = 0; i < 4; i++) {
        char *end;
        long v;
        *fields[i] = -1;
        if (!line)
            continue;
        v = strtol(line, &end, 10);
        if (end == line) {
            line = 0;
            continue;
        }
        *fields[i] = v < -1 ? -1 : v > 100000 ? 100000 : (int)v;
        line = end;
    }
    return out->rpm >= 0;
}

int ht_cds_gear(int code)
{
    return code >= 5 && code <= 12 ? code - 4 : 0;
}
