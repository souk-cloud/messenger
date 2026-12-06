#define _GNU_SOURCE
#include "proto.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>

void lr_init(struct linereader *r, int fd)
{
    memset(r, 0, sizeof *r);
    r->fd = fd;
}

int lr_fill(struct linereader *r)
{
    ssize_t n;
    if (r->start == r->end)
        r->start = r->end = 0;
    else if (r->end == sizeof r->buf && r->start > 0) {
        memmove(r->buf, r->buf + r->start, r->end - r->start);
        r->end -= r->start;
        r->start = 0;
    }
    if (r->end == sizeof r->buf)
        return -1;                        /* 호출 규칙 위반(가득 참) */
    do {
        n = read(r->fd, r->buf + r->end, sizeof r->buf - r->end);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;
    if (n == 0)
        return 0;
    r->end += (size_t)n;
    return (int)n;
}

int lr_getline(struct linereader *r, char *out, size_t cap)
{
    for (;;) {
        char *base = r->buf + r->start;
        char *nl = memchr(base, '\n', r->end - r->start);
        if (r->discard) {                 /* 긴 줄의 나머지를 버림 */
            if (!nl) { r->start = r->end = 0; return 0; }
            r->start += (size_t)(nl - base) + 1;
            r->discard = 0;
            continue;
        }
        if (!nl) {
            if (r->end - r->start >= MAX_LINE) {
                r->start = r->end = 0;
                r->discard = 1;
                return -1;
            }
            return 0;
        }
        size_t len = (size_t)(nl - base);
        r->start += len + 1;
        if (len > 0 && base[len - 1] == '\r')
            len--;
        if (len >= cap || len >= MAX_LINE)
            return -1;
        memcpy(out, base, len);
        out[len] = '\0';
        return 1;
    }
}

int lr_readline(struct linereader *r, char *out, size_t cap)
{
    for (;;) {
        int g = lr_getline(r, out, cap);
        if (g == 1) return 1;
        if (g == -1) return -2;
        int n = lr_fill(r);
        if (n == 0) return 0;
        if (n == -1) return -1;
    }
}

ssize_t lr_bytes(struct linereader *r, void *dst, size_t n)
{
    if (r->end > r->start) {
        size_t avail = r->end - r->start;
        if (avail > n) avail = n;
        memcpy(dst, r->buf + r->start, avail);
        r->start += avail;
        return (ssize_t)avail;
    }
    ssize_t k;
    do {
        k = read(r->fd, dst, n);
    } while (k < 0 && errno == EINTR);
    return k;
}

int send_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n > 0) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        if (k < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

int send_line(int fd, const char *fmt, ...)
{
    char buf[MAX_LINE + 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n > sizeof buf - 2) n = sizeof buf - 2;
    buf[n++] = '\n';
    return send_all(fd, buf, (size_t)n);
}

int tcp_listen(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_addr.s_addr = htonl(INADDR_ANY),
                             .sin_port = htons((uint16_t)port) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 64) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int tcp_connect(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res, *ai;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0)
        return -1;
    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int fl = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            if (poll(&p, 1, timeout_ms) == 1) {
                int err = 0;
                socklen_t l = sizeof err;
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l);
                rc = err ? -1 : 0;
            } else rc = -1;
        }
        if (rc == 0) {
            fcntl(fd, F_SETFL, fl);       /* 다시 블로킹으로 */
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

char *proto_tok(char **p)
{
    char *s = *p;
    while (*s == ' ') s++;
    if (!*s) { *p = s; return NULL; }
    char *t = s;
    while (*s && *s != ' ') s++;
    if (*s) *s++ = '\0';
    *p = s;
    return t;
}

char *proto_rest(char **p)
{
    char *s = *p;
    while (*s == ' ') s++;
    *p = s + strlen(s);
    return s;
}

static int all_chars(const char *s, size_t lo, size_t hi, int (*ok)(unsigned char))
{
    size_t n = strlen(s);
    if (n < lo || n > hi) return 0;
    for (; *s; s++)
        if (!ok((unsigned char)*s)) return 0;
    return 1;
}
static int ok_user(unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int ok_room(unsigned char c) { return ok_user(c) || c == '-'; }
static int ok_pass(unsigned char c) { return c >= 0x21 && c <= 0x7e; }

int valid_user(const char *s) { return s && all_chars(s, 2, MAX_USER, ok_user); }
int valid_room(const char *s) { return s && all_chars(s, 1, MAX_ROOM, ok_room); }
int valid_pass(const char *s) { return s && all_chars(s, 4, 32, ok_pass); }

void sanitize_fname(char *dst, const char *src, size_t cap)
{
    const char *base = src, *p;
    for (p = src; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    size_t n = 0, lim = cap - 1 < MAX_FNAME ? cap - 1 : MAX_FNAME;
    for (p = base; *p && n < lim; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x21 || c == 0x7f || c == ':' || c == '"' || c == '\'')
            c = '_';
        dst[n++] = (char)c;
    }
    /* UTF-8 중간에서 잘렸다면 불완전한 뒤쪽 바이트 제거 */
    if (*p) {
        while (n > 0 && ((unsigned char)dst[n - 1] & 0xC0) == 0x80) n--;
        if (n > 0 && ((unsigned char)dst[n - 1] & 0xC0) == 0xC0) n--;
    }
    dst[n] = '\0';
    if (n == 0 || !strcmp(dst, ".") || !strcmp(dst, ".."))
        snprintf(dst, cap, "file");
}

void random_hex(char *dst, size_t nbytes)
{
    unsigned char b[64];
    if (nbytes > sizeof b) nbytes = sizeof b;
    if (getrandom(b, nbytes, 0) != (ssize_t)nbytes)
        for (size_t i = 0; i < nbytes; i++) b[i] = (unsigned char)rand();
    for (size_t i = 0; i < nbytes; i++)
        sprintf(dst + 2 * i, "%02x", b[i]);
}
