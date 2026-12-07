/* gui_client.c - GTK3 메신저 클라이언트.
 * 네트워크는 client_core 를 그대로 사용하고, 소켓은 GLib 메인 루프(g_io_add_watch)에 붙여
 * UI 가 멈추지 않게 한다. 파일 전송은 별도 스레드에서 전용 데이터 연결로 수행한다.
 * 빌드: sudo apt install libgtk-3-dev && make gui */
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "client_core.h"

typedef struct {
    struct mclient mc;
    guint          watch_id;
    GIOChannel    *chan;
    int            logged, drop, registering;
    char           pass[64];

    GtkWidget *login_win, *host_e, *port_e, *user_e, *pass_e, *login_status;
    GtkWidget *win, *msg_e, *chat_view, *status_lbl, *room_e, *room_title;
    GtkListStore *rooms_st, *users_st, *files_st;
    GtkTextBuffer *empty_buf;
    GHashTable    *bufs;                 /* 참여 중인 방 이름 -> GtkTextBuffer */
    char           cur[MAX_ROOM + 1];    /* 현재 보고 있는 방 */
} App;

static App app;

enum { RC_NAME, RC_COUNT, RC_MARK };
enum { FC_ID, FC_NAME, FC_SIZE, FC_UP };

/* ------------------------------------------------------------------ 유틸 */

static char *human_size(long n)
{
    if (n < 1024) return g_strdup_printf("%ld B", n);
    if (n < 1024L * 1024) return g_strdup_printf("%.1f KB", n / 1024.0);
    return g_strdup_printf("%.1f MB", n / (1024.0 * 1024.0));
}

static void set_status(const char *text)
{
    if (app.status_lbl) gtk_label_set_text(GTK_LABEL(app.status_lbl), text);
}

static void show_error(GtkWidget *parent, const char *msg)
{
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(parent), GTK_DIALOG_MODAL,
                                          GTK_MESSAGE_ERROR, GTK_BUTTONS_OK, "%s", msg);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

static GtkTextBuffer *new_chat_buffer(void)
{
    GtkTextBuffer *b = gtk_text_buffer_new(NULL);
    gtk_text_buffer_create_tag(b, "sys", "foreground", "#888888", "style", PANGO_STYLE_ITALIC, NULL);
    gtk_text_buffer_create_tag(b, "me", "foreground", "#1a5fb4", "weight", PANGO_WEIGHT_BOLD, NULL);
    gtk_text_buffer_create_tag(b, "whisper", "foreground", "#9141ac", NULL);
    gtk_text_buffer_create_tag(b, "file", "foreground", "#26a269", NULL);
    return b;
}

static void append_chat(const char *room, const char *text, const char *tag)
{
    GtkTextBuffer *b = g_hash_table_lookup(app.bufs, room);
    if (!b) return;
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(b, &end);
    if (tag) gtk_text_buffer_insert_with_tags_by_name(b, &end, text, -1, tag, NULL);
    else     gtk_text_buffer_insert(b, &end, text, -1);
    gtk_text_buffer_get_end_iter(b, &end);
    gtk_text_buffer_insert(b, &end, "\n", -1);
    if (!strcmp(room, app.cur)) {
        gtk_text_buffer_get_end_iter(b, &end);
        gtk_text_buffer_place_cursor(b, &end);
        gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(app.chat_view), gtk_text_buffer_get_insert(b));
    }
}

static char *now_hhmm(void)
{
    GDateTime *t = g_date_time_new_now_local();
    char *s = g_date_time_format(t, "%H:%M");
    g_date_time_unref(t);
    return s;
}

static int files_has(gint64 id)
{
    GtkTreeIter it;
    GtkTreeModel *m = GTK_TREE_MODEL(app.files_st);
    gboolean ok = gtk_tree_model_get_iter_first(m, &it);
    while (ok) {
        gint64 v;
        gtk_tree_model_get(m, &it, FC_ID, &v, -1);
        if (v == id) return 1;
        ok = gtk_tree_model_iter_next(m, &it);
    }
    return 0;
}

static void add_file_row(gint64 id, long size, const char *up, const char *name)
{
    if (files_has(id)) return;
    char *sz = human_size(size);
    GtkTreeIter it;
    gtk_list_store_append(app.files_st, &it);
    gtk_list_store_set(app.files_st, &it, FC_ID, id, FC_NAME, name, FC_SIZE, sz, FC_UP, up, -1);
    g_free(sz);
}

/* ------------------------------------------------------------------ 방 전환 */

static void switch_room(const char *room)
{
    GtkTextBuffer *b = g_hash_table_lookup(app.bufs, room);
    if (!b) return;
    snprintf(app.cur, sizeof app.cur, "%s", room);
    gtk_text_view_set_buffer(GTK_TEXT_VIEW(app.chat_view), b);
    char *title = g_strdup_printf("# %s", room);
    gtk_label_set_text(GTK_LABEL(app.room_title), title);
    g_free(title);
    gtk_list_store_clear(app.users_st);
    gtk_list_store_clear(app.files_st);
    mc_sendf(&app.mc, "USERS %s", room);
    mc_sendf(&app.mc, "FILES %s", room);
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(b, &end);
    gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(app.chat_view), &end, 0.0, FALSE, 0, 0);
}

static void clear_session_ui(void)
{
    app.cur[0] = '\0';
    g_hash_table_remove_all(app.bufs);
    gtk_list_store_clear(app.rooms_st);
    gtk_list_store_clear(app.users_st);
    gtk_list_store_clear(app.files_st);
    gtk_text_view_set_buffer(GTK_TEXT_VIEW(app.chat_view), app.empty_buf);
    gtk_label_set_text(GTK_LABEL(app.room_title), "방을 선택하세요");
}

/* ------------------------------------------------------------------ 연결 종료 */

static void drop_connection(const char *why)
{
    if (app.watch_id) { g_source_remove(app.watch_id); app.watch_id = 0; }
    if (app.chan) { g_io_channel_unref(app.chan); app.chan = NULL; }
    mc_close(&app.mc);
    int was_logged = app.logged;
    app.logged = 0;
    memset(app.pass, 0, sizeof app.pass);
    if (app.win) { gtk_widget_hide(app.win); clear_session_ui(); }
    gtk_label_set_text(GTK_LABEL(app.login_status), why);
    gtk_widget_show_all(app.login_win);
    if (was_logged) show_error(app.login_win, why);
}

/* ------------------------------------------------------------------ 서버 메시지 처리 */

static void build_main_window(void);

static void on_line(char *line, void *ud)
{
    (void)ud;
    char *p = line;
    char *t = proto_tok(&p);
    if (!t) return;

    if (!strcmp(t, "REGISTER_OK")) {
        gtk_label_set_text(GTK_LABEL(app.login_status), "가입 완료. 로그인합니다...");
        mc_sendf(&app.mc, "LOGIN %s %s", app.mc.user, app.pass);
    } else if (!strcmp(t, "LOGIN_OK")) {
        snprintf(app.mc.token, sizeof app.mc.token, "%s", proto_rest(&p));
        app.logged = 1;
        memset(app.pass, 0, sizeof app.pass);
        build_main_window();
        char *title = g_strdup_printf("메신저 - %s", app.mc.user);
        gtk_window_set_title(GTK_WINDOW(app.win), title);
        g_free(title);
        gtk_widget_hide(app.login_win);
        gtk_widget_show_all(app.win);
        set_status("서버에 연결되었습니다");
    } else if (!strcmp(t, "ERR")) {
        if (!app.logged) {
            gtk_label_set_text(GTK_LABEL(app.login_status), p);
            app.drop = 1;                       /* 로그인 단계 오류: 연결 정리 */
        } else if (app.cur[0]) {
            char *m = g_strdup_printf("오류: %s", p);
            append_chat(app.cur, m, "sys");
            g_free(m);
        }
    } else if (!strcmp(t, "JOINED")) {
        char *room = proto_rest(&p);
        if (!g_hash_table_contains(app.bufs, room))
            g_hash_table_insert(app.bufs, g_strdup(room), new_chat_buffer());
        append_chat(room, "방에 입장했습니다", "sys");
        switch_room(room);
        mc_sendf(&app.mc, "ROOMS");
    } else if (!strcmp(t, "LEFT")) {
        char *room = proto_rest(&p);
        g_hash_table_remove(app.bufs, room);
        if (!strcmp(room, app.cur)) {
            app.cur[0] = '\0';
            GHashTableIter it;
            gpointer k, v;
            g_hash_table_iter_init(&it, app.bufs);
            if (g_hash_table_iter_next(&it, &k, &v)) {
                char *next = g_strdup(k);
                switch_room(next);
                g_free(next);
            } else {
                gtk_text_view_set_buffer(GTK_TEXT_VIEW(app.chat_view), app.empty_buf);
                gtk_label_set_text(GTK_LABEL(app.room_title), "방을 선택하세요");
                gtk_list_store_clear(app.users_st);
                gtk_list_store_clear(app.files_st);
            }
        }
        mc_sendf(&app.mc, "ROOMS");
    } else if (!strcmp(t, "SYS")) {
        char *room = proto_tok(&p);
        if (room) append_chat(room, proto_rest(&p), "sys");
    } else if (!strcmp(t, "MSG")) {
        char *room = proto_tok(&p), *from = proto_tok(&p), *text = proto_rest(&p);
        if (!room || !from) return;
        char *hm = now_hhmm();
        char *m = g_strdup_printf("[%s] %s: %s", hm, from, text);
        append_chat(room, m, !strcmp(from, app.mc.user) ? "me" : NULL);
        g_free(m);
        g_free(hm);
    } else if (!strcmp(t, "WHISPER")) {
        char *from = proto_tok(&p), *to = proto_tok(&p), *text = proto_rest(&p);
        if (!from || !to || !app.cur[0]) return;
        char *m = g_strdup_printf("(귓속말) %s → %s: %s", from, to, text);
        append_chat(app.cur, m, "whisper");
        g_free(m);
    } else if (!strcmp(t, "ROOMLIST")) {
        proto_tok(&p);                           /* 개수는 건너뜀 */
        gtk_list_store_clear(app.rooms_st);
        char *tok;
        while ((tok = proto_tok(&p)) != NULL) {
            char *colon = strrchr(tok, ':');
            if (!colon) continue;
            *colon = '\0';
            GtkTreeIter it;
            gtk_list_store_append(app.rooms_st, &it);
            gtk_list_store_set(app.rooms_st, &it, RC_NAME, tok, RC_COUNT, atoi(colon + 1),
                               RC_MARK, g_hash_table_contains(app.bufs, tok) ? "●" : "", -1);
        }
    } else if (!strcmp(t, "USERLIST")) {
        char *room = proto_tok(&p);
        if (!room || strcmp(room, app.cur)) return;
        gtk_list_store_clear(app.users_st);
        char *u;
        while ((u = proto_tok(&p)) != NULL) {
            GtkTreeIter it;
            gtk_list_store_append(app.users_st, &it);
            gtk_list_store_set(app.users_st, &it, 0, u, -1);
        }
    } else if (!strcmp(t, "FILE") || !strcmp(t, "NEWFILE")) {
        char *room = proto_tok(&p), *ids = proto_tok(&p), *szs = proto_tok(&p), *up = proto_tok(&p);
        char *name = proto_rest(&p);
        if (!room || !ids || !szs || !up) return;
        if (!strcmp(t, "NEWFILE")) {
            char *m = g_strdup_printf("%s 님이 파일을 공유했습니다: %s", up, name);
            append_chat(room, m, "file");
            g_free(m);
        }
        if (!strcmp(room, app.cur)) add_file_row(atoll(ids), atol(szs), up, name);
    }
}

static gboolean on_socket(GIOChannel *src, GIOCondition cond, gpointer ud)
{
    (void)src; (void)ud;
    int r = mc_pump(&app.mc, on_line, NULL);
    if (r <= 0 || (cond & (G_IO_ERR | G_IO_NVAL)) || app.drop) {
        const char *why = app.drop ? gtk_label_get_text(GTK_LABEL(app.login_status))
                                   : "서버와 연결이 끊어졌습니다";
        char *copy = g_strdup(why);
        app.watch_id = 0;                        /* FALSE 반환으로 소스가 제거되므로 id 를 지움 */
        app.drop = 0;
        drop_connection(copy);
        g_free(copy);
        return FALSE;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ 로그인 창 */

static void do_login(int registering)
{
    const char *host = gtk_entry_get_text(GTK_ENTRY(app.host_e));
    int port = atoi(gtk_entry_get_text(GTK_ENTRY(app.port_e)));
    const char *user = gtk_entry_get_text(GTK_ENTRY(app.user_e));
    const char *pass = gtk_entry_get_text(GTK_ENTRY(app.pass_e));

    if (!valid_user(user)) { gtk_label_set_text(GTK_LABEL(app.login_status), "아이디: 영문/숫자/_ 2~15자"); return; }
    if (!valid_pass(pass)) { gtk_label_set_text(GTK_LABEL(app.login_status), "비밀번호: 공백 없이 4~32자"); return; }
    if (app.watch_id) return;                    /* 이미 연결 시도 중 */

    gtk_label_set_text(GTK_LABEL(app.login_status), "서버에 연결하는 중...");
    while (gtk_events_pending()) gtk_main_iteration();
    if (mc_connect(&app.mc, host, port > 0 ? port : DEFAULT_PORT) < 0) {
        gtk_label_set_text(GTK_LABEL(app.login_status), "서버에 연결할 수 없습니다");
        return;
    }
    snprintf(app.mc.user, sizeof app.mc.user, "%s", user);
    snprintf(app.pass, sizeof app.pass, "%s", pass);
    app.registering = registering;
    app.chan = g_io_channel_unix_new(app.mc.fd);
    app.watch_id = g_io_add_watch(app.chan, G_IO_IN | G_IO_HUP | G_IO_ERR | G_IO_NVAL, on_socket, NULL);
    mc_sendf(&app.mc, registering ? "REGISTER %s %s" : "LOGIN %s %s", user, pass);
}

static void on_login_clicked(GtkWidget *w, gpointer ud) { (void)w; (void)ud; do_login(0); }
static void on_register_clicked(GtkWidget *w, gpointer ud) { (void)w; (void)ud; do_login(1); }

static void build_login_window(void)
{
    app.login_win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.login_win), "메신저 로그인");
    gtk_window_set_default_size(GTK_WINDOW(app.login_win), 340, 260);
    gtk_container_set_border_width(GTK_CONTAINER(app.login_win), 14);
    g_signal_connect(app.login_win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    gtk_container_add(GTK_CONTAINER(app.login_win), grid);

    const char *labels[] = { "서버", "포트", "아이디", "비밀번호" };
    GtkWidget **entries[] = { &app.host_e, &app.port_e, &app.user_e, &app.pass_e };
    for (int i = 0; i < 4; i++) {
        gtk_grid_attach(GTK_GRID(grid), gtk_label_new(labels[i]), 0, i, 1, 1);
        *entries[i] = gtk_entry_new();
        gtk_widget_set_hexpand(*entries[i], TRUE);
        gtk_grid_attach(GTK_GRID(grid), *entries[i], 1, i, 2, 1);
        g_signal_connect(*entries[i], "activate", G_CALLBACK(on_login_clicked), NULL);
    }
    gtk_entry_set_text(GTK_ENTRY(app.host_e), "127.0.0.1");
    gtk_entry_set_text(GTK_ENTRY(app.port_e), "9090");
    gtk_entry_set_visibility(GTK_ENTRY(app.pass_e), FALSE);

    GtkWidget *b1 = gtk_button_new_with_label("로그인");
    GtkWidget *b2 = gtk_button_new_with_label("회원가입");
    g_signal_connect(b1, "clicked", G_CALLBACK(on_login_clicked), NULL);
    g_signal_connect(b2, "clicked", G_CALLBACK(on_register_clicked), NULL);
    gtk_grid_attach(GTK_GRID(grid), b1, 1, 4, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), b2, 2, 4, 1, 1);

    app.login_status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(app.login_status), TRUE);
    gtk_grid_attach(GTK_GRID(grid), app.login_status, 0, 5, 3, 1);
}

/* ------------------------------------------------------------------ 메인 창: 채팅 */

static void send_text(void)
{
    const char *raw = gtk_entry_get_text(GTK_ENTRY(app.msg_e));
    char *text = g_strstrip(g_strdup(raw));
    if (*text) {
        if (!strncmp(text, "/w ", 3)) {
            mc_sendf(&app.mc, "WHISPER %s", text + 3);
        } else if (!strncmp(text, "/join ", 6)) {
            mc_sendf(&app.mc, "JOIN %s", text + 6);
        } else if (!app.cur[0]) {
            set_status("먼저 방에 입장하세요");
        } else {
            mc_sendf(&app.mc, "MSG %s %s", app.cur, text);
        }
    }
    g_free(text);
    gtk_entry_set_text(GTK_ENTRY(app.msg_e), "");
}

static void on_send(GtkWidget *w, gpointer ud) { (void)w; (void)ud; send_text(); }

static void on_join_room(GtkWidget *w, gpointer ud)
{
    (void)w; (void)ud;
    const char *name = gtk_entry_get_text(GTK_ENTRY(app.room_e));
    if (!valid_room(name)) { set_status("방 이름: 영문/숫자/_/- 1~31자"); return; }
    if (g_hash_table_contains(app.bufs, name)) switch_room(name);
    else mc_sendf(&app.mc, "JOIN %s", name);
    gtk_entry_set_text(GTK_ENTRY(app.room_e), "");
}

static void on_leave_room(GtkWidget *w, gpointer ud)
{
    (void)w; (void)ud;
    if (app.cur[0]) mc_sendf(&app.mc, "LEAVE %s", app.cur);
}

static void on_room_activated(GtkTreeView *tv, GtkTreePath *path, GtkTreeViewColumn *col, gpointer ud)
{
    (void)col; (void)ud;
    GtkTreeModel *m = gtk_tree_view_get_model(tv);
    GtkTreeIter it;
    char *name = NULL;
    if (!gtk_tree_model_get_iter(m, &it, path)) return;
    gtk_tree_model_get(m, &it, RC_NAME, &name, -1);
    if (name) {
        if (g_hash_table_contains(app.bufs, name)) switch_room(name);
        else mc_sendf(&app.mc, "JOIN %s", name);
        g_free(name);
    }
}

static gboolean on_tick(gpointer ud)
{
    (void)ud;
    if (app.logged) mc_sendf(&app.mc, "ROOMS");
    return TRUE;
}

/* ------------------------------------------------------------------ 파일 전송 (스레드) */

typedef struct {
    int    upload;
    struct mclient mc;               /* 연결 정보/토큰 복사본 (스레드에서 사용) */
    char   room[MAX_ROOM + 1];
    char   path[1024];               /* 업로드: 원본 경로 / 다운로드: 저장 경로 */
    char   name[MAX_FNAME + 1];
    long   id;
    int    ok, last_pct;
    char   err[256];
} Xfer;

typedef struct { char text[128]; } StatusMsg;

static gboolean idle_status(gpointer data)
{
    StatusMsg *s = data;
    set_status(s->text);
    g_free(s);
    return G_SOURCE_REMOVE;
}

static void xfer_progress(long done, long total, void *ud)
{
    Xfer *x = ud;
    int pct = (int)(done * 100 / total);
    if (pct < x->last_pct + 5 && done != total) return;
    x->last_pct = pct;
    StatusMsg *s = g_new0(StatusMsg, 1);
    snprintf(s->text, sizeof s->text, "%s 중... %d%% (%s)", x->upload ? "업로드" : "다운로드", pct, x->name);
    g_idle_add(idle_status, s);
}

static gboolean idle_xfer_done(gpointer data)
{
    Xfer *x = data;
    char *m;
    if (x->ok) {
        m = g_strdup_printf("%s 완료: %s", x->upload ? "업로드" : "다운로드", x->name);
        set_status(m);
        g_free(m);
        if (!x->upload) {
            m = g_strdup_printf("파일을 저장했습니다: %s", x->path);
            if (g_hash_table_contains(app.bufs, x->room)) append_chat(x->room, m, "file");
            g_free(m);
        }
    } else {
        m = g_strdup_printf("%s 실패 (%s): %s", x->upload ? "업로드" : "다운로드", x->name, x->err);
        set_status(m);
        show_error(app.win, m);
        g_free(m);
    }
    g_free(x);
    return G_SOURCE_REMOVE;
}

static gpointer xfer_thread(gpointer data)
{
    Xfer *x = data;
    if (x->upload)
        x->ok = mc_upload(&x->mc, x->room, x->path, xfer_progress, x, &x->id, x->err, sizeof x->err) == 0;
    else
        x->ok = mc_download(&x->mc, x->room, x->id, x->path, xfer_progress, x, x->path, sizeof x->path,
                            x->err, sizeof x->err) == 0;
    g_idle_add(idle_xfer_done, x);
    return NULL;
}

static void start_xfer(Xfer *x)
{
    x->mc = app.mc;                  /* fd 는 쓰지 않으며 host/port/token 만 사용된다 */
    x->last_pct = -10;
    GThread *th = g_thread_new("xfer", xfer_thread, x);
    g_thread_unref(th);
}

static void on_upload(GtkWidget *w, gpointer ud)
{
    (void)w; (void)ud;
    if (!app.cur[0]) { set_status("먼저 방에 입장하세요"); return; }
    GtkWidget *dlg = gtk_file_chooser_dialog_new("보낼 파일 선택", GTK_WINDOW(app.win),
            GTK_FILE_CHOOSER_ACTION_OPEN, "취소", GTK_RESPONSE_CANCEL, "보내기", GTK_RESPONSE_ACCEPT, NULL);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *fn = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (fn) {
            Xfer *x = g_new0(Xfer, 1);
            x->upload = 1;
            snprintf(x->room, sizeof x->room, "%s", app.cur);
            snprintf(x->path, sizeof x->path, "%s", fn);
            char *base = g_path_get_basename(fn);
            snprintf(x->name, sizeof x->name, "%.*s", MAX_FNAME, base);
            g_free(base);
            g_free(fn);
            start_xfer(x);
        }
    }
    gtk_widget_destroy(dlg);
}

static void download_selected(GtkTreeView *tv, GtkTreePath *path_or_null)
{
    GtkTreeModel *m;
    GtkTreeIter it;
    if (path_or_null) {
        m = gtk_tree_view_get_model(tv);
        if (!gtk_tree_model_get_iter(m, &it, path_or_null)) return;
    } else {
        GtkTreeSelection *sel = gtk_tree_view_get_selection(tv);
        if (!gtk_tree_selection_get_selected(sel, &m, &it)) { set_status("받을 파일을 목록에서 선택하세요"); return; }
    }
    gint64 id;
    char *name = NULL;
    gtk_tree_model_get(m, &it, FC_ID, &id, FC_NAME, &name, -1);

    GtkWidget *dlg = gtk_file_chooser_dialog_new("저장 위치", GTK_WINDOW(app.win),
            GTK_FILE_CHOOSER_ACTION_SAVE, "취소", GTK_RESPONSE_CANCEL, "저장", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), name ? name : "download");
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *fn = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (fn) {
            Xfer *x = g_new0(Xfer, 1);
            x->upload = 0;
            x->id = (long)id;
            snprintf(x->room, sizeof x->room, "%s", app.cur);
            snprintf(x->path, sizeof x->path, "%s", fn);
            snprintf(x->name, sizeof x->name, "%.*s", MAX_FNAME, name ? name : "file");
            g_free(fn);
            start_xfer(x);
        }
    }
    gtk_widget_destroy(dlg);
    g_free(name);
}

static GtkWidget *files_view;

static void on_download(GtkWidget *w, gpointer ud) { (void)w; (void)ud; download_selected(GTK_TREE_VIEW(files_view), NULL); }
static void on_file_activated(GtkTreeView *tv, GtkTreePath *p, GtkTreeViewColumn *c, gpointer ud)
{
    (void)c; (void)ud;
    download_selected(tv, p);
}

/* ------------------------------------------------------------------ 메인 창 구성 */

static GtkWidget *scrolled(GtkWidget *child)
{
    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(sw), child);
    return sw;
}

static void on_main_destroy(GtkWidget *w, gpointer ud)
{
    (void)w; (void)ud;
    if (app.logged) mc_sendf(&app.mc, "QUIT");
    gtk_main_quit();
}

static void build_main_window(void)
{
    if (app.win) return;
    app.bufs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    app.empty_buf = new_chat_buffer();
    app.rooms_st = gtk_list_store_new(3, G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING);
    app.users_st = gtk_list_store_new(1, G_TYPE_STRING);
    app.files_st = gtk_list_store_new(4, G_TYPE_INT64, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);

    app.win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(app.win), 960, 620);
    g_signal_connect(app.win, "destroy", G_CALLBACK(on_main_destroy), NULL);

    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(outer), 6);
    gtk_container_add(GTK_CONTAINER(app.win), outer);
    GtkWidget *cols = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(outer), cols, TRUE, TRUE, 0);

    /* 왼쪽: 방 목록 */
    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_size_request(left, 200, -1);
    gtk_box_pack_start(GTK_BOX(cols), left, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(left), gtk_label_new("방 목록 (더블클릭: 입장/이동)"), FALSE, FALSE, 0);
    GtkWidget *rooms_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app.rooms_st));
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(rooms_view), -1, "", gtk_cell_renderer_text_new(), "text", RC_MARK, NULL);
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(rooms_view), -1, "방", gtk_cell_renderer_text_new(), "text", RC_NAME, NULL);
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(rooms_view), -1, "인원", gtk_cell_renderer_text_new(), "text", RC_COUNT, NULL);
    g_signal_connect(rooms_view, "row-activated", G_CALLBACK(on_room_activated), NULL);
    gtk_box_pack_start(GTK_BOX(left), scrolled(rooms_view), TRUE, TRUE, 0);
    app.room_e = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.room_e), "새 방 이름");
    g_signal_connect(app.room_e, "activate", G_CALLBACK(on_join_room), NULL);
    gtk_box_pack_start(GTK_BOX(left), app.room_e, FALSE, FALSE, 0);
    GtkWidget *jb = gtk_button_new_with_label("방 만들기 / 입장");
    g_signal_connect(jb, "clicked", G_CALLBACK(on_join_room), NULL);
    gtk_box_pack_start(GTK_BOX(left), jb, FALSE, FALSE, 0);
    GtkWidget *lb = gtk_button_new_with_label("현재 방 나가기");
    g_signal_connect(lb, "clicked", G_CALLBACK(on_leave_room), NULL);
    gtk_box_pack_start(GTK_BOX(left), lb, FALSE, FALSE, 0);

    /* 가운데: 대화 */
    GtkWidget *mid = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_pack_start(GTK_BOX(cols), mid, TRUE, TRUE, 0);
    app.room_title = gtk_label_new("방을 선택하세요");
    gtk_widget_set_halign(app.room_title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(mid), app.room_title, FALSE, FALSE, 0);
    app.chat_view = gtk_text_view_new_with_buffer(app.empty_buf);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app.chat_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(app.chat_view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app.chat_view), GTK_WRAP_WORD_CHAR);
    gtk_box_pack_start(GTK_BOX(mid), scrolled(app.chat_view), TRUE, TRUE, 0);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    app.msg_e = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.msg_e), "메시지 입력 (귓속말: /w 아이디 내용)");
    g_signal_connect(app.msg_e, "activate", G_CALLBACK(on_send), NULL);
    GtkWidget *sb = gtk_button_new_with_label("전송");
    g_signal_connect(sb, "clicked", G_CALLBACK(on_send), NULL);
    gtk_box_pack_start(GTK_BOX(row), app.msg_e, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row), sb, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mid), row, FALSE, FALSE, 0);

    /* 오른쪽: 참여자 + 공유 파일 */
    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_size_request(right, 260, -1);
    gtk_box_pack_start(GTK_BOX(cols), right, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right), gtk_label_new("참여자"), FALSE, FALSE, 0);
    GtkWidget *users_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app.users_st));
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(users_view), -1, "이름", gtk_cell_renderer_text_new(), "text", 0, NULL);
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(users_view), FALSE);
    GtkWidget *usw = scrolled(users_view);
    gtk_widget_set_size_request(usw, -1, 150);
    gtk_box_pack_start(GTK_BOX(right), usw, FALSE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(right), gtk_label_new("공유 파일 (더블클릭: 받기)"), FALSE, FALSE, 0);
    files_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app.files_st));
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(files_view), -1, "파일", gtk_cell_renderer_text_new(), "text", FC_NAME, NULL);
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(files_view), -1, "크기", gtk_cell_renderer_text_new(), "text", FC_SIZE, NULL);
    gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(files_view), -1, "올린이", gtk_cell_renderer_text_new(), "text", FC_UP, NULL);
    g_signal_connect(files_view, "row-activated", G_CALLBACK(on_file_activated), NULL);
    gtk_box_pack_start(GTK_BOX(right), scrolled(files_view), TRUE, TRUE, 0);
    GtkWidget *frow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *ub = gtk_button_new_with_label("파일 보내기");
    GtkWidget *db = gtk_button_new_with_label("선택 파일 받기");
    g_signal_connect(ub, "clicked", G_CALLBACK(on_upload), NULL);
    g_signal_connect(db, "clicked", G_CALLBACK(on_download), NULL);
    gtk_box_pack_start(GTK_BOX(frow), ub, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(frow), db, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(right), frow, FALSE, FALSE, 0);

    app.status_lbl = gtk_label_new("");
    gtk_widget_set_halign(app.status_lbl, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(outer), app.status_lbl, FALSE, FALSE, 0);

    g_timeout_add_seconds(5, on_tick, NULL);
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    app.mc.fd = -1;
    build_login_window();
    gtk_widget_show_all(app.login_win);
    gtk_main();
    return 0;
}
