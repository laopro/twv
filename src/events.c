/* Arriba del chat, como en twitch.tv: mensaje fijado, encuesta, predicción y "compartir racha".
 * Estado por GQL; PubSub solo avisa que algo cambió (y se vuelve a pedir el estado). */
#include "twv.h"
#include <string.h>

static GtkWidget *box, *scroller;
static GtkWidget *pin_card, *poll_card, *pred_card, *streak_card;
static GtkWidget *poll_timer, *pred_timer, *pred_amount;
static char *login, *cid;
static char *pin_hidden, *streak_hidden, *poll_voted_id, *collapsed;
static gint64 poll_end_us, pred_lock_us; /* tiempo real (µs) */
static long balance = -1;
static SoupWebsocketConnection *ps;
static gboolean ps_connecting;
static guint ps_ping, ps_retry, refresh_src;
static JsonNode *last; /* última respuesta, para redibujar tras ocultar/plegar */

static void render(void);
static guint tick_src;
static gboolean timed; /* lo mostrado vence con el tiempo (resultado, encuesta terminada, fijado pagado) */
static gboolean tick(gpointer _);
static void ps_connect(void);

/* ---------- utilidades ---------- */

static char *short_num(gint64 n) {
    if (n >= 1000000) return g_strdup_printf("%.1fM", n / 1e6);
    if (n >= 10000) return g_strdup_printf("%.0fK", n / 1e3);
    if (n >= 1000) return g_strdup_printf("%.1fK", n / 1e3);
    return g_strdup_printf("%" G_GINT64_FORMAT, n);
}

static gint64 iso_us(const char *s) {
    if (!s) return 0;
    GDateTime *d = g_date_time_new_from_iso8601(s, NULL);
    if (!d) return 0;
    gint64 r = g_date_time_to_unix_usec(d);
    g_date_time_unref(d);
    return r;
}

static gint64 jint(JsonObject *o, const char *k) {
    if (!o || !json_object_has_member(o, k)) return 0;
    JsonNode *n = json_object_get_member(o, k);
    if (!JSON_NODE_HOLDS_VALUE(n)) return 0;
    if (json_node_get_value_type(n) == G_TYPE_STRING) return g_ascii_strtoll(json_node_get_string(n), NULL, 10);
    return json_node_get_int(n);
}

static char *mmss(gint64 us) {
    int s = us > 0 ? (int)(us / G_USEC_PER_SEC) : 0;
    return s >= 3600 ? g_strdup_printf("%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60)
                     : g_strdup_printf("%d:%02d", s / 60, s % 60);
}

static GtkWidget *label(const char *t, const char *cls) {
    GtkWidget *l = gtk_label_new(t);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
    if (cls) gtk_widget_add_css_class(l, cls);
    return l;
}

static void clear(GtkWidget *b) {
    GtkWidget *c;
    while ((c = gtk_widget_get_first_child(b))) gtk_box_remove(GTK_BOX(b), c);
}

/* respuesta de una mutación: NULL si salió bien; si no, el motivo */
static char *mut_error(JsonNode *r, const char *field) {
    JsonObject *o = r && JSON_NODE_HOLDS_OBJECT(r) ? json_node_get_object(r) : NULL;
    if (!o) return g_strdup("sin respuesta de Twitch");
    JsonArray *e = jarr(o, "errors");
    if (e && json_array_get_length(e)) return g_strdup(jstr(json_array_get_object_element(e, 0), "message"));
    JsonObject *f = jobj(jobj(o, "data"), field);
    if (!f) return g_strdup("error de Twitch");
    JsonObject *er = jobj(f, "error");
    return er ? g_strdup(jstr(er, "code")) : NULL;
}

static void free_cl(gpointer d, GClosure *c) { g_free(d); }

/* cabecera de tarjeta: icono + título + (temporizador) + plegar + cerrar */
static void toggle_collapse(GtkButton *b, gpointer id) {
    if (!g_strcmp0(collapsed, id)) g_clear_pointer(&collapsed, g_free);
    else { g_free(collapsed); collapsed = g_strdup(id); }
    render();
}

static GtkWidget *card_head(GtkWidget *card, const char *title, GtkWidget **timer, const char *id,
                            GCallback close_cb) {
    GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *t = gtk_label_new(title);
    gtk_widget_add_css_class(t, "ev-kind");
    gtk_label_set_xalign(GTK_LABEL(t), 0);
    gtk_box_append(GTK_BOX(h), t);
    GtkWidget *tm = gtk_label_new("");
    gtk_widget_add_css_class(tm, "ev-timer");
    gtk_widget_set_hexpand(tm, TRUE);
    gtk_label_set_xalign(GTK_LABEL(tm), 0);
    gtk_box_append(GTK_BOX(h), tm);
    if (timer) *timer = tm;
    if (id) {
        gboolean c = !g_strcmp0(collapsed, id);
        GtkWidget *b = gtk_button_new_from_icon_name(c ? "pan-down-symbolic" : "pan-up-symbolic");
        gtk_widget_add_css_class(b, "ev-x");
        gtk_widget_set_tooltip_text(b, c ? "Mostrar" : "Plegar");
        g_signal_connect_data(b, "clicked", G_CALLBACK(toggle_collapse), g_strdup(id), free_cl, 0);
        gtk_box_append(GTK_BOX(h), b);
    }
    if (close_cb) {
        GtkWidget *x = gtk_button_new_from_icon_name("window-close-symbolic");
        gtk_widget_add_css_class(x, "ev-x");
        gtk_widget_set_tooltip_text(x, "Ocultar");
        g_signal_connect(x, "clicked", close_cb, NULL);
        gtk_box_append(GTK_BOX(h), x);
    }
    gtk_box_append(GTK_BOX(card), h);
    return h;
}

/* ---------- mensaje fijado ---------- */

static void pin_close(GtkButton *b, gpointer _) {
    g_free(pin_hidden);
    pin_hidden = g_strdup(g_object_get_data(G_OBJECT(pin_card), "id"));
    gtk_widget_set_visible(pin_card, FALSE);
}

static void render_pin(JsonObject *ch) {
    clear(pin_card);
    JsonArray *e = jarr(jobj(ch, "pinnedChatMessages"), "edges");
    JsonObject *n = e && json_array_get_length(e) ? jobj(json_array_get_object_element(e, 0), "node") : NULL;
    gint64 ends = n ? iso_us(jstr(n, "endsAt")) : 0;
    JsonObject *pm = n ? jobj(n, "pinnedMessage") : NULL;
    if (!pm || (ends && ends < g_get_real_time()) || !g_strcmp0(pin_hidden, jstr(n, "id"))) {
        gtk_widget_set_visible(pin_card, FALSE);
        return;
    }
    g_object_set_data_full(G_OBJECT(pin_card), "id", g_strdup(jstr(n, "id")), g_free);
    if (ends) timed = TRUE;
    JsonObject *by = jobj(n, "pinnedBy");
    char *t = g_strdup_printf("📌 Fijado por %s", by && jstr(by, "displayName") ? jstr(by, "displayName") : "un moderador");
    card_head(pin_card, t, NULL, NULL, G_CALLBACK(pin_close));
    g_free(t);
    /* texto + emotes de Twitch (posiciones en caracteres, como el tag de IRC) */
    JsonObject *c = jobj(pm, "content");
    GString *text = g_string_new(NULL), *tag = g_string_new(NULL);
    JsonArray *fr = jarr(c, "fragments");
    glong pos = 0;
    for (guint i = 0; fr && i < json_array_get_length(fr); i++) {
        JsonObject *f = json_array_get_object_element(fr, i);
        const char *ft = jstr(f, "text");
        if (!ft) continue;
        glong len = g_utf8_strlen(ft, -1);
        JsonObject *fc = jobj(f, "content");
        if (fc && !g_strcmp0(jstr(fc, "__typename"), "Emote") && jstr(fc, "id") && len > 0)
            g_string_append_printf(tag, "%s%s:%ld-%ld", tag->len ? "/" : "", jstr(fc, "id"), pos, pos + len - 1);
        g_string_append(text, ft);
        pos += len;
    }
    if (!text->len && jstr(c, "text")) g_string_append(text, jstr(c, "text"));
    JsonObject *s = jobj(pm, "sender");
    MsgSpec ms = {.text = text->str, .emotes_tag = tag->len ? tag->str : NULL,
                  .name = s ? jstr(s, "displayName") : NULL, .color = s ? jstr(s, "chatColor") : NULL};
    GtkWidget *m = twv_msg_new(&ms);
    gtk_widget_add_css_class(m, "ev-msg");
    gtk_box_append(GTK_BOX(pin_card), m);
    g_string_free(text, TRUE);
    g_string_free(tag, TRUE);
    gtk_widget_set_visible(pin_card, TRUE);
}

/* ---------- encuesta ---------- */

static void vote_done(JsonNode *r, guint st, gpointer id) {
    char *e = mut_error(r, "voteInPoll");
    if (e) {
        char *t = g_strdup_printf("No se pudo votar: %s", e);
        chat_notice(t);
        g_free(t);
        g_clear_pointer(&poll_voted_id, g_free);
    }
    g_free(e);
    g_free(id);
    events_refresh_soon();
}

static void vote_clicked(GtkButton *b, gpointer _) {
    const char *poll = g_object_get_data(G_OBJECT(b), "poll"), *choice = g_object_get_data(G_OBJECT(b), "choice");
    if (!auth.token) { auth_login(app_window(), G_CALLBACK(chat_relogin), NULL); return; }
    g_free(poll_voted_id);
    poll_voted_id = g_strdup(poll);
    char *vid = g_uuid_string_random();
    JsonBuilder *jb = json_builder_new();
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "i");
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "pollID"); json_builder_add_string_value(jb, poll);
    json_builder_set_member_name(jb, "choiceID"); json_builder_add_string_value(jb, choice);
    json_builder_set_member_name(jb, "userID"); json_builder_add_string_value(jb, auth.user_id);
    json_builder_set_member_name(jb, "voteID"); json_builder_add_string_value(jb, vid);
    json_builder_end_object(jb);
    json_builder_end_object(jb);
    gql("mutation($i:VoteInPollInput!){ voteInPoll(input:$i){ error{ code } } }", json_builder_get_root(jb),
        vote_done, g_strdup(poll));
    g_object_unref(jb);
    g_free(vid);
    render();
}

static void render_poll(JsonObject *u) {
    clear(poll_card);
    poll_timer = NULL;
    poll_end_us = 0;
    JsonObject *p = jobj(u, "viewablePoll");
    const char *st = p ? jstr(p, "status") : NULL;
    gboolean active = !g_strcmp0(st, "ACTIVE");
    gint64 ended = p ? iso_us(jstr(p, "endedAt")) : 0;
    if (!p || (!active && ended && g_get_real_time() - ended > 90 * G_USEC_PER_SEC)) {
        gtk_widget_set_visible(poll_card, FALSE);
        return;
    }
    const char *id = jstr(p, "id");
    if (!active) timed = TRUE;
    card_head(poll_card, "📊 ENCUESTA", &poll_timer, id, NULL);
    poll_end_us = active ? g_get_real_time() + jint(p, "remainingDurationMilliseconds") * 1000 : 0;
    gtk_box_append(GTK_BOX(poll_card), label(jstr(p, "title"), "ev-title"));
    if (!g_strcmp0(collapsed, id)) { gtk_widget_set_visible(poll_card, TRUE); return; }
    gint64 total = jint(jobj(p, "votes"), "total");
    gboolean can_vote = active && g_strcmp0(poll_voted_id, id);
    JsonArray *ch = jarr(p, "choices");
    gint64 top = 0;
    for (guint i = 0; ch && i < json_array_get_length(ch); i++)
        top = MAX(top, jint(jobj(json_array_get_object_element(ch, i), "votes"), "total"));
    for (guint i = 0; ch && i < json_array_get_length(ch); i++) {
        JsonObject *c = json_array_get_object_element(ch, i);
        gint64 v = jint(jobj(c, "votes"), "total");
        double frac = total ? (double)v / total : 0;
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_add_css_class(row, "ev-choice");
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *name = label(jstr(c, "title"), NULL);
        gtk_widget_set_hexpand(name, TRUE);
        char *pc = g_strdup_printf("%.0f%% (%" G_GINT64_FORMAT ")", frac * 100, v);
        GtkWidget *pl = gtk_label_new(pc);
        g_free(pc);
        gtk_widget_add_css_class(pl, "ev-num");
        gtk_box_append(GTK_BOX(line), name);
        gtk_box_append(GTK_BOX(line), pl);
        GtkWidget *bar = gtk_progress_bar_new();
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), frac);
        gtk_widget_add_css_class(bar, "ev-bar");
        if (!active && v == top && top > 0) gtk_widget_add_css_class(bar, "win");
        gtk_box_append(GTK_BOX(row), line);
        gtk_box_append(GTK_BOX(row), bar);
        if (can_vote) {
            GtkWidget *b = gtk_button_new();
            gtk_button_set_child(GTK_BUTTON(b), row);
            gtk_widget_add_css_class(b, "ev-vote");
            gtk_widget_set_tooltip_text(b, "Votar");
            g_object_set_data_full(G_OBJECT(b), "poll", g_strdup(id), g_free);
            g_object_set_data_full(G_OBJECT(b), "choice", g_strdup(jstr(c, "id")), g_free);
            g_signal_connect(b, "clicked", G_CALLBACK(vote_clicked), NULL);
            gtk_box_append(GTK_BOX(poll_card), b);
        } else gtk_box_append(GTK_BOX(poll_card), row);
    }
    char *ft = g_strdup_printf("%" G_GINT64_FORMAT " %s%s", total, total == 1 ? "voto" : "votos",
                               !g_strcmp0(poll_voted_id, id) && active ? " · votaste" : "");
    gtk_box_append(GTK_BOX(poll_card), label(ft, "ev-foot"));
    g_free(ft);
    gtk_widget_set_visible(poll_card, TRUE);
}

/* ---------- predicción ---------- */

static void bet_done(JsonNode *r, guint st, gpointer _) {
    char *e = mut_error(r, "makePrediction");
    if (e) {
        const char *why = !strcmp(e, "NOT_ENOUGH_POINTS") ? "no tienes suficientes puntos"
                        : !strcmp(e, "EVENT_NOT_ACTIVE") ? "la predicción ya cerró" : e;
        char *t = g_strdup_printf("No se pudo predecir: %s", why);
        chat_notice(t);
        g_free(t);
    }
    g_free(e);
    events_refresh_soon();
}

static void bet_clicked(GtkButton *b, gpointer _) {
    if (!auth.token) { auth_login(app_window(), G_CALLBACK(chat_relogin), NULL); return; }
    int pts = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(pred_amount));
    if (pts <= 0) return;
    char *tx = g_uuid_string_random();
    JsonBuilder *jb = json_builder_new();
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "i");
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "eventID"); json_builder_add_string_value(jb, g_object_get_data(G_OBJECT(b), "event"));
    json_builder_set_member_name(jb, "outcomeID"); json_builder_add_string_value(jb, g_object_get_data(G_OBJECT(b), "outcome"));
    json_builder_set_member_name(jb, "points"); json_builder_add_int_value(jb, pts);
    json_builder_set_member_name(jb, "transactionID"); json_builder_add_string_value(jb, tx);
    json_builder_end_object(jb);
    json_builder_end_object(jb);
    gql("mutation($i:MakePredictionInput!){ makePrediction(input:$i){ error{ code } } }", json_builder_get_root(jb),
        bet_done, NULL);
    g_object_unref(jb);
    g_free(tx);
    gtk_widget_set_sensitive(GTK_WIDGET(b), FALSE);
}

static JsonObject *pick_prediction(JsonObject *ch) {
    JsonArray *a = jarr(ch, "activePredictionEvents");
    if (a && json_array_get_length(a)) return json_array_get_object_element(a, 0);
    a = jarr(ch, "lockedPredictionEvents");
    if (a && json_array_get_length(a)) return json_array_get_object_element(a, 0);
    JsonArray *e = jarr(jobj(ch, "resolvedPredictionEvents"), "edges");
    JsonObject *n = e && json_array_get_length(e) ? jobj(json_array_get_object_element(e, 0), "node") : NULL;
    if (!n) return NULL;
    /* el resultado se queda un rato (más si apostaste), como en twitch.tv */
    gboolean mine = jobj(jobj(n, "self"), "prediction") != NULL;
    gint64 age = g_get_real_time() - iso_us(jstr(n, "endedAt"));
    return age < (mine ? 10 : 3) * 60 * G_USEC_PER_SEC ? n : NULL;
}

static void render_pred(JsonObject *ch) {
    int keep = pred_amount ? gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(pred_amount)) : 0;
    clear(pred_card);
    pred_timer = pred_amount = NULL;
    pred_lock_us = 0;
    JsonObject *p = pick_prediction(ch);
    if (!p) { gtk_widget_set_visible(pred_card, FALSE); return; }
    const char *id = jstr(p, "id"), *st = jstr(p, "status");
    gboolean active = !g_strcmp0(st, "ACTIVE"), resolved = !g_strcmp0(st, "RESOLVED");
    gboolean canceled = st && g_str_has_prefix(st, "CANCEL");
    if (resolved || canceled) timed = TRUE;
    card_head(pred_card, "🔮 PREDICCIÓN", &pred_timer, id, NULL);
    pred_lock_us = active ? iso_us(jstr(p, "createdAt")) + jint(p, "predictionWindowSeconds") * G_USEC_PER_SEC : 0;
    if (!active)
        gtk_label_set_text(GTK_LABEL(pred_timer), resolved ? "· Resultado" : canceled ? "· Cancelada, puntos devueltos"
                                                                         : "· Cerrada, esperando resultado");
    gtk_box_append(GTK_BOX(pred_card), label(jstr(p, "title"), "ev-title"));
    if (!g_strcmp0(collapsed, id)) { gtk_widget_set_visible(pred_card, TRUE); return; }

    JsonObject *mine = jobj(jobj(p, "self"), "prediction");
    const char *my_out = mine ? jstr(jobj(mine, "outcome"), "id") : NULL;
    const char *win = jstr(jobj(p, "winningOutcome"), "id");
    JsonArray *oc = jarr(p, "outcomes");
    guint n = oc ? json_array_get_length(oc) : 0;
    gint64 total = 0;
    for (guint i = 0; i < n; i++) total += jint(json_array_get_object_element(oc, i), "totalPoints");
    gboolean can_bet = active && !mine && auth.token;
    for (guint i = 0; i < n; i++) {
        JsonObject *o = json_array_get_object_element(oc, i);
        gint64 pts = jint(o, "totalPoints"), us = jint(o, "totalUsers");
        const char *col = n == 2 && i == 1 ? "pink" : "blue"; /* twitch: azul/rosa con 2, azul con más */
        if (!g_strcmp0(jstr(o, "color"), "PINK")) col = "pink";
        gboolean is_win = win && !g_strcmp0(win, jstr(o, "id"));
        gboolean is_mine = my_out && !g_strcmp0(my_out, jstr(o, "id"));
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_add_css_class(row, "ev-outcome");
        gtk_widget_add_css_class(row, col);
        if (resolved && !is_win) gtk_widget_add_css_class(row, "lost");
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        char *nt = g_strdup_printf("%s%s%s", is_win ? "🏆 " : "", jstr(o, "title"), is_mine ? "  ← tu apuesta" : "");
        GtkWidget *name = label(nt, "ev-oname");
        g_free(nt);
        gtk_widget_set_hexpand(name, TRUE);
        char *pc = g_strdup_printf("%.0f%%", total ? pts * 100.0 / total : 0);
        GtkWidget *pl = gtk_label_new(pc);
        g_free(pc);
        gtk_widget_add_css_class(pl, "ev-pct");
        gtk_box_append(GTK_BOX(line), name);
        gtk_box_append(GTK_BOX(line), pl);
        GtkWidget *bar = gtk_progress_bar_new();
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), total ? (double)pts / total : 0);
        gtk_widget_add_css_class(bar, "ev-bar");
        char *sp = short_num(pts);
        char *stats = pts ? g_strdup_printf("%s pts · 1:%.2f · %" G_GINT64_FORMAT " 👤", sp, (double)total / pts, us)
                          : g_strdup_printf("0 pts · %" G_GINT64_FORMAT " 👤", us);
        g_free(sp);
        gtk_box_append(GTK_BOX(row), line);
        gtk_box_append(GTK_BOX(row), bar);
        GtkWidget *sl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *stl = label(stats, "ev-num");
        gtk_widget_set_hexpand(stl, TRUE);
        g_free(stats);
        gtk_box_append(GTK_BOX(sl), stl);
        if (can_bet) {
            GtkWidget *b = gtk_button_new_with_label("Predecir");
            gtk_widget_add_css_class(b, "ev-bet");
            gtk_widget_add_css_class(b, col);
            g_object_set_data_full(G_OBJECT(b), "event", g_strdup(id), g_free);
            g_object_set_data_full(G_OBJECT(b), "outcome", g_strdup(jstr(o, "id")), g_free);
            g_signal_connect(b, "clicked", G_CALLBACK(bet_clicked), NULL);
            gtk_box_append(GTK_BOX(sl), b);
        }
        gtk_box_append(GTK_BOX(row), sl);
        gtk_box_append(GTK_BOX(pred_card), row);
    }
    if (can_bet) {
        GtkWidget *r = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *al = gtk_label_new("Apostar");
        gtk_widget_add_css_class(al, "ev-foot");
        gtk_box_append(GTK_BOX(r), al);
        double max = balance > 0 ? MIN(balance, 250000) : 250000;
        pred_amount = gtk_spin_button_new_with_range(1, max, 10);
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(pred_amount), keep > 0 ? MIN(keep, max) : MIN(100, max));
        gtk_box_append(GTK_BOX(r), pred_amount);
        if (balance >= 0) {
            char *b = short_num(balance), *t = g_strdup_printf("tienes %s", b);
            GtkWidget *tl = gtk_label_new(t);
            gtk_widget_add_css_class(tl, "ev-foot");
            gtk_box_append(GTK_BOX(r), tl);
            g_free(b);
            g_free(t);
        }
        gtk_box_append(GTK_BOX(pred_card), r);
    } else if (mine) {
        char *sp = short_num(jint(mine, "points"));
        char *t = resolved ? g_strdup_printf(!g_strcmp0(win, my_out) ? "¡Ganaste! Apostaste %s pts" : "Perdiste %s pts", sp)
                           : g_strdup_printf("Apostaste %s pts", sp);
        gtk_box_append(GTK_BOX(pred_card), label(t, "ev-foot"));
        g_free(t);
        g_free(sp);
    } else if (active && !auth.token) {
        gtk_box_append(GTK_BOX(pred_card), label("Inicia sesión para predecir", "ev-foot"));
    }
    gtk_widget_set_visible(pred_card, TRUE);
}

/* ---------- racha ---------- */

static void streak_close(GtkButton *b, gpointer _) {
    g_free(streak_hidden);
    streak_hidden = g_strdup(g_object_get_data(G_OBJECT(streak_card), "id"));
    gtk_widget_set_visible(streak_card, FALSE);
}

static void share_done(JsonNode *r, guint st, gpointer _) {
    char *e = mut_error(r, "shareViewerMilestone");
    if (e) {
        char *t = g_strdup_printf("No se pudo compartir la racha: %s", e);
        chat_notice(t);
        g_free(t);
        g_free(e);
    } else streak_close(NULL, NULL);
    events_refresh_soon();
}

static char *share_mid; /* hito que se puede compartir (o NULL) */

void events_share_streak(void) {
    const char *mid = share_mid;
    if (!mid || !cid) return;
    JsonBuilder *jb = json_builder_new();
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "i");
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "milestoneID"); json_builder_add_string_value(jb, mid);
    json_builder_set_member_name(jb, "channelID"); json_builder_add_string_value(jb, cid);
    json_builder_end_object(jb);
    json_builder_end_object(jb);
    gql("mutation($i:ShareViewerMilestoneInput!){ shareViewerMilestone(input:$i){ error{ code } } }",
        json_builder_get_root(jb), share_done, NULL);
    g_object_unref(jb);
    g_clear_pointer(&share_mid, g_free);
    gtk_widget_set_visible(streak_card, FALSE);
    points_set_streak(-1, NULL, 0, FALSE);
}

static void share_clicked(GtkButton *b, gpointer _) { events_share_streak(); }

static void render_streak(JsonObject *ch) {
    clear(streak_card);
    JsonArray *a = jarr(jobj(ch, "self"), "viewerMilestones");
    JsonObject *m = NULL, *any = NULL;
    for (guint i = 0; a && i < json_array_get_length(a); i++) {
        JsonObject *o = json_array_get_object_element(a, i);
        if (g_strcmp0(jstr(o, "category"), "WATCH_STREAK")) continue;
        any = o;
        if (!g_strcmp0(jstr(o, "shareStatus"), "CAN_SHARE")) m = o;
    }
    /* mini resumen en el menú de puntos */
    g_free(share_mid);
    share_mid = m ? g_strdup(jstr(m, "id")) : NULL;
    JsonObject *wm = jobj(jobj(ch, "self"), "watchStreakMilestone");
    points_set_streak(any ? (int)jint(any, "value") : 0, jstr(wm, "state"), (int)jint(wm, "watchStreakThreshold"), m != NULL);
    if (!m || !g_strcmp0(streak_hidden, jstr(m, "id"))) { gtk_widget_set_visible(streak_card, FALSE); return; }
    g_object_set_data_full(G_OBJECT(streak_card), "id", g_strdup(jstr(m, "id")), g_free);
    GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    char *t = g_strdup_printf("🔥 ¡Racha de %s directos seguidos!", jstr(m, "value") ? jstr(m, "value") : "?");
    GtkWidget *l = label(t, "ev-title");
    g_free(t);
    gtk_widget_set_hexpand(l, TRUE);
    gtk_widget_set_valign(l, GTK_ALIGN_CENTER);
    GtkWidget *b = gtk_button_new_with_label("Compartir");
    gtk_widget_add_css_class(b, "ev-share");
    gtk_widget_set_tooltip_text(b, "Anunciar tu racha en el chat (funciona aunque el chat esté restringido)");
    g_signal_connect(b, "clicked", G_CALLBACK(share_clicked), NULL);
    GtkWidget *x = gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_widget_add_css_class(x, "ev-x");
    g_signal_connect(x, "clicked", G_CALLBACK(streak_close), NULL);
    gtk_box_append(GTK_BOX(h), l);
    gtk_box_append(GTK_BOX(h), b);
    gtk_box_append(GTK_BOX(h), x);
    gtk_box_append(GTK_BOX(streak_card), h);
    gtk_widget_set_visible(streak_card, TRUE);
}

/* ---------- estado ---------- */

static void render(void) {
    JsonObject *u = last && JSON_NODE_HOLDS_OBJECT(last) ? jobj(jobj(json_node_get_object(last), "data"), "user") : NULL;
    JsonObject *ch = jobj(u, "channel");
    JsonObject *cp = jobj(jobj(ch, "self"), "communityPoints");
    if (cp && json_object_has_member(cp, "balance")) balance = jint(cp, "balance");
    timed = FALSE;
    render_streak(ch);
    render_pin(ch);
    render_poll(u);
    render_pred(ch);
    if ((poll_end_us || pred_lock_us) && !tick_src) { tick_src = g_timeout_add_seconds(1, tick, NULL); tick(NULL); }
    gtk_widget_set_visible(scroller, gtk_widget_get_visible(pin_card) || gtk_widget_get_visible(poll_card) ||
                                     gtk_widget_get_visible(pred_card) || gtk_widget_get_visible(streak_card));
}

static gboolean tick(gpointer _) {
    gint64 now = g_get_real_time();
    if (!poll_end_us && !pred_lock_us) { tick_src = 0; return G_SOURCE_REMOVE; } /* sin cuenta regresiva */
    if (poll_timer && poll_end_us) {
        char *s = mmss(poll_end_us - now), *t = g_strdup_printf("· %s", s);
        gtk_label_set_text(GTK_LABEL(poll_timer), t);
        g_free(s); g_free(t);
    }
    if (pred_timer && pred_lock_us) {
        char *s = mmss(pred_lock_us - now), *t = g_strdup_printf("· cierra en %s", s);
        gtk_label_set_text(GTK_LABEL(pred_timer), t);
        g_free(s); g_free(t);
    }
    if ((poll_end_us && now > poll_end_us + 2 * G_USEC_PER_SEC) || (pred_lock_us && now > pred_lock_us + 2 * G_USEC_PER_SEC)) {
        poll_end_us = pred_lock_us = 0;
        events_refresh_soon();
    }
    return G_SOURCE_CONTINUE;
}

#define PRED "id title status createdAt endedAt predictionWindowSeconds winningOutcome{ id } " \
             "outcomes{ id title color totalPoints totalUsers }"

static char *last_raw;

static void got(JsonNode *r, guint st, gpointer id) {
    if (g_strcmp0(id, cid) || !r) { g_free(id); return; }
    g_free(id);
    /* sin cambios (lo normal): no rehacer los widgets */
    JsonObject *o = JSON_NODE_HOLDS_OBJECT(r) ? json_node_get_object(r) : NULL;
    if (o) json_object_remove_member(o, "extensions");
    char *raw = json_to_string(r, FALSE);
    if (!g_strcmp0(raw, last_raw) && !timed) { g_free(raw); return; }
    g_free(last_raw);
    last_raw = raw;
    if (last) json_node_unref(last);
    last = json_node_copy(r);
    render();
}

static gboolean do_refresh(gpointer _) {
    refresh_src = 0;
    if (!cid) return G_SOURCE_REMOVE;
    gboolean me = auth.token != NULL;
    char *q = g_strdup_printf(
        "query($id:ID!){ user(id:$id){ viewablePoll{ id title status endedAt remainingDurationMilliseconds "
        "votes{ total } choices{ id title votes{ total } } } "
        "channel{ pinnedChatMessages(first:1){ edges{ node{ id endsAt pinnedBy{ displayName } pinnedMessage{ "
        "content{ text fragments{ text content{ __typename ... on Emote{ id } } } } sender{ displayName chatColor } } } } } "
        "activePredictionEvents{ ...P } lockedPredictionEvents{ ...P } resolvedPredictionEvents(first:1){ edges{ node{ ...P } } } "
        "%s } } } fragment P on PredictionEvent { " PRED " %s }",
        me ? "self{ viewerMilestones{ id category value shareStatus } watchStreakMilestone{ state watchStreakThreshold } communityPoints{ balance } }" : "",
        me ? "self{ prediction{ points outcome{ id } } }" : "");
    JsonBuilder *jb = json_builder_new();
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "id");
    json_builder_add_string_value(jb, cid);
    json_builder_end_object(jb);
    gql(q, json_builder_get_root(jb), got, g_strdup(cid));
    g_object_unref(jb);
    g_free(q);
    return G_SOURCE_REMOVE;
}

void events_refresh_soon(void) {
    if (!refresh_src) refresh_src = g_timeout_add(1200, do_refresh, NULL);
}

static gboolean slow_refresh(gpointer _) {
    events_refresh_soon(); /* por si PubSub se cae: igual se actualiza */
    return G_SOURCE_CONTINUE;
}

/* ---------- PubSub (solo como timbre) ---------- */

static void ps_send(const char *t) {
    if (ps && soup_websocket_connection_get_state(ps) == SOUP_WEBSOCKET_STATE_OPEN) soup_websocket_connection_send_text(ps, t);
}

static gboolean ps_ping_cb(gpointer _) {
    ps_send("{\"type\":\"PING\"}");
    return G_SOURCE_CONTINUE;
}

static void ps_message(SoupWebsocketConnection *c, int type, GBytes *b, gpointer _) {
    gsize n;
    const char *d = g_bytes_get_data(b, &n);
    if (g_strstr_len(d, n, "\"MESSAGE\"")) events_refresh_soon();
    else if (g_strstr_len(d, n, "\"RECONNECT\"")) soup_websocket_connection_close(c, 1000, NULL);
}

static gboolean ps_retry_cb(gpointer _) {
    ps_retry = 0;
    ps_connect();
    return G_SOURCE_REMOVE;
}

static void ps_closed(SoupWebsocketConnection *c, gpointer _) {
    if (c != ps) return;
    g_clear_object(&ps);
    if (ps_ping) { g_source_remove(ps_ping); ps_ping = 0; }
    if (cid && !ps_retry) ps_retry = g_timeout_add_seconds(15, ps_retry_cb, NULL);
}

static void ps_listen(void) {
    if (!cid) return;
    char *t = g_strdup_printf("{\"type\":\"LISTEN\",\"nonce\":\"twv\",\"data\":{\"topics\":[\"predictions-channel-v1.%s\","
                              "\"pinned-chat-updates-v1.%s\",\"polls.%s\"]}}", cid, cid, cid);
    ps_send(t);
    g_free(t);
}

static void ps_ready(GObject *src, GAsyncResult *res, gpointer _) {
    ps_connecting = FALSE;
    SoupWebsocketConnection *c = soup_session_websocket_connect_finish(SOUP_SESSION(src), res, NULL);
    if (!c) {
        if (cid && !ps_retry) ps_retry = g_timeout_add_seconds(30, ps_retry_cb, NULL);
        return;
    }
    ps = c;
    soup_websocket_connection_set_max_incoming_payload_size(ps, 0);
    g_signal_connect(ps, "message", G_CALLBACK(ps_message), NULL);
    g_signal_connect(ps, "closed", G_CALLBACK(ps_closed), NULL);
    ps_ping = g_timeout_add_seconds(240, ps_ping_cb, NULL);
    ps_listen();
}

static void ps_connect(void) {
    if (ps || ps_connecting || !cid) return;
    ps_connecting = TRUE;
    SoupMessage *m = soup_message_new("GET", "wss://pubsub-edge.twitch.tv/v1");
    soup_session_websocket_connect_async(http, m, NULL, NULL, G_PRIORITY_DEFAULT, NULL, ps_ready, NULL);
    g_object_unref(m);
}

/* ---------- público ---------- */

const char *events_channel_id(void) { return cid; }

void events_set_channel(const char *lg, const char *id) {
    if (!id || !g_strcmp0(id, cid)) return;
    if (ps && cid) {
        char *t = g_strdup_printf("{\"type\":\"UNLISTEN\",\"nonce\":\"twv\",\"data\":{\"topics\":[\"predictions-channel-v1.%s\","
                                  "\"pinned-chat-updates-v1.%s\",\"polls.%s\"]}}", cid, cid, cid);
        ps_send(t);
        g_free(t);
    }
    g_free(cid);
    cid = g_strdup(id);
    g_free(login);
    login = g_strdup(lg);
    if (last) { json_node_unref(last); last = NULL; }
    g_clear_pointer(&last_raw, g_free);
    render();
    do_refresh(NULL);
    if (ps) ps_listen();
    else ps_connect();
}

GtkWidget *events_new(void) {
    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(box, "events");
    streak_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    pin_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    poll_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    pred_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *cards[] = {streak_card, pin_card, pred_card, poll_card};
    for (int i = 0; i < 4; i++) {
        gtk_widget_add_css_class(cards[i], "ev-card");
        gtk_widget_set_visible(cards[i], FALSE);
        gtk_box_append(GTK_BOX(box), cards[i]);
    }
    gtk_widget_add_css_class(streak_card, "streak");
    scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 340);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), box);
    gtk_widget_set_visible(scroller, FALSE);
    g_timeout_add_seconds(60, slow_refresh, NULL);
    return scroller;
}
