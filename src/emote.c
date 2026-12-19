/* Emotes (Twitch/7TV/BTTV/FFZ) y badges: registro, descarga y animación. */
#include <stdlib.h>
#include "twv.h"
#include <string.h>
#include <malloc.h>
#include <webp/demux.h>

/* ---------- paintable animado ---------- */

#define TWV_TYPE_EMOTE (twv_emote_get_type())
G_DECLARE_FINAL_TYPE(TwvEmote, twv_emote, TWV, EMOTE, GObject)

/* Las animaciones se guardan comprimidas y se decodifica cada cuadro al momento, solo mientras el
 * emote se ve en pantalla (antes: todos los cuadros en RGBA para siempre → cientos de MB en chats
 * rápidos). Los emotes que ya no usa ningún mensaje se liberan (ver sweep). */
struct _TwvEmote {
    GObject parent;
    GdkTexture *tex; /* cuadro actual */
    int w, h;        /* tamaño lógico */
    int scale;       /* escala de la imagen descargada */
    char *url;
    int tries;
    gboolean anim;
    GBytes *data;                 /* archivo comprimido (webp/gif animado) */
    WebPAnimDecoder *wdec;
    int wts;                      /* timestamp del cuadro actual (webp) */
    GdkPixbufAnimation *gan;
    GdkPixbufAnimationIter *git;
    gint64 next_ms, drawn_ms;
};

static void anim_wake(void);
static void emote_snapshot(GdkPaintable *p, GdkSnapshot *s, double w, double h) {
    TwvEmote *e = TWV_EMOTE(p);
    if (!e->tex) return;
    e->drawn_ms = g_get_monotonic_time() / 1000;
    if (e->anim) anim_wake(); /* volvió a verse: reanudar la animación */
    gdk_paintable_snapshot(GDK_PAINTABLE(e->tex), s, w, h);
}
static int emote_iw(GdkPaintable *p) { return TWV_EMOTE(p)->w; }
static int emote_ih(GdkPaintable *p) { return TWV_EMOTE(p)->h; }

static void emote_iface(GdkPaintableInterface *i) {
    i->snapshot = emote_snapshot;
    i->get_intrinsic_width = emote_iw;
    i->get_intrinsic_height = emote_ih;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TwvEmote, twv_emote, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(GDK_TYPE_PAINTABLE, emote_iface))

static void anim_stop(TwvEmote *e) {
    if (e->wdec) { WebPAnimDecoderDelete(e->wdec); e->wdec = NULL; }
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    g_clear_object(&e->git);
    g_clear_object(&e->gan);
    G_GNUC_END_IGNORE_DEPRECATIONS
    g_clear_pointer(&e->data, g_bytes_unref);
    e->anim = FALSE;
}
static void emote_finalize(GObject *o) {
    TwvEmote *e = TWV_EMOTE(o);
    anim_stop(e);
    g_clear_object(&e->tex);
    g_free(e->url);
    G_OBJECT_CLASS(twv_emote_parent_class)->finalize(o);
}
static void twv_emote_class_init(TwvEmoteClass *k) { G_OBJECT_CLASS(k)->finalize = emote_finalize; }
static void twv_emote_init(TwvEmote *e) {}

static GPtrArray *animated; /* emotes animados vivos (sin ref) */
static guint anim_timer;
static gboolean animate = TRUE;

static void set_tex(TwvEmote *e, GdkTexture *t) {
    gboolean first = !e->tex;
    if (e->tex) g_object_unref(e->tex);
    e->tex = t;
    if (first) {
        int pw = gdk_texture_get_width(t), ph = gdk_texture_get_height(t);
        int nw = (pw + e->scale - 1) / e->scale, nh = (ph + e->scale - 1) / e->scale;
        if (nw != e->w || nh != e->h) {
            e->w = nw; e->h = nh;
            gdk_paintable_invalidate_size(GDK_PAINTABLE(e));
        }
    }
    gdk_paintable_invalidate_contents(GDK_PAINTABLE(e));
}

/* siguiente cuadro; devuelve su duración en ms */
static int webp_next(TwvEmote *e) {
    if (!WebPAnimDecoderHasMoreFrames(e->wdec)) { WebPAnimDecoderReset(e->wdec); e->wts = 0; }
    uint8_t *buf;
    int ts;
    if (!WebPAnimDecoderGetNext(e->wdec, &buf, &ts)) return -1;
    WebPAnimInfo i;
    WebPAnimDecoderGetInfo(e->wdec, &i);
    GBytes *b = g_bytes_new(buf, (gsize)i.canvas_width * i.canvas_height * 4);
    set_tex(e, gdk_memory_texture_new(i.canvas_width, i.canvas_height, GDK_MEMORY_R8G8B8A8, b, i.canvas_width * 4));
    g_bytes_unref(b);
    int d = ts - e->wts;
    e->wts = ts;
    return d > 10 ? d : 100;
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static int gif_next(TwvEmote *e, gint64 now) {
    GTimeVal tv = {now / 1000, (now % 1000) * 1000};
    gdk_pixbuf_animation_iter_advance(e->git, &tv);
    set_tex(e, gdk_texture_new_for_pixbuf(gdk_pixbuf_animation_iter_get_pixbuf(e->git)));
    int d = gdk_pixbuf_animation_iter_get_delay_time(e->git);
    return d > 10 ? d : 100;
}
G_GNUC_END_IGNORE_DEPRECATIONS

static gboolean anim_tick(gpointer _) {
    gint64 now = g_get_monotonic_time() / 1000;
    gboolean seen = FALSE;
    for (guint i = 0; i < animated->len; i++) {
        TwvEmote *e = animated->pdata[i];
        if (now - e->drawn_ms > 400) continue; /* no se ve */
        seen = TRUE;
        if (now < e->next_ms) continue;
        int d = e->wdec ? webp_next(e) : gif_next(e, now);
        if (d < 0) continue;
        e->next_ms = now - e->next_ms > 200 ? now + d : e->next_ms + d;
    }
    if (!seen) { anim_timer = 0; return G_SOURCE_REMOVE; } /* nada animado a la vista: no despertar */
    return G_SOURCE_CONTINUE;
}

static void anim_wake(void) {
    if (animate && !anim_timer && animated && animated->len) anim_timer = g_timeout_add(30, anim_tick, NULL);
}

void emote_set_animate(gboolean on) {
    animate = on;
    if (on && !anim_timer && animated && animated->len)
        anim_timer = g_timeout_add(30, anim_tick, NULL);
    else if (!on && anim_timer) {
        g_source_remove(anim_timer);
        anim_timer = 0;
    }
}

static void anim_start(TwvEmote *e, int first_delay) {
    e->anim = TRUE;
    e->next_ms = g_get_monotonic_time() / 1000 + first_delay;
    if (!animated) animated = g_ptr_array_new();
    g_ptr_array_add(animated, e);
    emote_set_animate(animate);
}

static gboolean decode_webp(TwvEmote *e, GBytes *b) {
    gsize n;
    const guint8 *d = g_bytes_get_data(b, &n);
    WebPAnimDecoderOptions opt;
    WebPAnimDecoderOptionsInit(&opt);
    opt.color_mode = MODE_RGBA;
    opt.use_threads = 0;
    WebPData wd = {d, n};
    WebPAnimDecoder *dec = WebPAnimDecoderNew(&wd, &opt);
    if (!dec) return FALSE;
    WebPAnimInfo info;
    WebPAnimDecoderGetInfo(dec, &info);
    e->wdec = dec;
    e->data = g_bytes_ref(b);
    int dl = webp_next(e);
    if (info.frame_count > 1 && dl > 0) anim_start(e, dl);
    else anim_stop(e); /* estático: basta con la textura */
    return e->tex != NULL;
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static void decode_pixbuf(TwvEmote *e, GBytes *b) {
    gsize n;
    const guint8 *d = g_bytes_get_data(b, &n);
    GdkPixbufLoader *ld = gdk_pixbuf_loader_new();
    if (gdk_pixbuf_loader_write(ld, d, n, NULL) && gdk_pixbuf_loader_close(ld, NULL)) {
        GdkPixbufAnimation *an = gdk_pixbuf_loader_get_animation(ld);
        if (an && gdk_pixbuf_animation_is_static_image(an))
            set_tex(e, gdk_texture_new_for_pixbuf(gdk_pixbuf_animation_get_static_image(an)));
        else if (an) {
            gint64 now = g_get_monotonic_time() / 1000;
            GTimeVal tv = {now / 1000, (now % 1000) * 1000};
            e->gan = g_object_ref(an);
            e->git = gdk_pixbuf_animation_get_iter(an, &tv);
            set_tex(e, gdk_texture_new_for_pixbuf(gdk_pixbuf_animation_iter_get_pixbuf(e->git)));
            int dl = gdk_pixbuf_animation_iter_get_delay_time(e->git);
            if (dl > 0) anim_start(e, dl);
        }
    }
    g_object_unref(ld);
}
G_GNUC_END_IGNORE_DEPRECATIONS

static void emote_loaded(GBytes *b, gpointer p);
static gboolean emote_retry(gpointer p) {
    TwvEmote *e = p;
    http_bytes(e->url, emote_loaded, e); /* conserva la referencia */
    return G_SOURCE_REMOVE;
}

static void emote_loaded(GBytes *b, gpointer p) {
    TwvEmote *e = p;
    if (b) {
        gsize n;
        const guint8 *d = g_bytes_get_data(b, &n);
        if (n > 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) decode_webp(e, b);
        else if (n > 4 && memcmp(d, "GIF8", 4) != 0) {
            GdkTexture *t = gdk_texture_new_from_bytes(b, NULL); /* PNG/JPEG */
            if (t) set_tex(e, t);
            else decode_pixbuf(e, b);
        } else decode_pixbuf(e, b);
    }
    /* falló la descarga o la imagen: reintentar (3 s, 10 s, 30 s) en vez de dejar el hueco vacío */
    if (!e->tex && e->tries < 3) {
        static const int wait[] = {3, 10, 30};
        g_timeout_add_seconds(wait[e->tries++], emote_retry, e);
        return;
    }
    g_object_unref(e);
}

static GHashTable *paint_cache; /* url -> TwvEmote */

/* Libera los emotes que ya no usa ningún mensaje (solo los tiene la caché). Si vuelven a salir,
 * se cargan de la caché HTTP en disco. */
static gboolean sweep(gpointer _) {
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, paint_cache);
    while (g_hash_table_iter_next(&it, &k, &v))
        if (G_OBJECT(v)->ref_count == 1) {
            if (TWV_EMOTE(v)->anim) g_ptr_array_remove_fast(animated, v);
            g_hash_table_iter_remove(&it);
        }
    if (animated && !animated->len && anim_timer) { g_source_remove(anim_timer); anim_timer = 0; }
    malloc_trim(0); /* devolver al sistema la memoria liberada */
    if (g_getenv("TWV_DEBUG"))
        g_printerr("[twv] emotes en memoria: %u (animados %u)\n", g_hash_table_size(paint_cache), animated ? animated->len : 0);
    return G_SOURCE_CONTINUE;
}

GdkPaintable *emote_get(const char *url, int w, int h) {
    if (!paint_cache) {
        paint_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
        g_timeout_add_seconds(30, sweep, NULL);
    }
    TwvEmote *e = g_hash_table_lookup(paint_cache, url);
    if (e) return GDK_PAINTABLE(e);
    e = g_object_new(TWV_TYPE_EMOTE, NULL);
    e->w = w > 0 ? w : 28;
    e->h = h > 0 ? h : 28;
    e->url = g_strdup(url);
    e->scale = (strstr(url, "/2.0") || strstr(url, "2x.") || strstr(url, "/2x") ||
                g_str_has_suffix(url, "/2")) ? 2 : 1;
    g_hash_table_insert(paint_cache, g_strdup(url), e);
    http_bytes(url, emote_loaded, g_object_ref(e));
    return GDK_PAINTABLE(e);
}

/* ---------- registro de emotes de terceros ---------- */

typedef struct { char *url, *big, *owner; int w, h, prio; } Ent;
static void ent_free(gpointer p) { Ent *e = p; g_free(e->url); g_free(e->big); g_free(e->owner); g_free(e); }
static GHashTable *glob, *chan;
static char *chan_room;

/* url y big pasan a ser del registro */
static void reg_full(GHashTable *t, const char *name, char *url, int w, int h, int prio, char *big,
                     const char *owner) {
    if (!name || !url) { g_free(url); g_free(big); return; }
    Ent *old = g_hash_table_lookup(t, name);
    if (old && old->prio >= prio) { g_free(url); g_free(big); return; }
    Ent *e = g_new(Ent, 1);
    e->url = url; e->w = w; e->h = h; e->prio = prio;
    e->big = big; e->owner = g_strdup(owner);
    g_hash_table_replace(t, g_strdup(name), e);
}

static int prov(int prio) { return prio % 10 == 0 ? 0 : prio % 10 == 9 ? 1 : 2; } /* 0 7TV, 1 BTTV, 2 FFZ */
static gboolean prov_on[3] = {TRUE, TRUE, TRUE};
void emote_set_provider(int p, gboolean on) { if (p >= 0 && p < 3) prov_on[p] = on; }

gboolean emote_lookup(const char *name, EmoteRef *out) {
    Ent *e = chan ? g_hash_table_lookup(chan, name) : NULL;
    if (e && !prov_on[prov(e->prio)]) e = NULL;
    if (!e && glob) e = g_hash_table_lookup(glob, name);
    if (!e || !prov_on[prov(e->prio)]) return FALSE;
    out->url = e->url; out->w = e->w; out->h = e->h;
    out->big = e->big ? e->big : e->url;
    out->owner = e->owner;
    out->prov = prov(e->prio);
    out->global = e->prio < 20;
    return TRUE;
}

/* ---------- tus emotes de Twitch (suscripciones, seguidor, globales) ---------- */
static GHashTable *tw; /* nombre -> Ent (owner = tipo) */

static const char *tw_type(const char *t) {
    if (!g_strcmp0(t, "subscriptions")) return "Emote de suscriptor";
    if (!g_strcmp0(t, "follower")) return "Emote de seguidor";
    if (!g_strcmp0(t, "globals") || !g_strcmp0(t, "smilies")) return "Emote global de Twitch";
    if (!g_strcmp0(t, "bitstier")) return "Emote de bits";
    return "Emote de Twitch";
}

static void tw_add(JsonArray *a) {
    if (!tw) tw = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, ent_free);
    for (guint i = 0; a && i < json_array_get_length(a); i++) {
        JsonObject *o = json_array_get_object_element(a, i);
        const char *id = jstr(o, "id"), *name = jstr(o, "name");
        if (!id || !name) continue;
        Ent *e = g_new0(Ent, 1);
        e->url = g_strdup_printf("https://static-cdn.jtvnw.net/emoticons/v2/%s/default/dark/%s", id, ui_scale > 1 ? "2.0" : "1.0");
        e->big = g_strdup_printf("https://static-cdn.jtvnw.net/emoticons/v2/%s/default/dark/3.0", id);
        e->owner = g_strdup(tw_type(jstr(o, "emote_type")));
        e->w = e->h = 28;
        g_hash_table_replace(tw, g_strdup(name), e);
    }
}

static char *tw_bid;
static void on_tw_user(JsonNode *r, guint st, gpointer gen) {
    if (!r || !JSON_NODE_HOLDS_OBJECT(r)) return;
    JsonObject *o = json_node_get_object(r);
    tw_add(jarr(o, "data"));
    JsonObject *pg = jobj(o, "pagination");
    const char *cur = jstr(pg, "cursor");
    if (cur && *cur) {
        char *u = g_strdup_printf("https://api.twitch.tv/helix/chat/emotes/user?user_id=%s%s%s&after=%s",
                                  auth.user_id, tw_bid ? "&broadcaster_id=" : "", tw_bid ? tw_bid : "", cur);
        http_json("GET", u, AUTH_HELIX, NULL, on_tw_user, gen);
        g_free(u);
    }
}

void emotes_twitch_user(const char *bid) {
    if (!auth.token || !auth.user_id || !auth.scopes || !strstr(auth.scopes, "user:read:emotes")) return;
    if (tw) g_hash_table_remove_all(tw);
    g_free(tw_bid);
    tw_bid = g_strdup(bid);
    char *u = g_strdup_printf("https://api.twitch.tv/helix/chat/emotes/user?user_id=%s%s%s", auth.user_id,
                              bid ? "&broadcaster_id=" : "", bid ? bid : "");
    http_json("GET", u, AUTH_HELIX, NULL, on_tw_user, NULL);
    g_free(u);
}

static void on_tw_set(JsonNode *r, guint st, gpointer _) {
    if (r && JSON_NODE_HOLDS_OBJECT(r)) tw_add(jarr(json_node_get_object(r), "data"));
}

/* sin el permiso user:read:emotes: los sets que manda el chat al conectar */
void emotes_twitch_sets(const char *sets) {
    if (!sets || !*sets || !auth.token) return;
    if (auth.scopes && strstr(auth.scopes, "user:read:emotes")) return;
    char **ids = g_strsplit(sets, ",", -1);
    GString *q = g_string_new(NULL);
    int n = 0;
    for (char **i = ids;; i++) {
        if (*i && **i) { g_string_append_printf(q, "%semote_set_id=%s", q->len ? "&" : "", *i); n++; }
        if ((!*i || n == 25) && q->len) {
            char *u = g_strdup_printf("https://api.twitch.tv/helix/chat/emotes/set?%s", q->str);
            http_json("GET", u, AUTH_HELIX, NULL, on_tw_set, NULL);
            g_free(u);
            g_string_truncate(q, 0);
            n = 0;
        }
        if (!*i) break;
    }
    g_string_free(q, TRUE);
    g_strfreev(ids);
}

/* para el menú de emotes y el autocompletado: 0 = del canal, 1 = globales, 2 = tus emotes de Twitch */
void emotes_foreach(int scope, EmoteFn fn, gpointer ud) {
    if (scope == 2) {
        if (!tw) return;
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, tw);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            Ent *e = v;
            EmoteRef r = {e->url, e->w, e->h, e->big, e->owner, 3, TRUE};
            fn(k, &r, ud);
        }
        return;
    }
    GHashTable *t = scope ? glob : chan;
    if (!t) return;
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, t);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        Ent *e = v;
        if (!prov_on[prov(e->prio)]) continue;
        if (scope && chan && g_hash_table_contains(chan, k)) continue; /* el del canal tapa al global */
        EmoteRef r = {e->url, e->w, e->h, e->big ? e->big : e->url, e->owner, prov(e->prio), e->prio < 20};
        fn(k, &r, ud);
    }
}

const char *emote_provider_name(int p) { return p == 0 ? "7TV" : p == 1 ? "BetterTTV" : p == 2 ? "FrankerFaceZ" : "Twitch"; }

static const char *sx(void) { return ui_scale > 1 ? "2x" : "1x"; }

static void seventv_list(GHashTable *t, JsonArray *a, int prio) {
    for (guint i = 0; a && i < json_array_get_length(a); i++) {
        JsonObject *o = json_array_get_object_element(a, i);
        JsonObject *d = jobj(o, "data");
        JsonObject *host = d ? jobj(d, "host") : NULL;
        const char *u = jstr(host, "url");
        if (!u) continue;
        int w = 0, h = 0;
        JsonArray *files = jarr(host, "files");
        for (guint j = 0; files && j < json_array_get_length(files); j++) {
            JsonObject *f = json_array_get_object_element(files, j);
            if (g_strcmp0(jstr(f, "name"), "1x.webp") == 0) {
                w = json_object_get_int_member_with_default(f, "width", 0);
                h = json_object_get_int_member_with_default(f, "height", 0);
            }
        }
        JsonObject *ow = d ? jobj(d, "owner") : NULL;
        const char *own = jstr(ow, "display_name");
        if (!own) own = jstr(ow, "username");
        reg_full(t, jstr(o, "name"), g_strdup_printf("https:%s/%s.webp", u, sx()), w, h, prio,
                 g_strdup_printf("https:%s/4x.webp", u), own);
    }
}

/* Carga de emotes del canal. Las recargas arman una tabla nueva y solo la cambian si todo llegó bien,
 * así nunca se pierden emotes por un fallo de red. ud de los callbacks: NULL = globales,
 * si no GUINT_TO_POINTER(generación) para descartar respuestas de un canal o recarga anterior. */
static struct { GHashTable *t; guint gen; int pending, count[3]; gboolean ok, refresh, manual; } ld;
static gboolean manual_next;
static void (*loaded_cb)(int n7, int nb, int nf, const char *added);
void emotes_on_loaded(void (*cb)(int, int, int, const char *)) { loaded_cb = cb; }

static char *ffz_sig;
static char *ffz_signature(JsonNode *r);
static char *stv_set, *stv_user; /* ids de 7TV del canal, para escuchar sus cambios */
static void ev_connect(void);

static gboolean ld_mine(gpointer ud) { return ud && GPOINTER_TO_UINT(ud) == ld.gen && ld.t; }
static gboolean net_failed(JsonNode *r, guint st) { return st == 0 || st >= 500 || (!r && st == 200); }

static void ld_done(void) {
    if (--ld.pending) return;
    GHashTable *t = ld.t;
    ld.t = NULL;
    if (!ld.refresh && g_getenv("TWV_TEST_DROP")) g_hash_table_remove(t, g_getenv("TWV_TEST_DROP"));
    if (!ld.ok && ld.refresh) { /* se queda la tabla actual */
        g_hash_table_destroy(t);
        if (ld.manual) chat_notice("No se pudieron recargar los emotes (¿sin internet?)");
        return;
    }
    GString *added = NULL;
    gboolean changed = !ld.refresh;
    if (ld.refresh) {
        added = g_string_new(NULL);
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, t);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            Ent *o = chan ? g_hash_table_lookup(chan, k) : NULL;
            if (!o) {
                if (added->len < 300) g_string_append_printf(added, "%s%s", added->len ? " " : "", (char *)k);
                changed = TRUE;
            } else if (strcmp(o->url, ((Ent *)v)->url)) changed = TRUE;
        }
        if (!chan || g_hash_table_size(chan) != g_hash_table_size(t)) changed = TRUE;
    }
    if (changed) {
        if (chan) g_hash_table_destroy(chan);
        chan = t;
        if (loaded_cb) loaded_cb(ld.count[0], ld.count[1], ld.count[2], added ? added->str : NULL);
    } else {
        g_hash_table_destroy(t);
        if (ld.manual) chat_notice("Emotes al día: no hay cambios");
    }
    if (ld.manual && changed && added && !added->len) chat_notice("Emotes recargados");
    if (added) g_string_free(added, TRUE);
    ev_connect();
}

static void on_7tv(JsonNode *r, guint st, gpointer ud) {
    if (!ud) {
        if (r && JSON_NODE_HOLDS_OBJECT(r)) seventv_list(glob, jarr(json_node_get_object(r), "emotes"), 10);
        return;
    }
    if (!ld_mine(ud)) return;
    if (net_failed(r, st)) ld.ok = FALSE;
    else if (r && JSON_NODE_HOLDS_OBJECT(r) && st == 200) {
        JsonObject *o = json_node_get_object(r);
        JsonObject *set = json_object_has_member(o, "emote_set") &&
                          JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, "emote_set"))
                              ? jobj(o, "emote_set") : NULL;
        JsonObject *user = json_object_has_member(o, "user") &&
                           JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, "user"))
                               ? jobj(o, "user") : NULL;
        g_free(stv_set); stv_set = g_strdup(jstr(set, "id"));
        g_free(stv_user); stv_user = g_strdup(jstr(user, "id"));
        if (set) {
            JsonArray *ea = jarr(set, "emotes");
            seventv_list(ld.t, ea, 30);
            ld.count[0] = ea ? json_array_get_length(ea) : 0;
        }
    }
    ld_done();
}

static void bttv_list(GHashTable *t, JsonArray *a, int prio) {
    for (guint i = 0; a && i < json_array_get_length(a); i++) {
        JsonObject *o = json_array_get_object_element(a, i);
        JsonObject *us = jobj(o, "user");
        reg_full(t, jstr(o, "code"),
                 g_strdup_printf("https://cdn.betterttv.net/emote/%s/%s.webp", jstr(o, "id"), sx()), 0,
                 28, prio, g_strdup_printf("https://cdn.betterttv.net/emote/%s/3x.webp", jstr(o, "id")),
                 us ? jstr(us, "displayName") : NULL);
    }
}

static void on_bttv(JsonNode *r, guint st, gpointer ud) {
    if (!ud) {
        if (r && JSON_NODE_HOLDS_ARRAY(r)) bttv_list(glob, json_node_get_array(r), 9);
        return;
    }
    if (!ld_mine(ud)) return;
    if (net_failed(r, st)) ld.ok = FALSE;
    else if (r && JSON_NODE_HOLDS_OBJECT(r) && st == 200) {
        JsonObject *o = json_node_get_object(r);
        JsonArray *c1 = jarr(o, "channelEmotes"), *c2 = jarr(o, "sharedEmotes");
        bttv_list(ld.t, c1, 29);
        bttv_list(ld.t, c2, 29);
        ld.count[1] = (c1 ? json_array_get_length(c1) : 0) + (c2 ? json_array_get_length(c2) : 0);
    }
    ld_done();
}

static void ffz_list(GHashTable *t, JsonArray *a, int prio) {
    for (guint i = 0; a && i < json_array_get_length(a); i++) {
        JsonObject *o = json_array_get_object_element(a, i);
        JsonObject *im = jobj(o, "images");
        const char *u = jstr(im, ui_scale > 1 ? "2x" : "1x");
        if (!u) u = jstr(im, "1x");
        const char *b = jstr(im, "4x");
        if (!b) b = jstr(im, "2x");
        JsonObject *us = jobj(o, "user");
        if (u) reg_full(t, jstr(o, "code"), g_strdup(u), 0, 28, prio, g_strdup(b ? b : u),
                        us ? jstr(us, "displayName") : NULL);
    }
}

static void on_ffz(JsonNode *r, guint st, gpointer ud) {
    if (!ud) {
        if (r && JSON_NODE_HOLDS_ARRAY(r)) ffz_list(glob, json_node_get_array(r), 8);
        return;
    }
    if (!ld_mine(ud)) return;
    if (net_failed(r, st)) ld.ok = FALSE;
    else if (r && JSON_NODE_HOLDS_ARRAY(r) && st == 200) {
        ffz_list(ld.t, json_node_get_array(r), 28);
        ld.count[2] = json_array_get_length(json_node_get_array(r));
        g_free(ffz_sig);
        ffz_sig = ffz_signature(r);
    }
    ld_done();
}

static void chan_fetch(gboolean refresh) {
    if (!chan_room) return;
    if (ld.t) g_hash_table_destroy(ld.t);
    ld.t = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, ent_free);
    ld.gen++;
    ld.pending = 3;
    ld.ok = TRUE;
    ld.refresh = refresh;
    ld.manual = manual_next;
    manual_next = FALSE;
    ld.count[0] = ld.count[1] = ld.count[2] = 0;
    gpointer g = GUINT_TO_POINTER(ld.gen);
    int mode = AUTH_NONE | (refresh ? HTTP_FRESH : 0);
    /* en recargas, ?t= salta la caché de Cloudflare/BTTV (si no, devuelven datos de hasta 5 min atrás) */
    char bust[32] = "";
    if (refresh) g_snprintf(bust, sizeof bust, "?t=%" G_GINT64_FORMAT, g_get_real_time() / 1000);
    char *u;
    u = g_strdup_printf("https://7tv.io/v3/users/twitch/%s%s", chan_room, bust);
    http_json("GET", u, mode, NULL, on_7tv, g); g_free(u);
    u = g_strdup_printf("https://api.betterttv.net/3/cached/users/twitch/%s%s", chan_room, bust);
    http_json("GET", u, mode, NULL, on_bttv, g); g_free(u);
    u = g_strdup_printf("https://api.betterttv.net/3/cached/frankerfacez/users/twitch/%s%s", chan_room, bust);
    http_json("GET", u, mode, NULL, on_ffz, g); g_free(u);
}

/* ---------- emotes nuevos en vivo ----------
 * 7TV avisa al instante por su EventAPI (lo mismo que usa Chatterino7) cuando el canal agrega,
 * quita o renombra un emote o cambia de set. BTTV/FFZ (y por si se pierde un aviso) se revisan cada 5 min. */
static SoupWebsocketConnection *ev;
static char *ev_for;           /* set al que está suscrita la conexión */
static guint ev_retry_src, refresh_src, poll_src;

static gboolean refresh_now(gpointer _) {
    refresh_src = 0;
    chan_fetch(TRUE);
    return G_SOURCE_REMOVE;
}
static void refresh_soon(guint ms) {
    if (refresh_src) g_source_remove(refresh_src);
    refresh_src = g_timeout_add(ms, refresh_now, NULL);
}
static gboolean poll_tick(gpointer _) {
    if (!refresh_src) refresh_soon(10);
    return G_SOURCE_CONTINUE;
}

void emotes_reload(void) {
    if (!chan_room) return;
    manual_next = TRUE;
    refresh_soon(10);
}

/* FFZ no avisa en vivo (Chatterino tampoco): se revisa su lista (chica) cada 90 s y, si cambió, se recarga todo */
static char *ffz_signature(JsonNode *r) {
    if (!r || !JSON_NODE_HOLDS_ARRAY(r)) return NULL;
    JsonArray *a = json_node_get_array(r);
    GPtrArray *c = g_ptr_array_new();
    for (guint i = 0; i < json_array_get_length(a); i++) {
        const char *k = jstr(json_array_get_object_element(a, i), "code");
        if (k) g_ptr_array_add(c, (gpointer)k);
    }
    g_ptr_array_sort_values(c, (GCompareFunc)g_strcmp0);
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < c->len; i++) { g_string_append(s, c->pdata[i]); g_string_append_c(s, ' '); }
    g_ptr_array_free(c, TRUE);
    return g_string_free(s, FALSE);
}
static void ffz_checked(JsonNode *r, guint st, gpointer room) {
    if (!g_strcmp0(room, chan_room) && st == 200) {
        char *sig = ffz_signature(r);
        if (g_getenv("TWV_DEBUG")) g_printerr("[twv] FFZ revisado: %s\n", sig && ffz_sig && strcmp(sig, ffz_sig) ? "cambió" : "igual");
        if (sig && ffz_sig && strcmp(sig, ffz_sig) && !refresh_src) refresh_soon(10);
        g_free(sig);
    }
    g_free(room);
}
static gboolean ffz_tick(gpointer _) {
    if (!chan_room || !ffz_sig || !prov_on[2]) return G_SOURCE_CONTINUE;
    char *u = g_strdup_printf("https://api.betterttv.net/3/cached/frankerfacez/users/twitch/%s?t=%" G_GINT64_FORMAT,
                              chan_room, g_get_real_time() / 1000);
    http_json("GET", u, AUTH_NONE | HTTP_FRESH, NULL, ffz_checked, g_strdup(chan_room));
    g_free(u);
    return G_SOURCE_CONTINUE;
}

/* BTTV avisa al instante por su socket (como en Chatterino) */
static SoupWebsocketConnection *bt;
static gboolean bt_connecting;
static char *bt_room;
static guint bt_retry;
static void bt_connect(void);
static gboolean bt_retry_cb(gpointer _) { bt_retry = 0; bt_connect(); return G_SOURCE_REMOVE; }
static void bt_send_room(const char *what, const char *room) {
    if (!bt || !room || soup_websocket_connection_get_state(bt) != SOUP_WEBSOCKET_STATE_OPEN) return;
    char *j = g_strdup_printf("{\"name\":\"%s\",\"data\":{\"name\":\"twitch:%s\"}}", what, room);
    soup_websocket_connection_send_text(bt, j);
    g_free(j);
}
static void bt_message(SoupWebsocketConnection *c, int type, GBytes *b, gpointer _) {
    gsize n;
    const char *d = g_bytes_get_data(b, &n);
    if (g_strstr_len(d, n, "\"emote_")) {
        if (g_getenv("TWV_DEBUG")) g_printerr("[twv] BTTV: %.160s\n", d);
        refresh_soon(1500);
    }
}
static void bt_closed(SoupWebsocketConnection *c, gpointer _) {
    if (c != bt) return;
    g_clear_object(&bt);
    g_clear_pointer(&bt_room, g_free);
    if (chan_room && !bt_retry) bt_retry = g_timeout_add_seconds(20, bt_retry_cb, NULL);
}
static void bt_ready(GObject *src, GAsyncResult *res, gpointer _) {
    bt_connecting = FALSE;
    SoupWebsocketConnection *c = soup_session_websocket_connect_finish(SOUP_SESSION(src), res, NULL);
    if (!c) { if (!bt_retry) bt_retry = g_timeout_add_seconds(60, bt_retry_cb, NULL); return; }
    bt = c;
    soup_websocket_connection_set_keepalive_interval(bt, 60);
    g_signal_connect(bt, "message", G_CALLBACK(bt_message), NULL);
    g_signal_connect(bt, "closed", G_CALLBACK(bt_closed), NULL);
    bt_room = g_strdup(chan_room);
    bt_send_room("join_channel", bt_room);
    if (g_getenv("TWV_DEBUG")) g_printerr("[twv] BTTV socket: escuchando %s\n", bt_room);
}
static void bt_connect(void) {
    if (!chan_room || !prov_on[1]) return;
    if (bt) {
        if (g_strcmp0(bt_room, chan_room)) {
            bt_send_room("part_channel", bt_room);
            g_free(bt_room);
            bt_room = g_strdup(chan_room);
            bt_send_room("join_channel", bt_room);
        }
        return;
    }
    if (bt_connecting) return;
    bt_connecting = TRUE;
    SoupMessage *m = soup_message_new("GET", "wss://sockets.betterttv.net/ws");
    soup_session_websocket_connect_async(http, m, NULL, NULL, G_PRIORITY_DEFAULT, NULL, bt_ready, NULL);
    g_object_unref(m);
}

static void ev_sub(const char *type, const char *id) {
    if (!id) return;
    char *j = g_strdup_printf("{\"op\":35,\"d\":{\"type\":\"%s\",\"condition\":{\"object_id\":\"%s\"}}}", type, id);
    soup_websocket_connection_send_text(ev, j);
    g_free(j);
}

static void ev_close(void) {
    if (ev_retry_src) { g_source_remove(ev_retry_src); ev_retry_src = 0; }
    if (ev) {
        g_signal_handlers_disconnect_matched(ev, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, &ev);
        if (soup_websocket_connection_get_state(ev) == SOUP_WEBSOCKET_STATE_OPEN)
            soup_websocket_connection_close(ev, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
        g_clear_object(&ev);
    }
    g_clear_pointer(&ev_for, g_free);
}

static gboolean ev_retry(gpointer _) {
    ev_retry_src = 0;
    ev_connect();
    refresh_soon(500); /* lo que haya cambiado mientras no hubo conexión */
    return G_SOURCE_REMOVE;
}

static void ev_message(SoupWebsocketConnection *c, int type, GBytes *msg, gpointer _) {
    gsize n;
    const char *d = g_bytes_get_data(msg, &n);
    JsonParser *jp = json_parser_new();
    if (json_parser_load_from_data(jp, d, n, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(jp))) {
        JsonObject *o = json_node_get_object(json_parser_get_root(jp));
        int op = json_object_get_int_member_with_default(o, "op", -1);
        if (g_getenv("TWV_DEBUG") && op != 2) g_printerr("[twv] 7TV EventAPI op=%d %.160s\n", op, d);
        if (op == 1) { /* hello */
            ev_sub("emote_set.update", stv_set);
            ev_sub("user.update", stv_user);
        } else if (op == 0) { /* dispatch: algo cambió en el set o en el usuario */
            if (g_getenv("TWV_DEBUG")) g_printerr("[twv] 7TV: cambio de emotes\n");
            /* aplicar el cambio al instante con lo que trae el aviso (como Chatterino7) */
            JsonObject *body = jobj(jobj(o, "d"), "body");
            gboolean applied = FALSE;
            GString *added = g_string_new(NULL);
            if (chan && body && !g_strcmp0(jstr(jobj(o, "d"), "type"), "emote_set.update")) {
                const char *keys[] = {"pulled", "updated", "pushed"};
                for (int k = 0; k < 3; k++) {
                    JsonArray *a = jarr(body, keys[k]);
                    for (guint i = 0; a && i < json_array_get_length(a); i++) {
                        JsonObject *ch = json_array_get_object_element(a, i);
                        if (g_strcmp0(jstr(ch, "key"), "emotes")) continue;
                        JsonObject *ov = jobj(ch, "old_value"), *nv = jobj(ch, "value");
                        if (ov && jstr(ov, "name")) { g_hash_table_remove(chan, jstr(ov, "name")); applied = TRUE; }
                        if (nv && jobj(nv, "data")) {
                            JsonArray *one = json_array_new();
                            json_array_add_object_element(one, json_object_ref(nv));
                            seventv_list(chan, one, 30);
                            json_array_unref(one);
                            if (jstr(nv, "name")) g_string_append_printf(added, "%s%s", added->len ? " " : "", jstr(nv, "name"));
                            applied = TRUE;
                        }
                    }
                }
            }
            if (applied && loaded_cb) loaded_cb(ld.count[0], ld.count[1], ld.count[2], added->str);
            g_string_free(added, TRUE);
            refresh_soon(applied ? 8000 : 1500); /* y confirmar con la lista completa */
        } else if (op == 4) { /* el servidor pide reconectar */
            ev_close();
            ev_retry_src = g_timeout_add_seconds(2, ev_retry, NULL);
        }
    }
    g_object_unref(jp);
}

static void ev_closed(SoupWebsocketConnection *c, gpointer _) {
    g_clear_object(&ev);
    g_clear_pointer(&ev_for, g_free);
    if (chan_room && !ev_retry_src) ev_retry_src = g_timeout_add_seconds(15, ev_retry, NULL);
}

static void ev_ready(GObject *src, GAsyncResult *res, gpointer room) {
    SoupWebsocketConnection *c = soup_session_websocket_connect_finish(SOUP_SESSION(src), res, NULL);
    gboolean cur = g_strcmp0(room, chan_room) == 0 && !ev;
    g_free(room);
    if (!c) {
        if (cur && !ev_retry_src) ev_retry_src = g_timeout_add_seconds(30, ev_retry, NULL);
        return;
    }
    if (!cur) { soup_websocket_connection_close(c, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL); g_object_unref(c); return; }
    ev = c;
    ev_for = g_strdup(stv_set);
    soup_websocket_connection_set_max_incoming_payload_size(ev, 8 << 20);
    soup_websocket_connection_set_keepalive_interval(ev, 0);
    g_signal_connect(ev, "message", G_CALLBACK(ev_message), &ev);
    g_signal_connect(ev, "closed", G_CALLBACK(ev_closed), &ev);
}

static void ev_connect(void) {
    bt_connect();
    if (!poll_src) g_timeout_add_seconds(90, ffz_tick, NULL);
    if (!poll_src) poll_src = g_timeout_add_seconds(g_getenv("TWV_TEST_POLL") ? atoi(g_getenv("TWV_TEST_POLL")) : 300, poll_tick, NULL);
    if (!stv_set) { ev_close(); return; }      /* el canal no usa 7TV */
    if (ev && !g_strcmp0(ev_for, stv_set)) return; /* ya escuchando este set */
    ev_close();
    SoupMessage *m = soup_message_new("GET", "wss://events.7tv.io/v3");
    if (!m) return;
    soup_session_websocket_connect_async(http, m, NULL, NULL, G_PRIORITY_DEFAULT, NULL, ev_ready,
                                         g_strdup(chan_room));
    g_object_unref(m);
}

/* ---------- badges ---------- */
static GHashTable *bglob, *bchan;

static void badges_parse(GHashTable *t, JsonNode *r) {
    if (!r || !JSON_NODE_HOLDS_OBJECT(r)) return;
    JsonArray *a = jarr(json_node_get_object(r), "data");
    for (guint i = 0; a && i < json_array_get_length(a); i++) {
        JsonObject *s = json_array_get_object_element(a, i);
        JsonArray *v = jarr(s, "versions");
        for (guint j = 0; v && j < json_array_get_length(v); j++) {
            JsonObject *o = json_array_get_object_element(v, j);
            const char *u = jstr(o, ui_scale > 1 ? "image_url_2x" : "image_url_1x");
            const char *big = jstr(o, "image_url_4x");
            if (u) { /* "url\ttítulo\turl grande" */
                char *v = g_strdup_printf("%s\t%s\t%s", u, jstr(o, "title") ? jstr(o, "title") : "",
                                          big ? big : u);
                g_hash_table_replace(t, g_strdup_printf("%s/%s", jstr(s, "set_id"), jstr(o, "id")), v);
            }
        }
    }
}
static gboolean room_ok(gpointer room) { return room == NULL || g_strcmp0(room, chan_room) == 0; }
static void on_bglob(JsonNode *r, guint st, gpointer _) { badges_parse(bglob, r); }
static void on_bchan(JsonNode *r, guint st, gpointer room) {
    if (room_ok(room)) badges_parse(bchan, r);
    g_free(room);
}

/* devuelve url, y si se piden, título e imagen grande (cadenas nuevas) */
gboolean badge_info(const char *set, const char *ver, char **url, char **title, char **big) {
    char k[128];
    g_snprintf(k, sizeof k, "%s/%s", set, ver);
    const char *u = bchan ? g_hash_table_lookup(bchan, k) : NULL;
    if (!u && bglob) u = g_hash_table_lookup(bglob, k);
    if (!u) return FALSE;
    char **f = g_strsplit(u, "\t", 3);
    if (url) *url = g_strdup(f[0]);
    if (title) *title = g_strdup(f[0] && f[1] ? f[1] : "");
    if (big) *big = g_strdup(f[0] && f[1] && f[2] ? f[2] : f[0]);
    g_strfreev(f);
    return TRUE;
}

void emotes_global(void) {
    glob = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, ent_free);
    bglob = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    http_json("GET", "https://7tv.io/v3/emote-sets/global", AUTH_NONE, NULL, on_7tv, NULL);
    http_json("GET", "https://api.betterttv.net/3/cached/emotes/global", AUTH_NONE, NULL, on_bttv, NULL);
    http_json("GET", "https://api.betterttv.net/3/cached/frankerfacez/emotes/global", AUTH_NONE,
              NULL, on_ffz, NULL);
    if (auth.token)
        http_json("GET", "https://api.twitch.tv/helix/chat/badges/global", AUTH_HELIX, NULL, on_bglob,
                  NULL);
}

void emotes_channel(const char *room) {
    if (g_strcmp0(room, chan_room) == 0) return;
    g_free(chan_room);
    chan_room = g_strdup(room);
    ev_close();
    g_clear_pointer(&stv_set, g_free);
    g_clear_pointer(&stv_user, g_free);
    if (refresh_src) { g_source_remove(refresh_src); refresh_src = 0; }
    g_clear_pointer(&ffz_sig, g_free);
    if (chan) { g_hash_table_destroy(chan); chan = NULL; }
    if (bchan) g_hash_table_destroy(bchan);
    bchan = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    chan_fetch(FALSE);
    emotes_twitch_user(room); /* incluye los de seguidor de este canal */
    if (auth.token) {
        char *u = g_strdup_printf("https://api.twitch.tv/helix/chat/badges?broadcaster_id=%s", room);
        http_json("GET", u, AUTH_HELIX, NULL, on_bchan, g_strdup(room));
        g_free(u);
    }
}
