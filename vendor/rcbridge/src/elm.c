/* elm.c - ELM327 v1.5 emulation over a BMW UDS transport.
 *
 * What OBD apps (RaceChrono, Torque, Car Scanner) send: AT commands to set up the adapter, then hex requests such as
 * "010C" (mode 01 PID 0C = rpm), possibly several PIDs at once ("010C0D11") and an optional trailing response-count
 * digit. We answer like an ELM327 on ISO 15765-4 CAN 11/500.
 *
 * Mode 01 strategy per PID (learned once, cached):
 *   DIRECT  the DME answers OBD service 01 on its diag address
 *   VIA22   it does not, but answers UDS ReadDataByIdentifier 0xF4xx (the OBD PIDs as DIDs, ISO 27145 style);
 *           62 F4 pp <data> is rewritten to 41 pp <data>
 *   BMW     neither, but a BMW DID carries the value (the commonly used DIDs and scaling on B58 /
 *           B48 DMEs: coolant 4300, intake air 580F, boost 4205, ambient pressure 4201, oil 4402)
 *   NONE    none of these: NO DATA
 * Other allowed services (09, 22, 19, ...) go to the ECU as they are. Header (ATSH) picks the ECU:
 * 7DF/7E0 -> DME 0x12, 7E1 -> EGS 0x18, 6xx -> BMW address xx, 29-bit DA xx F1 -> xx.
 */
#include "qnxmini.h"
#include "elm.h"

static const char HEXD[] = "0123456789ABCDEF";

static void put(Elm *e, const char *s) { e->out(e->out_ctx, s, strlen(s)); }

static void eol(Elm *e) { put(e, e->linefeed ? "\r\n" : "\r"); }

static void prompt(Elm *e) {
    eol(e);
    put(e, ">");
}

static void say(Elm *e, const char *s) {
    put(e, s);
    eol(e);
}

void elm_init(Elm *e, elm_uds_fn uds, void *uds_ctx, elm_out_fn out, void *out_ctx) {
    memset(e, 0, sizeof *e);
    e->echo = 1;
    e->spaces = 1;
    e->header = 0x7DF;
    e->uds = uds;
    e->uds_ctx = uds_ctx;
    e->out = out;
    e->out_ctx = out_ctx;
    memcpy(e->voltage, "14.2V", 6);
}

unsigned elm_target_ecu(const Elm *e) {
    unsigned h = e->header;
    if (h > 0xFFF) return (h >> 8) & 0xFF;               /* 29-bit: priority DA SA */
    if (h == 0x7DF || h == 0x7E0) return 0x12;
    if (h == 0x7E1) return 0x18;
    if (h >= 0x600 && h <= 0x6FF) return h & 0xFF;
    return 0x12;
}

int elm_request_allowed(const uint8_t *req, int n) {
    if (n < 1) return 0;
    switch (req[0]) {
    case 0x01: case 0x02: case 0x03: case 0x06: case 0x07: case 0x09: case 0x0A:
    case 0x19: case 0x22: case 0x3E:
        return 1;
    case 0x10:
        return n == 2 && req[1] == 0x01;
    default:
        return 0;
    }
}

/* ---- output of ECU replies in ELM format ------------------------------------------------------------------ */
static void hex_bytes(Elm *e, const uint8_t *b, int n) {
    char buf[4];
    for (int i = 0; i < n; i++) {
        buf[0] = HEXD[b[i] >> 4];
        buf[1] = HEXD[b[i] & 15];
        buf[2] = (e->spaces && i + 1 < n) ? ' ' : 0;
        buf[3] = 0;
        put(e, buf);
    }
}

static unsigned reply_id(Elm *e) { return 0x7E8 + (elm_target_ecu(e) == 0x18 ? 1 : 0); }

static void print_reply(Elm *e, const uint8_t *r, int n) {
    char h[8];
    if (n <= 7) {
        if (e->headers) {
            uint8_t pci = (uint8_t)n;
            snprintf(h, sizeof h, "%03X%s", reply_id(e), e->spaces ? " " : "");
            put(e, h);
            hex_bytes(e, &pci, 1);
            if (e->spaces) put(e, " ");
        }
        hex_bytes(e, r, n);
        eol(e);
        return;
    }
    /* ISO-TP multi-frame, the way an ELM327 prints it */
    if (!e->headers) {
        snprintf(h, sizeof h, "%03X", n);
        say(e, h);
        int off = 0, idx = 0;
        while (off < n) {
            int room = idx == 0 ? 6 : 7;                 /* first frame carries 6 data bytes, consecutive ones 7 */
            int k = n - off < room ? n - off : room;
            snprintf(h, sizeof h, "%X:%s", idx & 15, e->spaces ? " " : "");
            put(e, h);
            hex_bytes(e, r + off, k);
            eol(e);
            off += k;
            idx++;
        }
        return;
    }
    uint8_t fr[8];
    fr[0] = (uint8_t)(0x10 | ((n >> 8) & 15));
    fr[1] = (uint8_t)(n & 0xFF);
    memcpy(fr + 2, r, 6);
    snprintf(h, sizeof h, "%03X%s", reply_id(e), e->spaces ? " " : "");
    put(e, h);
    hex_bytes(e, fr, 8);
    eol(e);
    int off = 6, sn = 1;
    while (off < n) {
        int k = n - off < 7 ? n - off : 7;
        fr[0] = (uint8_t)(0x20 | (sn & 15));
        memset(fr + 1, 0xAA, 7);   /* padding as the DME sends it; apps ignore it */
        memcpy(fr + 1, r + off, (size_t)k);
        put(e, h);
        hex_bytes(e, fr, 1 + k);
        eol(e);
        off += k;
        sn++;
    }
}

/* ---- requests ---------------------------------------------------------------------------------------------- */
static int ask(Elm *e, const uint8_t *req, int n, uint8_t *resp, int cap) {
    int r = e->uds(e->uds_ctx, elm_target_ecu(e), req, n, resp, cap);
    /* 7F xx 78 = response pending is handled by the transport; anything else is final */
    return r;
}

static void remember(Elm *e, uint8_t pid, const uint8_t *data, int n) {
    if (pid == 0x0C && n >= 2) { e->rpm_raw[0] = data[0]; e->rpm_raw[1] = data[1]; e->have_rpm = 1; }
    if (pid == 0x0D && n >= 1) { e->speed_raw = data[0]; e->have_speed = 1; }
}

/* BMW DID -> OBD mode-01 PID payload. Returns payload length, -1 if the PID has no BMW source. */
static int bmw_pid(Elm *e, uint8_t pid, uint8_t *out) {
    uint8_t req[3] = {0x22, 0, 0}, r[16];
    unsigned did;
    switch (pid) {
    case 0x05: did = 0x4300; break;   /* coolant: u8 0.75 C - 48 */
    case 0x0F: did = 0x580F; break;   /* intake air: same */
    case 0x0B: did = 0x4205; break;   /* charge pressure abs: u16 kPa * 128 */
    case 0x33: did = 0x4201; break;   /* ambient pressure: u16 kPa * 256 */
    case 0x5C: did = 0x4402; break;   /* oil: u16 0.75 C - 48 */
    default: return -1;
    }
    req[1] = (uint8_t)(did >> 8);
    req[2] = (uint8_t)did;
    int n = ask(e, req, 3, r, sizeof r);
    if (n < 4 || r[0] != 0x62 || r[1] != req[1] || r[2] != req[2]) return n < 0 ? -2 : -1;
    const uint8_t *d = r + 3;
    int dl = n - 3;
    long v;
    switch (pid) {
    case 0x05: case 0x0F:                                  /* raw*0.75-48 C, OBD wants C+40 */
        v = (long)d[0] * 3 / 4 - 48 + 40;
        break;
    case 0x5C:
        if (dl < 2) return -1;
        v = (long)(d[0] << 8 | d[1]) * 3 / 4 - 48 + 40;
        break;
    case 0x0B:
        if (dl < 2) return -1;
        v = (long)(d[0] << 8 | d[1]) / 128;
        break;
    default: /* 0x33 */
        if (dl < 2) return -1;
        v = (long)(d[0] << 8 | d[1]) / 256;
        break;
    }
    out[0] = pid;
    out[1] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    return 2;
}

/* one mode-01 PID -> "pp data..." appended to out; returns bytes appended or -1 */
static int mode01_one(Elm *e, uint8_t pid, uint8_t *out, int cap) {
    uint8_t req[3], resp[64];
    int r;
    uint8_t m = e->pid_mode[pid];
    if (m == ELM_PID_NONE) return -1;
    if (m == ELM_PID_BMW) {
        uint8_t b[2];
        if (bmw_pid(e, pid, b) != 2 || cap < 2) return -1;
        memcpy(out, b, 2);
        return 2;
    }
    if (m == ELM_PID_UNKNOWN || m == ELM_PID_DIRECT) {
        req[0] = 0x01;
        req[1] = pid;
        r = ask(e, req, 2, resp, sizeof resp);
        if (r >= 2 && resp[0] == 0x41 && resp[1] == pid) {
            e->pid_mode[pid] = ELM_PID_DIRECT;
            if (r - 1 > cap) return -1;
            memcpy(out, resp + 1, (size_t)(r - 1));
            remember(e, pid, resp + 2, r - 2);
            return r - 1;
        }
        if (m == ELM_PID_DIRECT) return -1;              /* worked before: a one-off miss, keep the mode */
    }
    req[0] = 0x22;
    req[1] = 0xF4;
    req[2] = pid;
    r = ask(e, req, 3, resp, sizeof resp);
    if (r >= 3 && resp[0] == 0x62 && resp[1] == 0xF4 && resp[2] == pid) {
        e->pid_mode[pid] = ELM_PID_VIA22;
        if (r - 2 > cap) return -1;
        memcpy(out, resp + 2, (size_t)(r - 2));
        remember(e, pid, resp + 3, r - 3);
        return r - 2;
    }
    if (m == ELM_PID_VIA22) return -1;                   /* worked before: a one-off miss */
    if (r < 0) return -1;                                /* timeout: learn nothing */
    uint8_t b[2];
    int k = bmw_pid(e, pid, b);
    if (k == 2 && cap >= 2) {
        e->pid_mode[pid] = ELM_PID_BMW;
        memcpy(out, b, 2);
        return 2;
    }
    if (k == -1) e->pid_mode[pid] = ELM_PID_NONE;        /* definite refusals everywhere */
    return -1;
}

static void do_mode01(Elm *e, const uint8_t *req, int n) {
    uint8_t out[128];
    int len = 1;
    out[0] = 0x41;
    if (n == 1) { say(e, "?"); return; }
    for (int i = 1; i < n && i <= 6; i++) {
        int k = mode01_one(e, req[i], out + len, (int)sizeof out - len);
        if (k > 0) len += k;
    }
    if (len == 1) { say(e, "NO DATA"); return; }
    e->answered++;
    print_reply(e, out, len);
}

static void do_request(Elm *e, const uint8_t *req, int n) {
    e->requests++;
    if (!elm_request_allowed(req, n)) { say(e, "NO DATA"); return; }
    if (req[0] == 0x01) { do_mode01(e, req, n); return; }
    uint8_t resp[512];
    int r = ask(e, req, n, resp, sizeof resp);
    if (r <= 0) { say(e, "NO DATA"); return; }
    e->answered++;
    print_reply(e, resp, r);
}

/* ---- AT commands ------------------------------------------------------------------------------------------- */
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void do_at(Elm *e, const char *c) {              /* c = upper-case command without "AT" and spaces */
    if (!strcmp(c, "Z")) { eol(e); say(e, "ELM327 v1.5"); e->echo = 1; e->spaces = 1; e->headers = 0; e->linefeed = 0; e->header = 0x7DF; return; }
    if (!strcmp(c, "I") || !strcmp(c, "WS")) { say(e, "ELM327 v1.5"); return; }
    if (!strcmp(c, "@1")) { say(e, "OBDII to RS232 Interpreter"); return; }
    if (!strcmp(c, "D")) { e->echo = 1; e->spaces = 1; e->headers = 0; e->header = 0x7DF; say(e, "OK"); return; }
    if (!strcmp(c, "DP")) { say(e, "AUTO, ISO 15765-4 (CAN 11/500)"); return; }
    if (!strcmp(c, "DPN")) { say(e, "A6"); return; }
    if (!strcmp(c, "RV")) { say(e, e->voltage); return; }
    if (c[0] == 'E' && (c[1] == '0' || c[1] == '1') && !c[2]) { e->echo = c[1] == '1'; say(e, "OK"); return; }
    if (c[0] == 'L' && (c[1] == '0' || c[1] == '1') && !c[2]) { e->linefeed = c[1] == '1'; say(e, "OK"); return; }
    if (c[0] == 'S' && (c[1] == '0' || c[1] == '1') && !c[2]) { e->spaces = c[1] == '1'; say(e, "OK"); return; }
    if (c[0] == 'H' && (c[1] == '0' || c[1] == '1') && !c[2]) { e->headers = c[1] == '1'; say(e, "OK"); return; }
    if (c[0] == 'S' && c[1] == 'H') {
        unsigned v = 0;
        int k = 0;
        for (const char *p = c + 2; *p; p++, k++) {
            int d = hexval(*p);
            if (d < 0) { say(e, "?"); return; }
            v = (v << 4) | (unsigned)d;
        }
        if (k != 3 && k != 6) { say(e, "?"); return; }
        e->header = v;
        say(e, "OK");
        return;
    }
    /* accepted and ignored: protocol, timeouts, CAN flow control / filters, memory, adaptive timing ... */
    static const char *const ok_prefix[] = {"SP", "TP", "ST", "AT", "CAF", "CFC", "CF", "CM", "CRA", "CEA", "AL", "NL",
                                            "M0", "M1", "PC", "R0", "R1", "FC", "IB", "V0", "V1", "BI", "MA", "AR",
                                            "CSM", "D0", "D1", "JE", "JS", "KW", "SW", "TA", "SR", "AMC", 0};
    for (int i = 0; ok_prefix[i]; i++)
        if (!strncmp(c, ok_prefix[i], strlen(ok_prefix[i]))) { say(e, "OK"); return; }
    say(e, "?");
}

static void process_line(Elm *e, char *raw) {
    char c[160];
    int n = 0;
    for (char *p = raw; *p && n + 1 < (int)sizeof c; p++) {
        char ch = *p;
        if (ch == ' ' || ch == '\t' || ch == '\n') continue;
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        c[n++] = ch;
    }
    c[n] = 0;
    if (!n) return;                                      /* empty line: real ELM repeats the last command; we don't */
    snprintf(e->last, sizeof e->last, "%s", c);
    if (c[0] == 'A' && c[1] == 'T') { do_at(e, c + 2); return; }
    /* hex request, optional trailing response-count digit */
    if (n & 1) n--;
    if (n < 2) { say(e, "?"); return; }
    uint8_t req[80];
    int k = 0;
    for (int i = 0; i + 1 < n + 1 && i < n && k < (int)sizeof req; i += 2) {
        int hi = hexval(c[i]), lo = hexval(c[i + 1]);
        if (hi < 0 || lo < 0) { say(e, "?"); return; }
        req[k++] = (uint8_t)((hi << 4) | lo);
    }
    do_request(e, req, k);
}

void elm_feed(Elm *e, const char *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch == '\r' || ch == '\n') {
            if (ch == '\n' && e->n == 0) continue;       /* CR LF from some apps */
            if (e->echo) { e->line[e->n] = 0; put(e, e->line); eol(e); }
            e->line[e->n] = 0;
            process_line(e, e->line);
            e->n = 0;
            prompt(e);
            continue;
        }
        if (ch == 0) continue;
        if (e->n + 1 < (int)sizeof e->line) e->line[e->n++] = ch;
    }
}
