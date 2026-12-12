/* Chat de Twitch: IRC sobre websocket + GtkListView (solo dibuja lo visible). */
#include "twv.h"
#include <string.h>

#define MAX_MSGS 300

static GListStore *store;
static GtkListView *list;
static GtkScrolledWindow *scroller;
static GtkWidget *more_btn, *entry, *send_btn;
static SoupWebsocketConnection *ws;
static char *channel;
static gboolean stick = TRUE, connecting;
static guint scroll_idle, retry_id;
static struct { char *name, *color, *badges; } me;

/* ---------- lista ---------- */

static void bind(GtkListItemFactory *f, GtkListItem *li, gpointer _) {
    gtk_list_item_set_child(li, GTK_WIDGET(gtk_list_item_get_item(li)));
}
static void unbind(GtkListItemFactory *f, GtkListItem *li, gpointer _) {
    gtk_list_item_set_child(li, NULL);
}

static GtkAdjustment *vadj;
static gboolean programmatic;

static void to_bottom(void) {
    programmatic = TRUE;
    gtk_adjustment_set_value(vadj, gtk_adjustment_get_upper(vadj) - gtk_adjustment_get_page_size(vadj));
    programmatic = FALSE;
}

static gboolean do_scroll(gpointer _) {
    scroll_idle = 0;
    guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
    if (n && stick) {
        gtk_list_view_scroll_to(list, n - 1, GTK_LIST_SCROLL_NONE, NULL);
        to_bottom();
    }
    return G_SOURCE_REMOVE;
}

static void add(GtkWidget *w) {
    g_object_ref_sink(w);
    g_list_store_append(store, w);
    g_object_unref(w);
    guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
    if (stick && n > MAX_MSGS) g_list_store_splice(store, 0, n - MAX_MSGS + 50, NULL, 0);
    else if (n > MAX_MSGS * 4) g_list_store_splice(store, 0, n - MAX_MSGS * 4, NULL, 0);
    if (stick && !scroll_idle) scroll_idle = g_idle_add_full(G_PRIORITY_LOW, do_scroll, NULL, NULL);
}

static void notice(const char *t) {
    MsgSpec s = {.text = t, .notice = TRUE};
    add(twv_msg_new(&s));
}

static void set_stick(gboolean v) {
    stick = v;
    gtk_widget_set_visible(more_btn, !v);
}

/* contenido creció (mensaje nuevo / emote cargado): seguir abajo */
void chat_notice(const char *t) { notice(t); }
void chat_add_spec(const MsgSpec *s) { add(twv_msg_new(s)); }

void chat_rebuild_all(void) {
    guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
    for (guint i = 0; i < n; i++) {
        GObject *o = g_list_model_get_item(G_LIST_MODEL(store), i);
        twv_msg_rebuild(TWV_MSG(o));
        g_object_unref(o);
    }
}

static void on_vadj_changed(GtkAdjustment *a, gpointer _) {
    if (stick) to_bottom();
}

/* solo el usuario pausa el chat (rueda hacia arriba); volver abajo lo reanuda */
static void on_vadj_value(GtkAdjustment *a, gpointer _) {
    if (programmatic || stick) return;
    double v = gtk_adjustment_get_value(a), up = gtk_adjustment_get_upper(a),
           pg = gtk_adjustment_get_page_size(a);
    if (v + pg >= up - 4) set_stick(TRUE);
}

static gboolean on_wheel(GtkEventControllerScroll *c, double dx, double dy, gpointer _) {
    if (dy < 0 && stick) set_stick(FALSE);
    return FALSE;
}

static void more_clicked(GtkButton *b, gpointer _) {
    set_stick(TRUE);
    do_scroll(NULL);
}

static void on_click(GtkGestureClick *g, int n, double x, double y, gpointer _) {
    GtkWidget *w = gtk_widget_pick(GTK_WIDGET(list), x, y, GTK_PICK_DEFAULT);
    while (w && !TWV_IS_MSG(w)) w = gtk_widget_get_parent(w);
    if (!w) return;
    graphene_point_t in = GRAPHENE_POINT_INIT(x, y), out;
    if (!gtk_widget_compute_point(GTK_WIDGET(list), w, &in, &out)) return;
    const char *url = twv_msg_link_at(TWV_MSG(w), out.x, out.y);
    if (url) open_url(w, url);
}

/* ---------- IRC ---------- */

static void irc_send(const char *line) {
    if (ws && soup_websocket_connection_get_state(ws) == SOUP_WEBSOCKET_STATE_OPEN)
        soup_websocket_connection_send_text(ws, line);
}

static char *unescape(const char *v) {
    GString *s = g_string_new(NULL);
    for (; *v; v++) {
        if (*v == '\\' && v[1]) {
            v++;
            switch (*v) {
            case 's': g_string_append_c(s, ' '); break;
            case ':': g_string_append_c(s, ';'); break;
            case 'r': g_string_append_c(s, '\r'); break;
            case 'n': g_string_append_c(s, '\n'); break;
            default: g_string_append_c(s, *v);
            }
        } else g_string_append_c(s, *v);
    }
    return g_string_free(s, FALSE);
}

static void set_entry_state(void) {
    if (!entry) return;
    gtk_editable_set_editable(GTK_EDITABLE(entry), auth_can_send());
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), auth_can_send()
                                       ? "Enviar mensaje"
                                       : "Inicia sesión para escribir");
}

static void mark_deleted(const char *key, const char *val) {
    guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
    for (guint i = 0; i < n; i++) {
        GObject *o = g_list_model_get_item(G_LIST_MODEL(store), i);
        if (g_strcmp0(g_object_get_data(o, key), val) == 0) twv_msg_set_deleted(TWV_MSG(o));
        g_object_unref(o);
    }
}

static gboolean mentions_me(const char *t) {
    if (!auth.login || !t) return FALSE;
    char *lt = g_utf8_strdown(t, -1);
    char *p = strstr(lt, auth.login);
    gboolean r = FALSE;
    while (p) {
        size_t L = strlen(auth.login);
        gboolean b0 = p == lt || !g_ascii_isalnum(p[-1]);
        gboolean b1 = !g_ascii_isalnum(p[L]) && p[L] != '_';
        if (b0 && b1) { r = TRUE; break; }
        p = strstr(p + 1, auth.login);
    }
    g_free(lt);
    return r;
}

static void handle(char *line) {
    GHashTable *tags = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
    char *p = line, *nick = NULL;
    if (*p == '@') {
        char *sp = strchr(p, ' ');
        if (!sp) goto out;
        *sp = 0;
        for (char *t = strtok(p + 1, ";"); t; t = strtok(NULL, ";")) {
            char *eq = strchr(t, '=');
            if (eq) { *eq = 0; g_hash_table_insert(tags, t, unescape(eq + 1)); }
        }
        p = sp + 1;
    }
    if (*p == ':') {
        char *sp = strchr(p, ' ');
        if (!sp) goto out;
        *sp = 0;
        nick = p + 1;
        char *ex = strchr(nick, '!');
        if (ex) *ex = 0;
        p = sp + 1;
    }
    char *trail = strstr(p, " :");
    if (trail) { *trail = 0; trail += 2; }
    char *cmd = p, *args = strchr(p, ' ');
    if (args) *args++ = 0;
#define TAG(k) ((const char *)g_hash_table_lookup(tags, k))

    if (!strcmp(cmd, "PING")) {
        irc_send("PONG :tmi.twitch.tv");
    } else if (!strcmp(cmd, "PRIVMSG")) {
        MsgSpec s = {.text = trail, .emotes_tag = TAG("emotes"), .badges_tag = TAG("badges"),
                     .name = TAG("display-name") && *TAG("display-name") ? TAG("display-name") : nick,
                     .color = TAG("color")};
        char *t = trail ? g_strdup(trail) : NULL;
        if (t && g_str_has_prefix(t, "\001ACTION ")) {
            s.action = TRUE;
            memmove(t, t + 8, strlen(t + 8) + 1);
            char *e = strrchr(t, '\001');
            if (e) *e = 0;
        }
        s.text = t;
        s.highlight = mentions_me(t) && g_strcmp0(nick, auth.login) != 0;
        GtkWidget *w = twv_msg_new(&s);
        g_object_set_data_full(G_OBJECT(w), "id", g_strdup(TAG("id")), g_free);
        g_object_set_data_full(G_OBJECT(w), "uid", g_strdup(TAG("user-id")), g_free);
        add(w);
        g_free(t);
    } else if (!strcmp(cmd, "USERNOTICE")) {
        MsgSpec s = {.system = TAG("system-msg"), .text = trail, .emotes_tag = TAG("emotes"),
                     .badges_tag = TAG("badges"), .name = TAG("display-name"), .color = TAG("color")};
        add(twv_msg_new(&s));
    } else if (!strcmp(cmd, "NOTICE")) {
        if (trail) notice(trail);
    } else if (!strcmp(cmd, "CLEARMSG")) {
        if (TAG("target-msg-id")) mark_deleted("id", TAG("target-msg-id"));
    } else if (!strcmp(cmd, "CLEARCHAT")) {
        if (TAG("target-user-id")) mark_deleted("uid", TAG("target-user-id"));
        else notice("Un moderador borró el chat");
    } else if (!strcmp(cmd, "ROOMSTATE")) {
        if (TAG("room-id")) emotes_channel(TAG("room-id"));
    } else if (!strcmp(cmd, "USERSTATE") || !strcmp(cmd, "GLOBALUSERSTATE")) {
        g_free(me.name); g_free(me.color); g_free(me.badges);
        me.name = g_strdup(TAG("display-name"));
        me.color = g_strdup(TAG("color"));
        me.badges = g_strdup(TAG("badges"));
    } else if (!strcmp(cmd, "RECONNECT")) {
        if (ws) soup_websocket_connection_close(ws, 1000, NULL);
    } else if (!strcmp(cmd, "JOIN") && nick && auth.login && !strcmp(nick, auth.login)) {
        /* nada */
    } else if (!strcmp(cmd, "001")) {
        if (channel) {
            char *j = g_strdup_printf("JOIN #%s", channel);
            irc_send(j);
            g_free(j);
            char *t = g_strdup_printf("Conectado al chat de %s", channel);
            notice(t);
            g_free(t);
        }
    }
out:
    g_hash_table_destroy(tags);
}

static void ws_message(SoupWebsocketConnection *c, int type, GBytes *b, gpointer _) {
    gsize n;
    const char *d = g_bytes_get_data(b, &n);
    char *s = g_strndup(d, n);
    char *save = NULL;
    for (char *l = strtok_r(s, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) handle(l);
    g_free(s);
}

static void irc_connect(void);
static gboolean retry(gpointer _) {
    retry_id = 0;
    irc_connect();
    return G_SOURCE_REMOVE;
}

static void ws_closed(SoupWebsocketConnection *c, gpointer _) {
    if (c == ws) {
        g_clear_object(&ws);
        if (!retry_id) retry_id = g_timeout_add_seconds(2, retry, NULL);
    }
}

static void ws_ready(GObject *src, GAsyncResult *res, gpointer _) {
    connecting = FALSE;
    GError *e = NULL;
    SoupWebsocketConnection *c = soup_session_websocket_connect_finish(SOUP_SESSION(src), res, &e);
    if (!c) {
        notice("No se pudo conectar al chat, reintentando…");
        g_clear_error(&e);
        if (!retry_id) retry_id = g_timeout_add_seconds(3, retry, NULL);
        return;
    }
    ws = c;
    soup_websocket_connection_set_max_incoming_payload_size(ws, 0);
    g_signal_connect(ws, "message", G_CALLBACK(ws_message), NULL);
    g_signal_connect(ws, "closed", G_CALLBACK(ws_closed), NULL);
    irc_send("CAP REQ :twitch.tv/tags twitch.tv/commands");
    if (auth.token) {
        char *a = g_strdup_printf("PASS oauth:%s", auth.token);
        irc_send(a);
        g_free(a);
        a = g_strdup_printf("NICK %s", auth.login);
        irc_send(a);
        g_free(a);
    } else {
        irc_send("NICK justinfan54321");
    }
}

static void irc_connect(void) {
    if (ws || connecting) return;
    connecting = TRUE;
    SoupMessage *m = soup_message_new("GET", "wss://irc-ws.chat.twitch.tv:443");
    soup_session_websocket_connect_async(http, m, NULL, NULL, G_PRIORITY_DEFAULT, NULL, ws_ready,
                                         NULL);
    g_object_unref(m);
}

void chat_join(const char *ch) {
    if (channel && ws) {
        char *pt = g_strdup_printf("PART #%s", channel);
        irc_send(pt);
        g_free(pt);
    }
    g_free(channel);
    channel = g_ascii_strdown(ch, -1);
    g_list_store_remove_all(store);
    set_stick(TRUE);
    set_entry_state();
    if (ws && soup_websocket_connection_get_state(ws) == SOUP_WEBSOCKET_STATE_OPEN) {
        char *j = g_strdup_printf("JOIN #%s", channel);
        irc_send(j);
        g_free(j);
        char *t = g_strdup_printf("Conectado al chat de %s", channel);
        notice(t);
        g_free(t);
    } else {
        irc_connect();
    }
}

/* reconecta con la sesión nueva tras iniciar sesión */
void chat_relogin(void) {
    set_entry_state();
    if (ws) soup_websocket_connection_close(ws, 1000, NULL);
    else irc_connect();
}

static void on_send(GtkEntry *e, gpointer _) {
    if (!auth_can_send()) {
        auth_login(app_window(), G_CALLBACK(chat_relogin), NULL);
        return;
    }
    const char *t = gtk_editable_get_text(GTK_EDITABLE(e));
    if (!*t || !channel) return;
    if (!auth_can_send()) {
        auth_login(app_window(), G_CALLBACK(chat_relogin), NULL);
        return;
    }
    char *body = g_str_has_prefix(t, "/me ") ? g_strdup_printf("\001ACTION %s\001", t + 4) : g_strdup(t);
    char *line = g_strdup_printf("PRIVMSG #%s :%s", channel, body);
    irc_send(line);
    MsgSpec s = {.text = g_str_has_prefix(t, "/me ") ? t + 4 : t,
                 .name = me.name ? me.name : auth.login,
                 .color = me.color,
                 .badges_tag = me.badges,
                 .action = g_str_has_prefix(t, "/me ")};
    set_stick(TRUE);
    add(twv_msg_new(&s));
    g_free(line);
    g_free(body);
    gtk_editable_set_text(GTK_EDITABLE(e), "");
}

static gboolean entry_click(GtkGestureClick *g, int n, double x, double y, gpointer _) {
    if (!auth_can_send()) auth_login(app_window(), G_CALLBACK(chat_relogin), NULL);
    return FALSE;
}

GtkWidget *chat_new(void) {
    store = g_list_store_new(GTK_TYPE_WIDGET);
    GtkListItemFactory *f = gtk_signal_list_item_factory_new();
    g_signal_connect(f, "bind", G_CALLBACK(bind), NULL);
    g_signal_connect(f, "unbind", G_CALLBACK(unbind), NULL);
    list = GTK_LIST_VIEW(gtk_list_view_new(GTK_SELECTION_MODEL(gtk_no_selection_new(G_LIST_MODEL(store))), f));
    gtk_widget_add_css_class(GTK_WIDGET(list), "chat");
    GtkGesture *click = gtk_gesture_click_new();
    g_signal_connect(click, "released", G_CALLBACK(on_click), NULL);
    gtk_widget_add_controller(GTK_WIDGET(list), GTK_EVENT_CONTROLLER(click));

    scroller = GTK_SCROLLED_WINDOW(gtk_scrolled_window_new());
    gtk_scrolled_window_set_policy(scroller, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(scroller, GTK_WIDGET(list));
    gtk_widget_set_vexpand(GTK_WIDGET(scroller), TRUE);
    vadj = gtk_scrolled_window_get_vadjustment(scroller);
    g_signal_connect(vadj, "value-changed", G_CALLBACK(on_vadj_value), NULL);
    g_signal_connect(vadj, "changed", G_CALLBACK(on_vadj_changed), NULL);
    GtkEventController *wh = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    gtk_event_controller_set_propagation_phase(wh, GTK_PHASE_CAPTURE);
    g_signal_connect(wh, "scroll", G_CALLBACK(on_wheel), NULL);
    gtk_widget_add_controller(GTK_WIDGET(scroller), wh);

    GtkWidget *ov = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(ov), GTK_WIDGET(scroller));
    more_btn = gtk_button_new_with_label("↓ Chat en pausa — ver nuevos");
    gtk_widget_add_css_class(more_btn, "more");
    gtk_widget_set_halign(more_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(more_btn, GTK_ALIGN_END);
    gtk_widget_set_margin_bottom(more_btn, 8);
    gtk_widget_set_visible(more_btn, FALSE);
    g_signal_connect(more_btn, "clicked", G_CALLBACK(more_clicked), NULL);
    gtk_overlay_add_overlay(GTK_OVERLAY(ov), more_btn);

    entry = gtk_entry_new();
    gtk_widget_add_css_class(entry, "chat-entry");
    gtk_entry_set_max_length(GTK_ENTRY(entry), 500);
    g_signal_connect(entry, "activate", G_CALLBACK(on_send), NULL);
    GtkGesture *ec = gtk_gesture_click_new();
    g_signal_connect(ec, "pressed", G_CALLBACK(entry_click), NULL);
    gtk_widget_add_controller(entry, GTK_EVENT_CONTROLLER(ec));
    set_entry_state();

    /* abajo, como en twitch.tv: puntos a la izquierda y botón "Chat" a la derecha */
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(row, "chat-actions");
    GtkWidget *sp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(sp, TRUE);
    send_btn = gtk_button_new_with_label("Chat");
    gtk_widget_add_css_class(send_btn, "chat-send");
    g_signal_connect_swapped(send_btn, "clicked", G_CALLBACK(on_send), entry);
    gtk_box_append(GTK_BOX(row), points_button());
    gtk_box_append(GTK_BOX(row), sp);
    gtk_box_append(GTK_BOX(row), send_btn);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(box), ov);
    gtk_box_append(GTK_BOX(box), entry);
    gtk_box_append(GTK_BOX(box), row);
    return box;
}
