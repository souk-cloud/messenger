/* server.h - 서버 내부 공유 선언 */
#ifndef SERVER_H
#define SERVER_H

#include <pthread.h>
#include "../common/proto.h"

#define MAX_CLIENTS   256
#define MAX_JOINED    8          /* 한 사용자가 동시에 들어갈 수 있는 방 수 */
#define LOBBY         "lobby"

struct client {
    int             fd;
    pthread_mutex_t wmu;                      /* 소켓 쓰기 직렬화 */
    int             logged;
    char            user[MAX_USER + 1];
    char            token[33];                /* 파일 전송용 세션 토큰 */
    char            rooms[MAX_JOINED][MAX_ROOM + 1];
    int             nrooms;
};

extern pthread_mutex_t g_mu;                  /* clients[] 및 방 소속 정보 보호 */
extern struct client  *g_clients[MAX_CLIENTS];

/* ---- users.c : 사용자 등록/인증 (파일 저장, crypt 해시) ---- */
int  users_load(const char *path);
int  users_register(const char *user, const char *pass);   /* 0 성공, -1 중복, -2 I/O 오류 */
int  users_check(const char *user, const char *pass);      /* 1 일치 */

/* ---- rooms.c : 채팅방 / 메시지 전달 ---- */
int  client_send(struct client *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  in_room_locked(struct client *c, const char *room);
void room_broadcast(const char *room, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  room_join(struct client *c, const char *room);        /* 0 성공, -1 이미 참여, -2 한도 초과 */
int  room_leave(struct client *c, const char *room);       /* 0 성공, -1 참여 중 아님 */
void room_leave_all(struct client *c);
void send_roomlist(struct client *c);
void send_userlist(struct client *c, const char *room);
void push_userlist(const char *room);                      /* 방 전원에게 최신 목록 전송 */
struct client *find_user_locked(const char *user);
struct client *find_token_locked(const char *token);

/* ---- transfer.c : 파일 전송 (FTP 의 제어/데이터 연결 분리 방식 참고) ---- */
int  transfer_init(const char *datadir);
void send_filelist(struct client *c, const char *room);
void handle_upload(int fd, struct linereader *lr, char *args);
void handle_download(int fd, struct linereader *lr, char *args);

#endif
