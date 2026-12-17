/* twv — Twitch viewer ligero: video (mpv) | puntos + chat. */
#include "twv.h"
#include <malloc.h>
#include <string.h>

static GtkWindow *win;
static GtkWidget *topbar, *right, *paned, *chan_entry, *live_list, *live_pop, *acct_btn;
static char *start_channel;

static const char *CSS =
    "window.twv, .twv .chatbox { background: #0e0e10; }"
    ".topbar { padding: 4px 8px; background: #18181b; border-bottom: 1px solid #2a2a2e; }"
    ".topbar entry { min-width: 180px; }"
    ".video { background: black; }"
    ".vstatus { background: rgba(0,0,0,.65); color: #eee; padding: 10px 16px; border-radius: 8px; font-size: 14pt; }"
    ".controls { padding: 2px 6px; background: #18181b; }"
    ".controls .buf { color: #adadb8; font-feature-settings: 'tnum'; margin-left: 6px; }"
    ".points { padding: 6px 4px 2px; }"
    ".ptitle { font-size: 8pt; font-weight: bold; color: #adadb8; letter-spacing: 1px; }"
    ".pstate { font-size: 8.5pt; color: #adadb8; } .pstate.on { color: #00e676; } .pstate.err { color: #ff6b6b; }"
    ".ptotal { font-size: 20pt; font-weight: 800; color: #bf94ff; transition: color 300ms; }"
    ".ptotal.flash { color: #00e676; }"
    ".psess { color: #dedee3; font-size: 9pt; }"
    ".pbar block.filled { background: #9147ff; } .pbar block.empty { background: #35353b; }"
    ".pbar trough { min-height: 4px; } .pbar block { min-height: 4px; border-radius: 2px; }"
    ".pnext { font-size: 8pt; color: #adadb8; }"
    "button.id-badge, button.id-color { padding: 3px; min-height: 0; min-width: 0; background: none; box-shadow: none;"
    "  border: 2px solid transparent; border-radius: 6px; }"
    "button.id-badge:hover, button.id-color:hover { background: rgba(83,83,95,.48); }"
    "button.id-badge.sel, button.id-color.sel { border-color: #a970ff; }"
    ".id-preview { padding: 6px; background: #18181b; border-radius: 6px; }"
    ".pstreak { margin-top: 8px; padding: 6px 8px; border-radius: 6px; background: rgba(255,179,26,.10); }"
    ".pstreak-n { font-weight: 700; color: #ffb31a; }"
    ".feed { margin-top: 4px; } .feed-row { font-size: 9pt; } .feed-row .gain { color: #00e676; font-weight: bold; min-width: 34px; }"
    "listview.chat { background: #18181b; }"
    "listview.chat > row { padding: 3px 10px; background: none; }"
    "listview.chat > row:hover { background: rgba(255,255,255,.04); }"
    "msg { color: #efeff1; font-size: 10.5pt; }"
    "msg.mention { background: rgba(145,71,255,.28); border-radius: 4px; }"
    "msg.system { border-left: 3px solid #9147ff; padding-left: 6px; }"
    "msg.sub { background: rgba(145,71,255,.10); border-radius: 0 4px 4px 0; }"
    "msg.milestone { border-left-color: #ffb31a; background: rgba(255,179,26,.08); border-radius: 0 4px 4px 0; }"
    "msg.raid { border-left-color: #ff6b6b; } msg.announce { border-left-color: #00c8af; background: rgba(0,200,175,.08); }"
    /* fijado / encuesta / predicción / racha (arriba del chat, como twitch.tv) */
    ".events { padding: 6px 8px 0; background: #18181b; }"
    ".ev-card { background: #1f1f23; border: 1px solid #2f2f35; border-radius: 6px; padding: 6px 8px; }"
    ".ev-card.streak { border-color: rgba(255,179,26,.55); }"
    ".ev-kind { font-size: 8pt; font-weight: 800; letter-spacing: .5px; color: #adadb8; }"
    ".ev-timer { font-size: 8.5pt; color: #adadb8; font-feature-settings: 'tnum'; }"
    ".ev-title { font-weight: 700; color: #efeff1; }"
    ".ev-msg { font-size: 10pt; }"
    ".ev-foot, .ev-num { font-size: 8.5pt; color: #adadb8; }"
    ".ev-pct { font-weight: 700; font-feature-settings: 'tnum'; }"
    "button.ev-x { min-height: 18px; min-width: 18px; padding: 0; background: none; box-shadow: none; color: #adadb8; }"
    "button.ev-x:hover { color: #efeff1; }"
    "button.ev-vote { padding: 4px 6px; background: #2f2f35; box-shadow: none; border-radius: 4px; }"
    "button.ev-vote:hover { background: #3a3a3d; }"
    ".ev-choice { padding: 2px 0; }"
    "progressbar.ev-bar trough { min-height: 6px; background: #35353b; border-radius: 3px; }"
    "progressbar.ev-bar progress { min-height: 6px; background: #9147ff; border-radius: 3px; }"
    "progressbar.ev-bar.win progress { background: #00e676; }"
    ".ev-outcome { padding: 3px 0; } .ev-outcome.lost { opacity: .5; }"
    ".ev-outcome.blue .ev-oname, .ev-outcome.blue .ev-pct { color: #5c9dff; }"
    ".ev-outcome.pink .ev-oname, .ev-outcome.pink .ev-pct { color: #f5009b; }"
    ".ev-outcome.blue progressbar.ev-bar progress { background: #387aff; }"
    ".ev-outcome.pink progressbar.ev-bar progress { background: #f5009b; }"
    "button.ev-bet { min-height: 22px; padding: 0 10px; color: #fff; font-weight: 600; border-radius: 4px; box-shadow: none; }"
    "button.ev-bet.blue { background: #387aff; } button.ev-bet.pink { background: #f5009b; }"
    "button.ev-share { background: #ffb31a; color: #0e0e10; font-weight: 700; border-radius: 4px; box-shadow: none; padding: 2px 10px; }"
    "button.ev-share:hover { background: #ffc54d; }"
    "msg.deleted { opacity: .35; }"
    ".more { background: #9147ff; color: white; border-radius: 14px; padding: 2px 12px; }"
    /* entrada y botones estilo twitch.tv */
    ".chat-entry { margin: 8px 10px 0; min-height: 36px; border-radius: 6px; background: #2f2f35;"
    "  border: 2px solid transparent; box-shadow: none; outline: none; color: #efeff1; }"
    ".chat-entry:focus-within { background: #0e0e10; border-color: #a970ff; }"
    ".chat-actions { margin: 6px 10px 10px; }"
    "menubutton.pts-btn > button, menubutton.pts-btn > button:checked { padding: 2px 6px; min-height: 30px; background: none; box-shadow: none; border: none; outline: none; color: #dedee3;"
    "  font-weight: 600; border-radius: 4px; }"
    "menubutton.pts-btn > button:hover { background: rgba(83,83,95,.48); }"
    "menubutton.pts-btn.err > button { color: #ff6b6b; }"
    ".pts-btn arrow { -gtk-icon-size: 0; min-width: 0; min-height: 0; }"
    ".pts-gain { color: #00e676; font-weight: 700; font-size: 9pt; }"
    ".chat-send { background: #9147ff; color: #fff; font-weight: 600; min-height: 30px; padding: 0 12px;"
    "  border-radius: 4px; box-shadow: none; }"
    ".chat-send:hover { background: #772ce8; }"
    ".chat-send:disabled { background: #3a3a3d; color: #adadb8; }"
    ".chat-entry.blocked { background: #1f1f23; }"
    "button.follow { background: #9147ff; color: #fff; font-weight: 600; border-radius: 4px; box-shadow: none; padding: 2px 10px; }"
    "button.follow:hover { background: #772ce8; }"
    "button.following { background: #2f2f35; color: #efeff1; font-weight: 600; border-radius: 4px; box-shadow: none; padding: 2px 10px; }"
    "button.following:hover { background: #53535f; }"
    ".subchip { font-weight: 600; font-size: 9pt; padding: 2px 8px; border-radius: 4px; }"
    ".subchip.sub { color: #bf94ff; background: rgba(145,71,255,.18); }"
    ".subchip.nosub { color: #adadb8; background: #2f2f35; }"
    ".emo-grid { background: transparent; } .emo-grid > child { padding: 3px; border-radius: 4px; }"
    ".emo-grid > child:hover { background: rgba(83,83,95,.48); }"
    ".pts-pop > contents { padding: 6px; }"
    ".login { padding: 18px; } .login-code { font-size: 26pt; font-weight: 800; letter-spacing: 4px; color: #bf94ff; }"
    ".live-row { padding: 4px 6px; } .live-row .sub { font-size: 8.5pt; color: #adadb8; }"
    ".live-row .viewers { color: #ff6b6b; font-size: 8.5pt; }";

GtkWindow *app_window(void) { return win; }

/* chat visible: se recuerda aparte para ventana y pantalla completa (en pantalla completa queda a la derecha) */
static gboolean is_fs;
static gboolean chat_pref(void) {
    GError *e = NULL;
    gboolean v = g_key_file_get_boolean(cfg(), "app", is_fs ? "chat_fullscreen" : "chat", &e);
    if (e) { g_error_free(e); return TRUE; }
    return v;
}

void app_set_fullscreen(gboolean fs) {
    is_fs = fs;
    gtk_widget_set_visible(topbar, !fs);
    gtk_widget_set_visible(right, chat_pref());
}

void app_toggle_chat(void) {
    gboolean v = !gtk_widget_get_visible(right);
    gtk_widget_set_visible(right, v);
    g_key_file_set_boolean(cfg(), "app", is_fs ? "chat_fullscreen" : "chat", v);
    cfg_save();
}

static void update_account(void) {
    gtk_button_set_label(GTK_BUTTON(acct_btn), auth.login ? auth.login : "Iniciar sesión");
    gtk_widget_set_tooltip_text(acct_btn, auth.login ? "Cambiar de cuenta" : "Iniciar sesión en Twitch");
}

void app_switch_channel(const char *ch) {
    if (!ch || !*ch) return;
    char *c = g_ascii_strdown(ch, -1);
    g_strstrip(c);
    char *slash = strrchr(c, '/');
    if (slash) memmove(c, slash + 1, strlen(slash));
    char *t = g_strdup_printf("%s — twv", c);
    gtk_window_set_title(win, t);
    g_free(t);
    gtk_editable_set_text(GTK_EDITABLE(chan_entry), c);
    g_key_file_set_string(cfg(), "app", "channel", c);
    cfg_save();
    video_play(c);
    social_set_channel(c);
    if (!g_getenv("TWV_NOCHAT")) chat_join(c);
    points_start(c);
    g_free(c);
}

static void entry_go(GtkEntry *e, gpointer _) {
    app_switch_channel(gtk_editable_get_text(GTK_EDITABLE(e)));
    gtk_window_set_focus(win, NULL);
}

/* ---- canales en vivo que sigues ---- */

static void live_row_activated(GtkListBox *lb, GtkListBoxRow *row, gpointer _) {
    const char *ch = g_object_get_data(G_OBJECT(row), "ch");
    gtk_popover_popdown(GTK_POPOVER(live_pop));
    app_switch_channel(ch);
}

static void live_msg(const char *t) {
    GtkWidget *l = gtk_label_new(t);
    gtk_label_set_wrap(GTK_LABEL(l), TRUE);
    gtk_widget_add_css_class(l, "dim-label");
    gtk_widget_set_margin_top(l, 8);
    gtk_widget_set_margin_bottom(l, 8);
    gtk_list_box_append(GTK_LIST_BOX(live_list), l);
}

static void live_done(JsonNode *r, guint st, gpointer _) {
    gtk_list_box_remove_all(GTK_LIST_BOX(live_list));
    if (st == 401 || st == 403) { live_msg("Vuelve a iniciar sesión (botón de cuenta) para ver tus seguidos"); return; }
    JsonArray *a = r && JSON_NODE_HOLDS_OBJECT(r) ? jarr(json_node_get_object(r), "data") : NULL;
    if (!a || !json_array_get_length(a)) { live_msg("Nadie que sigues está en directo"); return; }
    for (guint i = 0; i < json_array_get_length(a); i++) {
        JsonObject *o = json_array_get_object_element(a, i);
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *g = gtk_grid_new();
        gtk_widget_add_css_class(g, "live-row");
        gtk_grid_set_column_spacing(GTK_GRID(g), 10);
        GtkWidget *n = gtk_label_new(jstr(o, "user_name"));
        gtk_widget_add_css_class(n, "heading");
        gtk_label_set_xalign(GTK_LABEL(n), 0);
        gtk_widget_set_hexpand(n, TRUE);
        char *v = g_strdup_printf("● %ld", (long)json_object_get_int_member_with_default(o, "viewer_count", 0));
        GtkWidget *vl = gtk_label_new(v);
        g_free(v);
        gtk_widget_add_css_class(vl, "viewers");
        GtkWidget *sub = gtk_label_new(jstr(o, "game_name"));
        gtk_widget_add_css_class(sub, "sub");
        gtk_label_set_xalign(GTK_LABEL(sub), 0);
        gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(sub), 34);
        gtk_widget_set_tooltip_text(row, jstr(o, "title"));
        gtk_grid_attach(GTK_GRID(g), n, 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(g), vl, 1, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(g), sub, 0, 1, 2, 1);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), g);
        g_object_set_data_full(G_OBJECT(row), "ch", g_strdup(jstr(o, "user_login")), g_free);
        gtk_list_box_append(GTK_LIST_BOX(live_list), row);
    }
}

static void live_show(GtkPopover *p, gpointer _) {
    gtk_list_box_remove_all(GTK_LIST_BOX(live_list));
    if (!auth.token) { live_msg("Inicia sesión para ver tus seguidos"); return; }
    live_msg("Cargando…");
    char *u = g_strdup_printf("https://api.twitch.tv/helix/streams/followed?user_id=%s&first=50", auth.user_id);
    http_json("GET", u, AUTH_HELIX, NULL, live_done, NULL);
    g_free(u);
}

static void after_login(gpointer _) {
    update_account();
    chat_relogin();
    points_start(NULL);
}

static void acct_clicked(GtkButton *b, gpointer _) {
    auth_login(win, G_CALLBACK(after_login), NULL);
}

/* ---- ajustes: emotes (como Chatterino7) ---- */

static const struct { const char *key, *label; int prov; } EMO[] = {
    {"7tv", "Emotes de 7TV", 0},
    {"bttv", "Emotes de BetterTTV", 1},
    {"ffz", "Emotes de FrankerFaceZ", 2},
    {"animated", "Emotes animados", -1},
};

static gboolean emo_get(const char *k) {
    GError *e = NULL;
    gboolean v = g_key_file_get_boolean(cfg(), "emotes", k, &e);
    if (e) { g_error_free(e); return TRUE; }
    return v;
}

static void emo_apply(int i, gboolean on) {
    if (EMO[i].prov >= 0) emote_set_provider(EMO[i].prov, on);
    else emote_set_animate(on);
}

static void emo_toggled(GtkCheckButton *b, gpointer ip) {
    int i = GPOINTER_TO_INT(ip);
    gboolean on = gtk_check_button_get_active(b);
    g_key_file_set_boolean(cfg(), "emotes", EMO[i].key, on);
    cfg_save();
    emo_apply(i, on);
    chat_rebuild_all();
}

static void emotes_loaded(int n7, int nb, int nf, const char *added) {
    chat_rebuild_all(); /* mensajes que llegaron antes de cargar, o emotes recién agregados */
    if (added) {
        if (*added) {
            char *t = g_strdup_printf("Emotes nuevos en el canal: %s", added);
            chat_notice(t);
            g_free(t);
        }
        return;
    }
    char *t = g_strdup_printf("Emotes del canal: 7TV %d%s · BetterTTV %d%s · FFZ %d%s", n7,
                              emo_get("7tv") ? "" : " (apagado)", nb, emo_get("bttv") ? "" : " (apagado)",
                              nf, emo_get("ffz") ? "" : " (apagado)");
    chat_notice(t);
    g_free(t);
    if (g_getenv("TWV_INJECT")) {
        MsgSpec ms = {.text = g_getenv("TWV_INJECT"), .name = "prueba", .color = "#ffcc00"};
        chat_add_spec(&ms);
    }
}

static GtkWidget *settings_button(void) {
    GtkWidget *mb = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(mb), "emblem-system-symbolic");
    gtk_widget_set_tooltip_text(mb, "Ajustes");
    GtkWidget *pop = gtk_popover_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_start(box, 6);
    gtk_widget_set_margin_end(box, 6);
    GtkWidget *h = gtk_label_new("Chat");
    gtk_widget_add_css_class(h, "heading");
    gtk_label_set_xalign(GTK_LABEL(h), 0);
    gtk_box_append(GTK_BOX(box), h);
    for (int i = 0; i < (int)G_N_ELEMENTS(EMO); i++) {
        GtkWidget *c = gtk_check_button_new_with_label(EMO[i].label);
        gtk_check_button_set_active(GTK_CHECK_BUTTON(c), emo_get(EMO[i].key));
        g_signal_connect(c, "toggled", G_CALLBACK(emo_toggled), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(box), c);
    }
    GtkWidget *note = gtk_label_new("Se aplica a los mensajes nuevos");
    gtk_widget_add_css_class(note, "dim-label");
    gtk_box_append(GTK_BOX(box), note);
    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(mb), pop);
    return mb;
}

/* ---- ventana ---- */

static gboolean on_close(GtkWindow *w, gpointer _) {
    int ww, hh;
    gtk_window_get_default_size(w, &ww, &hh);
    if (!gtk_window_is_fullscreen(w) && !gtk_window_is_maximized(w)) {
        g_key_file_set_integer(cfg(), "app", "w", ww);
        g_key_file_set_integer(cfg(), "app", "h", hh);
    }
    g_key_file_set_integer(cfg(), "app", "paned", gtk_paned_get_position(GTK_PANED(paned)));
    cfg_save();
    points_stop();
    media_shutdown();
    video_shutdown();
    return FALSE;
}

/* ---- arranque: dependencias (primera vez) y login ---- */

static void startup_continue(void) {
    char *ch = start_channel ? g_strdup(start_channel) : g_key_file_get_string(cfg(), "app", "channel", NULL);
    if (ch) {
        app_switch_channel(ch);
        gtk_window_set_focus(win, NULL);
    } else gtk_widget_grab_focus(chan_entry);
    g_free(ch);
    if (!auth.token) auth_login(win, G_CALLBACK(after_login), NULL);
}

static GtkWindow *setup_win;
static GtkWidget *setup_lbl;

static void setup_done(GObject *src, GAsyncResult *res, gpointer _) {
    char *err = NULL;
    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, NULL, &err, NULL);
    gboolean ok = g_subprocess_get_successful(G_SUBPROCESS(src));
    g_object_unref(src);
    if (ok && deps_ready()) {
        gtk_window_destroy(setup_win);
        startup_continue();
    } else {
        char *tail = err && strlen(err) > 400 ? err + strlen(err) - 400 : err;
        char *t = g_strdup_printf("No se pudo instalar (¿hay internet y python3?):\n%s", tail ? tail : "");
        gtk_label_set_text(GTK_LABEL(setup_lbl), t);
        g_free(t);
    }
    g_free(err);
}

static void setup_deps(void) {
    setup_win = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(setup_win, "Preparando twv");
    gtk_window_set_transient_for(setup_win, win);
    gtk_window_set_modal(setup_win, TRUE);
    gtk_window_set_default_size(setup_win, 380, -1);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_add_css_class(box, "login");
    GtkWidget *sp = gtk_spinner_new();
    gtk_spinner_start(GTK_SPINNER(sp));
    setup_lbl = gtk_label_new("Preparando twv (solo la primera vez)…\nInstalando streamlink y el miner de puntos.");
    gtk_label_set_wrap(GTK_LABEL(setup_lbl), TRUE);
    gtk_label_set_selectable(GTK_LABEL(setup_lbl), TRUE);
    gtk_box_append(GTK_BOX(box), sp);
    gtk_box_append(GTK_BOX(box), setup_lbl);
    gtk_window_set_child(setup_win, box);
    gtk_window_present(setup_win);
    const char *pkgs = g_find_program_in_path("streamlink") ? "" : "streamlink";
    char *script = g_strdup_printf(
        "set -e; [ -x \"$1/.venv/bin/python\" ] || python3 -m venv \"$1/.venv\"; "
        "\"$1/.venv/bin/pip\" install -q --disable-pip-version-check %s requests websocket-client "
        "python-dateutil emoji millify colorama irc pytz validators", pkgs);
    GSubprocess *p = spawn(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL,
                           "sh", "-c", script, "sh", state_dir(), NULL);
    g_free(script);
    if (p) g_subprocess_communicate_utf8_async(p, NULL, NULL, setup_done, NULL);
    else gtk_label_set_text(GTK_LABEL(setup_lbl), "No se pudo ejecutar sh");
}

static void activate(GtkApplication *app, gpointer _) {
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css, CSS);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_set(gtk_settings_get_default(), "gtk-interface-color-scheme", GTK_INTERFACE_COLOR_SCHEME_DARK, NULL);
    GListModel *mons = gdk_display_get_monitors(gdk_display_get_default());
    for (guint i = 0; i < g_list_model_get_n_items(mons); i++) {
        GdkMonitor *m = g_list_model_get_item(mons, i);
        if (gdk_monitor_get_scale(m) > 1.01) ui_scale = 2;
        g_object_unref(m);
    }

    g_setenv("TWV_STATE", state_dir(), TRUE);
    char *own = state_path("TwitchChannelPointsMiner");
    char *bundled = g_build_filename(data_dir(), "miner", NULL);
    g_setenv("TWV_MINER_SRC", g_file_test(own, G_FILE_TEST_IS_DIR) ? state_dir() : bundled, TRUE);
    g_free(own); g_free(bundled);
    auth_load();
    emotes_global();
    for (int i = 0; i < (int)G_N_ELEMENTS(EMO); i++) emo_apply(i, emo_get(EMO[i].key));
    emotes_on_loaded(emotes_loaded);

    win = GTK_WINDOW(gtk_application_window_new(app));
    gtk_widget_add_css_class(GTK_WIDGET(win), "twv");
    gtk_window_set_title(win, "twv");
    int w = g_key_file_get_integer(cfg(), "app", "w", NULL), h = g_key_file_get_integer(cfg(), "app", "h", NULL);
    gtk_window_set_default_size(win, w > 300 ? w : 1280, h > 200 ? h : 720);

    /* barra superior */
    topbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(topbar, "topbar");
    chan_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(chan_entry), "Canal (Enter para abrir)");
    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(chan_entry), GTK_ENTRY_ICON_PRIMARY, "system-search-symbolic");
    g_signal_connect(chan_entry, "activate", G_CALLBACK(entry_go), NULL);
    GtkWidget *live_btn = gtk_menu_button_new();
    gtk_menu_button_set_label(GTK_MENU_BUTTON(live_btn), "En vivo");
    live_pop = gtk_popover_new();
    live_list = gtk_list_box_new();
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(live_list), TRUE);
    g_signal_connect(live_list, "row-activated", G_CALLBACK(live_row_activated), NULL);
    GtkWidget *ls = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ls), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(ls), 480);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(ls), TRUE);
    gtk_widget_set_size_request(ls, 300, -1);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(ls), live_list);
    gtk_popover_set_child(GTK_POPOVER(live_pop), ls);
    g_signal_connect(live_pop, "show", G_CALLBACK(live_show), NULL);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(live_btn), live_pop);
    GtkWidget *sp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(sp, TRUE);
    acct_btn = gtk_button_new();
    gtk_widget_add_css_class(acct_btn, "flat");
    g_signal_connect(acct_btn, "clicked", G_CALLBACK(acct_clicked), NULL);
    update_account();
    gtk_box_append(GTK_BOX(topbar), chan_entry);
    gtk_box_append(GTK_BOX(topbar), live_btn);
    gtk_box_append(GTK_BOX(topbar), sp);
    gtk_box_append(GTK_BOX(topbar), acct_btn);
    gtk_box_append(GTK_BOX(topbar), settings_button());

    /* video | puntos + chat */
    right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(right, "chatbox");
    gtk_box_append(GTK_BOX(right), chat_new());
    gtk_widget_set_size_request(right, 300, -1);
    gtk_widget_set_visible(right, chat_pref());

    paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_start_child(GTK_PANED(paned), video_new(win));
    gtk_paned_set_end_child(GTK_PANED(paned), right);
    gtk_paned_set_resize_end_child(GTK_PANED(paned), FALSE);
    gtk_paned_set_shrink_end_child(GTK_PANED(paned), FALSE);
    gtk_paned_set_shrink_start_child(GTK_PANED(paned), FALSE);
    int pp = g_key_file_get_integer(cfg(), "app", "paned", NULL);
    gtk_paned_set_position(GTK_PANED(paned), pp > 200 ? pp : (w > 300 ? w : 1280) - 360);
    gtk_widget_set_vexpand(paned, TRUE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(box), topbar);
    gtk_box_append(GTK_BOX(box), paned);
    gtk_window_set_child(win, box);
    g_signal_connect(win, "close-request", G_CALLBACK(on_close), NULL);
    gtk_window_present(win);
    media_init(app);
    media_set_window(win);

    if (deps_ready()) startup_continue();
    else setup_deps();
}

int main(int argc, char **argv) {
    mallopt(M_ARENA_MAX, 2); /* menos fragmentación con los hilos de mpv/soup */
    g_setenv("GIO_USE_VFS", "local", TRUE);
    /* renderer GL: el video ya es OpenGL (GtkGLArea) → sin copia GL→Vulkan y sin cargar el driver Vulkan */
    g_setenv("GSK_RENDERER", "gl", FALSE);
    if (argc > 1) start_channel = argv[1];
    http_init();
    GtkApplication *app = gtk_application_new("io.github.laopro.twv", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    char *args[] = {argv[0], NULL};
    int r = g_application_run(G_APPLICATION(app), 1, args);
    http_shutdown();
    g_object_unref(app);
    return r;
}
