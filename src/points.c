/* Panel de puntos de canal: corre miner_bridge.py solo mientras la app está abierta. */
#include "twv.h"
#include <signal.h>
#include <string.h>
#include <stdlib.h>

#define WATCH_CYCLE 300 /* Twitch da +10 cada 5 min viendo */
#define FEED_MAX 4

static GtkWidget *pbtn, *pbtn_amt, *pbtn_gain; /* botón compacto junto al chat, como en twitch.tv */
static GtkWidget *card, *state_lbl, *total_lbl, *sess_lbl, *bar, *next_lbl, *feed, *login_btn;
static GSubprocess *proc;
static GDataInputStream *reader;
static GCancellable *cancel;
static char *channel;
static long balance = -1, session_gain;
static gint64 t_start, t_last_watch;
static gboolean online, stopping;
static gint64 watched; /* segundos viendo con el canal en vivo */
static guint restart_id;
static int feed_n;

/* 26100 → "26.1 K", como lo abrevia Twitch */
static char *compact(long v) {
    if (v < 0) return g_strdup("—");
    if (v < 1000) return g_strdup_printf("%ld", v);
    double d = v >= 1000000 ? v / 1e6 : v / 1e3;
    char *s = d < 100 ? g_strdup_printf("%.1f", d) : g_strdup_printf("%.0f", d);
    if (g_str_has_suffix(s, ".0")) s[strlen(s) - 2] = 0;
    char *r = g_strdup_printf("%s %s", s, v >= 1000000 ? "M" : "K");
    g_free(s);
    return r;
}

static void set_total(long v) {
    balance = v;
    char *s = v >= 0 ? fmt_points(v) : g_strdup("—");
    gtk_label_set_text(GTK_LABEL(total_lbl), s);
    g_free(s);
    if (pbtn_amt) {
        char *c = compact(v);
        gtk_label_set_text(GTK_LABEL(pbtn_amt), c);
        g_free(c);
    }
}

static void set_state(const char *t, const char *css) {
    gtk_label_set_text(GTK_LABEL(state_lbl), t);
    if (pbtn) {
        char *tip = g_strdup_printf("Puntos de canal · %s", t);
        gtk_widget_set_tooltip_text(pbtn, tip);
        g_free(tip);
        if (css && !strcmp(css, "err")) gtk_widget_add_css_class(pbtn, "err");
        else gtk_widget_remove_css_class(pbtn, "err");
    }
    gtk_widget_remove_css_class(state_lbl, "on");
    gtk_widget_remove_css_class(state_lbl, "off");
    gtk_widget_remove_css_class(state_lbl, "err");
    if (css) gtk_widget_add_css_class(state_lbl, css);
}

static const char *reason_es(const char *r) {
    if (!strcmp(r, "WATCH")) return "5 min viendo";
    if (!strcmp(r, "CLAIM")) return "Cofre de bonus";
    if (!strcmp(r, "WATCH_STREAK")) return "Racha de visualización";
    if (!strcmp(r, "RAID")) return "Raid";
    if (!strcmp(r, "PREDICTION")) return "Predicción";
    if (!strcmp(r, "REFUND")) return "Reembolso";
    return r;
}

static void feed_add(int pts, const char *reason) {
    GDateTime *now = g_date_time_new_now_local();
    char *hm = g_date_time_format(now, "%H:%M");
    g_date_time_unref(now);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(row, "feed-row");
    GtkWidget *t = gtk_label_new(hm), *p = gtk_label_new(NULL), *r = gtk_label_new(reason_es(reason));
    char *ps = g_strdup_printf("+%d", pts);
    gtk_label_set_text(GTK_LABEL(p), ps);
    g_free(ps);
    gtk_widget_add_css_class(t, "dim-label");
    gtk_widget_add_css_class(p, "gain");
    gtk_label_set_xalign(GTK_LABEL(r), 0);
    gtk_label_set_ellipsize(GTK_LABEL(r), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(r, TRUE);
    gtk_box_append(GTK_BOX(row), t);
    gtk_box_append(GTK_BOX(row), p);
    gtk_box_append(GTK_BOX(row), r);
    gtk_box_prepend(GTK_BOX(feed), row);
    g_free(hm);
    if (++feed_n > FEED_MAX) {
        gtk_box_remove(GTK_BOX(feed), gtk_widget_get_last_child(feed));
        feed_n--;
    }
    gtk_widget_set_visible(feed, TRUE);
}

static void update_session(void) {
    double hrs = (g_get_monotonic_time() - t_start) / 3.6e9;
    char *g = fmt_points(session_gain);
    char w[32];
    g_snprintf(w, sizeof w, "%" G_GINT64_FORMAT "h %02dm viendo", watched / 3600, (int)(watched / 60 % 60));
    char *t = hrs > 0.08 && session_gain > 0
                  ? g_strdup_printf("+%s · ≈ +%ld/h · %s", g, (long)(session_gain / hrs), w)
                  : g_strdup_printf("+%s esta sesión · %s", g, w);
    gtk_label_set_text(GTK_LABEL(sess_lbl), t);
    g_free(t);
    g_free(g);
}

static gboolean tick(gpointer _) {
    if (proc && online) {
        watched++;
        if (watched % 60 == 0) update_session();
    }
    if (!proc || !online || !t_last_watch) {
        gtk_level_bar_set_value(GTK_LEVEL_BAR(bar), 0);
        gtk_label_set_text(GTK_LABEL(next_lbl), online ? "esperando primer +10…" : "");
        return G_SOURCE_CONTINUE;
    }
    int el = (g_get_monotonic_time() - t_last_watch) / G_USEC_PER_SEC;
    int left = WATCH_CYCLE - el % WATCH_CYCLE;
    gtk_level_bar_set_value(GTK_LEVEL_BAR(bar), (double)(el % WATCH_CYCLE) / WATCH_CYCLE);
    char t[64];
    g_snprintf(t, sizeof t, "próximos +10 en ~%d:%02d", left / 60, left % 60);
    gtk_label_set_text(GTK_LABEL(next_lbl), t);
    return G_SOURCE_CONTINUE;
}

static void unflash(gpointer _) {
    gtk_widget_remove_css_class(total_lbl, "flash");
    if (pbtn_gain) gtk_widget_set_visible(pbtn_gain, FALSE);
}

static void handle(const char *line) {
    JsonParser *jp = json_parser_new();
    if (!json_parser_load_from_data(jp, line, -1, NULL)) goto out;
    JsonObject *o = json_node_get_object(json_parser_get_root(jp));
    const char *type = jstr(o, "type");
    if (!type) goto out;
    if (!strcmp(type, "status")) {
        set_total(json_object_get_int_member(o, "points"));
        online = json_object_get_boolean_member(o, "online");
        set_state(online ? "● sumando puntos" : "○ canal offline", online ? "on" : "off");
        if (online && !t_last_watch) t_last_watch = g_get_monotonic_time();
    } else if (!strcmp(type, "gain")) {
        int pts = json_object_get_int_member(o, "points");
        const char *r = jstr(o, "reason");
        session_gain += pts;
        if (balance >= 0) set_total(balance + pts);
        if (r && !strcmp(r, "WATCH")) t_last_watch = g_get_monotonic_time();
        feed_add(pts, r ? r : "?");
        update_session();
        gtk_widget_add_css_class(total_lbl, "flash");
        if (pbtn_gain) { /* "+10" junto al saldo, como en twitch.tv */
            char t[24];
            g_snprintf(t, sizeof t, "+%d", pts);
            gtk_label_set_text(GTK_LABEL(pbtn_gain), t);
            gtk_widget_set_visible(pbtn_gain, TRUE);
        }
        g_timeout_add_once(3000, unflash, NULL);
    } else if (!strcmp(type, "warn")) {
        const char *m = jstr(o, "msg");
        if (m && strstr(m, "BADAUTH")) {
            set_state("✖ sesión inválida", "err");
            gtk_widget_set_visible(login_btn, TRUE);
        }
        gtk_widget_set_tooltip_text(state_lbl, m);
    } else if (!strcmp(type, "log")) {
        gtk_widget_set_tooltip_text(state_lbl, jstr(o, "msg"));
    }
out:
    g_object_unref(jp);
}

static gboolean restart_cb(gpointer _) {
    restart_id = 0;
    if (!stopping) points_start(NULL);
    return G_SOURCE_REMOVE;
}

static void read_line(GObject *src, GAsyncResult *res, gpointer _) {
    GError *e = NULL;
    char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, NULL, &e);
    if (!line) {
        if (!g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED) && src == (GObject *)reader) {
            set_state("✖ el miner se cerró — reiniciando…", "err");
            online = FALSE;
            if (!stopping && !restart_id) restart_id = g_timeout_add_seconds(10, restart_cb, NULL);
        }
        g_clear_error(&e);
        return;
    }
    if (src == (GObject *)reader) handle(line);
    g_free(line);
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_LOW, cancel, read_line, NULL);
}

static gboolean force_kill(gpointer p) {
    GSubprocess *sp = p;
    if (!g_subprocess_get_if_exited(sp) && !g_subprocess_get_if_signaled(sp)) g_subprocess_force_exit(sp);
    g_object_unref(sp);
    return G_SOURCE_REMOVE;
}

void points_stop(void) {
    stopping = TRUE;
    if (restart_id) { g_source_remove(restart_id); restart_id = 0; }
    if (cancel) { g_cancellable_cancel(cancel); g_clear_object(&cancel); }
    g_clear_object(&reader);
    if (proc) {
        g_subprocess_send_signal(proc, SIGINT);
        g_timeout_add(2500, force_kill, proc);
        proc = NULL;
    }
    online = FALSE;
    stopping = FALSE;
}

/* salida de la app: no esperar */
static void points_kill_now(void) {
    if (proc) g_subprocess_force_exit(proc);
}

static gboolean have_session(void) {
    if (!auth.login) return FALSE;
    char *ck = cookie_path(auth.login);
    gboolean ok = g_file_test(ck, G_FILE_TEST_EXISTS);
    g_free(ck);
    return ok;
}

void points_start(const char *ch) {
    points_stop();
    if (ch) {
        if (g_strcmp0(ch, channel)) watched = 0;
        g_free(channel);
        channel = g_ascii_strdown(ch, -1);
    }
    if (!channel) return;
    if (ch) { /* canal nuevo: reiniciar estadísticas (un reinicio del miner las conserva) */
        set_total(-1);
        session_gain = 0;
        t_start = g_get_monotonic_time();
        t_last_watch = 0;
        while (feed_n) { gtk_box_remove(GTK_BOX(feed), gtk_widget_get_first_child(feed)); feed_n--; }
        gtk_widget_set_visible(feed, FALSE);
    }
    update_session();
    if (!have_session()) {
        set_state("Inicia sesión para sumar puntos", "off");
        gtk_widget_set_visible(login_btn, TRUE);
        return;
    }
    gtk_widget_set_visible(login_btn, FALSE);
    char *py = python_path();
    char *bridge = g_build_filename(data_dir(), "miner_bridge.py", NULL);
    GError *e = NULL;
    proc = spawn(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &e, py,
                            "-u", bridge, auth.login, channel, NULL);
    g_free(py);
    g_free(bridge);
    if (!proc) {
        set_state("✖ no se pudo iniciar el miner", "err");
        gtk_widget_set_tooltip_text(state_lbl, e->message);
        g_clear_error(&e);
        return;
    }
    set_state("conectando…", NULL);
    cancel = g_cancellable_new();
    reader = g_data_input_stream_new(g_subprocess_get_stdout_pipe(proc));
    g_data_input_stream_read_line_async(reader, G_PRIORITY_LOW, cancel, read_line, NULL);
}

static void after_login(gpointer _) {
    chat_relogin();
    points_start(NULL);
}

static void login_clicked(GtkButton *b, gpointer _) {
    auth_login(app_window(), G_CALLBACK(after_login), NULL);
}

static void on_destroy(GtkWidget *w, gpointer _) { points_kill_now(); }

static GtkWidget *streak_row, *streak_lbl, *streak_sub, *streak_btn;

/* n = directos seguidos (0 = sin racha); state: ACTIVE / SUSPENDED (en riesgo) */
void points_set_streak(int n, const char *state, int next, gboolean can_share) {
    if (!streak_row) return;
    gboolean risk = !g_strcmp0(state, "SUSPENDED");
    if (n <= 0 || (!risk && g_strcmp0(state, "ACTIVE"))) { gtk_widget_set_visible(streak_row, FALSE); return; }
    char *t = g_strdup_printf("🔥 Racha de %d %s", n, n == 1 ? "directo" : "directos");
    gtk_label_set_text(GTK_LABEL(streak_lbl), t);
    g_free(t);
    char *sub;
    if (risk) sub = g_strdup("⚠ En riesgo: te perdiste un directo. Mira un clip o el VOD para salvarla");
    else if (next > n) sub = g_strdup_printf("Faltan %d %s para el próximo mensaje de racha (%d)", next - n,
                                             next - n == 1 ? "directo" : "directos", next);
    else sub = g_strdup("Directos seguidos que viste en este canal");
    gtk_label_set_text(GTK_LABEL(streak_sub), sub);
    g_free(sub);
    gtk_widget_set_visible(streak_btn, can_share);
    gtk_widget_set_sensitive(streak_btn, TRUE);
    gtk_widget_set_visible(streak_row, TRUE);
}

GtkWidget *points_new(void) {
    card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_add_css_class(card, "points");
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *title = gtk_label_new("PUNTOS DE CANAL");
    gtk_widget_add_css_class(title, "ptitle");
    gtk_widget_set_hexpand(title, TRUE);
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    state_lbl = gtk_label_new("");
    gtk_widget_add_css_class(state_lbl, "pstate");
    gtk_box_append(GTK_BOX(head), title);
    gtk_box_append(GTK_BOX(head), state_lbl);

    GtkWidget *mid = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    total_lbl = gtk_label_new("—");
    gtk_widget_add_css_class(total_lbl, "ptotal");
    sess_lbl = gtk_label_new("");
    gtk_widget_add_css_class(sess_lbl, "psess");
    gtk_label_set_xalign(GTK_LABEL(sess_lbl), 0);
    gtk_widget_set_valign(sess_lbl, GTK_ALIGN_BASELINE_CENTER);
    gtk_widget_set_valign(total_lbl, GTK_ALIGN_BASELINE_CENTER);
    login_btn = gtk_button_new_with_label("Iniciar sesión");
    gtk_widget_add_css_class(login_btn, "suggested-action");
    gtk_widget_set_visible(login_btn, FALSE);
    gtk_widget_set_hexpand(sess_lbl, TRUE);
    g_signal_connect(login_btn, "clicked", G_CALLBACK(login_clicked), NULL);
    gtk_box_append(GTK_BOX(mid), total_lbl);
    gtk_box_append(GTK_BOX(mid), sess_lbl);
    gtk_box_append(GTK_BOX(mid), login_btn);

    bar = gtk_level_bar_new();
    gtk_widget_add_css_class(bar, "pbar");
    next_lbl = gtk_label_new("");
    gtk_widget_add_css_class(next_lbl, "pnext");
    gtk_label_set_xalign(GTK_LABEL(next_lbl), 0);

    /* racha de visualización (la llena events.c) */
    streak_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(streak_row, "pstreak");
    GtkWidget *sv = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(sv, TRUE);
    streak_lbl = gtk_label_new("");
    gtk_widget_add_css_class(streak_lbl, "pstreak-n");
    gtk_label_set_xalign(GTK_LABEL(streak_lbl), 0);
    streak_sub = gtk_label_new("");
    gtk_widget_add_css_class(streak_sub, "pnext");
    gtk_label_set_xalign(GTK_LABEL(streak_sub), 0);
    gtk_label_set_wrap(GTK_LABEL(streak_sub), TRUE);
    gtk_box_append(GTK_BOX(sv), streak_lbl);
    gtk_box_append(GTK_BOX(sv), streak_sub);
    streak_btn = gtk_button_new_with_label("Compartir");
    gtk_widget_add_css_class(streak_btn, "ev-share");
    gtk_widget_set_valign(streak_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(streak_btn, "Anunciar tu racha en el chat");
    g_signal_connect(streak_btn, "clicked", G_CALLBACK(events_share_streak), NULL);
    gtk_box_append(GTK_BOX(streak_row), sv);
    gtk_box_append(GTK_BOX(streak_row), streak_btn);
    gtk_widget_set_visible(streak_row, FALSE);

    feed = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(feed, "feed");
    gtk_widget_set_visible(feed, FALSE);

    gtk_box_append(GTK_BOX(card), head);
    gtk_box_append(GTK_BOX(card), mid);
    gtk_box_append(GTK_BOX(card), bar);
    gtk_box_append(GTK_BOX(card), next_lbl);
    gtk_box_append(GTK_BOX(card), streak_row);
    gtk_box_append(GTK_BOX(card), feed);
    g_signal_connect(card, "destroy", G_CALLBACK(on_destroy), NULL);
    g_timeout_add_seconds(1, tick, NULL);
    return card;
}

/* ícono de puntos de canal: aro con un arco interior, dibujado (sin depender del tema de íconos) */
static void draw_icon(GtkDrawingArea *a, cairo_t *cr, int w, int h, gpointer _) {
    GdkRGBA c;
    gtk_widget_get_color(GTK_WIDGET(a), &c);
    gdk_cairo_set_source_rgba(cr, &c);
    double r = MIN(w, h) / 2.0 - 1.2;
    cairo_set_line_width(cr, 1.8);
    cairo_arc(cr, w / 2.0, h / 2.0, r, 0, 2 * G_PI);
    cairo_stroke(cr);
    cairo_set_line_width(cr, 1.6);
    cairo_arc(cr, w / 2.0, h / 2.0, r * 0.5, G_PI, 1.5 * G_PI);
    cairo_stroke(cr);
}

GtkWidget *points_button(void) {
    pbtn = gtk_menu_button_new();
    gtk_widget_add_css_class(pbtn, "pts-btn");
    gtk_menu_button_set_direction(GTK_MENU_BUTTON(pbtn), GTK_ARROW_UP);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    GtkWidget *ic = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(ic), 16);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(ic), 16);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(ic), draw_icon, NULL, NULL);
    gtk_widget_set_valign(ic, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(ic, "pts-icon");
    pbtn_amt = gtk_label_new("—");
    pbtn_gain = gtk_label_new("");
    gtk_widget_add_css_class(pbtn_gain, "pts-gain");
    gtk_widget_set_visible(pbtn_gain, FALSE);
    gtk_box_append(GTK_BOX(box), ic);
    gtk_box_append(GTK_BOX(box), pbtn_amt);
    gtk_box_append(GTK_BOX(box), pbtn_gain);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(pbtn), box);
    GtkWidget *pop = gtk_popover_new();
    gtk_widget_add_css_class(pop, "pts-pop");
    gtk_widget_set_size_request(card ? card : points_new(), 300, -1);
    gtk_popover_set_child(GTK_POPOVER(pop), card);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(pbtn), pop);
    char *c = compact(balance);
    gtk_label_set_text(GTK_LABEL(pbtn_amt), c);
    g_free(c);
    gtk_widget_set_tooltip_text(pbtn, "Puntos de canal");
    if (g_getenv("TWV_POPTEST")) g_timeout_add_seconds_once(atoi(g_getenv("TWV_POPTEST")), (GSourceOnceFunc)gtk_menu_button_popup, pbtn);
    return pbtn;
}
