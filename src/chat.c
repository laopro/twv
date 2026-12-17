/* Chat de Twitch: IRC sobre websocket + GtkListView (solo dibuja lo visible). */
#include "twv.h"
#include <string.h>
#include <stdlib.h>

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
/* modos del chat (ROOMSTATE): solo subs, solo seguidores (minutos, -1 = no), solo emotes, lento (s) */
static struct { int subs, fol, emote, slow; } room = {0, -1, 0, 0};
static gint64 slow_until;
static guint slow_src;
static GHashTable *chatters; /* nombre en minúsculas -> como se muestra, para autocompletar */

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
void chat_set_my_color(const char *c) {
    if (c && *c) { g_free(me.color); me.color = g_strdup(c); }
}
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

static gboolean privileged(void) { /* a estos no les aplican los modos del chat */
    const char *b = me.badges ? me.badges : "";
    return strstr(b, "broadcaster/") || strstr(b, "moderator/") || strstr(b, "vip/") || strstr(b, "staff/") ||
           strstr(b, "admin/") || strstr(b, "global_mod/");
}

/* NULL si puede escribir; si no, el motivo (como lo muestra twitch.tv) */
static char *blocked_reason(void) {
    if (!auth_can_send()) return g_strdup("Inicia sesión para escribir");
    if (privileged()) return NULL;
    if (room.subs && !social_subscribed()) return g_strdup("🔒 Chat solo para suscriptores");
    if (room.fol >= 0) {
        gint64 since;
        if (!social_known()) return NULL; /* aún no sabemos: que decida Twitch */
        if (!social_following(&since)) return g_strdup("🔒 Chat solo para seguidores — sigue al canal para escribir");
        gint64 need = since + (gint64)room.fol * 60 * G_USEC_PER_SEC - g_get_real_time();
        if (need > 0) {
            int min = (int)(need / (60 * G_USEC_PER_SEC)) + 1;
            return min >= 60 * 24 ? g_strdup_printf("🔒 Solo seguidores de hace %d días — podrás escribir en %d días", room.fol / 1440, min / 1440 + 1)
                                  : g_strdup_printf("🔒 Solo seguidores — podrás escribir en %d min", min);
        }
    }
    return NULL;
}

static void set_entry_state(void) {
    if (!entry) return;
    char *why = blocked_reason();
    gboolean ok = why == NULL;
    if (ok) {
        GString *ph = g_string_new("Enviar mensaje");
        if (room.emote) g_string_append(ph, " · solo emotes");
        if (room.slow && !privileged()) g_string_append_printf(ph, " · modo lento %d s", room.slow);
        if (room.subs) g_string_append(ph, " · solo suscriptores");
        else if (room.fol >= 0) g_string_append(ph, " · solo seguidores");
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), ph->str);
        g_string_free(ph, TRUE);
        gtk_widget_remove_css_class(entry, "blocked");
    } else { /* se puede escribir igual; solo no se envía (como en twitch.tv) */
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), why);
        gtk_widget_add_css_class(entry, "blocked");
    }
    if (send_btn) gtk_widget_set_sensitive(send_btn, ok && g_get_monotonic_time() >= slow_until);
    g_free(why);
}

static gboolean gate_tick(gpointer _) {
    if (room.fol > 0) set_entry_state(); /* cuenta regresiva de solo seguidores */
    return G_SOURCE_CONTINUE;
}

static gboolean slow_tick(gpointer _) {
    gint64 left = slow_until - g_get_monotonic_time();
    if (left <= 0) {
        gtk_button_set_label(GTK_BUTTON(send_btn), "Chat");
        slow_src = 0;
        set_entry_state();
        return G_SOURCE_REMOVE;
    }
    char t[16];
    g_snprintf(t, sizeof t, "%d", (int)(left / G_USEC_PER_SEC) + 1);
    gtk_button_set_label(GTK_BUTTON(send_btn), t);
    return G_SOURCE_CONTINUE;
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
        if (s.name) {
            if (g_hash_table_size(chatters) > 3000) g_hash_table_remove_all(chatters);
            g_hash_table_replace(chatters, g_utf8_strdown(s.name, -1), g_strdup(s.name));
        }
        GtkWidget *w = twv_msg_new(&s);
        g_object_set_data_full(G_OBJECT(w), "id", g_strdup(TAG("id")), g_free);
        g_object_set_data_full(G_OBJECT(w), "uid", g_strdup(TAG("user-id")), g_free);
        add(w);
        g_free(t);
    } else if (!strcmp(cmd, "USERNOTICE")) {
        MsgSpec s = {.system = TAG("system-msg"), .text = trail, .emotes_tag = TAG("emotes"),
                     .badges_tag = TAG("badges"), .name = TAG("display-name"), .color = TAG("color")};
        char *sys = NULL;
        const char *mid = TAG("msg-id");
        if (!g_strcmp0(mid, "viewermilestone") && !g_strcmp0(TAG("msg-param-category"), "watch-streak")) {
            /* racha de visualización, como la muestra twitch.tv */
            int v = TAG("msg-param-value") ? atoi(TAG("msg-param-value")) : 0;
            int pts = TAG("msg-param-copoReward") ? atoi(TAG("msg-param-copoReward")) : 0;
            sys = pts > 0 ? g_strdup_printf("🔥 %s vio %d directos seguidos y ganó %d puntos", s.name ? s.name : nick, v, pts)
                          : g_strdup_printf("🔥 %s vio %d directos seguidos", s.name ? s.name : nick, v);
            s.system = sys;
            s.kind = "milestone";
            if (auth.login && !g_strcmp0(TAG("login"), auth.login)) events_refresh_soon();
        } else if (!g_strcmp0(mid, "sub") || !g_strcmp0(mid, "resub") || !g_strcmp0(mid, "subgift") ||
                   !g_strcmp0(mid, "submysterygift") || !g_strcmp0(mid, "giftpaidupgrade")) {
            s.kind = "sub";
        } else if (!g_strcmp0(mid, "raid")) {
            s.kind = "raid";
        } else if (!g_strcmp0(mid, "announcement")) {
            s.kind = "announce";
        }
        add(twv_msg_new(&s));
        g_free(sys);
    } else if (!strcmp(cmd, "NOTICE")) {
        if (trail) notice(trail);
    } else if (!strcmp(cmd, "CLEARMSG")) {
        if (TAG("target-msg-id")) mark_deleted("id", TAG("target-msg-id"));
    } else if (!strcmp(cmd, "CLEARCHAT")) {
        if (TAG("target-user-id")) mark_deleted("uid", TAG("target-user-id"));
        else notice("Un moderador borró el chat");
    } else if (!strcmp(cmd, "ROOMSTATE")) {
        if (TAG("room-id")) {
            emotes_channel(TAG("room-id"));
            events_set_channel(channel, TAG("room-id"));
        }
        if (TAG("subs-only")) room.subs = atoi(TAG("subs-only"));
        if (TAG("followers-only")) room.fol = atoi(TAG("followers-only"));
        if (TAG("emote-only")) room.emote = atoi(TAG("emote-only"));
        if (TAG("slow")) room.slow = atoi(TAG("slow"));
        set_entry_state();
    } else if (!strcmp(cmd, "USERSTATE") || !strcmp(cmd, "GLOBALUSERSTATE")) {
        g_free(me.name); g_free(me.color); g_free(me.badges);
        me.name = g_strdup(TAG("display-name"));
        me.color = g_strdup(TAG("color"));
        me.badges = g_strdup(TAG("badges"));
        identity_set_color(me.color);
        if (!strcmp(cmd, "GLOBALUSERSTATE")) emotes_twitch_sets(TAG("emote-sets"));
        else social_set_userstate(TAG("badges"), TAG("badge-info"));
        set_entry_state();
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
    room.subs = room.emote = room.slow = 0;
    room.fol = -1;
    g_hash_table_remove_all(chatters);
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
    identity_refresh();
    if (ws) soup_websocket_connection_close(ws, 1000, NULL);
    else irc_connect();
}

static void on_send(GtkEntry *e, gpointer _) {
    if (!auth_can_send()) {
        auth_login(app_window(), G_CALLBACK(chat_relogin), NULL);
        return;
    }
    char *why = blocked_reason();
    if (why) {
        static gint64 last_warn;
        if (g_get_monotonic_time() - last_warn > 3 * G_USEC_PER_SEC) { notice(why); last_warn = g_get_monotonic_time(); }
        g_free(why);
        return;
    }
    if (g_get_monotonic_time() < slow_until) return;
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
    if (room.slow && !privileged()) { /* modo lento: el botón cuenta los segundos, como en twitch.tv */
        slow_until = g_get_monotonic_time() + (gint64)room.slow * G_USEC_PER_SEC;
        gtk_widget_set_sensitive(send_btn, FALSE);
        slow_tick(NULL);
        if (!slow_src) slow_src = g_timeout_add(250, slow_tick, NULL);
    }
}

static gboolean entry_click(GtkGestureClick *g, int n, double x, double y, gpointer _) {
    if (!auth_can_send()) auth_login(app_window(), G_CALLBACK(chat_relogin), NULL);
    return FALSE;
}

/* ---------- Tab: completar emotes y nombres (como Chatterino); Tab otra vez pasa al siguiente ---------- */
static struct { GPtrArray *cands; guint i; int start, len; char *after; } comp;

static void cand_add(const char *name, const EmoteRef *e, gpointer pfx) {
    char *k = g_utf8_strdown(name, -1);
    if (g_str_has_prefix(k, pfx)) g_ptr_array_add(comp.cands, g_strdup(name));
    g_free(k);
}
static int cand_cmp(gconstpointer a, gconstpointer b) {
    return g_ascii_strcasecmp(*(char **)a, *(char **)b);
}

static gboolean on_entry_key(GtkEventControllerKey *k, guint kv, guint code, GdkModifierType st, gpointer _) {
    if (kv != GDK_KEY_Tab && kv != GDK_KEY_ISO_Left_Tab) {
        g_clear_pointer(&comp.after, g_free);
        return FALSE;
    }
    GtkEditable *ed = GTK_EDITABLE(entry);
    const char *text = gtk_editable_get_text(ed);
    int pos = gtk_editable_get_position(ed);
    gboolean back = kv == GDK_KEY_ISO_Left_Tab || (st & GDK_SHIFT_MASK);
    if (comp.after && !strcmp(comp.after, text) && comp.cands && comp.cands->len) {
        comp.i = (comp.i + (back ? comp.cands->len - 1 : 1)) % comp.cands->len; /* siguiente */
    } else {
        /* palabra antes del cursor */
        const char *cur = g_utf8_offset_to_pointer(text, pos), *w = cur;
        while (w > text && w[-1] != ' ') w--;
        if (w == cur) return TRUE;
        gboolean at = *w == '@';
        char *raw = g_strndup(w + at, cur - w - at);
        char *pfx = g_utf8_strdown(raw, -1);
        g_free(raw);
        if (comp.cands) g_ptr_array_unref(comp.cands);
        comp.cands = g_ptr_array_new_with_free_func(g_free);
        if (!at) for (int sc = 0; sc < 3; sc++) emotes_foreach(sc, cand_add, pfx);
        GHashTableIter it;
        gpointer key, val;
        g_hash_table_iter_init(&it, chatters);
        while (g_hash_table_iter_next(&it, &key, &val))
            if (g_str_has_prefix(key, pfx)) g_ptr_array_add(comp.cands, at ? g_strconcat("@", val, NULL) : g_strdup(val));
        g_free(pfx);
        if (!comp.cands->len) return TRUE;
        g_ptr_array_sort(comp.cands, cand_cmp);
        comp.i = back ? comp.cands->len - 1 : 0;
        comp.start = g_utf8_pointer_to_offset(text, w);
        comp.len = pos - comp.start;
    }
    const char *c = comp.cands->pdata[comp.i];
    gtk_editable_delete_text(ed, comp.start, comp.start + comp.len);
    char *ins = g_strconcat(c, " ", NULL);
    int p = comp.start;
    gtk_editable_insert_text(ed, ins, -1, &p);
    gtk_editable_set_position(ed, p);
    comp.len = g_utf8_strlen(ins, -1);
    g_free(ins);
    g_free(comp.after);
    comp.after = g_strdup(gtk_editable_get_text(ed));
    return TRUE;
}

GtkWidget *chat_new(void) {
    chatters = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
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
    GtkEventController *kc = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(kc, GTK_PHASE_CAPTURE);
    g_signal_connect(kc, "key-pressed", G_CALLBACK(on_entry_key), NULL);
    gtk_widget_add_controller(entry, kc);
    emote_menu_attach(GTK_ENTRY(entry));
    social_on_change(set_entry_state);
    g_timeout_add_seconds(20, gate_tick, NULL);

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
    gtk_box_append(GTK_BOX(row), identity_button());
    gtk_box_append(GTK_BOX(row), send_btn);
    set_entry_state();

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(box), events_new());
    gtk_box_append(GTK_BOX(box), ov);
    gtk_box_append(GTK_BOX(box), entry);
    gtk_box_append(GTK_BOX(box), row);
    return box;
}
