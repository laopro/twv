/* Video: HLS propio de baja latencia (hls.c; streamlink de respaldo) -> libmpv render API en un GtkGLArea. */
#include "twv.h"
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <gdk/wayland/gdkwayland.h>
#include <mpv/client.h>
#include <mpv/render_gl.h>
#include <locale.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

#define PORT_BASE 47830
#define CATCH_HI 1.5
#define CATCH_LO 0.6
#define CATCH_JUMP 4.0
#define CATCH_SPEED 1.10

typedef struct {
    GSubprocess *p;
    GDataInputStream *rd;
    char *err;
    int gen, port, tries;
    gboolean alive, killed;
} Proc;

static mpv_handle *mpv;
static mpv_render_context *rctx;
static GtkWidget *glarea, *video_ov, *status_lbl, *buf_lbl, *view_lbl, *up_lbl, *title_lbl, *qdrop, *vol, *mute_btn, *root_box;
static GtkWindow *main_win, *pip_win;
static GtkStringList *qmodel;
static GPtrArray *qids; /* ids de calidad paralelos al modelo */
static GHashTable *procs; /* gen -> Proc */
static char *channel, *cur_q;
static int gen;
static gboolean q_updating, fullscreen, user_paused;
static gint wake_pending, render_pending;
static char *saved_vid;

/* ---------- mpv ---------- */

static void *get_proc(void *ctx, const char *name) { return (void *)eglGetProcAddress(name); }

static gboolean render_idle(gpointer _) {
    g_atomic_int_set(&render_pending, 0);
    if (rctx && (mpv_render_context_update(rctx) & MPV_RENDER_UPDATE_FRAME))
        gtk_gl_area_queue_render(GTK_GL_AREA(glarea));
    return G_SOURCE_REMOVE;
}
static void on_mpv_update(void *_) {
    if (g_atomic_int_compare_and_exchange(&render_pending, 0, 1))
        g_idle_add_full(G_PRIORITY_HIGH_IDLE, render_idle, NULL, NULL);
}

static void gl_realize(GtkGLArea *a) {
    gtk_gl_area_make_current(a);
    if (g_getenv("TWV_DEBUG")) g_printerr("[twv] gl_realize err=%s\n", gtk_gl_area_get_error(a) ? gtk_gl_area_get_error(a)->message : "none");
    if (gtk_gl_area_get_error(a)) return;
    mpv_opengl_init_params gi = {.get_proc_address = get_proc};
    mpv_render_param p[4] = {{MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_OPENGL},
                             {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gi}};
    GdkDisplay *d = gtk_widget_get_display(GTK_WIDGET(a));
    if (GDK_IS_WAYLAND_DISPLAY(d))
        p[2] = (mpv_render_param){MPV_RENDER_PARAM_WL_DISPLAY,
                                  gdk_wayland_display_get_wl_display(d)};
    if (mpv_render_context_create(&rctx, mpv, p) < 0) {
        g_warning("mpv render context falló");
        rctx = NULL;
        return;
    }
    mpv_render_context_set_update_callback(rctx, on_mpv_update, NULL);
    /* al mover el video (PiP) mpv apaga la salida de video: reactivarla */
    static gboolean first = TRUE;
    if (!first) {
        mpv_set_property_string(mpv, "vid", saved_vid ? saved_vid : "1");
    }
    first = FALSE;
}

static void gl_unrealize(GtkGLArea *a) {
    if (!rctx) return;
    g_free(saved_vid);
    char *v = mpv_get_property_string(mpv, "vid");
    saved_vid = g_strdup(v && strcmp(v, "no") ? v : "1");
    mpv_free(v);
    gtk_gl_area_make_current(a);
    mpv_render_context_free(rctx);
    rctx = NULL;
}

static gboolean gl_render(GtkGLArea *a, GdkGLContext *c) {
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!rctx) return TRUE;
    GLint fbo = 0, vp[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
    glGetIntegerv(GL_VIEWPORT, vp);
    mpv_opengl_fbo f = {fbo, vp[2], vp[3], 0};
    int flip = 1;
    mpv_render_param p[] = {{MPV_RENDER_PARAM_OPENGL_FBO, &f}, {MPV_RENDER_PARAM_FLIP_Y, &flip}, {0}};
    mpv_render_context_render(rctx, p);
    static int nr;
    if (g_getenv("TWV_DEBUG") && ++nr % 120 == 0) g_printerr("[twv] render %dx%d fbo=%d\n", vp[2], vp[3], fbo);
    return TRUE;
}

static void set_status(const char *t) {
    gtk_label_set_text(GTK_LABEL(status_lbl), t ? t : "");
    gtk_widget_set_visible(status_lbl, t != NULL);
}

/* ---------- streamlink ---------- */

static void try_load(int g);

static gboolean try_load_cb(gpointer p) {
    try_load(GPOINTER_TO_INT(p));
    return G_SOURCE_REMOVE;
}

static void proc_kill(Proc *p) {
    if (p->alive && !p->killed) {
        p->killed = TRUE;
        g_subprocess_send_signal(p->p, SIGTERM);
    }
}

static void kill_others(int keep) {
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, procs);
    while (g_hash_table_iter_next(&it, &k, &v))
        if (GPOINTER_TO_INT(k) != keep) proc_kill(v);
}

static void try_load(int g) {
    Proc *p = g_hash_table_lookup(procs, GINT_TO_POINTER(g));
    if (!p || !p->alive || g != gen) return;
    kill_others(g);
    char url[64];
    g_snprintf(url, sizeof url, "http://127.0.0.1:%d/", p->port);
    const char *cmd[] = {"loadfile", url, "replace", NULL};
    mpv_command_async(mpv, 0, cmd);
}

static guint ad_timer;
static gboolean ad_clear(gpointer _) {
    ad_timer = 0;
    set_status(NULL);
    return G_SOURCE_REMOVE;
}

/* anuncios: streamlink los salta y el video se queda quieto; avisarlo */
static void show_ad(int secs) {
    char *t = secs > 0
        ? g_strdup_printf("📺 Anuncio de Twitch — se salta solo, el video vuelve en ~%d s", secs)
        : g_strdup("📺 Esperando que terminen los anuncios de entrada de Twitch…");
    set_status(t);
    g_free(t);
    if (ad_timer) g_source_remove(ad_timer);
    ad_timer = g_timeout_add_seconds(secs > 0 ? secs + 1 : 30, ad_clear, NULL);
}

static void proc_exit(GObject *src, GAsyncResult *res, gpointer data) {
    Proc *p = data;
    g_subprocess_wait_finish(G_SUBPROCESS(src), res, NULL);
    p->alive = FALSE;
    if (p->gen == gen && !p->killed) {
        char *msg;
        if (p->err && strstr(p->err, "No playable streams"))
            msg = g_strdup_printf("%s no está en directo", channel);
        else if (p->err)
            msg = g_strdup(p->err);
        else
            msg = g_strdup("El stream se cortó — pulsa ⟳ para reconectar");
        set_status(msg);
        g_free(msg);
        media_set_playing(FALSE);
    }
    g_hash_table_remove(procs, GINT_TO_POINTER(p->gen));
}

static void proc_line(GObject *src, GAsyncResult *res, gpointer data) {
    Proc *p = data;
    char *l = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, NULL, NULL);
    if (!l) { /* stdout cerrado: el proceso terminó */
        g_subprocess_wait_async(p->p, NULL, proc_exit, p);
        return;
    }
    const char *e;
    if (p->gen == gen && (e = strstr(l, "advertisement break of "))) show_ad(atoi(e + 23));
    else if (p->gen == gen && strstr(l, "pre-roll ads")) show_ad(0);
    else if ((e = strstr(l, "error: "))) { g_free(p->err); p->err = g_strdup(e + 7); }
    g_free(l);
    g_data_input_stream_read_line_async(p->rd, G_PRIORITY_LOW, NULL, proc_line, p);
}

static void proc_free(gpointer d) {
    Proc *p = d;
    g_clear_object(&p->rd);
    g_object_unref(p->p);
    g_free(p->err);
    g_free(p);
}

/* ---------- video propio (hls.c); streamlink queda de respaldo ---------- */

static Hls *hls_cur, *hls_old;
static gboolean use_sl; /* Twitch rechazó el cliente propio: usar streamlink */
static int hls_tries;
static void start(const char *q, guint delay_ms);
static void load_qualities(void);
static void set_qualities(char **names);

static void hls_stop_all(void) {
    if (hls_old) { hls_stop(hls_old); hls_old = NULL; }
    if (hls_cur) { hls_stop(hls_cur); hls_cur = NULL; }
}

static void on_hls(Hls *h, int kind, int val, const char *msg, gpointer _) {
    if (h != hls_cur) return;
    switch (kind) {
    case HLS_QUALITIES: set_qualities((char **)msg); break;
    case HLS_READY: {
        char *u = hls_uri(h);
        const char *cmd[] = {"loadfile", u, "replace", NULL};
        mpv_command_async(mpv, 0, cmd);
        g_free(u);
        break;
    }
    case HLS_AD: show_ad(val); break;
    case HLS_PREROLL: show_ad(0); break;
    case HLS_OFFLINE: case HLS_ENDED: {
        char *t = kind == HLS_OFFLINE ? g_strdup_printf("%s no está en directo", channel)
                                      : g_strdup("El stream terminó o se cortó — pulsa ⟳ para reconectar");
        set_status(t);
        g_free(t);
        media_set_playing(FALSE);
        break;
    }
    case HLS_ERROR:
        if (g_getenv("TWV_DEBUG")) g_printerr("[twv] hls: %s\n", msg);
        if (g_file_test(streamlink_path(), G_FILE_TEST_IS_EXECUTABLE)) {
            use_sl = TRUE; /* respaldo: lo de siempre */
            hls_stop_all();
            start(cur_q, 0);
            load_qualities();
        } else set_status(msg);
        break;
    }
}

static void start(const char *q, guint delay_ms) {
    if (!channel) return;
    if (!use_sl) {
        gen++;
        if (hls_old) hls_stop(hls_old);
        hls_old = hls_cur; /* sigue sonando hasta que la nueva carga */
        hls_cur = hls_start(channel, q, on_hls, NULL);
        if (cur_q != q) { g_free(cur_q); cur_q = g_strdup(q); }
        return;
    }
    gen++;
    char port[8], url[256];
    int pt = free_port();
    if (!pt) pt = PORT_BASE + gen % 40;
    g_snprintf(port, sizeof port, "%d", pt);
    g_snprintf(url, sizeof url, "https://twitch.tv/%s", channel);
    GError *e = NULL;
    GSubprocess *sp = spawn(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &e, streamlink_path(),
        "--twitch-low-latency", "--player-external-http", "--player-external-http-interface",
        "127.0.0.1", "--player-external-http-port", port, "--loglevel", "info", url, q, NULL);
    if (!sp) {
        set_status("No se encontró streamlink (sudo pacman -S streamlink)");
        g_clear_error(&e);
        return;
    }
    Proc *p = g_new0(Proc, 1);
    p->p = sp; p->gen = gen; p->port = pt; p->alive = TRUE;
    g_hash_table_insert(procs, GINT_TO_POINTER(gen), p);
    p->rd = g_data_input_stream_new(g_subprocess_get_stdout_pipe(sp));
    g_data_input_stream_read_line_async(p->rd, G_PRIORITY_LOW, NULL, proc_line, p);
    if (cur_q != q) { g_free(cur_q); cur_q = g_strdup(q); }
    if (delay_ms) g_timeout_add(delay_ms, try_load_cb, GINT_TO_POINTER(gen));
    else try_load(gen);
}

/* ---------- calidades ---------- */

static int q_rank(const char *n) {
    if (!strcmp(n, "audio_only")) return 0;
    int h = 0, f = 0;
    if (sscanf(n, "%dp%d", &h, &f) < 1) return -1;
    if (!strchr(n, 'p')) return -1;
    return h * 1000 + (f ? f : 30);
}
static int q_cmp(gconstpointer a, gconstpointer b) {
    int ra = q_rank(*(char **)a), rb = q_rank(*(char **)b);
    if (!ra) return 1;
    if (!rb) return -1;
    return rb - ra;
}

static char *q_label(const char *id) {
    if (!strcmp(id, "audio_only")) return g_strdup("Solo audio");
    return g_strdup(id);
}

static void select_current(void) {
    if (!qids || !cur_q) return;
    char **chain = g_strsplit(cur_q, ",", -1);
    for (char **c = chain; *c; c++)
        for (guint i = 0; i < qids->len; i++)
            if (!strcmp(qids->pdata[i], *c) ||
                (!strcmp(*c, "best") && i == 0 && strcmp(qids->pdata[0], "audio_only"))) {
                q_updating = TRUE;
                gtk_drop_down_set_selected(GTK_DROP_DOWN(qdrop), i);
                q_updating = FALSE;
                g_strfreev(chain);
                return;
            }
    g_strfreev(chain);
}

static void qlist_done(GObject *src, GAsyncResult *res, gpointer data) {
    char *out = NULL;
    int g = GPOINTER_TO_INT(data);
    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, NULL);
    g_object_unref(src);
    if (!out || g != gen) { g_free(out); return; }
    JsonParser *jp = json_parser_new();
    if (json_parser_load_from_data(jp, out, -1, NULL)) {
        JsonObject *o = json_node_get_object(json_parser_get_root(jp));
        JsonObject *st = json_object_has_member(o, "streams") ? json_object_get_object_member(o, "streams") : NULL;
        if (st) {
            GList *keys = json_object_get_members(st);
            GPtrArray *a = g_ptr_array_new();
            for (GList *l = keys; l; l = l->next) g_ptr_array_add(a, l->data);
            g_ptr_array_add(a, NULL);
            set_qualities((char **)a->pdata);
            g_ptr_array_free(a, TRUE);
            g_list_free(keys);
        }
    }
    g_object_unref(jp);
    g_free(out);
}

static void set_qualities(char **names) {
    {
        {
            g_ptr_array_set_size(qids, 0);
            for (char **l = names; *l; l++)
                if (q_rank(*l) >= 0) g_ptr_array_add(qids, g_strdup(*l));
            g_ptr_array_sort(qids, q_cmp);
            q_updating = TRUE;
            guint n = g_list_model_get_n_items(G_LIST_MODEL(qmodel));
            char **labels = g_new0(char *, qids->len + 1);
            for (guint i = 0; i < qids->len; i++) labels[i] = q_label(qids->pdata[i]);
            gtk_string_list_splice(qmodel, 0, n, (const char *const *)labels);
            g_strfreev(labels);
            q_updating = FALSE;
            gtk_widget_set_sensitive(qdrop, TRUE);
            select_current();
        }
    }
}

static void load_qualities(void) {
    char url[256];
    g_snprintf(url, sizeof url, "https://twitch.tv/%s", channel);
    GSubprocess *sp = spawn(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                       NULL, streamlink_path(), "--json", url, NULL);
    if (sp) g_subprocess_communicate_utf8_async(sp, NULL, NULL, qlist_done, GINT_TO_POINTER(gen));
}

static void q_changed(GObject *dd, GParamSpec *ps, gpointer _) {
    if (q_updating || !qids) return;
    guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
    if (i >= qids->len) return;
    const char *id = qids->pdata[i];
    if (!g_strcmp0(id, cur_q)) return;
    g_key_file_set_string(cfg(), "video", "quality", id);
    cfg_save();
    char *t = g_strdup_printf("Cambiando a %s…", id);
    set_status(t);
    g_free(t);
    start(id, 2200); /* la calidad anterior sigue mientras abre la nueva */
}

/* ---------- eventos mpv ---------- */

static void reconnect(void);
static gboolean reconnect_cb(gpointer _) {
    reconnect();
    return G_SOURCE_REMOVE;
}

static gboolean mpv_events(gpointer _) {
    g_atomic_int_set(&wake_pending, 0);
    while (mpv) {
        mpv_event *ev = mpv_wait_event(mpv, 0);
        if (ev->event_id == MPV_EVENT_NONE) break;
        if (ev->event_id == MPV_EVENT_END_FILE) {
            mpv_event_end_file *ef = ev->data;
            if (ef->reason != MPV_END_FILE_REASON_ERROR && ef->reason != MPV_END_FILE_REASON_EOF)
                continue;
            if (!use_sl) {
                if (hls_alive(hls_cur) && hls_tries++ < 10) g_timeout_add(500, reconnect_cb, NULL);
                continue;
            }
            Proc *p = g_hash_table_lookup(procs, GINT_TO_POINTER(gen));
            if (p && p->alive && p->tries++ < 80)
                g_timeout_add(300, try_load_cb, GINT_TO_POINTER(gen));
        } else if (ev->event_id == MPV_EVENT_FILE_LOADED) {
            Proc *p = g_hash_table_lookup(procs, GINT_TO_POINTER(gen));
            if (p) p->tries = 0;
            hls_tries = 0;
            if (hls_old) { hls_stop(hls_old); hls_old = NULL; } /* la calidad nueva ya suena */
            double one = 1;
            mpv_set_property(mpv, "speed", MPV_FORMAT_DOUBLE, &one);
            set_status(g_strcmp0(cur_q, "audio_only") ? NULL : "Solo audio");
            if (!user_paused) media_set_playing(TRUE);
        }
    }
    return G_SOURCE_REMOVE;
}

static void on_mpv_wakeup(void *_) {
    if (g_atomic_int_compare_and_exchange(&wake_pending, 0, 1))
        g_idle_add(mpv_events, NULL);
}

/* buffer/latencia: acelera un poco si nos quedamos atrás */
static void uptime_update(void);
static gboolean catchup(gpointer _) {
    double d = 0, s = 1;
    int paused = 0;
    if (!mpv) return G_SOURCE_REMOVE;
    mpv_get_property(mpv, "paused-for-cache", MPV_FORMAT_FLAG, &paused);
    if (mpv_get_property(mpv, "demuxer-cache-duration", MPV_FORMAT_DOUBLE, &d) < 0) {
        gtk_label_set_text(GTK_LABEL(buf_lbl), "");
        return G_SOURCE_CONTINUE;
    }
    mpv_get_property(mpv, "speed", MPV_FORMAT_DOUBLE, &s);
    /* si el render context se recreó (PiP), mpv deja vid=no: reactivar */
    if (rctx && g_strcmp0(cur_q, "audio_only")) {
        char *vid = mpv_get_property_string(mpv, "vid");
        if (vid && !strcmp(vid, "no")) mpv_set_property_string(mpv, "vid", saved_vid ? saved_vid : "1");
        mpv_free(vid);
    }
    if (!paused) {
        if (d > CATCH_JUMP) {
            char off[32];
            g_snprintf(off, sizeof off, "%.2f", d - 1.0);
            const char *cmd[] = {"seek", off, "relative+exact", NULL};
            mpv_command_async(mpv, 0, cmd);
        } else if (d > CATCH_HI && s < CATCH_SPEED) {
            double v = CATCH_SPEED;
            mpv_set_property(mpv, "speed", MPV_FORMAT_DOUBLE, &v);
        } else if (d < CATCH_LO && s > 1) {
            double v = 1;
            mpv_set_property(mpv, "speed", MPV_FORMAT_DOUBLE, &v);
        }
    }
    char *hw = mpv_get_property_string(mpv, "hwdec-current");
    char t[64];
    g_snprintf(t, sizeof t, "%s %.1fs%s", paused ? "⏳" : "⏱", d, s > 1.01 ? " ⏩" : "");
    gtk_label_set_text(GTK_LABEL(buf_lbl), t);
    uptime_update();
    char *tip = g_strdup_printf("Retraso del buffer local · decodificación: %s",
                                hw && *hw && strcmp(hw, "no") ? hw : "CPU");
    gtk_widget_set_tooltip_text(buf_lbl, tip);
    static int dbg;
    if (g_getenv("TWV_DEBUG") && ++dbg % 10 == 0) { char *vid = mpv_get_property_string(mpv, "vid"), *vo = mpv_get_property_string(mpv, "current-vo"), *vp = mpv_get_property_string(mpv, "video-params/w"); g_printerr("[twv] buf=%.2f speed=%.2f hw=%s vid=%s vo=%s w=%s rctx=%p\n", d, s, hw, vid, vo, vp, (void *)rctx); mpv_free(vid); mpv_free(vo); mpv_free(vp); }
    g_free(tip);
    mpv_free(hw);
    return G_SOURCE_CONTINUE;
}

/* ---------- viewers y tiempo en directo (Helix) ---------- */

static GDateTime *started_at;
static guint info_timer;

static void info_done(JsonNode *r, guint st, gpointer ch) {
    if (g_strcmp0(ch, channel)) { g_free(ch); return; }
    g_free(ch);
    JsonArray *a = r && JSON_NODE_HOLDS_OBJECT(r) ? jarr(json_node_get_object(r), "data") : NULL;
    g_clear_pointer(&started_at, g_date_time_unref);
    if (!a || !json_array_get_length(a)) {
        gtk_label_set_text(GTK_LABEL(view_lbl), st == 200 ? "offline" : "");
        gtk_label_set_text(GTK_LABEL(up_lbl), "");
        gtk_label_set_text(GTK_LABEL(title_lbl), "");
        return;
    }
    JsonObject *o = json_array_get_object_element(a, 0);
    char *n = fmt_points(json_object_get_int_member_with_default(o, "viewer_count", 0));
    char *t = g_strdup_printf("👁 %s", n);
    gtk_label_set_text(GTK_LABEL(view_lbl), t);
    g_free(t); g_free(n);
    if (jstr(o, "started_at")) started_at = g_date_time_new_from_iso8601(jstr(o, "started_at"), NULL);
    media_set_info(channel, jstr(o, "title"));
    gtk_label_set_text(GTK_LABEL(title_lbl), jstr(o, "title") ? jstr(o, "title") : "");
    gtk_widget_set_tooltip_text(title_lbl, jstr(o, "title"));
}

static gboolean info_poll(gpointer _) {
    if (!channel || !auth.token) return G_SOURCE_CONTINUE;
    char *u = g_strdup_printf("https://api.twitch.tv/helix/streams?user_login=%s", channel);
    http_json("GET", u, AUTH_HELIX, NULL, info_done, g_strdup(channel));
    g_free(u);
    return G_SOURCE_CONTINUE;
}

static void uptime_update(void) {
    if (!started_at) return;
    GDateTime *now = g_date_time_new_now_utc();
    gint64 sec = g_date_time_difference(now, started_at) / G_USEC_PER_SEC;
    g_date_time_unref(now);
    if (sec < 0) sec = 0;
    char t[48];
    g_snprintf(t, sizeof t, "🔴 %" G_GINT64_FORMAT ":%02d:%02d", sec / 3600, (int)(sec / 60 % 60), (int)(sec % 60));
    gtk_label_set_text(GTK_LABEL(up_lbl), t);
}

/* ---------- pausa (teclas multimedia / espacio) ---------- */

static void reconnect(void);

void video_set_paused(gboolean p) {
    if (!mpv || p == user_paused) return;
    user_paused = p;
    if (p) {
        int one = 1;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &one);
        set_status("⏸ En pausa — espacio para volver al directo");
        media_set_playing(FALSE);
    } else {
        int zero = 0;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &zero);
        reconnect(); /* volver al directo, no al punto donde se pausó */
    }
}

/* ---------- controles ---------- */

static void vol_changed(GtkRange *r, gpointer _) {
    double v = gtk_range_get_value(r);
    mpv_set_property(mpv, "volume", MPV_FORMAT_DOUBLE, &v);
    g_key_file_set_double(cfg(), "video", "volume", v);
}

static void mute_toggle(void) {
    int m = 0;
    mpv_get_property(mpv, "mute", MPV_FORMAT_FLAG, &m);
    m = !m;
    mpv_set_property(mpv, "mute", MPV_FORMAT_FLAG, &m);
    gtk_button_set_icon_name(GTK_BUTTON(mute_btn), m ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic");
}

static void reconnect(void) {
    if (!cur_q) return;
    set_status("Reconectando…");
    start(cur_q, 0);
}

static void pip_toggle(void);

void video_toggle_fullscreen(void) {
    if (pip_win) return;
    fullscreen = !fullscreen;
    app_set_fullscreen(fullscreen);
    if (fullscreen) gtk_window_fullscreen(main_win);
    else gtk_window_unfullscreen(main_win);
}

static void scroll_volume(double dy) {
    double v = gtk_range_get_value(GTK_RANGE(vol)) - dy * 5;
    gtk_range_set_value(GTK_RANGE(vol), CLAMP(v, 0, 100));
}

static gboolean on_scroll(GtkEventControllerScroll *c, double dx, double dy, gpointer _) {
    scroll_volume(dy);
    return TRUE;
}

static void video_pressed(GtkGestureClick *g, int n, double x, double y, gpointer _) {
    if (n == 2) {
        if (pip_win) pip_toggle();
        else video_toggle_fullscreen();
    }
}

/* PiP: mover arrastrando, redimensionar desde la esquina */
static void pip_drag_begin(GtkGestureDrag *g, double x, double y, gpointer _) {
    if (!pip_win) return;
    GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(pip_win));
    GdkDevice *dev = gtk_gesture_get_device(GTK_GESTURE(g));
    guint32 t = gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(g));
    int w = gtk_widget_get_width(GTK_WIDGET(pip_win)), h = gtk_widget_get_height(GTK_WIDGET(pip_win));
    if (x > w - 24 && y > h - 24)
        gdk_toplevel_begin_resize(GDK_TOPLEVEL(s), GDK_SURFACE_EDGE_SOUTH_EAST, dev, 1, x, y, t);
    else
        gdk_toplevel_begin_move(GDK_TOPLEVEL(s), dev, 1, x, y, t);
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_DENIED);
}

static gboolean pip_close(GtkWindow *w, gpointer _) {
    pip_toggle();
    return TRUE;
}

static GtkGesture *pip_drag;
static gboolean on_key(GtkEventControllerKey *k, guint kv, guint code, GdkModifierType st, gpointer _);

static void pip_toggle(void) {
    g_object_ref(glarea);
    if (!pip_win) {
        if (fullscreen) video_toggle_fullscreen();
        gtk_overlay_set_child(GTK_OVERLAY(video_ov), NULL);
        pip_win = GTK_WINDOW(gtk_window_new());
        gtk_window_set_title(pip_win, "twv PiP");
        gtk_window_set_decorated(pip_win, FALSE);
        gtk_window_set_application(pip_win, gtk_window_get_application(main_win));
        int w = g_key_file_get_integer(cfg(), "pip", "w", NULL), h = g_key_file_get_integer(cfg(), "pip", "h", NULL);
        gtk_window_set_default_size(pip_win, w > 100 ? w : 480, h > 60 ? h : 270);
        gtk_window_set_child(pip_win, glarea);
        gtk_widget_add_css_class(GTK_WIDGET(pip_win), "pip");
        pip_drag = gtk_gesture_drag_new();
        g_signal_connect(pip_drag, "drag-begin", G_CALLBACK(pip_drag_begin), NULL);
        gtk_widget_add_controller(glarea, GTK_EVENT_CONTROLLER(pip_drag));
        g_signal_connect(pip_win, "close-request", G_CALLBACK(pip_close), NULL);
        GtkEventController *kc = gtk_event_controller_key_new();
        g_signal_connect(kc, "key-pressed", G_CALLBACK(on_key), NULL);
        gtk_widget_add_controller(GTK_WIDGET(pip_win), kc);
        gtk_window_present(pip_win);
        gtk_window_minimize(main_win);
        media_set_window(pip_win);
    } else {
        g_key_file_set_integer(cfg(), "pip", "w", gtk_widget_get_width(GTK_WIDGET(pip_win)));
        g_key_file_set_integer(cfg(), "pip", "h", gtk_widget_get_height(GTK_WIDGET(pip_win)));
        gtk_widget_remove_controller(glarea, GTK_EVENT_CONTROLLER(pip_drag));
        pip_drag = NULL;
        gtk_window_set_child(pip_win, NULL);
        GtkWindow *w = pip_win;
        pip_win = NULL;
        gtk_window_destroy(w);
        gtk_overlay_set_child(GTK_OVERLAY(video_ov), glarea);
        gtk_window_unminimize(main_win);
        gtk_window_present(main_win);
        media_set_window(main_win);
        gtk_window_set_focus(main_win, NULL);
    }
    g_object_unref(glarea);
}

static gboolean on_key(GtkEventControllerKey *k, guint kv, guint code, GdkModifierType st, gpointer _) {
    switch (kv) {
    case GDK_KEY_f: case GDK_KEY_F11: video_toggle_fullscreen(); return TRUE;
    case GDK_KEY_p: pip_toggle(); return TRUE;
    case GDK_KEY_c: app_toggle_chat(); return TRUE;
    case GDK_KEY_m: mute_toggle(); return TRUE;
    case GDK_KEY_space: case GDK_KEY_k: video_set_paused(!user_paused); return TRUE;
    case GDK_KEY_q:
        if (qids && qids->len && gtk_widget_get_sensitive(qdrop))
            gtk_drop_down_set_selected(GTK_DROP_DOWN(qdrop),
                                       (gtk_drop_down_get_selected(GTK_DROP_DOWN(qdrop)) + 1) % qids->len);
        return TRUE;
    case GDK_KEY_r: case GDK_KEY_F5: reconnect(); return TRUE;
    case GDK_KEY_Up: scroll_volume(-1); return TRUE;
    case GDK_KEY_Down: scroll_volume(1); return TRUE;
    case GDK_KEY_Escape:
        if (pip_win) pip_toggle();
        else if (fullscreen) video_toggle_fullscreen();
        return TRUE;
    }
    return FALSE;
}

static GtkWidget *icon_btn(const char *icon, const char *tip, GCallback cb) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon);
    gtk_widget_set_tooltip_text(b, tip);
    gtk_widget_add_css_class(b, "flat");
    g_signal_connect_swapped(b, "clicked", cb, NULL);
    return b;
}

GtkWidget *video_new(GtkWindow *win) {
    main_win = win;
    procs = g_hash_table_new_full(NULL, NULL, NULL, proc_free);
    qids = g_ptr_array_new_with_free_func(g_free);

    setlocale(LC_NUMERIC, "C");
    mpv = mpv_create();
    if (!mpv) g_error("mpv_create falló");
    struct { const char *k, *v; } o[] = {
        {"vo", "libmpv"}, {"hwdec", "vaapi,auto-safe"}, {"profile", "low-latency,fast"},
        {"audio-buffer", "0.1"}, {"vd-lavc-threads", "0"}, {"cache", "yes"},
        {"cache-pause", "yes"}, {"cache-pause-wait", "0.4"}, {"cache-pause-initial", "no"},
        {"force-seekable", "yes"}, {"demuxer-max-bytes", "12MiB"},
        {"demuxer-max-back-bytes", "0"}, {"idle", "yes"}, {"keep-open", "no"},
        {"ytdl", "no"}, {"input-default-bindings", "no"}, {"osc", "no"}, {"osd-level", "0"},
        {"terminal", "no"}, {"audio-client-name", "twv"}, {"title", "twv"},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(o); i++) mpv_set_option_string(mpv, o[i].k, o[i].v);
    if (g_getenv("TWV_AO")) mpv_set_option_string(mpv, "ao", g_getenv("TWV_AO"));
    double v = g_key_file_has_key(cfg(), "video", "volume", NULL)
                   ? g_key_file_get_double(cfg(), "video", "volume", NULL) : 80;
    mpv_set_option(mpv, "volume", MPV_FORMAT_DOUBLE, &v);
    mpv_initialize(mpv);
    hls_register(mpv);
    mpv_set_wakeup_callback(mpv, on_mpv_wakeup, NULL);

    glarea = gtk_gl_area_new();
    gtk_gl_area_set_auto_render(GTK_GL_AREA(glarea), FALSE);
    gtk_widget_set_hexpand(glarea, TRUE);
    gtk_widget_set_vexpand(glarea, TRUE);
    g_signal_connect(glarea, "realize", G_CALLBACK(gl_realize), NULL);
    g_signal_connect(glarea, "unrealize", G_CALLBACK(gl_unrealize), NULL);
    g_signal_connect(glarea, "render", G_CALLBACK(gl_render), NULL);
    GtkGesture *click = gtk_gesture_click_new();
    g_signal_connect(click, "pressed", G_CALLBACK(video_pressed), NULL);
    gtk_widget_add_controller(glarea, GTK_EVENT_CONTROLLER(click));
    GtkEventController *sc = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(sc, "scroll", G_CALLBACK(on_scroll), NULL);
    gtk_widget_add_controller(glarea, sc);

    video_ov = gtk_overlay_new();
    gtk_widget_add_css_class(video_ov, "video");
    gtk_overlay_set_child(GTK_OVERLAY(video_ov), glarea);
    status_lbl = gtk_label_new("");
    gtk_widget_add_css_class(status_lbl, "vstatus");
    gtk_widget_set_halign(status_lbl, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(status_lbl, GTK_ALIGN_CENTER);
    gtk_widget_set_can_target(status_lbl, FALSE);
    gtk_widget_set_visible(status_lbl, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(video_ov), status_lbl);

    /* barra de controles */
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_add_css_class(bar, "controls");
    mute_btn = icon_btn("audio-volume-high-symbolic", "Silenciar (m)", G_CALLBACK(mute_toggle));
    vol = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(vol), FALSE);
    gtk_widget_set_size_request(vol, 110, -1);
    gtk_range_set_value(GTK_RANGE(vol), v);
    g_signal_connect(vol, "value-changed", G_CALLBACK(vol_changed), NULL);
    g_object_ref_sink(vol); /* sin barra visible: el volumen va con la rueda sobre el video y ↑/↓ */
    qmodel = gtk_string_list_new(NULL);
    gtk_string_list_append(qmodel, "…");
    qdrop = gtk_drop_down_new(G_LIST_MODEL(qmodel), NULL);
    gtk_widget_set_tooltip_text(qdrop, "Calidad (q para cambiar)");
    gtk_widget_set_sensitive(qdrop, FALSE);
    g_signal_connect(qdrop, "notify::selected", G_CALLBACK(q_changed), NULL);
    buf_lbl = gtk_label_new("");
    gtk_widget_add_css_class(buf_lbl, "buf");
    view_lbl = gtk_label_new("");
    gtk_widget_add_css_class(view_lbl, "buf");
    gtk_widget_set_tooltip_text(view_lbl, "Espectadores");
    up_lbl = gtk_label_new("");
    gtk_widget_add_css_class(up_lbl, "buf");
    gtk_widget_set_tooltip_text(up_lbl, "Tiempo en directo");
    title_lbl = gtk_label_new("");
    gtk_widget_add_css_class(title_lbl, "stream-title");
    gtk_label_set_ellipsize(GTK_LABEL(title_lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(title_lbl), 0);
    gtk_widget_set_hexpand(title_lbl, TRUE);
    gtk_widget_set_margin_start(title_lbl, 6);
    GtkWidget *sp = title_lbl;
    gtk_box_append(GTK_BOX(bar), mute_btn);
    gtk_box_append(GTK_BOX(bar), qdrop);
    gtk_box_append(GTK_BOX(bar), buf_lbl);
    gtk_box_append(GTK_BOX(bar), view_lbl);
    gtk_box_append(GTK_BOX(bar), up_lbl);
    gtk_box_append(GTK_BOX(bar), sp);
    gtk_box_append(GTK_BOX(bar), social_widget());
    gtk_box_append(GTK_BOX(bar), icon_btn("view-refresh-symbolic", "Reconectar / volver al directo (r)", G_CALLBACK(reconnect)));
    gtk_box_append(GTK_BOX(bar), icon_btn("view-restore-symbolic", "Picture-in-picture (p)", G_CALLBACK(pip_toggle)));
    gtk_box_append(GTK_BOX(bar), icon_btn("sidebar-show-right-symbolic", "Mostrar/ocultar chat (c)", G_CALLBACK(app_toggle_chat)));
    gtk_box_append(GTK_BOX(bar), icon_btn("view-fullscreen-symbolic", "Pantalla completa (f)", G_CALLBACK(video_toggle_fullscreen)));

    GtkEventController *kc = gtk_event_controller_key_new();
    g_signal_connect(kc, "key-pressed", G_CALLBACK(on_key), NULL);
    gtk_widget_add_controller(GTK_WIDGET(win), kc);

    root_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(root_box), video_ov);
    gtk_box_append(GTK_BOX(root_box), bar);
    g_timeout_add(500, catchup, NULL);
    return root_box;
}

void video_play(const char *ch) {
    g_free(channel);
    channel = g_ascii_strdown(ch, -1);
    kill_others(-1);
    hls_stop_all();
    char *pref = g_key_file_get_string(cfg(), "video", "quality", NULL);
    char *chain = g_strdup_printf("%s%s720p60,720p,best", pref ? pref : "", pref ? "," : "");
    g_free(pref);
    gtk_widget_set_sensitive(qdrop, FALSE);
    set_status("Cargando…");
    start(chain, 0);
    g_free(chain);
    if (use_sl) load_qualities();
    gtk_label_set_text(GTK_LABEL(view_lbl), "");
    gtk_label_set_text(GTK_LABEL(up_lbl), "");
    gtk_label_set_text(GTK_LABEL(title_lbl), "");
    g_clear_pointer(&started_at, g_date_time_unref);
    gtk_label_set_text(GTK_LABEL(title_lbl), "");
    media_set_info(channel, NULL);
    if (user_paused) {
        user_paused = FALSE;
        int zero = 0;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &zero);
    }
    info_poll(NULL);
    if (!info_timer) info_timer = g_timeout_add_seconds(60, info_poll, NULL);
}

void video_shutdown(void) {
    if (!mpv) return;
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, procs);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        Proc *p = v;
        if (p->alive) g_subprocess_force_exit(p->p);
    }
    hls_stop_all();
    if (rctx && gtk_widget_get_realized(glarea)) gl_unrealize(GTK_GL_AREA(glarea));
    mpv_terminate_destroy(mpv);
    mpv = NULL;
}
