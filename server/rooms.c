/* rooms.c - 채팅방 소속 관리와 메시지 전달.
 * 락 순서: g_mu -> client.wmu (항상 이 순서) */
#include "server.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

int client_send(struct client *c, const char *fmt, ...)
{
    char buf[MAX_LINE + 128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n > sizeof buf - 2) n = sizeof buf - 2;
    buf[n++] = '\n';
    pthread_mutex_lock(&c->wmu);
    int rc = send_all(c->fd, buf, (size_t)n);
    pthread_mutex_unlock(&c->wmu);
    if (rc < 0) shutdown(c->fd, SHUT_RDWR);     /* 느리거나 죽은 클라이언트 → 세션 종료 유도 */
    return rc;
}

int in_room_locked(struct client *c, const char *room)
{
    for (int i = 0; i < c->nrooms; i++)
        if (!strcmp(c->rooms[i], room)) return 1;
    return 0;
}

struct client *find_user_locked(const char *user)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (g_clients[i] && g_clients[i]->logged && !strcmp(g_clients[i]->user, user))
            return g_clients[i];
    return NULL;
}

struct client *find_token_locked(const char *token)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (g_clients[i] && g_clients[i]->logged && !strcmp(g_clients[i]->token, token))
            return g_clients[i];
    return NULL;
}

void room_broadcast(const char *room, const char *fmt, ...)
{
    char msg[MAX_LINE + 128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = g_clients[i];
        if (c && c->logged && in_room_locked(c, room))
            client_send(c, "%s", msg);
    }
    pthread_mutex_unlock(&g_mu);
}

int room_join(struct client *c, const char *room)
{
    int rc = 0;
    pthread_mutex_lock(&g_mu);
    if (in_room_locked(c, room)) rc = -1;
    else if (c->nrooms >= MAX_JOINED) rc = -2;
    else strcpy(c->rooms[c->nrooms++], room);
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int room_leave(struct client *c, const char *room)
{
    int rc = -1;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < c->nrooms; i++) {
        if (!strcmp(c->rooms[i], room)) {
            memmove(c->rooms[i], c->rooms[i + 1], (size_t)(c->nrooms - i - 1) * sizeof c->rooms[0]);
            c->nrooms--;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return rc;
}

void room_leave_all(struct client *c)
{
    char names[MAX_JOINED][MAX_ROOM + 1];
    int n;
    pthread_mutex_lock(&g_mu);
    n = c->nrooms;
    memcpy(names, c->rooms, sizeof names);
    c->nrooms = 0;
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < n; i++) {
        room_broadcast(names[i], "SYS %s %s 님이 나갔습니다", names[i], c->user);
        push_userlist(names[i]);
    }
}

void send_roomlist(struct client *c)
{
    char names[MAX_CLIENTS * MAX_JOINED][MAX_ROOM + 1];
    int counts[MAX_CLIENTS * MAX_JOINED], n = 0;

    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *o = g_clients[i];
        if (!o || !o->logged) continue;
        for (int j = 0; j < o->nrooms; j++) {
            int k;
            for (k = 0; k < n; k++)
                if (!strcmp(names[k], o->rooms[j])) { counts[k]++; break; }
            if (k == n) { strcpy(names[n], o->rooms[j]); counts[n++] = 1; }
        }
    }
    pthread_mutex_unlock(&g_mu);

    char line[MAX_LINE];
    int len = snprintf(line, sizeof line, "ROOMLIST %d", n);
    for (int k = 0; k < n && len < (int)sizeof line - 64; k++)
        len += snprintf(line + len, sizeof line - (size_t)len, " %s:%d", names[k], counts[k]);
    client_send(c, "%s", line);
}

static int build_userlist(const char *room, char *line, size_t cap)
{
    int len = snprintf(line, cap, "USERLIST %s", room);
    for (int i = 0; i < MAX_CLIENTS && len < (int)cap - 32; i++) {
        struct client *o = g_clients[i];
        if (o && o->logged && in_room_locked(o, room))
            len += snprintf(line + len, cap - (size_t)len, " %s", o->user);
    }
    return len;
}

void send_userlist(struct client *c, const char *room)
{
    char line[MAX_LINE];
    pthread_mutex_lock(&g_mu);
    build_userlist(room, line, sizeof line);
    pthread_mutex_unlock(&g_mu);
    client_send(c, "%s", line);
}

void push_userlist(const char *room)
{
    char line[MAX_LINE];
    pthread_mutex_lock(&g_mu);
    build_userlist(room, line, sizeof line);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *o = g_clients[i];
        if (o && o->logged && in_room_locked(o, room))
            client_send(o, "%s", line);
    }
    pthread_mutex_unlock(&g_mu);
}
