/* users.c - 사용자 등록과 로그인 인증. 비밀번호는 SHA-512 crypt 해시로만 저장한다. */
#define _GNU_SOURCE
#include "server.h"
#include <crypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_USERS 1024

static struct { char user[MAX_USER + 1]; char hash[128]; } g_users[MAX_USERS];
static int g_nusers;
static char g_path[512];
static pthread_mutex_t g_umu = PTHREAD_MUTEX_INITIALIZER;

int users_load(const char *path)
{
    snprintf(g_path, sizeof g_path, "%s", path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;                              /* 처음 실행: 파일 없음 */
    char line[256];
    while (fgets(line, sizeof line, f) && g_nusers < MAX_USERS) {
        line[strcspn(line, "\r\n")] = '\0';
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        if (!valid_user(line) || strlen(colon + 1) >= sizeof g_users[0].hash) continue;
        strcpy(g_users[g_nusers].user, line);
        strcpy(g_users[g_nusers].hash, colon + 1);
        g_nusers++;
    }
    fclose(f);
    return g_nusers;
}

static int find_idx(const char *user)
{
    for (int i = 0; i < g_nusers; i++)
        if (!strcmp(g_users[i].user, user)) return i;
    return -1;
}

int users_register(const char *user, const char *pass)
{
    static const char alphabet[] =
        "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    char raw[16], salt[32] = "$6$", hex[33];
    random_hex(hex, 16);
    for (int i = 0; i < 16; i++)
        raw[i] = alphabet[(unsigned char)hex[i * 2] * 7 % 64];
    memcpy(salt + 3, raw, 16);
    salt[19] = '\0';

    struct crypt_data *cd = calloc(1, sizeof *cd);
    if (!cd) return -2;
    char *h = crypt_r(pass, salt, cd);
    int rc = -2;

    pthread_mutex_lock(&g_umu);
    if (find_idx(user) >= 0) {
        rc = -1;
    } else if (h && g_nusers < MAX_USERS && strlen(h) < sizeof g_users[0].hash) {
        FILE *f = fopen(g_path, "a");
        if (f) {
            fprintf(f, "%s:%s\n", user, h);
            if (fclose(f) == 0) {
                strcpy(g_users[g_nusers].user, user);
                strcpy(g_users[g_nusers].hash, h);
                g_nusers++;
                rc = 0;
            }
        }
    }
    pthread_mutex_unlock(&g_umu);
    free(cd);
    return rc;
}

int users_check(const char *user, const char *pass)
{
    char hash[128] = "";
    pthread_mutex_lock(&g_umu);
    int i = find_idx(user);
    if (i >= 0) strcpy(hash, g_users[i].hash);
    pthread_mutex_unlock(&g_umu);
    if (i < 0) return 0;

    struct crypt_data *cd = calloc(1, sizeof *cd);
    if (!cd) return 0;
    char *h = crypt_r(pass, hash, cd);
    int ok = h && strcmp(h, hash) == 0;
    free(cd);
    return ok;
}
