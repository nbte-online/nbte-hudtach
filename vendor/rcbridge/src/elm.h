/* elm.h - ELM327 command interpreter (the part RaceChrono and other OBD apps talk to), transport-agnostic.
 * The caller feeds raw bytes from the TCP client and supplies a UDS transport to the car's ECUs. */
#ifndef RCB_ELM_H
#define RCB_ELM_H

#include <stddef.h>
#include <stdint.h>

/* Send one diagnostic request to ECU `ecu` (BMW diag address, DME = 0x12); write the reply into resp.
 * Returns reply length, or -1 for no answer / timeout. */
typedef int (*elm_uds_fn)(void *ctx, unsigned ecu, const uint8_t *req, int reqlen, uint8_t *resp, int respcap);
typedef void (*elm_out_fn)(void *ctx, const char *text, size_t n);

enum { ELM_PID_UNKNOWN = 0, ELM_PID_DIRECT = 1, ELM_PID_VIA22 = 2, ELM_PID_NONE = 3, ELM_PID_BMW = 4 };

typedef struct {
    int echo, linefeed, spaces, headers;
    unsigned header;          /* last ATSH (11-bit id or 29-bit), default 0x7DF */
    char line[160];
    int n;
    uint8_t pid_mode[256];    /* per mode-01 PID: how the DME answers it */
    elm_uds_fn uds;
    void *uds_ctx;
    elm_out_fn out;
    void *out_ctx;
    unsigned long requests, answered;
    char last[48];            /* last request, for the status screen */
    uint8_t rpm_raw[2], speed_raw;
    int have_rpm, have_speed;
    char voltage[8];          /* ATRV answer, e.g. "14.2V" */
} Elm;

void elm_init(Elm *e, elm_uds_fn uds, void *uds_ctx, elm_out_fn out, void *out_ctx);
void elm_feed(Elm *e, const char *data, size_t n);
unsigned elm_target_ecu(const Elm *e);
/* Read-only whitelist: OBD modes 01 02 03 06 07 09 0A, UDS 19 / 22 / 3E, 10 01 (default session).
 * Everything else (clear codes, write, routines, security access, reset, flash) is refused locally. */
int elm_request_allowed(const uint8_t *req, int n);

#endif
