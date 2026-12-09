/* elm_host.c - host test driver for elm.c: stdin bytes -> ELM327 -> stdout, with a fake DME behind it.
 * FAKE_DME=direct  DME answers OBD service 01
 * FAKE_DME=via22   DME refuses 01 (7F 01 11) but answers 22 F4xx
 * FAKE_DME=bmw     refuses 01 and 22 F4xx, answers the common BMW DIDs (4300 4205 ...)
 * FAKE_DME=dead    no answers at all (timeouts)
 * Every request that reaches the "car" is logged to stderr as "UDS ecu: hex", so tests can check the whitelist. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "elm.h"

static const char *mode;

/* OBD PID payloads (without the 41 pp prefix) */
static int pid_data(unsigned pid, uint8_t *d) {
    switch (pid) {
    case 0x00: d[0] = 0x18; d[1] = 0x3B; d[2] = 0x80; d[3] = 0x01; return 4;   /* 04 05 0B 0C 0D 0F 10 11 20 */
    case 0x20: d[0] = 0x00; d[1] = 0x00; d[2] = 0x00; d[3] = 0x00; return 4;
    case 0x04: d[0] = 0x80; return 1;                                         /* load 50 % */
    case 0x05: d[0] = 90 + 40; return 1;                                      /* coolant 90 C */
    case 0x0B: d[0] = 0x8C; return 1;                                         /* MAP 140 kPa */
    case 0x0C: d[0] = 0x1F; d[1] = 0x40; return 2;                            /* 2000 rpm */
    case 0x0D: d[0] = 87; return 1;                                           /* 87 km/h */
    case 0x0F: d[0] = 30 + 40; return 1;                                      /* IAT 30 C */
    case 0x10: d[0] = 0x01; d[1] = 0x90; return 2;                            /* MAF */
    case 0x11: d[0] = 0x40; return 1;                                         /* throttle 25 % */
    default: return -1;
    }
}

static int fake_uds(void *ctx, unsigned ecu, const uint8_t *req, int n, uint8_t *resp, int cap) {
    (void)ctx;
    (void)cap;
    fprintf(stderr, "UDS %02X:", ecu);
    for (int i = 0; i < n; i++) fprintf(stderr, " %02X", req[i]);
    fprintf(stderr, "\n");
    if (!strcmp(mode, "dead")) return -1;
    if (ecu != 0x12) return -1;
    uint8_t d[8];
    if (req[0] == 0x01 && n >= 2) {
        if (strcmp(mode, "direct")) { resp[0] = 0x7F; resp[1] = 0x01; resp[2] = 0x11; return 3; }
        int k = pid_data(req[1], d);
        if (k < 0) { resp[0] = 0x7F; resp[1] = 0x01; resp[2] = 0x31; return 3; }
        resp[0] = 0x41; resp[1] = req[1]; memcpy(resp + 2, d, (size_t)k); return 2 + k;
    }
    if (req[0] == 0x22 && n == 3) {
        if (req[1] == 0xF4 && !strcmp(mode, "via22")) {
            int k = pid_data(req[2], d);
            if (k >= 0) { resp[0] = 0x62; resp[1] = 0xF4; resp[2] = req[2]; memcpy(resp + 3, d, (size_t)k); return 3 + k; }
        }
        if (!strcmp(mode, "bmw")) {
            unsigned did = (unsigned)(req[1] << 8 | req[2]);
            int k = -1;
            if (did == 0x4300) { d[0] = 184; k = 1; }                          /* 184*0.75-48 = 90 C */
            if (did == 0x580F) { d[0] = 104; k = 1; }                          /* 30 C */
            if (did == 0x4205) { d[0] = 0x46; d[1] = 0x00; k = 2; }            /* 17920/128 = 140 kPa */
            if (did == 0x4201) { d[0] = 0x65; d[1] = 0x4D; k = 2; }            /* 25933/256 = 101 kPa */
            if (did == 0x4402) { d[0] = 0x00; d[1] = 0xC8; k = 2; }            /* 200*0.75-48 = 102 C */
            if (k > 0) { resp[0] = 0x62; resp[1] = req[1]; resp[2] = req[2]; memcpy(resp + 3, d, (size_t)k); return 3 + k; }
        }
        if (req[1] == 0xF1 && req[2] == 0x90) {                               /* VIN, multi-frame */
            static const char vin[] = "WBA4D31090G000000";
            resp[0] = 0x62; resp[1] = 0xF1; resp[2] = 0x90; memcpy(resp + 3, vin, 17); return 20;
        }
        resp[0] = 0x7F; resp[1] = 0x22; resp[2] = 0x31; return 3;
    }
    if (req[0] == 0x09 && n == 2 && req[1] == 0x02) {                         /* VIN via mode 09 */
        static const char vin[] = "WBA4D31090G000000";
        resp[0] = 0x49; resp[1] = 0x02; resp[2] = 0x01; memcpy(resp + 3, vin, 17); return 20;
    }
    resp[0] = 0x7F; resp[1] = req[0]; resp[2] = 0x11;
    return 3;
}

static void out(void *ctx, const char *t, size_t n) { (void)ctx; fwrite(t, 1, n, stdout); }

int main(void) {
    mode = getenv("FAKE_DME");
    if (!mode) mode = "direct";
    Elm e;
    elm_init(&e, fake_uds, 0, out, 0);
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) elm_feed(&e, buf, n);
    fprintf(stderr, "STATS requests=%lu answered=%lu rpm=%d speed=%d\n", e.requests, e.answered,
            e.have_rpm ? (e.rpm_raw[0] * 256 + e.rpm_raw[1]) / 4 : -1, e.have_speed ? e.speed_raw : -1);
    return 0;
}
