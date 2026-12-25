/* ht_core.c - HUD tachometer core (see ht_core.h). */
#include "qnxmini.h"            /* strtol on both builds */
#include "ht_core.h"

/* HUDTerminal (FBlock 0x82) functions and the 6WB HUD handles, as in sdk/nbte/hudterm.py and nav.py. */
#define INST_HUD          2

/* HUDTerminal instance drawn on: 2 = windscreen HUD, 0 = cluster (cars whose cluster has no instance 2) */
int ht_instance = INST_HUD;
/* 1 = 6WA cluster (it mirrors its nav texts onto the HUD, but not the drawn planes): the tachometer goes out as the
 * nav distance text (rpm) and unit text (gear / SHIFT), UTF-16BE, on handles 1 area, 3 distance, 4 unit, 5/6 planes */
int ht_text_mode = 0;
#define TEXTAREA_SET_TEXT 0x210
#define A_AREA            0x01
#define A_DISTANCE        0x03
#define A_UNIT            0x04
#define A_PLANE           0x05
#define A_TWIN            0x06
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
    int dx, dy;                      /* the owner's offset for the element being drawn (ht_layout) */
};

struct ht_layout ht_layout = { 0, 0, 0, 0, 0, 0, 100, 100, 0 };   /* no layout.conf yet: the designed size */

void ht_layout_defaults(struct ht_layout *l)
{
    memset(l, 0, sizeof *l);
    l->gear_size = l->rpm_size = 100;
}

int ht_layout_set(struct ht_layout *l, const char *key, const char *value)
{
    static const char *const keys[9] = { "bar_x", "bar_y", "gear_x", "gear_y", "rpm_x", "rpm_y", "gear_size",
                                         "rpm_size", "strip" };
    int *fields[9], lo = -HT_LAYOUT_RANGE, hi = HT_LAYOUT_RANGE;
    long v;
    char *end;
    int i;
    fields[0] = &l->bar_x; fields[1] = &l->bar_y; fields[2] = &l->gear_x;
    fields[3] = &l->gear_y; fields[4] = &l->rpm_x; fields[5] = &l->rpm_y;
    fields[6] = &l->gear_size; fields[7] = &l->rpm_size; fields[8] = &l->strip;
    for (i = 0; i < 9; i++)
        if (!strcmp(key, keys[i]))
            break;
    if (i == 9)
        return -1;
    if (i == 8) {
        lo = 0;
        hi = 1;
    } else if (i >= 6) {
        lo = HT_SIZE_MIN;
        hi = HT_SIZE_MAX;
    }
    v = strtol(value, &end, 10);
    if (end == value)
        return -1;
    if (v > hi)
        v = hi;
    if (v < lo)
        v = lo;
    *fields[i] = (int)v;
    return 0;
}

static const char *next_pair(const char *text, char key[16], char value[16])
{
    const char *end = strchr(text, '\n'), *eq, *p;
    int k = 0, v = 0;
    if (!end)
        end = text + strlen(text);
    eq = memchr(text, '=', (size_t)(end - text));
    if (eq && *text != '#') {
        for (p = text; p < eq && k < 15; p++)
            if (*p != ' ' && *p != '\t' && *p != '\r')
                key[k++] = *p;
        for (p = eq + 1; p < end && v < 15; p++)
            if (*p != ' ' && *p != '\t' && *p != '\r')
                value[v++] = *p;
    }
    key[k] = value[v] = 0;
    return *end ? end + 1 : end;
}

void ht_layout_parse(struct ht_layout *l, const char *text)
{
    char key[16], value[16];
    ht_layout_defaults(l);
    while (text && *text) {
        text = next_pair(text, key, value);
        ht_layout_set(l, key, value);
    }
}

int ht_option(const char *text, const char *name, const char *yes, const char *no, int fallback)
{
    char key[16], value[16];
    while (*text) {
        text = next_pair(text, key, value);
        if (!strcmp(key, name) && (!strcmp(value, yes) || !strcmp(value, no)))
            fallback = !strcmp(value, yes);
    }
    return fallback;
}

/* Updates are complete, newline-terminated settings. Keep all other lines verbatim. */
int ht_merge(const char *old_text, const char *updates, char *out, int capacity)
{
    char key[16], other[16], value[16];
    int n = (int)strlen(updates);
    if (n >= capacity)
        return -1;
    memcpy(out, updates, (size_t)n);
    while (*old_text) {
        const char *next = next_pair(old_text, key, value), *p = updates;
        int len = (int)(next - old_text), replaced = 0;
        while (*p && !replaced) {
            p = next_pair(p, other, value);
            replaced = key[0] && !strcmp(key, other);
        }
        if (!replaced) {
            if (len >= capacity - n)
                return -1;
            memcpy(out + n, old_text, (size_t)len);
            n += len;
        }
        old_text = next;
    }
    out[n] = 0;
    return n;
}

int ht_layout_format(const struct ht_layout *l, char *out, int capacity)
{
    int n = snprintf(out, (size_t)capacity,
                     "bar_x=%d\nbar_y=%d\ngear_x=%d\ngear_y=%d\nrpm_x=%d\nrpm_y=%d\n"
                     "gear_size=%d\nrpm_size=%d\nstrip=%d\n",
                     l->bar_x, l->bar_y, l->gear_x, l->gear_y, l->rpm_x, l->rpm_y, l->gear_size, l->rpm_size, l->strip);
    return n < capacity ? n : -1;
}

#define PICTURE_W 120                /* both planes / pictures: points are kept inside */
#define PICTURE_H 72
#define MIN_X_6WA 6

static int clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void put_message(struct line *l, unsigned function, const uint8_t *data, int n)
{
    static const char digits[] = "0123456789abcdef";
    char head[24];
    int i, need;
    snprintf(head, sizeof head, "%s%x:%x:", l->length ? " " : "", (unsigned)ht_instance, function);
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
    uint8_t d[6 + 4 * 64];
    int i, at = 6;
    if (n > 64) {
        l->overflow = 1;
        return;
    }
    d[0] = (uint8_t)(handle >> 8);
    d[1] = (uint8_t)handle;
    d[2] = d[3] = 0;
    d[4] = 3;
    d[5] = (uint8_t)n;
    for (i = 0; i < n; i++) {
        int x = l->dx + dx + points[i][0] * unit, y = l->dy + dy + points[i][1] * unit;
        x = clamp(x, ht_text_mode ? MIN_X_6WA : 0, PICTURE_W);
        y = clamp(y, 0, PICTURE_H);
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
    struct line l = { out, capacity, 0, 0, ht_layout.bar_x, ht_layout.bar_y };
    out[0] = 0;
    put_remove(&l, H_PLANE);
    put_handle_byte(&l, LINE_WIDTH, H_PLANE, 0);
    if (bar->red_from < HT_BAR_WIDTH && bar->lit < HT_BAR_WIDTH) {
        put_handle_byte(&l, FILL_COLOR, H_PLANE, COLOR_SHIFT);
        put_rect(&l, H_PLANE, bar->red_from > bar->lit ? bar->red_from : bar->lit, BAR_HEIGHT - ZONE_HEIGHT,
                 HT_BAR_WIDTH,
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

static void put_digits(struct line *l, unsigned handle, const char *s, int x, int y, int w, int h, int t);

/* v at the owner's size (percent), at least 1 */
static int scaled(int v, int percent)
{
    int r = (v * percent + 50) / 100;
    return r < 1 ? 1 : r;
}

#define HUD_RPM_X      82            /* the rpm on the HUD: right of the gear glyph, bottoms level */
#define HUD_RPM_BOTTOM (GLYPH_Y + 12 * GLYPH_UNIT)
#define HUD_RPM_W      9
#define HUD_RPM_H      16
#define HUD_RPM_T      2

int ht_batch_gear(int gear, const char *rpm, char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0, ht_layout.gear_x, ht_layout.gear_y };
    int i, u = GLYPH_UNIT * ht_layout.gear_size;          /* glyph grid step in hundredths of a pixel */
#define GX(v) (GLYPH_X + ((v) * u + 50) / 100)
#define GY(v) (HUD_RPM_BOTTOM - ((12 - (v)) * u + 50) / 100)   /* bottom stays: sizes keep one baseline */
    unsigned lit = gear > 0 && gear <= 9 ? g_digit[gear] : gear == HT_GEAR_D ? 0x5E : 0;   /* 0x5E: a "d" */
    out[0] = 0;
    put_remove(&l, H_TWIN);
    if (lit || gear == 1 || (rpm && rpm[0])) {
        put_handle_byte(&l, LINE_WIDTH, H_TWIN, 0);
        put_handle_byte(&l, FILL_COLOR, H_TWIN, COLOR_LIT);
    }
    if (lit || gear == 1) {
        if (gear == 1)
            put_rect(&l, H_TWIN, GX(3), GY(0), GX(5), GY(12));
        for (i = 0; i < 7; i++)
            if (lit & (1u << i))
                put_rect(&l, H_TWIN, GX(g_segment[i][0]), GY(g_segment[i][1]), GX(g_segment[i][2]),
                         GY(g_segment[i][3]));
    }
#undef GX
#undef GY
    if (rpm && rpm[0]) {
        int h = scaled(HUD_RPM_H, ht_layout.rpm_size);
        l.dx = ht_layout.rpm_x;
        l.dy = ht_layout.rpm_y;
        put_digits(&l, H_TWIN, rpm, HUD_RPM_X, HUD_RPM_BOTTOM - h, scaled(HUD_RPM_W, ht_layout.rpm_size), h,
                   scaled(HUD_RPM_T, ht_layout.rpm_size));
    }
    return done(&l);
}

int ht_batch_show(char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0, 0, 0 };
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
    struct line l = { out, capacity, 0, 0, 0, 0 };
    out[0] = 0;
    put_remove(&l, H_PLANE);
    put_remove(&l, H_TWIN);
    put_handle_byte(&l, SET_VISIBILITY, H_PLANE, 0);
    put_handle_byte(&l, SET_VISIBILITY, H_TWIN, 0);
    put_handle_byte(&l, SET_VISIBILITY, H_AREA, 0);
    return done(&l);
}

/* ---- 6WA text frames ---------------------------------------------------------------------------------------- */
/* The same picture (comb + gear + rpm digits) on the 6WB HUD (instance 2): its own handles, the look the car has. */
#define TPLANE    (ht_instance == INST_HUD ? H_PLANE : A_PLANE)
#define TTWIN     (ht_instance == INST_HUD ? H_TWIN : A_TWIN)
#define TDISTANCE (ht_instance == INST_HUD ? H_DISTANCE : A_DISTANCE)
#define TUNIT     (ht_instance == INST_HUD ? H_UNIT : A_UNIT)
#define TAREA     (ht_instance == INST_HUD ? H_AREA : A_AREA)


static void put_text16(struct line *l, unsigned handle, const char *ascii)
{
    uint8_t d[3 + 2 * 16 + 2];
    int at = 0;
    d[at++] = (uint8_t)(handle >> 8);
    d[at++] = (uint8_t)handle;
    d[at++] = 0;                                /* 00 = UTF-16BE */
    for (; *ascii && at < 3 + 2 * 16; ascii++) {
        d[at++] = 0;
        d[at++] = (uint8_t)*ascii;
    }
    d[at++] = 0;
    d[at++] = 0;
    put_message(l, TEXTAREA_SET_TEXT, d, at);
}

void ht_text_for(const struct ht_config *c, int rpm, int gear, char distance[12], char unit[8])
{
    /* gear in the distance text (left on the 6WA HUD), rpm in the unit text (right of it, above the bar): the
       owner's layout (car 2026-12-10). The unit text shows 3 characters at most: rpm in thousands ("1.5"). */
    int r;
    (void)c;                                    /* the shift point shows as the red bar */
    if (rpm < 0)
        rpm = 0;
    if (gear > 0 && gear <= 9)
        snprintf(distance, 12, "%d", gear);
    else if (gear >= HT_GEAR_P && gear <= HT_GEAR_D)
        snprintf(distance, 12, "%c", "PRND"[gear - HT_GEAR_P]);
    else
        distance[0] = 0;
    r = (rpm + 50) / 100;
    snprintf(unit, 8, "%d.%d", r / 10, r % 10);
}

/* The 6WA bar: HT_SEGMENTS blocks in picture 5, inside the car-tested glyph box (20,-10)-(120,90). */
#define SEG_X0   10                       /* 6WA drops a polygon with any point at x < ~5 (car 2026-12-10) */
#define SEG_W    8
#define SEG_GAP  2
#define SEG_Y0   40                       /* owner-picked on the car, 2026-12-10: x10 y40 */
#define SEG_H    16
#define COLOR_RED_6WA 3                  /* 6WA palette: 3 is bright red (car photo 2026-12-10), 4 white */
#define COLOR_RED_6WB 5                  /* 6WB HUD: 3 is dark grey / dark red, 5 orange by day, red at night */
#define COLOR_RED (ht_instance == INST_HUD ? COLOR_RED_6WB : COLOR_RED_6WA)
#define SEG_STUB 5                        /* height of an unlit segment */

int ht_segments_for(const struct ht_config *c, int rpm)
{
    long lit;
    if (rpm <= 0 || c->max_rpm <= 0)
        return 0;
    lit = ((long)rpm * HT_SEGMENTS + c->max_rpm / 2) / c->max_rpm;
    return lit > HT_SEGMENTS ? HT_SEGMENTS : (int)lit;
}

/* One polygon per colour (the 6WA answers ~4 messages a second, so a frame must be few messages): a comb with a
   base line under segments i0..i1-1, full-height teeth for the lit ones, short stubs for the rest. */
struct comb_shape {
    int x0, w, gap;                   /* the first tooth's left edge, a tooth's width, the gap between two */
    int y0, h, stub, foot;            /* top of a lit tooth, its height, an unlit stub's height, the base line */
};
static const struct comb_shape g_comb = { SEG_X0, SEG_W, SEG_GAP, SEG_Y0, SEG_H, SEG_STUB, 3 };
/* The strip over a nav hint: rows 1..8, right of the display's distance text ("1.2 km" ends near x 41 of the
   picture, emulator 2026-12-11), so teeth 48..116. */
static const struct comb_shape g_strip = { 48, 5, 2, 1, 6, 2, 1 };

static void put_comb_on(struct line *l, unsigned handle, const struct comb_shape *k, int i0, int i1, int lit)
{
    int points[2 + 4 * HT_SEGMENTS][2], n = 0, i;
    int xs = k->x0 + i0 * (k->w + k->gap), xe = k->x0 + i1 * (k->w + k->gap) - k->gap;
    int base = k->y0 + k->h, bottom = base + k->foot;
    if (i1 <= i0)
        return;
    points[n][0] = xe; points[n++][1] = bottom;
    points[n][0] = xs; points[n++][1] = bottom;
    for (i = i0; i < i1; i++) {
        int x = k->x0 + i * (k->w + k->gap), top = i < lit ? k->y0 : base - k->stub;
        if (i > i0) {
            points[n][0] = x; points[n++][1] = base;
        }
        points[n][0] = x; points[n++][1] = top;
        points[n][0] = x + k->w; points[n++][1] = top;
        if (i < i1 - 1) {
            points[n][0] = x + k->w; points[n++][1] = base;
        }
    }
    points[n][0] = xe; points[n++][1] = base;
    put_polygon(l, handle, (const int (*)[2])points, n, 0, 0, 1);
}

static void put_comb(struct line *l, int i0, int i1, int lit)
{
    put_comb_on(l, TPLANE, &g_comb, i0, i1, lit);
}

/* White up to the red zone, red after it, all red at the shift point: two polygons at most. */
static void put_comb_colours(struct line *l, unsigned handle, const struct comb_shape *k, const struct ht_config *c,
                             int lit, int shift)
{
    int red_from = shift ? 0 : (int)((long)c->redline * HT_SEGMENTS / c->max_rpm);
    if (red_from > HT_SEGMENTS)
        red_from = HT_SEGMENTS;
    if (red_from > 0) {
        put_handle_byte(l, FILL_COLOR, handle, COLOR_LIT);
        put_comb_on(l, handle, k, 0, red_from, lit);
    }
    if (red_from < HT_SEGMENTS) {
        put_handle_byte(l, FILL_COLOR, handle, COLOR_RED);
        put_comb_on(l, handle, k, red_from, HT_SEGMENTS, lit);
    }
}

int ht_batch_segments(const struct ht_config *c, int lit, int shift, char *out, int capacity)
{   /* F80-style comb: white up to the red zone, red after it; all red at the shift point. The 6WA has no yellow:
       white (1, 4), bright red (2, 3, 6, 10), dim red (0, 5); 7-9 and 11-15 draw nothing (car 2026-12-10). */
    struct line l = { out, capacity, 0, 0, ht_layout.bar_x, ht_layout.bar_y };
    int red_from = shift ? 0 : (int)((long)c->redline * HT_SEGMENTS / c->max_rpm);
    if (red_from > HT_SEGMENTS)
        red_from = HT_SEGMENTS;
    out[0] = 0;
    put_remove(&l, TPLANE);
    if (red_from > 0) {
        put_handle_byte(&l, FILL_COLOR, TPLANE, COLOR_LIT);
        put_comb(&l, 0, red_from, lit);
    }
    if (red_from < HT_SEGMENTS) {
        put_handle_byte(&l, FILL_COLOR, TPLANE, COLOR_RED);
        put_comb(&l, red_from, HT_SEGMENTS, lit);
    }
    put_handle_byte(&l, SET_VISIBILITY, TPLANE, 1);  /* the 6WA hides the picture after RemoveAll until shown again */
    return done(&l);
}

int ht_batch_segments_add(const struct ht_config *c, int from, int lit, int shift, char *out, int capacity)
{   /* segments from..lit-1 lit since the last frame: full-height teeth drawn over the stubs, nothing erased */
    struct line l = { out, capacity, 0, 0, 0, 0 };
    int pass, i, red_from = shift ? 0 : (int)((long)c->redline * HT_SEGMENTS / c->max_rpm);
    out[0] = 0;
    for (pass = 0; pass < 2; pass++) {
        int any = 0;
        for (i = from; i < lit && i < HT_SEGMENTS; i++) {
            int x = SEG_X0 + i * (SEG_W + SEG_GAP);
            if ((i >= red_from) != pass)
                continue;
            if (!any++)
                put_handle_byte(&l, FILL_COLOR, TPLANE, pass ? COLOR_RED : COLOR_LIT);
            put_rect(&l, TPLANE, x, SEG_Y0, x + SEG_W, SEG_Y0 + SEG_H);
        }
    }
    return done(&l);
}

/* The rpm drawn as 7-segment digits in the twin picture (handle 6) above the bar: the 6WA centres its texts over
   the speed, so a text can't sit over the bar; a picture of its own also changes without erasing the bar. */
#define GEAR_X0 22                        /* left edge: the twin picture cuts a digit at x 10 (car 2026-12-10) */
#define DIG_X0  46                        /* the rpm, right of the gear, over the bar */
#define DIG_Y0  18
#define DIG_W   9
#define DIG_H   16
#define DIG_T   2
#define DIG_GAP 3

static void put_quad(struct line *l, unsigned handle, int x0, int y0, int x1, int y1, int x2, int y2, int x3, int y3)
{
    int points[4][2];
    points[0][0] = x0; points[0][1] = y0;
    points[1][0] = x1; points[1][1] = y1;
    points[2][0] = x2; points[2][1] = y2;
    points[3][0] = x3; points[3][1] = y3;
    put_polygon(l, handle, (const int (*)[2])points, 4, 0, 0, 1);
}

/* P R N D for the selector, in the same box and stroke as a digit */
static void put_letter(struct line *l, unsigned handle, char c, int x, int y, int w, int h, int t)
{
    int m = h / 2;
    put_rect(l, handle, x, y, x + t, y + h);                          /* left stem: all four */
    switch (c) {
    case 'P':
    case 'R':
        put_rect(l, handle, x, y, x + w, y + t);
        put_rect(l, handle, x, y + m - t / 2, x + w, y + m - t / 2 + t);
        put_rect(l, handle, x + w - t, y, x + w, y + m + t / 2);
        if (c == 'R')
            put_quad(l, handle, x + w / 2 - 1, y + m, x + w / 2 + t, y + m, x + w, y + h, x + w - t - 1, y + h);
        break;
    case 'N':
        put_rect(l, handle, x + w - t, y, x + w, y + h);
        put_quad(l, handle, x, y, x + t + 1, y, x + w, y + h, x + w - t - 1, y + h);
        break;
    case 'D':
        put_rect(l, handle, x, y, x + w - t, y + t);
        put_rect(l, handle, x, y + h - t, x + w - t, y + h);
        put_rect(l, handle, x + w - t, y + t, x + w, y + h - t);
        break;
    }
}

static void put_digits(struct line *l, unsigned handle, const char *s, int x, int y, int w, int h, int t)
{
    static const char *const segs[10] = { "abcdef", "bc", "abged", "abgcd", "fgbc", "afgcd", "afgedc", "abc",
                                          "abcdefg", "abcdfg" };
    int m = h / 2;
    for (; *s; s++) {
        const char *g;
        if (*s == '.') {
            put_rect(l, handle, x, y + h - t, x + t, y + h);
            x += t + DIG_GAP;
            continue;
        }
        if (*s == 'P' || *s == 'R' || *s == 'N' || *s == 'D') {
            put_letter(l, handle, *s, x, y, w, h, t);
            x += w + DIG_GAP;
            continue;
        }
        if (*s == '-') {
            put_rect(l, handle, x, y + m - t / 2, x + w, y + m - t / 2 + t);
            x += w + DIG_GAP;
            continue;
        }
        if (*s < '0' || *s > '9')
            continue;
        for (g = segs[*s - '0']; *g; g++)
            switch (*g) {
            case 'a': put_rect(l, handle, x, y, x + w, y + t); break;
            case 'b': put_rect(l, handle, x + w - t, y, x + w, y + m + t / 2); break;
            case 'c': put_rect(l, handle, x + w - t, y + m - t / 2, x + w, y + h); break;
            case 'd': put_rect(l, handle, x, y + h - t, x + w, y + h); break;
            case 'e': put_rect(l, handle, x, y + m - t / 2, x + t, y + h); break;
            case 'f': put_rect(l, handle, x, y, x + t, y + m + t / 2); break;
            case 'g': put_rect(l, handle, x, y + m - t / 2, x + w, y + m - t / 2 + t); break;
            }
        x += w + DIG_GAP;
    }
}

int ht_batch_text(const char *distance, const char *unit, int first, char *out, int capacity)
{   /* distance: the gear ("" = not known: a dash), unit: the rpm ("1.5"); both drawn as digits in the twin picture,
       the gear big over the start of the bar, the rpm right of it. The cluster's own texts stay empty. */
    struct line l = { out, capacity, 0, 0, 0, 0 };
    int h;
    out[0] = 0;
    if (first) {
        put_handle_byte(&l, SET_VISIBILITY, TPLANE, 1);
        put_text16(&l, TDISTANCE, "");
        put_text16(&l, TUNIT, "");
        put_handle_byte(&l, SET_VISIBILITY, TDISTANCE, 0);
        put_handle_byte(&l, SET_VISIBILITY, TUNIT, 0);
        put_handle_byte(&l, LINE_WIDTH, TTWIN, 0);
    }
    put_remove(&l, TTWIN);
    if (ht_layout.strip) {
        put_handle_byte(&l, SET_VISIBILITY, TTWIN, 0);
        if (first)
            put_handle_byte(&l, SET_VISIBILITY, TAREA, 1);
        return done(&l);
    }
    put_handle_byte(&l, FILL_COLOR, TTWIN, COLOR_LIT);
    l.dx = ht_layout.gear_x;
    l.dy = ht_layout.gear_y;
    h = scaled(22, ht_layout.gear_size);              /* bottoms level with the rpm at any size */
    put_digits(&l, TTWIN, distance[0] ? distance : "-", GEAR_X0, DIG_Y0 + DIG_H - h, scaled(13, ht_layout.gear_size),
               h, scaled(3, ht_layout.gear_size));
    l.dx = ht_layout.rpm_x;
    l.dy = ht_layout.rpm_y;
    h = scaled(DIG_H, ht_layout.rpm_size);
    put_digits(&l, TTWIN, unit, DIG_X0, DIG_Y0 + DIG_H - h, scaled(DIG_W, ht_layout.rpm_size), h,
               scaled(DIG_T, ht_layout.rpm_size));
    l.dx = l.dy = 0;
    put_handle_byte(&l, SET_VISIBILITY, TTWIN, 1);
    if (first)
        put_handle_byte(&l, SET_VISIBILITY, TAREA, 1);
    return done(&l);
}

int ht_batch_text_hide(char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0, 0, 0 };
    out[0] = 0;
    put_remove(&l, TPLANE);
    put_remove(&l, TTWIN);
    put_text16(&l, TDISTANCE, "");
    put_text16(&l, TUNIT, "");
    put_handle_byte(&l, SET_VISIBILITY, TAREA, 0);
    return done(&l);
}

/* ---- 6WB HUD without a blink ------------------------------------------------------------------------------- */
int ht_batch_frame(const struct ht_config *c, int buffer, int first, int lit, int shift, const char *gear,
                   const char *rpm, char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0, ht_layout.bar_x, ht_layout.bar_y };
    unsigned draw = buffer ? H_TWIN : H_PLANE, other = buffer ? H_PLANE : H_TWIN;
    int h;
    out[0] = 0;
    if (first) {
        put_text16(&l, H_DISTANCE, "");
        put_text16(&l, H_UNIT, "");
        put_handle_byte(&l, SET_VISIBILITY, H_DISTANCE, 0);
        put_handle_byte(&l, SET_VISIBILITY, H_UNIT, 0);
        put_handle_byte(&l, LINE_WIDTH, H_PLANE, 0);
        put_handle_byte(&l, LINE_WIDTH, H_TWIN, 0);
    }
    put_remove(&l, draw);
    put_comb_colours(&l, draw, &g_comb, c, lit, shift);
    if ((gear && gear[0]) || (rpm && rpm[0]))
        put_handle_byte(&l, FILL_COLOR, draw, COLOR_LIT);
    if (gear && gear[0]) {
        l.dx = ht_layout.gear_x;
        l.dy = ht_layout.gear_y;
        h = scaled(22, ht_layout.gear_size);              /* bottoms level with the rpm at any size */
        put_digits(&l, draw, gear, GEAR_X0, DIG_Y0 + DIG_H - h, scaled(13, ht_layout.gear_size), h,
                   scaled(3, ht_layout.gear_size));
    }
    if (rpm && rpm[0]) {
        l.dx = ht_layout.rpm_x;
        l.dy = ht_layout.rpm_y;
        h = scaled(DIG_H, ht_layout.rpm_size);
        put_digits(&l, draw, rpm, DIG_X0, DIG_Y0 + DIG_H - h, scaled(DIG_W, ht_layout.rpm_size), h,
                   scaled(DIG_T, ht_layout.rpm_size));
    }
    put_handle_byte(&l, SET_VISIBILITY, draw, 1);       /* the new one on first, then the old one off */
    put_handle_byte(&l, SET_VISIBILITY, other, 0);
    if (first)
        put_handle_byte(&l, SET_VISIBILITY, H_AREA, 1);
    return done(&l);
}

int ht_batch_strip(const struct ht_config *c, int yield, int from, int lit, int shift, char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0, 0, 0 };
    int pass, i, red_from = shift ? 0 : (int)((long)c->redline * HT_SEGMENTS / c->max_rpm);
    out[0] = 0;
    if (yield) {
        if (yield == 1)                                 /* our frame in the plane: it goes */
            put_remove(&l, H_PLANE);
        put_handle_byte(&l, LINE_WIDTH, H_TWIN, 0);
    }
    if (yield || from < 0 || lit < from) {
        put_remove(&l, H_TWIN);
        put_comb_colours(&l, H_TWIN, &g_strip, c, lit, shift);
        put_handle_byte(&l, SET_VISIBILITY, H_TWIN, 1);
        return done(&l);
    }
    for (pass = 0; pass < 2; pass++) {                  /* the new teeth over their stubs, nothing erased */
        int any = 0;
        for (i = from; i < lit && i < HT_SEGMENTS; i++) {
            int x = g_strip.x0 + i * (g_strip.w + g_strip.gap);
            if ((i >= red_from) != pass)
                continue;
            if (!any++)
                put_handle_byte(&l, FILL_COLOR, H_TWIN, pass ? COLOR_RED : COLOR_LIT);
            put_rect(&l, H_TWIN, x, g_strip.y0, x + g_strip.w, g_strip.y0 + g_strip.h);
        }
    }
    return done(&l);
}

int ht_batch_strip_clear(char *out, int capacity)
{
    struct line l = { out, capacity, 0, 0, 0, 0 };
    out[0] = 0;
    put_remove(&l, H_TWIN);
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

int ht_cds_selector(int code)
{
    switch (code) {
    case 1: return HT_GEAR_N;
    case 2: return HT_GEAR_R;
    case 3: return HT_GEAR_P;
    case 4: return HT_GEAR_D;
    }
    return ht_cds_gear(code);       /* 5..12: the gearbox's gear, in D, S and manual alike */
}

int ht_gear_steady(struct ht_gear_hold *h, int gear, int hold)
{
    if (gear == h->candidate) {
        if (h->count < 1000)
            h->count++;
    } else {
        h->candidate = gear;
        h->count = 1;
    }
    if ((gear >= 1 && gear <= 9) || h->count >= hold)
        h->shown = gear;
    return h->shown;
}

int ht_cds_gear(int code)
{
    return code >= 5 && code <= 12 ? code - 4 : 0;
}

static void link_check(struct ht_link *link, long now)
{
    if (link->started && now - link->started > HT_LINK_SETUP_S + 1) {
        link->up = 1;
        link->status = 0;
    }
}

void ht_link_started(struct ht_link *link, long now)
{
    link->started = now;
}

void ht_link_ended(struct ht_link *link, int status, long now)
{
    link_check(link, now);
    link->started = 0;
    if (link->up && status)
        link->up = 0;                /* it was there a moment ago: the next session tells whether it still is */
    else if (status)
        link->status = status;
}

void ht_link_text(struct ht_link *link, long now, const char *name, char *out, size_t capacity)
{
    link_check(link, now);
    if (link->up)
        snprintf(out, capacity, "ok");
    else if (link->status == 3)
        snprintf(out, capacity, "no %s on this car", name);
    else if (link->status)
        snprintf(out, capacity, "hudsend failed (%d)", link->status);
    else
        snprintf(out, capacity, link->started ? "connecting" : "waiting");
}
