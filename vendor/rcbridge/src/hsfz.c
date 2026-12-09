/* hsfz.c - see hsfz.h. Blocking sockets with SO_RCVTIMEO: no poll()/select() constants to get wrong on QNX. */
#include "rcb_net.h"
#include "hsfz.h"

#define CTRL_DATA  0x0001
#define CTRL_ACK   0x0002
#define CTRL_ALIVE 0x0012
#define CTRL_ALIVE_REPLY 0x0013
#define CTRL_NACK_MIN 0x0040   /* 0x40.. = error replies (wrong address, out of memory, ...) */

void hsfz_init(Hsfz *h, const char *ip, unsigned port, unsigned tester) {
    memset(h, 0, sizeof *h);
    snprintf(h->ip, sizeof h->ip, "%s", ip);
    h->port = port;
    h->tester = tester;
    h->fd = -1;
    h->timeout_ms = 1500;
    snprintf(h->state, sizeof h->state, "not connected");
}

void hsfz_close(Hsfz *h) {
    if (h->fd >= 0) close(h->fd);
    h->fd = -1;
}

void hsfz_set_stacks(Hsfz *h, char socks[][96], int n) {
    if (n > 4) n = 4;
    for (int i = 0; i < n; i++) snprintf(h->socks[i], sizeof h->socks[i], "%s", socks[i]);
    h->nsocks = n;
    h->good = 0;
}

static int connect_once(Hsfz *h) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    rcb_timeouts(fd, 3000);
    struct sockaddr_in a;
    rcb_sockaddr(&a, rcb_inet_addr(h->ip), h->port);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    return fd;
}

static int hsfz_connect(Hsfz *h) {
    if (h->fd >= 0) return 0;
    int tries = h->nsocks ? h->nsocks : 1, fd = -1, i = 0;
    for (int t = 0; t < tries && fd < 0; t++) {
        i = (h->good + t) % tries;
        if (h->nsocks) rcb_use_sock(h->socks[i]);   /* the network stack is picked when the socket is created */
        fd = connect_once(h);
    }
    if (fd < 0) { snprintf(h->state, sizeof h->state, "no gateway at %s", h->ip); return -1; }
    h->good = i;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    rcb_timeouts(fd, h->timeout_ms);
    h->fd = fd;
    if (h->nsocks > 1) snprintf(h->state, sizeof h->state, "gateway %s (%s)", h->ip, h->socks[i][0] ? h->socks[i] : "default");
    else snprintf(h->state, sizeof h->state, "gateway %s", h->ip);
    return 0;
}

static int send_all(int fd, const uint8_t *b, int n) {
    while (n > 0) {
        ssize_t k = send(fd, b, (size_t)n, 0);
        if (k <= 0) return -1;
        b += k;
        n -= (int)k;
    }
    return 0;
}

static int recv_all(int fd, uint8_t *b, int n) {
    while (n > 0) {
        ssize_t k = recv(fd, b, (size_t)n, 0);
        if (k <= 0) return -1;                       /* closed, error or SO_RCVTIMEO timeout */
        b += k;
        n -= (int)k;
    }
    return 0;
}

/* next frame; payload truncated to cap (rest drained). Returns payload length or -1. */
static int read_frame(int fd, unsigned *control, uint8_t *payload, int cap) {
    uint8_t hdr[6];
    if (recv_all(fd, hdr, 6)) return -1;
    uint32_t len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | hdr[3];
    *control = (unsigned)(hdr[4] << 8 | hdr[5]);
    if (len > 0x10000) return -1;                    /* garbage: resync by reconnecting */
    int keep = (int)len < cap ? (int)len : cap;
    if (keep && recv_all(fd, payload, keep)) return -1;
    uint8_t sink[64];
    for (int left = (int)len - keep; left > 0;) {
        int k = left < (int)sizeof sink ? left : (int)sizeof sink;
        if (recv_all(fd, sink, k)) return -1;
        left -= k;
    }
    return keep;
}

int hsfz_request(void *ctx, unsigned ecu, const uint8_t *req, int n, uint8_t *resp, int cap) {
    Hsfz *h = (Hsfz *)ctx;
    if (n <= 0 || n > 4000) return -1;
    for (int attempt = 0; attempt < 2; attempt++) {  /* one reconnect if the gateway dropped us */
        if (hsfz_connect(h)) return -1;
        uint8_t frame[6 + 2 + 4000];
        uint32_t len = (uint32_t)n + 2;
        frame[0] = (uint8_t)(len >> 24); frame[1] = (uint8_t)(len >> 16); frame[2] = (uint8_t)(len >> 8); frame[3] = (uint8_t)len;
        frame[4] = 0; frame[5] = CTRL_DATA;
        frame[6] = (uint8_t)h->tester;
        frame[7] = (uint8_t)ecu;
        memcpy(frame + 8, req, (size_t)n);
        if (send_all(h->fd, frame, 8 + n)) { hsfz_close(h); continue; }
        int pending = 0;
        for (;;) {
            unsigned control;
            uint8_t pl[4100];
            int k = read_frame(h->fd, &control, pl, sizeof pl);
            if (k < 0) {
                h->errors++;
                hsfz_close(h);
                snprintf(h->state, sizeof h->state, "gateway timeout (%02X)", ecu);
                return -1;                           /* timeout: do not resend, the ECU may just be silent */
            }
            if (control == CTRL_ACK || control == CTRL_ALIVE) {
                if (control == CTRL_ALIVE) {         /* alive check: answer with our address */
                    uint8_t a[8] = {0, 0, 0, 2, 0, CTRL_ALIVE_REPLY, 0, (uint8_t)h->tester};
                    send_all(h->fd, a, 8);
                }
                continue;
            }
            if (control >= CTRL_NACK_MIN) { h->errors++; return -1; }   /* gateway refused (unknown ECU, ...) */
            if (control != CTRL_DATA || k < 3) continue;
            if (pl[0] != (uint8_t)ecu || pl[1] != (uint8_t)h->tester) continue;   /* someone else's reply */
            int r = k - 2;
            if (r >= 3 && pl[2] == 0x7F && pl[4] == 0x78 && pending++ < 20) continue;   /* response pending */
            if (r > cap) r = cap;
            memcpy(resp, pl + 2, (size_t)r);
            return r;
        }
    }
    return -1;
}
