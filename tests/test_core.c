/* Host tests for ht_core: gear estimate, config parsing, frame batches. */
#include "ht_core.h"
#include <assert.h>

static int count_messages(const char *line)
{
    int n = 1;
    if (!*line)
        return 0;
    for (; *line; line++)
        n += *line == ' ';
    return n;
}

static void test_config(void)
{
    struct ht_config c;
    ht_config_defaults(&c);
    assert(c.gears == 8 && c.redline == 6500);
    assert(ht_config_set(&c, "redline", "6800") == 0 && c.redline == 6800);
    assert(ht_config_set(&c, "redline", "abc") < 0 && c.redline == 6800);
    assert(ht_config_set(&c, "redline", "99999") < 0);
    assert(ht_config_set(&c, "nope", "1") < 0);
    assert(ht_config_set(&c, "gears", "40,30,20.5,15") == 0 && c.gears == 4 && c.rpm_per_kph[2] == 205);
    assert(ht_config_set(&c, "gears", "20,30") < 0 && c.gears == 4);         /* must fall */
    assert(ht_config_set(&c, "gears", "40,,30") < 0);
    assert(ht_config_set(&c, "gears", "") < 0);
    assert(ht_config_set(&c, "max_rpm", "7500.5") == 0 && c.max_rpm == 7500);
    assert(ht_config_set(&c, "gears", "1.2.3") < 0);
    assert(ht_config_set(&c, "tolerance", "10") == 0 && c.tolerance == 100);
}

static void test_gear(void)
{
    struct ht_config c;
    struct ht_gear g = { 0, 0, 0 };
    ht_config_defaults(&c);
    assert(ht_gear_match(&c, 2790, 50) == 1);     /* 55.8 */
    assert(ht_gear_match(&c, 1488, 40) == 2);
    assert(ht_gear_match(&c, 1580, 200) == 8);
    assert(ht_gear_match(&c, 800, 0) == 0);       /* standing */
    assert(ht_gear_match(&c, 4000, 50) == 0);     /* clutch / slip: no gear near 80 */
    /* hysteresis: two samples to show, a brief miss keeps the gear */
    assert(ht_gear_feed(&g, &c, 1488, 40) == 0);
    assert(ht_gear_feed(&g, &c, 1488, 40) == 2);
    assert(ht_gear_feed(&g, &c, 4000, 50) == 2);
    assert(ht_gear_feed(&g, &c, 1000, 40) == 2);  /* 25 = 3rd, first sample */
    assert(ht_gear_feed(&g, &c, 1000, 40) == 3);
    for (int i = 0; i < 6; i++)
        ht_gear_feed(&g, &c, 4000, 50);
    assert(g.shown == 0);
    assert(ht_gear_feed(&g, &c, 1000, 40) == 0 && ht_gear_feed(&g, &c, 800, 2) == 0);  /* stopped */
}

static void test_frames(void)
{
    struct ht_config c;
    struct ht_bar b;
    char line[HT_BATCH_BYTES];
    ht_config_defaults(&c);
    b = ht_bar_for(&c, 3500);
    assert(b.lit == 60 && b.red_from == 111 && !b.shift);
    b = ht_bar_for(&c, 99999);
    assert(b.lit == 120 && b.shift);
    b = ht_bar_for(&c, -5);
    assert(b.lit == 0);

    b = ht_bar_for(&c, 3500);
    assert(ht_batch_bar(&b, line, sizeof line) > 0);
    /* remove, width, zone colour + rect, lit colour + rect */
    assert(count_messages(line) == 6);
    assert(!strncmp(line, "2:220:0020 2:219:002000 2:21b:002002 2:21d:00200000", 51));
    assert(strstr(line, "2:21b:002004 2:21d:00200000030400000000003c0000003c000c0000000c"));
    b = ht_bar_for(&c, 6200);
    ht_batch_bar(&b, line, sizeof line);
    assert(strstr(line, "2:21b:002002"));     /* shift: orange */
    b = ht_bar_for(&c, 0);
    ht_batch_bar(&b, line, sizeof line);
    assert(count_messages(line) == 4);        /* no lit part */
    b = ht_bar_for(&c, 7000);
    ht_batch_bar(&b, line, sizeof line);
    assert(count_messages(line) == 4);        /* bar full: no zone left */
    assert(ht_batch_bar(&b, line, 20) < 0);

    for (int gear = 0; gear <= 9; gear++) {
        int n = ht_batch_gear(gear, "", line, sizeof line);
        static const int rects[10] = { 0, 1, 5, 5, 4, 5, 6, 3, 7, 6 };
        assert(n > 0 && count_messages(line) == (gear ? 3 + rects[gear] : 1));
    }
    assert(ht_batch_gear(HT_GEAR_D, "", line, sizeof line) > 0 && count_messages(line) == 3 + 5);   /* "d" */
    assert(ht_batch_show(line, sizeof line) > 0 && count_messages(line) == 5);
    assert(ht_batch_hide(line, sizeof line) > 0 && count_messages(line) == 5);
}

static void test_cds(void)
{
    struct ht_cds d;
    assert(ht_cds_parse("3100 125 7 0\n", &d) && d.rpm == 3100 && d.kph == 125 && d.gear == 7 && d.shift == 0);
    assert(ht_cds_parse("800 -1 -1 -1", &d) && d.kph == -1 && d.gear == -1);
    assert(ht_cds_parse("900", &d) && d.rpm == 900 && d.kph == -1 && d.shift == -1);
    assert(!ht_cds_parse("-1 30 5 0", &d));
    assert(!ht_cds_parse("", &d) && !ht_cds_parse("x", &d));
    assert(ht_cds_gear(5) == 1 && ht_cds_gear(12) == 8);
    assert(!ht_cds_gear(4) && !ht_cds_gear(1) && !ht_cds_gear(3) && !ht_cds_gear(15) && !ht_cds_gear(-1));
    assert(ht_cds_selector(7) == 3 && ht_cds_selector(4) == HT_GEAR_D && ht_cds_selector(1) == HT_GEAR_N);
    {
        struct ht_gear_hold h = { 0, 0, 0 };
        assert(ht_gear_steady(&h, 3, 5) == 3);
        assert(ht_gear_steady(&h, HT_GEAR_N, 5) == 3);                   /* a short N between gears */
        assert(ht_gear_steady(&h, 4, 5) == 4);                           /* digits at once */
        for (int i = 0; i < 4; i++)
            assert(ht_gear_steady(&h, HT_GEAR_D, 5) == 4);
        assert(ht_gear_steady(&h, HT_GEAR_D, 5) == HT_GEAR_D);           /* held long enough */
    }
}

static void test_owner_settings(void)
{
    const char *old = "show = sport\nstyle=bar\ndisplay=6wa\nenabled=0\nstrip=0\n# keep\nfuture=42";
    struct ht_layout l;
    char fields[200], saved[512], changed[512];
    ht_layout_parse(&l, old);
    l.bar_x = 7;
    l.strip = 1;
    assert(ht_layout_format(&l, fields, sizeof fields) > 0);
    assert(ht_merge(old, fields, saved, sizeof saved) > 0);
    assert(strstr(saved, "bar_x=7\n") && strstr(saved, "strip=1\n") && !strstr(saved, "strip=0"));
    assert(ht_option(saved, "show", "sport", "always", 0));
    assert(ht_merge(saved, "show=always\n", changed, sizeof changed) > 0);
    assert(!ht_option(changed, "show", "sport", "always", 1));
    assert(strstr(changed, "style=bar\ndisplay=6wa\nenabled=0\n# keep\nfuture=42"));
    assert(ht_merge(changed, "enabled=1\n", saved, 20) < 0);
}

static void test_layout(void)
{
    struct ht_layout l;
    char text[200];
    ht_layout_parse(&l, "# moved\nbar_x = 5\nbar_y=-3\ngear_x=99\nrpm_y=-99\nbogus=1\ngear_y=x\n");
    assert(l.bar_x == 5 && l.bar_y == -3 && l.gear_x == HT_LAYOUT_RANGE && l.rpm_y == -HT_LAYOUT_RANGE);
    assert(l.gear_y == 0 && l.rpm_x == 0 && l.gear_size == 100 && l.rpm_size == 100);
    ht_layout_parse(&l, "gear_size=300\nrpm_size=10\n");
    assert(l.gear_size == HT_SIZE_MAX && l.rpm_size == HT_SIZE_MIN);
    ht_layout_parse(&l, "# moved\nbar_x = 5\nbar_y=-3\ngear_x=99\nrpm_y=-99\nbogus=1\ngear_y=x\nrpm_size=120\n");
    assert(ht_layout_set(&l, "nope", "1") < 0 && ht_layout_set(&l, "bar_x", "") < 0 && l.bar_x == 5);
    assert(ht_layout_format(&l, text, sizeof text) > 0);
    {
        struct ht_layout back;
        ht_layout_parse(&back, text);
        assert(!memcmp(&back, &l, sizeof l));
    }
    assert(ht_layout_format(&l, text, 10) < 0);

    ht_layout_parse(&l, "strip=1\n");
    assert(l.strip == 1);
    ht_layout_parse(&l, "strip=7\n");
    assert(l.strip == 1);
}

static void test_positions(void)
{
    struct ht_bar b;
    struct ht_config c;
    char line[HT_BATCH_BYTES];
    /* the lit bar moved 5 right, 3 up: y clamped to 0 at the top, x right edge clamped to 120 */
    ht_config_defaults(&c);
    ht_layout_defaults(&ht_layout);
    ht_layout.bar_x = 5;
    ht_layout.bar_y = 2;
    b = ht_bar_for(&c, 3500);
    ht_batch_bar(&b, line, sizeof line);
    assert(strstr(line, "2:21b:002004 2:21d:00200000030400050002004100020041000e0005000e"));
    ht_layout.bar_y = -3;
    ht_batch_bar(&b, line, sizeof line);
    assert(strstr(line, "2:21d:00200000030400050000004100000041000900050009"));
    /* gear 7 moved 40 left: the top stroke from x 4; 6WA clamps x to 6 (a point at x < 5 drops the polygon) */
    ht_layout_defaults(&ht_layout);
    ht_layout.gear_x = -40;
    ht_batch_gear(7, "", line, sizeof line);
    assert(strstr(line, "2:21d:001f0000030400040016002400160024001e0004001e"));
    /* the rpm next to the gear on the HUD: "1.5" = 1 + dot + 5 (2 + 1 + 5 rects); sizes scale both */
    ht_layout_defaults(&ht_layout);
    ht_batch_gear(0, "1.5", line, sizeof line);
    assert(count_messages(line) == 3 + 2 + 1 + 5);
    assert(strstr(line, "2:21d:001f0000030400590036005b0036005b003f0059003f"));
    ht_layout.rpm_size = 200;
    ht_batch_gear(0, "1.5", line, sizeof line);
    assert(strstr(line, "2:21d:001f0000030400600026006400260064003800600038"));
    ht_layout.gear_size = 50;
    ht_batch_gear(8, "", line, sizeof line);
    assert(strstr(line, "2:21d:001f00000304002c002e003c002e003c0032002c0032"));
    ht_layout_defaults(&ht_layout);
    ht_text_mode = 1;
    ht_instance = 0;
    ht_layout.gear_x = -30;
    ht_batch_text("3", "1.5", 0, line, sizeof line);
    {
        const char *p = line;
        while ((p = strstr(p, ":21d:0006")) != 0) {     /* every polygon point of the twin picture at x >= 6 */
            int n = 0, i;
            char hex[5] = { 0 };
            p += 5 + 12;
            memcpy(hex, p - 2, 2);
            n = (int)strtol(hex, 0, 16);
            for (i = 0; i < n; i++) {
                memcpy(hex, p + i * 8, 4);
                assert(strtol(hex, 0, 16) >= 6);
            }
        }
    }
    ht_text_mode = 0;
    ht_instance = 2;
    ht_layout_defaults(&ht_layout);
}

static void test_double_buffer(void)
{
    struct ht_config c;
    char line[3 * HT_BATCH_BYTES];
    ht_config_defaults(&c);
    ht_layout_defaults(&ht_layout);
    /* into the twin (buffer 1): its items removed, drawn, shown, then the plane hidden; the plane is not touched */
    assert(ht_batch_frame(&c, 1, 0, 4, 0, "3", "2.5", line, sizeof line) > 0);
    assert(!strncmp(line, "2:220:001f ", 11));
    assert(!strstr(line, "2:220:0020") && !strstr(line, "2:21d:0020"));
    assert(strstr(line, "2:204:001f01 2:204:002000"));
    assert(ht_batch_frame(&c, 0, 1, 4, 0, "", "", line, sizeof line) > 0);
    assert(strstr(line, "2:220:0020") && !strstr(line, "2:220:001f") && strstr(line, "2:204:001701"));
    /* the strip: yield empties both, then only adds teeth while the rpm climbs */
    assert(ht_batch_strip(&c, 1, -1, 3, 0, line, sizeof line) > 0);
    assert(!strncmp(line, "2:220:0020 ", 11) && strstr(line, "2:220:001f"));
    /* started during a hint: the arrow already in the plane stays */
    assert(ht_batch_strip(&c, 2, -1, 3, 0, line, sizeof line) > 0);
    assert(!strstr(line, "2:220:0020") && !strncmp(line, "2:219:001f00 2:220:001f ", 24));
    assert(ht_batch_strip(&c, 0, 3, 5, 0, line, sizeof line) > 0);
    assert(!strstr(line, "2:220:") && count_messages(line) == 1 + 2);      /* colour + two teeth */
    assert(ht_batch_strip(&c, 0, 5, 2, 0, line, sizeof line) > 0 && strstr(line, "2:220:001f"));   /* down: redrawn */
    assert(ht_batch_strip_clear(line, sizeof line) > 0 && !strcmp(line, "2:220:001f"));
}

static void test_link(void)
{
    struct ht_link link = { 0, 0, 0 };
    char text[64];
    ht_link_text(&link, 100, "HUD", text, sizeof text);
    assert(!strcmp(text, "waiting"));
    ht_link_started(&link, 100);
    ht_link_text(&link, 105, "HUD", text, sizeof text);
    assert(!strcmp(text, "connecting"));             /* frames go out, nothing has confirmed the display yet */
    ht_link_ended(&link, 3, 110);
    ht_link_text(&link, 111, "HUD", text, sizeof text);
    assert(!strcmp(text, "no HUD on this car"));
    ht_link_started(&link, 113);                     /* tried again: the text does not flicker */
    ht_link_text(&link, 114, "HUD", text, sizeof text);
    assert(!strcmp(text, "no HUD on this car"));
    ht_link_text(&link, 130, "HUD", text, sizeof text);
    assert(!strcmp(text, "ok"));                     /* the cluster came up late */
    ht_link_ended(&link, 0, 200);                    /* handed over to a nav hint */
    ht_link_started(&link, 210);
    ht_link_text(&link, 211, "HUD", text, sizeof text);
    assert(!strcmp(text, "ok"));
    ht_link_ended(&link, 3, 230);                    /* it stopped answering */
    ht_link_started(&link, 233);
    ht_link_text(&link, 234, "HUD", text, sizeof text);
    assert(!strcmp(text, "connecting"));
    ht_link_ended(&link, 2, 235);
    ht_link_text(&link, 236, "HUD", text, sizeof text);
    assert(!strcmp(text, "hudsend failed (2)"));
}

int main(void)
{
    test_link();
    test_owner_settings();
    test_layout();
    test_positions();
    test_cds();
    test_config();
    test_gear();
    test_frames();
    test_double_buffer();
    puts("all hudtach core tests passed");
    return 0;
}
