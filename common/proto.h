/* proto.h - 서버/클라이언트 공통: 프로토콜 상수, 줄 단위 버퍼 리더, 소켓 유틸 */
#ifndef PROTO_H
#define PROTO_H

#include <stddef.h>
#include <sys/types.h>

#define DEFAULT_PORT   9090
#define MAX_LINE       2048              /* 제어 메시지 한 줄 최대 길이 */
#define MAX_USER       15
#define MAX_ROOM       31
#define MAX_FNAME      100
#define MAX_FILE_SIZE  (100L * 1024 * 1024)   /* 파일 1개 최대 100MB */
#define XFER_CHUNK     65536

/* 줄(\n) 단위로 읽고, 줄 뒤에 이어지는 바이너리 데이터도 같은 버퍼로 읽는 리더 */
struct linereader {
    int    fd;
    char   buf[8192];
    size_t start, end;
    int    discard;                      /* 너무 긴 줄을 버리는 중 */
};

void    lr_init(struct linereader *r, int fd);
int     lr_fill(struct linereader *r);   /* read() 1회: >0 바이트, 0 EOF, -1 오류, -2 EAGAIN */
int     lr_getline(struct linereader *r, char *out, size_t cap);
                                         /* 1 줄 얻음, 0 아직 없음, -1 너무 긴 줄(버림) */
int     lr_readline(struct linereader *r, char *out, size_t cap);
                                         /* 블로킹: 1 성공, 0 EOF, -1 오류, -2 너무 긴 줄 */
ssize_t lr_bytes(struct linereader *r, void *dst, size_t n);
                                         /* 최대 n 바이트: >0, 0 EOF, -1 오류 */

int  send_all(int fd, const void *buf, size_t n);
int  send_line(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

int  tcp_listen(int port);
int  tcp_connect(const char *host, int port, int timeout_ms);

/* 토큰 분리 도우미: proto_tok 은 공백 기준 다음 토큰, proto_rest 는 남은 전체 */
char *proto_tok(char **p);
char *proto_rest(char **p);

int  valid_user(const char *s);
int  valid_room(const char *s);
int  valid_pass(const char *s);
void sanitize_fname(char *dst, const char *src, size_t cap);
void random_hex(char *dst, size_t nbytes);   /* nbytes*2 글자 + NUL */

#endif
