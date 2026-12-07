/* transfer.c - 파일 전송.
 * FTP 처럼 "제어 연결(채팅)"과 "데이터 연결(파일)"을 분리한다.
 *   UPLOAD   <token> <room> <size> <name>   -> READY -> (size 바이트) -> UPLOADED <id>
 *   DOWNLOAD <token> <room> <id>            -> FILEINFO <size> <name> -> (size 바이트)
 * 파일은 서버에 저장(<datadir>/files/<id>.dat)되어, 업로드 시점에 접속해 있지 않던 사람도 받을 수 있다. */
#define _GNU_SOURCE
#include "server.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_FILES 8192

struct fileent {
    long id;
    long size;
    char room[MAX_ROOM + 1];
    char uploader[MAX_USER + 1];
    char name[MAX_FNAME + 1];
};

static struct fileent g_files[MAX_FILES];
static int  g_nfiles;
static long g_next_id = 1;
static char g_dir[512];           /* <datadir>/files */
static char g_index[600];         /* <datadir>/files/index.tsv */
static pthread_mutex_t g_fmu = PTHREAD_MUTEX_INITIALIZER;

int transfer_init(const char *datadir)
{
    snprintf(g_dir, sizeof g_dir, "%s/files", datadir);
    snprintf(g_index, sizeof g_index, "%s/index.tsv", g_dir);
    if (mkdir(g_dir, 0755) < 0 && errno != EEXIST) return -1;

    FILE *f = fopen(g_index, "r");
    if (!f) return 0;
    char line[512];
    while (fgets(line, sizeof line, f) && g_nfiles < MAX_FILES) {
        struct fileent e;
        char room[64], up[64], name[MAX_FNAME + 1];
        if (sscanf(line, "%ld\t%63[^\t]\t%ld\t%63[^\t]\t%100[^\n]", &e.id, room, &e.size, up, name) != 5)
            continue;
        if (!valid_room(room) || !valid_user(up)) continue;
        strcpy(e.room, room);
        strcpy(e.uploader, up);
        strcpy(e.name, name);
        g_files[g_nfiles++] = e;
        if (e.id >= g_next_id) g_next_id = e.id + 1;
    }
    fclose(f);
    return 0;
}

static void blob_path(char *out, size_t cap, long id)
{
    snprintf(out, cap, "%s/%ld.dat", g_dir, id);
}

void send_filelist(struct client *c, const char *room)
{
    struct fileent *snap = malloc(sizeof *snap * MAX_FILES);
    int n = 0;
    if (!snap) return;
    pthread_mutex_lock(&g_fmu);
    for (int i = 0; i < g_nfiles; i++)
        if (!strcmp(g_files[i].room, room)) snap[n++] = g_files[i];
    pthread_mutex_unlock(&g_fmu);
    for (int i = 0; i < n; i++)
        client_send(c, "FILE %s %ld %ld %s %s", room, snap[i].id, snap[i].size,
                    snap[i].uploader, snap[i].name);
    client_send(c, "FILES_END %s", room);
    free(snap);
}

/* 토큰으로 세션을 찾아 사용자명을 복사하고, 그 사용자가 방에 있는지 확인 */
static int authorize(const char *token, const char *room, char *user_out)
{
    int ok = 0;
    if (!token || !room || !valid_room(room)) return 0;
    pthread_mutex_lock(&g_mu);
    struct client *c = find_token_locked(token);
    if (c && in_room_locked(c, room)) {
        strcpy(user_out, c->user);
        ok = 1;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

void handle_upload(int fd, struct linereader *lr, char *args)
{
    char *token = proto_tok(&args), *room = proto_tok(&args), *sz = proto_tok(&args);
    char *rawname = proto_rest(&args);
    char user[MAX_USER + 1];

    if (!sz || !*rawname) { send_line(fd, "ERR 사용법: UPLOAD <토큰> <방> <크기> <이름>"); return; }
    if (!authorize(token, room, user)) { send_line(fd, "ERR 인증 실패 또는 참여 중인 방이 아닙니다"); return; }
    char *end;
    long size = strtol(sz, &end, 10);
    if (*end || size <= 0) { send_line(fd, "ERR 파일 크기가 올바르지 않습니다"); return; }
    if (size > MAX_FILE_SIZE) { send_line(fd, "ERR 파일이 너무 큽니다 (최대 %ld MB)", MAX_FILE_SIZE >> 20); return; }

    pthread_mutex_lock(&g_fmu);
    int full = g_nfiles >= MAX_FILES;
    pthread_mutex_unlock(&g_fmu);
    if (full) { send_line(fd, "ERR 서버에 저장 가능한 파일 수를 초과했습니다"); return; }

    char name[MAX_FNAME + 1], tmp[640], rnd[17];
    sanitize_fname(name, rawname, sizeof name);
    random_hex(rnd, 8);
    snprintf(tmp, sizeof tmp, "%s/tmp_%s", g_dir, rnd);
    int out = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) { send_line(fd, "ERR 서버 저장소 오류"); return; }

    send_line(fd, "READY");
    char *buf = malloc(XFER_CHUNK);
    long got = 0;
    int ok = buf != NULL;
    while (ok && got < size) {
        size_t want = (size - got) < XFER_CHUNK ? (size_t)(size - got) : XFER_CHUNK;
        ssize_t n = lr_bytes(lr, buf, want);
        if (n <= 0) { ok = 0; break; }
        if (write(out, buf, (size_t)n) != n) { ok = 0; break; }
        got += n;
    }
    free(buf);
    if (close(out) < 0) ok = 0;
    if (!ok) {
        unlink(tmp);
        send_line(fd, "ERR 전송이 중단되었습니다 (%ld/%ld 바이트)", got, size);
        return;
    }

    pthread_mutex_lock(&g_fmu);
    long id = g_next_id++;
    char dst[640];
    blob_path(dst, sizeof dst, id);
    int rc = rename(tmp, dst);
    if (rc == 0) {
        struct fileent *e = &g_files[g_nfiles++];
        e->id = id; e->size = size;
        strcpy(e->room, room); strcpy(e->uploader, user); strcpy(e->name, name);
        FILE *f = fopen(g_index, "a");
        if (f) { fprintf(f, "%ld\t%s\t%ld\t%s\t%s\n", id, room, size, user, name); fclose(f); }
    }
    pthread_mutex_unlock(&g_fmu);
    if (rc != 0) { unlink(tmp); send_line(fd, "ERR 서버 저장소 오류"); return; }

    send_line(fd, "UPLOADED %ld", id);
    room_broadcast(room, "NEWFILE %s %ld %ld %s %s", room, id, size, user, name);
    fprintf(stderr, "파일 업로드: #%ld %s (%ld바이트) %s -> %s\n", id, name, size, user, room);
}

void handle_download(int fd, struct linereader *lr, char *args)
{
    (void)lr;
    char *token = proto_tok(&args), *room = proto_tok(&args), *ids = proto_tok(&args);
    char user[MAX_USER + 1];
    if (!ids) { send_line(fd, "ERR 사용법: DOWNLOAD <토큰> <방> <번호>"); return; }
    if (!authorize(token, room, user)) { send_line(fd, "ERR 인증 실패 또는 참여 중인 방이 아닙니다"); return; }
    char *end;
    long id = strtol(ids, &end, 10);

    struct fileent e;
    int found = 0;
    pthread_mutex_lock(&g_fmu);
    for (int i = 0; !*end && i < g_nfiles; i++)
        if (g_files[i].id == id && !strcmp(g_files[i].room, room)) { e = g_files[i]; found = 1; break; }
    pthread_mutex_unlock(&g_fmu);
    if (!found) { send_line(fd, "ERR 그런 파일이 없습니다"); return; }

    char path[640];
    blob_path(path, sizeof path, e.id);
    int in = open(path, O_RDONLY);
    if (in < 0) { send_line(fd, "ERR 서버 저장소 오류"); return; }

    send_line(fd, "FILEINFO %ld %s", e.size, e.name);
    char *buf = malloc(XFER_CHUNK);
    long sent = 0;
    while (buf && sent < e.size) {
        ssize_t n = read(in, buf, XFER_CHUNK);
        if (n <= 0 || send_all(fd, buf, (size_t)n) < 0) break;
        sent += n;
    }
    free(buf);
    close(in);
    if (sent == e.size)
        fprintf(stderr, "파일 다운로드: #%ld %s -> %s\n", e.id, e.name, user);
}
