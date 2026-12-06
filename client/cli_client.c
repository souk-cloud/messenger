/* cli_client.c - 텍스트 클라이언트. GUI 없이 서버/프로토콜을 시험하고, 자동 테스트에 쓴다.
 *   ./cli_client <호스트> <포트> <아이디> <비밀번호> [register]
 * 입력: 그냥 입력하면 현재 방에 전송, /join /leave /room /rooms /users /w /files /up /down /quit */
#define _GNU_SOURCE
#include "client_core.h"
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct mclient mc;
static char cur_room[MAX_ROOM + 1] = "lobby";
static int  logged, ready, login_failed, got_pong, join_state;
static char join_want[MAX_ROOM + 1];

static void on_line(char *line, void *ud)
{
    (void)ud;
    char *p = line;
    char *t = proto_tok(&p);
    if (!t) return;
    if (!strcmp(t, "LOGIN_OK")) {
        snprintf(mc.token, sizeof mc.token, "%s", proto_rest(&p));
        logged = 1;
        printf("* 로그인 성공\n");
    } else if (!strcmp(t, "REGISTER_OK")) {
        printf("* 가입 완료\n");
    } else if (!strcmp(t, "ERR")) {
        printf("! %s\n", p);
        if (!logged) login_failed = 1;
        join_state = 2;
    } else if (!strcmp(t, "JOINED")) {
        snprintf(cur_room, sizeof cur_room, "%s", proto_rest(&p));
        if (!strcmp(cur_room, join_want)) join_state = 1;
        if (logged) ready = 1;                    /* 로그인 직후 lobby 입장까지 끝나면 입력 허용 */
        printf("* [%s] 방에 입장 (현재 방)\n", cur_room);
    } else if (!strcmp(t, "LEFT")) {
        printf("* [%s] 방에서 나감\n", proto_rest(&p));
    } else if (!strcmp(t, "MSG")) {
        char *room = proto_tok(&p), *from = proto_tok(&p);
        printf("[%s] %s: %s\n", room, from, proto_rest(&p));
    } else if (!strcmp(t, "WHISPER")) {
        char *from = proto_tok(&p), *to = proto_tok(&p);
        printf("(귓속말 %s -> %s) %s\n", from, to, proto_rest(&p));
    } else if (!strcmp(t, "SYS")) {
        char *room = proto_tok(&p);
        printf("* [%s] %s\n", room, proto_rest(&p));
    } else if (!strcmp(t, "ROOMLIST")) {
        printf("* 방 목록:%s\n", p);
    } else if (!strcmp(t, "USERLIST")) {
        char *room = proto_tok(&p);
        printf("* [%s] 참여자:%s\n", room, p);
    } else if (!strcmp(t, "FILE") || !strcmp(t, "NEWFILE")) {
        char *room = proto_tok(&p), *id = proto_tok(&p), *sz = proto_tok(&p), *up = proto_tok(&p);
        printf("* %s [%s] #%s %s (%s바이트, 올린이 %s)\n", t, room, id, proto_rest(&p), sz, up);
    } else if (!strcmp(t, "PONG")) {
        got_pong = 1;
    } else if (!strcmp(t, "FILES_END")) {
        /* 표시 불필요 */
    } else {
        printf("? %s\n", line);
    }
    fflush(stdout);
}

static void progress(long done, long total, void *ud)
{
    (void)ud;
    if (done == total) { printf("* 전송 완료 %ld/%ld\n", done, total); fflush(stdout); }
}

static int do_input(char *line)
{
    line[strcspn(line, "\r\n")] = '\0';
    if (!*line) return 0;
    if (line[0] != '/') { mc_sendf(&mc, "MSG %s %s", cur_room, line); return 0; }

    char *p = line + 1, *cmd = proto_tok(&p);
    if (!cmd) return 0;
    if (!strcmp(cmd, "quit")) return 1;
    else if (!strcmp(cmd, "join")) {
        /* 입장 응답이 올 때까지 기다려, 바로 다음 명령(/up 등)이 새 방 기준으로 동작하게 한다 */
        join_state = 0;
        snprintf(join_want, sizeof join_want, "%s", proto_rest(&p));
        mc_sendf(&mc, "JOIN %s", join_want);
        for (int i = 0; i < 20 && !join_state; i++) {
            struct pollfd pf = { .fd = mc.fd, .events = POLLIN };
            if (poll(&pf, 1, 100) > 0 && mc_pump(&mc, on_line, NULL) <= 0) break;
        }
    }
    else if (!strcmp(cmd, "leave")) mc_sendf(&mc, "LEAVE %s", proto_rest(&p));
    else if (!strcmp(cmd, "room"))  snprintf(cur_room, sizeof cur_room, "%s", proto_rest(&p));
    else if (!strcmp(cmd, "rooms")) mc_sendf(&mc, "ROOMS");
    else if (!strcmp(cmd, "users")) mc_sendf(&mc, "USERS %s", cur_room);
    else if (!strcmp(cmd, "files")) mc_sendf(&mc, "FILES %s", cur_room);
    else if (!strcmp(cmd, "w")) {
        char *to = proto_tok(&p);
        mc_sendf(&mc, "WHISPER %s %s", to ? to : "", proto_rest(&p));
    } else if (!strcmp(cmd, "up")) {
        char err[256] = ""; long id = 0;
        if (mc_upload(&mc, cur_room, proto_rest(&p), progress, NULL, &id, err, sizeof err) < 0)
            printf("! 업로드 실패: %s\n", err);
        else printf("* 업로드 성공 #%ld\n", id);
    } else if (!strcmp(cmd, "down")) {
        char *ids = proto_tok(&p), *dest = proto_rest(&p);
        char err[256] = "", saved[1024] = "";
        if (!ids) { printf("! 사용법: /down <번호> [저장경로]\n"); return 0; }
        if (mc_download(&mc, cur_room, atol(ids), *dest ? dest : ".", progress, NULL,
                        saved, sizeof saved, err, sizeof err) < 0)
            printf("! 다운로드 실패: %s\n", err);
        else printf("* 저장됨: %s\n", saved);
    } else printf("! 알 수 없는 명령: /%s\n", cmd);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "사용법: %s <호스트> <포트> <아이디> <비밀번호> [register]\n", argv[0]);
        return 2;
    }
    if (mc_connect(&mc, argv[1], atoi(argv[2])) < 0) { fprintf(stderr, "서버에 연결할 수 없습니다\n"); return 1; }
    snprintf(mc.user, sizeof mc.user, "%s", argv[3]);
    if (argc > 5 && !strcmp(argv[5], "register"))
        mc_sendf(&mc, "REGISTER %s %s", argv[3], argv[4]);
    mc_sendf(&mc, "LOGIN %s %s", argv[3], argv[4]);

    int in_open = 1, quitting = 0;
    for (;;) {
        /* 로그인이 끝나기 전에는 키보드 입력을 받지 않는다 (파이프 입력 시 경쟁 상태 방지) */
        int want_in = in_open && ready && !quitting;
        struct pollfd pf[2] = { { .fd = mc.fd, .events = POLLIN },
                                { .fd = want_in ? 0 : -1, .events = POLLIN } };
        if (poll(pf, 2, quitting ? 2000 : -1) < 0) continue;
        if (quitting && !(pf[0].revents & (POLLIN | POLLHUP))) break;   /* 응답 대기 시간 초과 */
        if (pf[0].revents & (POLLIN | POLLHUP)) {
            int r = mc_pump(&mc, on_line, NULL);
            if (r <= 0) { printf("* 서버와 연결이 끊어졌습니다\n"); break; }
            if (login_failed) break;
            if (quitting && got_pong) break;
        }
        if (want_in && (pf[1].revents & (POLLIN | POLLHUP))) {
            char line[MAX_LINE];
            if (!fgets(line, sizeof line, stdin) || do_input(line)) {
                /* 입력 끝/종료 명령: PING 의 PONG 이 오면 앞선 응답을 모두 받은 것이다 */
                in_open = 0;
                quitting = 1;
                mc_sendf(&mc, "PING");
            }
        }
    }
    mc_sendf(&mc, "QUIT");
    mc_close(&mc);
    return 0;
}
