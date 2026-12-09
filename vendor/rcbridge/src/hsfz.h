/* hsfz.h - BMW HSFZ diagnostic client (TCP 6801 on the central gateway, ZGW).
 * Frame: u32 length | u16 control | payload; diagnostic payload = src | dst | UDS. */
#ifndef RCB_HSFZ_H
#define RCB_HSFZ_H

#include <stdint.h>

typedef struct {
    char ip[32];
    unsigned port;
    unsigned tester;          /* our diag address, 0xF4 */
    int fd;                   /* -1 when not connected */
    int timeout_ms;
    unsigned long errors;
    char state[64];           /* human readable, for the status screen */
    char socks[4][96];        /* QNX io-pkt instances to try for the gateway ("" = default); none = keep SOCK as is */
    int nsocks, good;         /* good: index that connected last time, tried first */
} Hsfz;

void hsfz_init(Hsfz *h, const char *ip, unsigned port, unsigned tester);
/* One UDS request to ECU `ecu`. Connects on demand; waits through 7F xx 78 (response pending).
 * Returns reply length, -1 on no answer / connection trouble. Signature fits elm_uds_fn. */
int hsfz_request(void *h, unsigned ecu, const uint8_t *req, int n, uint8_t *resp, int cap);
void hsfz_close(Hsfz *h);
/* Try these io-pkt instances in turn when connecting (first success is remembered). */
void hsfz_set_stacks(Hsfz *h, char socks[][96], int n);

#endif
