/* server.c - 메신저 서버: 접속 수락, 세션(제어 연결) 처리, 명령 해석.
 * 접속당 스레드 1개. 첫 줄이 UPLOAD/DOWNLOAD 이면 파일 전송 전용(데이터) 연결로 처리한다. */
#define _GNU_SOURCE
#include "server.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
struct client  *g_clients[MAX_CLIENTS];
static volatile sig_atomic_t g_stop;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    fprintf(stderr, "[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ---------- 명령 처리 ---------- */

static void do_register(struct client *c, char *args)
{
    char *u = proto_tok(&args), *p = proto_tok(&args);
    if (!valid_user(u)) { client_send(c, "ERR 아이디는 영문/숫자/_ 2~%d자입니다", MAX_USER); return; }
    if (!valid_pass(p)) { client_send(c, "ERR 비밀번호는 공백 없이 4~32자입니다"); return; }
    switch (users_register(u, p)) {
    case 0:  client_send(c, "REGISTER_OK"); logf_("가입: %s", u); break;
    case -1: client_send(c, "ERR 이미 존재하는 아이디입니다"); break;
    default: client_send(c, "ERR 서버 오류로 가입하지 못했습니다"); break;
    }
}

static void do_login(struct client *c, char *args)
{
    char *u = proto_tok(&args), *p = proto_tok(&args);
    if (!valid_user(u) || !valid_pass(p) || !users_check(u, p)) {
        client_send(c, "ERR 아이디 또는 비밀번호가 올바르지 않습니다");
        return;
    }
    char token[33];
    random_hex(token, 16);
    pthread_mutex_lock(&g_mu);
    int dup = find_user_locked(u) != NULL;
    if (!dup) {
        strcpy(c->user, u);
        strcpy(c->token, token);
        c->logged = 1;
    }
    pthread_mutex_unlock(&g_mu);
    if (dup) { client_send(c, "ERR 이미 접속 중인 아이디입니다"); return; }

    logf_("로그인: %s", u);
    client_send(c, "LOGIN_OK %s", token);
    room_join(c, LOBBY);
    client_send(c, "JOINED %s", LOBBY);
    room_broadcast(LOBBY, "SYS %s %s 님이 입장했습니다", LOBBY, u);
    push_userlist(LOBBY);
    send_filelist(c, LOBBY);
    send_roomlist(c);
}

static void do_join(struct client *c, char *args)
{
    char *room = proto_tok(&args);
    if (!valid_room(room)) { client_send(c, "ERR 방 이름은 영문/숫자/_/- 1~%d자입니다", MAX_ROOM); return; }
    int rc = room_join(c, room);
    if (rc == -1) { client_send(c, "ERR 이미 참여 중인 방입니다"); return; }
    if (rc == -2) { client_send(c, "ERR 동시에 참여할 수 있는 방은 %d개까지입니다", MAX_JOINED); return; }
    client_send(c, "JOINED %s", room);
    room_broadcast(room, "SYS %s %s 님이 입장했습니다", room, c->user);
    push_userlist(room);
    send_filelist(c, room);
}

static void do_leave(struct client *c, char *args)
{
    char *room = proto_tok(&args);
    if (!room || room_leave(c, room) < 0) { client_send(c, "ERR 참여 중인 방이 아닙니다"); return; }
    client_send(c, "LEFT %s", room);
    room_broadcast(room, "SYS %s %s 님이 나갔습니다", room, c->user);
    push_userlist(room);
}

static int member_of(struct client *c, const char *room)
{
    if (!room) return 0;
    pthread_mutex_lock(&g_mu);
    int r = in_room_locked(c, room);
    pthread_mutex_unlock(&g_mu);
    return r;
}

static void do_msg(struct client *c, char *args)
{
    char *room = proto_tok(&args);
    char *text = proto_rest(&args);
    if (!member_of(c, room)) { client_send(c, "ERR 참여 중인 방이 아닙니다"); return; }
    if (!*text) { client_send(c, "ERR 빈 메시지입니다"); return; }
    room_broadcast(room, "MSG %s %s %s", room, c->user, text);
}

static void do_whisper(struct client *c, char *args)
{
    char *to = proto_tok(&args);
    char *text = proto_rest(&args);
    if (!to || !*text) { client_send(c, "ERR 사용법: WHISPER <사용자> <내용>"); return; }
    pthread_mutex_lock(&g_mu);
    struct client *t = find_user_locked(to);
    if (t) {
        client_send(t, "WHISPER %s %s %s", c->user, t->user, text);
        if (t != c) client_send(c, "WHISPER %s %s %s", c->user, t->user, text);
    }
    pthread_mutex_unlock(&g_mu);
    if (!t) client_send(c, "ERR '%s' 사용자는 접속 중이 아닙니다", to);
}

/* 반환: 0 계속, 1 종료 */
static int handle_cmd(struct client *c, char *line)
{
    char *p = line;
    char *cmd = proto_tok(&p);
    if (!cmd) return 0;

    if (!strcmp(cmd, "PING"))  { client_send(c, "PONG"); return 0; }
    if (!strcmp(cmd, "QUIT"))  return 1;

    if (!c->logged) {
        if (!strcmp(cmd, "REGISTER")) do_register(c, p);
        else if (!strcmp(cmd, "LOGIN")) do_login(c, p);
        else client_send(c, "ERR 먼저 로그인하세요");
        return 0;
    }
    if      (!strcmp(cmd, "JOIN"))    do_join(c, p);
    else if (!strcmp(cmd, "LEAVE"))   do_leave(c, p);
    else if (!strcmp(cmd, "ROOMS"))   send_roomlist(c);
    else if (!strcmp(cmd, "USERS")) {
        char *room = proto_tok(&p);
        if (member_of(c, room)) send_userlist(c, room);
        else client_send(c, "ERR 참여 중인 방이 아닙니다");
    }
    else if (!strcmp(cmd, "MSG"))     do_msg(c, p);
    else if (!strcmp(cmd, "WHISPER")) do_whisper(c, p);
    else if (!strcmp(cmd, "FILES")) {
        char *room = proto_tok(&p);
        if (member_of(c, room)) send_filelist(c, room);
        else client_send(c, "ERR 참여 중인 방이 아닙니다");
    }
    else client_send(c, "ERR 알 수 없는 명령: %.20s", cmd);
    return 0;
}

/* ---------- 접속 스레드 ---------- */

static void set_timeouts(int fd, int rcv_sec, int snd_sec)
{
    struct timeval r = { .tv_sec = rcv_sec }, s = { .tv_sec = snd_sec };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof r);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &s, sizeof s);
}

static void *conn_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    struct linereader *lr = malloc(sizeof *lr);
    char line[MAX_LINE + 1];
    if (!lr) { close(fd); return NULL; }
    lr_init(lr, fd);

    set_timeouts(fd, 60, 5);                       /* 로그인 전 / 첫 줄 대기 */
    int r = lr_readline(lr, line, sizeof line);
    if (r != 1) { close(fd); free(lr); return NULL; }

    if (!strncmp(line, "UPLOAD ", 7)) {
        set_timeouts(fd, 30, 30);
        handle_upload(fd, lr, line + 7);
        close(fd); free(lr);
        return NULL;
    }
    if (!strncmp(line, "DOWNLOAD ", 9)) {
        set_timeouts(fd, 30, 30);
        handle_download(fd, lr, line + 9);
        close(fd); free(lr);
        return NULL;
    }

    struct client *c = calloc(1, sizeof *c);
    if (!c) { close(fd); free(lr); return NULL; }
    c->fd = fd;
    pthread_mutex_init(&c->wmu, NULL);

    pthread_mutex_lock(&g_mu);
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (!g_clients[i]) { slot = i; g_clients[i] = c; break; }
    pthread_mutex_unlock(&g_mu);
    if (slot < 0) {
        send_line(fd, "ERR 서버가 가득 찼습니다");
        close(fd); free(c); free(lr);
        return NULL;
    }

    int done = handle_cmd(c, line);
    while (!done) {
        if (c->logged) set_timeouts(fd, 0, 5);    /* 로그인 후에는 무제한 대기 */
        r = lr_readline(lr, line, sizeof line);
        if (r == -2) { client_send(c, "ERR 메시지가 너무 깁니다"); continue; }
        if (r != 1) break;
        done = handle_cmd(c, line);
    }

    if (c->logged) {
        room_leave_all(c);
        logf_("로그아웃: %s", c->user);
    }
    pthread_mutex_lock(&g_mu);
    g_clients[slot] = NULL;
    pthread_mutex_unlock(&g_mu);
    close(fd);
    pthread_mutex_destroy(&c->wmu);
    free(c);
    free(lr);
    return NULL;
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;
    const char *datadir = "./serverdata";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) datadir = argv[++i];
        else { fprintf(stderr, "사용법: %s [-p 포트] [-d 데이터디렉터리]\n", argv[0]); return 2; }
    }
    mkdir(datadir, 0755);

    char path[600];
    snprintf(path, sizeof path, "%s/users.db", datadir);
    int nu = users_load(path);
    if (transfer_init(datadir) < 0) { fprintf(stderr, "데이터 디렉터리를 준비하지 못했습니다: %s\n", datadir); return 1; }

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int lfd = tcp_listen(port);
    if (lfd < 0) { perror("listen"); return 1; }
    logf_("서버 시작: 포트 %d, 데이터 %s, 등록 사용자 %d명", port, datadir, nu);

    while (!g_stop) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, (void *)(intptr_t)fd) != 0) {
            close(fd);
            continue;
        }
        pthread_detach(th);
    }
    logf_("서버 종료");
    close(lfd);
    return 0;
}
