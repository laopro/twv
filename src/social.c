/* Seguir / dejar de seguir (GQL, como la web) e indicador de suscripción (insignia del chat). */
#include "twv.h"
#include <stdlib.h>
#include <string.h>

#define FOLLOW_HASH "800e7346bdf7e5278a3c1d3f21b2b56e2639928f86815677a7126b093b2fdd08"
#define UNFOLLOW_HASH "f7dae976ebf41c755ae2d758546bfd176b4eeb856656098bb40e0a672ca0d880"

static GtkWidget *box, *follow_btn, *sub_lbl, *confirm_pop, *confirm_lbl;
static char *login, *bid;
static gboolean following, known, busy, subbed, sub_known;
static gint64 since_us;
static void (*changed_cb)(void);

void social_on_change(void (*cb)(void)) { changed_cb = cb; }
gboolean social_following(gint64 *since) {
    if (since) *since = since_us;
    return following;
}
gboolean social_known(void) { return known; }

static void update(void) {
    if (!box) return;
    gtk_widget_set_visible(box, auth.token && login);
    gtk_widget_set_sensitive(follow_btn, known && !busy);
    gtk_button_set_label(GTK_BUTTON(follow_btn), following ? "♥ Siguiendo" : "♡ Seguir");
    gtk_widget_set_tooltip_text(follow_btn, following ? "Dejar de seguir" : "Seguir al canal");
    if (following) {
        gtk_widget_remove_css_class(follow_btn, "follow");
        gtk_widget_add_css_class(follow_btn, "following");
    } else {
        gtk_widget_remove_css_class(follow_btn, "following");
        gtk_widget_add_css_class(follow_btn, "follow");
    }
    if (changed_cb) changed_cb();
}

static void on_followed(JsonNode *r, guint st, gpointer ch) {
    if (g_strcmp0(ch, login)) { g_free(ch); return; }
    g_free(ch);
    JsonArray *a = r && JSON_NODE_HOLDS_OBJECT(r) ? jarr(json_node_get_object(r), "data") : NULL;
    following = a && json_array_get_length(a) > 0;
    since_us = 0;
    if (following) {
        GDateTime *d = g_date_time_new_from_iso8601(jstr(json_array_get_object_element(a, 0), "followed_at"), NULL);
        if (d) { since_us = g_date_time_to_unix_usec(d); g_date_time_unref(d); }
    }
    known = st == 200;
    update();
}

static void check_follow(void) {
    if (!auth.token || !auth.user_id || !bid) return;
    char *u = g_strdup_printf("https://api.twitch.tv/helix/channels/followed?user_id=%s&broadcaster_id=%s",
                              auth.user_id, bid);
    http_json("GET", u, AUTH_HELIX, NULL, on_followed, g_strdup(login));
    g_free(u);
}

static void on_user(JsonNode *r, guint st, gpointer ch) {
    if (g_strcmp0(ch, login)) { g_free(ch); return; }
    g_free(ch);
    JsonArray *a = r && JSON_NODE_HOLDS_OBJECT(r) ? jarr(json_node_get_object(r), "data") : NULL;
    if (!a || !json_array_get_length(a)) return;
    g_free(bid);
    bid = g_strdup(jstr(json_array_get_object_element(a, 0), "id"));
    check_follow();
}

void social_set_channel(const char *ch) {
    g_free(login);
    login = g_ascii_strdown(ch, -1);
    g_clear_pointer(&bid, g_free);
    following = known = busy = subbed = sub_known = FALSE;
    since_us = 0;
    if (sub_lbl) gtk_widget_set_visible(sub_lbl, FALSE);
    update();
    if (!auth.token) return;
    char *u = g_strdup_printf("https://api.twitch.tv/helix/users?login=%s", login);
    http_json("GET", u, AUTH_HELIX, NULL, on_user, g_strdup(login));
    g_free(u);
}

/* USERSTATE del canal: badges=subscriber/12,... badge-info=subscriber/14 */
void social_set_userstate(const char *badges, const char *badge_info) {
    subbed = badges && (strstr(badges, "subscriber/") || strstr(badges, "founder/"));
    sub_known = TRUE;
    int months = 0;
    const char *m = badge_info ? strstr(badge_info, "subscriber/") : NULL;
    if (!m && badge_info) m = strstr(badge_info, "founder/");
    if (m) months = atoi(strchr(m, '/') + 1);
    if (!sub_lbl) return;
    char *t = subbed ? (months > 0 ? g_strdup_printf("★ Suscrito · %d %s", months, months == 1 ? "mes" : "meses")
                                   : g_strdup("★ Suscrito"))
                     : g_strdup("☆ No suscrito");
    gtk_label_set_text(GTK_LABEL(sub_lbl), t);
    g_free(t);
    gtk_widget_remove_css_class(sub_lbl, subbed ? "nosub" : "sub");
    gtk_widget_add_css_class(sub_lbl, subbed ? "sub" : "nosub");
    gtk_widget_set_tooltip_text(sub_lbl, subbed ? "Tienes suscripción a este canal"
                                                : "No tienes suscripción a este canal");
    gtk_widget_set_visible(sub_lbl, TRUE);
    if (changed_cb) changed_cb();
}
gboolean social_subscribed(void) { return subbed; }

/* ---- GQL ---- */

typedef struct { char *ch; gboolean follow; } Op;

static void gql_done(GObject *src, GAsyncResult *res, gpointer p) {
    Op *op = p;
    GError *e = NULL;
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, &e);
    gboolean ok = FALSE;
    char *err = NULL;
    if (b) {
        JsonParser *jp = json_parser_new();
        if (json_parser_load_from_data(jp, g_bytes_get_data(b, NULL), g_bytes_get_size(b), NULL) &&
            JSON_NODE_HOLDS_OBJECT(json_parser_get_root(jp))) {
            JsonObject *o = json_node_get_object(json_parser_get_root(jp));
            JsonArray *errs = jarr(o, "errors");
            JsonObject *d = jobj(o, "data");
            JsonObject *r = d ? jobj(d, op->follow ? "followUser" : "unfollowUser") : NULL;
            JsonObject *fe = r ? jobj(r, "error") : NULL;
            if (errs && json_array_get_length(errs)) err = g_strdup(jstr(json_array_get_object_element(errs, 0), "message"));
            else if (fe) err = g_strdup(jstr(fe, "code"));
            else ok = r != NULL;
        }
        g_object_unref(jp);
        g_bytes_unref(b);
    }
    if (!g_strcmp0(op->ch, login)) {
        busy = FALSE;
        if (ok) {
            following = op->follow;
            since_us = op->follow ? g_get_real_time() : 0;
        } else {
            char *t = g_strdup_printf("No se pudo %s: %s", op->follow ? "seguir" : "dejar de seguir",
                                      err ? err : e ? e->message : "error de Twitch");
            chat_notice(t);
            g_free(t);
        }
        update();
        if (ok) check_follow(); /* confirmar con Twitch */
    }
    g_clear_error(&e);
    g_free(err);
    g_free(op->ch);
    g_free(op);
}

static void gql_follow(gboolean follow) {
    if (!bid || !auth.token || busy) return;
    char *body = follow
        ? g_strdup_printf("{\"operationName\":\"FollowButton_FollowUser\",\"variables\":{\"input\":{\"disableNotifications\":false,"
                          "\"targetID\":\"%s\"}},\"extensions\":{\"persistedQuery\":{\"version\":1,\"sha256Hash\":\"" FOLLOW_HASH "\"}}}", bid)
        : g_strdup_printf("{\"operationName\":\"FollowButton_UnfollowUser\",\"variables\":{\"input\":{\"targetID\":\"%s\"}},"
                          "\"extensions\":{\"persistedQuery\":{\"version\":1,\"sha256Hash\":\"" UNFOLLOW_HASH "\"}}}", bid);
    SoupMessage *m = soup_message_new("POST", "https://gql.twitch.tv/gql");
    SoupMessageHeaders *h = soup_message_get_request_headers(m);
    char *a = g_strconcat("OAuth ", auth.token, NULL);
    soup_message_headers_replace(h, "Authorization", a);
    soup_message_headers_replace(h, "Client-Id", TV_CLIENT_ID);
    g_free(a);
    GBytes *bb = g_bytes_new_take(body, strlen(body));
    soup_message_set_request_body_from_bytes(m, "application/json", bb);
    g_bytes_unref(bb);
    Op *op = g_new0(Op, 1);
    op->ch = g_strdup(login);
    op->follow = follow;
    busy = TRUE;
    update();
    soup_session_send_and_read_async(http, m, G_PRIORITY_DEFAULT, NULL, gql_done, op);
    g_object_unref(m);
}

static void follow_clicked(GtkButton *b, gpointer _) {
    if (!following) { gql_follow(TRUE); return; }
    char *t = g_strdup_printf("¿Dejar de seguir a %s?", login);
    gtk_label_set_text(GTK_LABEL(confirm_lbl), t);
    g_free(t);
    gtk_popover_popup(GTK_POPOVER(confirm_pop));
}
static void unfollow_confirmed(GtkButton *b, gpointer _) {
    gtk_popover_popdown(GTK_POPOVER(confirm_pop));
    gql_follow(FALSE);
}

GtkWidget *social_widget(void) {
    box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    sub_lbl = gtk_label_new("");
    gtk_widget_add_css_class(sub_lbl, "subchip");
    gtk_widget_set_visible(sub_lbl, FALSE);
    follow_btn = gtk_button_new_with_label("♡ Seguir");
    gtk_widget_add_css_class(follow_btn, "follow");
    g_signal_connect(follow_btn, "clicked", G_CALLBACK(follow_clicked), NULL);
    confirm_pop = gtk_popover_new();
    gtk_widget_set_parent(confirm_pop, follow_btn);
    GtkWidget *cb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    confirm_lbl = gtk_label_new("");
    GtkWidget *yes = gtk_button_new_with_label("Dejar de seguir");
    gtk_widget_add_css_class(yes, "destructive-action");
    g_signal_connect(yes, "clicked", G_CALLBACK(unfollow_confirmed), NULL);
    gtk_box_append(GTK_BOX(cb), confirm_lbl);
    gtk_box_append(GTK_BOX(cb), yes);
    gtk_popover_set_child(GTK_POPOVER(confirm_pop), cb);
    gtk_box_append(GTK_BOX(box), sub_lbl);
    gtk_box_append(GTK_BOX(box), follow_btn);
    gtk_widget_set_visible(box, FALSE);
    return box;
}
