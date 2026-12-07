/* client_core.h - GUI/CLI 클라이언트가 공유하는 네트워크 계층 (GUI 코드와 분리하여 단독 테스트 가능) */
#ifndef CLIENT_CORE_H
#define CLIENT_CORE_H

#include "../common/proto.h"

struct mclient {
    int    fd;
    char   host[128];
    int    port;
    char   user[MAX_USER + 1];
    char   token[40];                 /* LOGIN_OK 로 받은 세션 토큰 (파일 전송에 사용) */
    struct linereader lr;
};

typedef void (*mc_line_cb)(char *line, void *ud);
/* 전송 진행 콜백: 전송한 바이트 / 전체 바이트 (전송 스레드에서 호출됨) */
typedef void (*mc_progress_cb)(long done, long total, void *ud);

int  mc_connect(struct mclient *mc, const char *host, int port);   /* 0 성공, -1 실패 */
int  mc_sendf(struct mclient *mc, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  mc_pump(struct mclient *mc, mc_line_cb cb, void *ud);          /* 1 정상, 0 서버가 연결 종료, -1 오류 */
void mc_close(struct mclient *mc);

/* 파일 업로드. 성공 시 0 과 파일 번호(*id_out), 실패 시 -1 과 err 메시지 */
int  mc_upload(const struct mclient *mc, const char *room, const char *path,
               mc_progress_cb cb, void *ud, long *id_out, char *err, size_t errcap);
/* 파일 다운로드. dest 가 디렉터리면 서버가 알려준 이름으로, 아니면 그 경로로 저장.
 * 저장된 실제 경로를 saved 에 돌려준다. */
int  mc_download(const struct mclient *mc, const char *room, long id, const char *dest,
                 mc_progress_cb cb, void *ud, char *saved, size_t savedcap,
                 char *err, size_t errcap);

#endif
