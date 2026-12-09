/* rcb_net.h - the socket subset RCBridge needs. QNX 6.5 io-pkt is NetBSD-derived: BSD sockaddr_in with a length
 * byte, SOL_SOCKET 0xffff, SO_RCVTIMEO 0x1006, 32-bit timeval. Host build: system headers. */
#ifndef RCB_NET_H
#define RCB_NET_H

#include "qnxmini.h"

#ifdef QNX_TARGET
#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned socklen_t;
struct in_addr { uint32_t s_addr; };
struct sockaddr { uint8_t sa_len; uint8_t sa_family; char sa_data[14]; };
struct sockaddr_in { uint8_t sin_len; uint8_t sin_family; uint16_t sin_port; struct in_addr sin_addr; char sin_zero[8]; };
struct timeval { long tv_sec; long tv_usec; };

#define AF_INET       2
#define SOCK_STREAM   1
#define SOL_SOCKET    0xffff
#define SO_REUSEADDR  0x0004
#define SO_KEEPALIVE  0x0008
#define SO_SNDTIMEO   0x1005
#define SO_RCVTIMEO   0x1006
#define IPPROTO_TCP   6
#define TCP_NODELAY   0x01
#define INADDR_ANY    0u

int socket(int domain, int type, int proto);
int bind(int fd, const struct sockaddr *a, socklen_t n);
int listen(int fd, int backlog);
int accept(int fd, struct sockaddr *a, socklen_t *n);
int connect(int fd, const struct sockaddr *a, socklen_t n);
int setsockopt(int fd, int level, int name, const void *v, socklen_t n);
ssize_t send(int fd, const void *b, size_t n, int flags);
ssize_t recv(int fd, void *b, size_t n, int flags);
/* <poll.h> QNX values (libc.so.3): POLLIN = RDNORM|RDBAND, not Linux's 0x1 */
struct pollfd { int fd; short events; short revents; };
int poll(struct pollfd *fds, unsigned nfds, int timeout_ms);
#define RCB_POLLIN 0x0005
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
/* htons / inet_addr / inet_ntoa are not exported by the car's libsocket.so.3: own versions below. */
#define RCB_HAS_SIN_LEN 1

#ifdef __cplusplus
}
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#define RCB_POLLIN POLLIN
#ifdef __APPLE__
#define RCB_HAS_SIN_LEN 1
#else
#define RCB_HAS_SIN_LEN 0
#endif
#endif

/* byte order and dotted-quad helpers without libc/libsocket (ARM and x86/arm64 hosts are all little endian,
 * but stay generic: build the network-order value byte by byte). */
static inline uint16_t rcb_htons(uint16_t v) {
    const uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    uint16_t r;
    memcpy(&r, b, 2);
    return r;
}

/* "a.b.c.d" -> network-order address, 0xffffffff on bad input (like inet_addr) */
static inline uint32_t rcb_inet_addr(const char *s) {
    uint8_t b[4];
    for (int i = 0; i < 4; i++) {
        unsigned v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 4) { v = v * 10 + (unsigned)(*s++ - '0'); digits++; }
        if (!digits || v > 255) return 0xffffffffu;
        b[i] = (uint8_t)v;
        if (i < 3 && *s++ != '.') return 0xffffffffu;
    }
    if (*s) return 0xffffffffu;
    uint32_t r;
    memcpy(&r, b, 4);
    return r;
}

static inline void rcb_ntoa(uint32_t addr_be, char *out, size_t cap) {
    uint8_t b[4];
    memcpy(b, &addr_be, 4);
    snprintf(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static inline void rcb_sockaddr(struct sockaddr_in *a, uint32_t addr_be, unsigned port) {
    memset(a, 0, sizeof *a);
#if RCB_HAS_SIN_LEN
    a->sin_len = sizeof *a;
#endif
    a->sin_family = AF_INET;
    a->sin_port = rcb_htons((uint16_t)port);
    a->sin_addr.s_addr = addr_be;
}

static inline void rcb_timeouts(int fd, int ms) {
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

/* QNX: socket() binds to the io-pkt instance named by $SOCK ("" / unset = the default /dev/socket) */
static inline void rcb_use_sock(const char *sock) {
    if (sock && sock[0]) setenv("SOCK", sock, 1);
    else unsetenv("SOCK");
}

#endif
