#define _GNU_SOURCE
#include "client_core.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

int mc_connect(struct mclient *mc, const char *host, int port)
{
    memset(mc, 0, sizeof *mc);
    mc->fd = tcp_connect(host, port, 5000);
    if (mc->fd < 0) return -1;
    snprintf(mc->host, sizeof mc->host, "%s", host);
    mc->port = port;
    lr_init(&mc->lr, mc->fd);
    return 0;
}

int mc_sendf(struct mclient *mc, const char *fmt, ...)
{
    char buf[MAX_LINE + 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n > MAX_LINE - 1) n = MAX_LINE - 1;       /* 서버 한 줄 제한 */
    for (int i = 0; i < n; i++)                           /* 개행 주입 방지 */
        if (buf[i] == '\n' || buf[i] == '\r') buf[i] = ' ';
    buf[n++] = '\n';
    return send_all(mc->fd, buf, (size_t)n);
}

int mc_pump(struct mclient *mc, mc_line_cb cb, void *ud)
{
    char line[MAX_LINE + 1];
    int n = lr_fill(&mc->lr);
    if (n == 0) return 0;
    if (n == -1) return -1;
    int g;
    while ((g = lr_getline(&mc->lr, line, sizeof line)) != 0)
        if (g == 1) cb(line, ud);
    return 1;
}

void mc_close(struct mclient *mc)
{
    if (mc->fd >= 0) { close(mc->fd); mc->fd = -1; }
}

static void set_err(char *err, size_t cap, const char *msg)
{
    if (err && cap) snprintf(err, cap, "%s", msg);
}

/* 데이터 연결을 열고 첫 줄을 보낸다 */
static int open_data(const struct mclient *mc, struct linereader *lr, const char *fmt, ...)
{
    char buf[MAX_LINE];
    va_list ap;
    int fd = tcp_connect(mc->host, mc->port, 5000);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 30 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (send_line(fd, "%s", buf) < 0) { close(fd); return -1; }
    lr_init(lr, fd);
    return fd;
}

int mc_upload(const struct mclient *mc, const char *room, const char *path,
              mc_progress_cb cb, void *ud, long *id_out, char *err, size_t errcap)
{
    struct stat st;
    int in = open(path, O_RDONLY);
    if (in < 0 || fstat(in, &st) < 0 || !S_ISREG(st.st_mode)) {
        set_err(err, errcap, "파일을 열 수 없습니다");
        if (in >= 0) close(in);
        return -1;
    }
    if (st.st_size <= 0) { set_err(err, errcap, "빈 파일은 보낼 수 없습니다"); close(in); return -1; }
    if (st.st_size > MAX_FILE_SIZE) { set_err(err, errcap, "파일이 너무 큽니다 (최대 100MB)"); close(in); return -1; }

    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char name[MAX_FNAME + 1], line[MAX_LINE];
    sanitize_fname(name, base, sizeof name);

    struct linereader *lr = malloc(sizeof *lr);
    char *buf = malloc(XFER_CHUNK);
    int fd = -1, rc = -1;
    if (!lr || !buf) { set_err(err, errcap, "메모리 부족"); goto out; }
    fd = open_data(mc, lr, "UPLOAD %s %s %ld %s", mc->token, room, (long)st.st_size, name);
    if (fd < 0) { set_err(err, errcap, "서버에 연결할 수 없습니다"); goto out; }
    if (lr_readline(lr, line, sizeof line) != 1) { set_err(err, errcap, "서버 응답이 없습니다"); goto out; }
    if (strcmp(line, "READY")) { set_err(err, errcap, !strncmp(line, "ERR ", 4) ? line + 4 : line); goto out; }

    long sent = 0;
    while (sent < st.st_size) {
        ssize_t n = read(in, buf, XFER_CHUNK);
        if (n <= 0) { set_err(err, errcap, "파일을 읽는 중 오류가 발생했습니다"); goto out; }
        if (send_all(fd, buf, (size_t)n) < 0) { set_err(err, errcap, "전송 중 연결이 끊어졌습니다"); goto out; }
        sent += n;
        if (cb) cb(sent, st.st_size, ud);
    }
    if (lr_readline(lr, line, sizeof line) != 1) { set_err(err, errcap, "서버 응답이 없습니다"); goto out; }
    if (strncmp(line, "UPLOADED ", 9)) { set_err(err, errcap, !strncmp(line, "ERR ", 4) ? line + 4 : line); goto out; }
    if (id_out) *id_out = atol(line + 9);
    rc = 0;
out:
    if (fd >= 0) close(fd);
    close(in);
    free(lr);
    free(buf);
    return rc;
}

static int is_dir(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

int mc_download(const struct mclient *mc, const char *room, long id, const char *dest,
                mc_progress_cb cb, void *ud, char *saved, size_t savedcap,
                char *err, size_t errcap)
{
    struct linereader *lr = malloc(sizeof *lr);
    char *buf = malloc(XFER_CHUNK);
    char line[MAX_LINE], path[1024];
    int fd = -1, out = -1, rc = -1;
    if (!lr || !buf) { set_err(err, errcap, "메모리 부족"); goto done; }

    fd = open_data(mc, lr, "DOWNLOAD %s %s %ld", mc->token, room, id);
    if (fd < 0) { set_err(err, errcap, "서버에 연결할 수 없습니다"); goto done; }
    if (lr_readline(lr, line, sizeof line) != 1) { set_err(err, errcap, "서버 응답이 없습니다"); goto done; }
    if (strncmp(line, "FILEINFO ", 9)) { set_err(err, errcap, !strncmp(line, "ERR ", 4) ? line + 4 : line); goto done; }

    char *p = line + 9, *szs = proto_tok(&p), *srvname = proto_rest(&p);
    long size = szs ? atol(szs) : -1;
    if (size < 0) { set_err(err, errcap, "잘못된 서버 응답"); goto done; }

    char safe[MAX_FNAME + 1];
    sanitize_fname(safe, srvname, sizeof safe);
    if (is_dir(dest)) {
        /* 이미 있는 파일을 덮어쓰지 않도록 name, name_1, name_2 ... */
        snprintf(path, sizeof path, "%s/%s", dest, safe);
        for (int k = 1; k < 1000 && access(path, F_OK) == 0; k++)
            snprintf(path, sizeof path, "%s/%d_%s", dest, k, safe);
    } else {
        snprintf(path, sizeof path, "%s", dest);
    }
    out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { set_err(err, errcap, "저장할 파일을 만들 수 없습니다"); goto done; }

    long got = 0;
    while (got < size) {
        size_t want = (size - got) < XFER_CHUNK ? (size_t)(size - got) : XFER_CHUNK;
        ssize_t n = lr_bytes(lr, buf, want);
        if (n <= 0) { set_err(err, errcap, "전송 중 연결이 끊어졌습니다"); goto done; }
        if (write(out, buf, (size_t)n) != n) { set_err(err, errcap, "디스크에 쓰지 못했습니다"); goto done; }
        got += n;
        if (cb) cb(got, size, ud);
    }
    if (saved && savedcap) snprintf(saved, savedcap, "%s", path);
    rc = 0;
done:
    if (out >= 0) { close(out); if (rc < 0) unlink(path); }
    if (fd >= 0) close(fd);
    free(lr);
    free(buf);
    return rc;
}
