/* Cliente HLS de Twitch en baja latencia, sin streamlink (un proceso Python de ~50 MB menos).
 * Hace lo mismo que `streamlink --twitch-low-latency`: token de reproducción (GQL), lista maestra
 * (usher), y la lista del video recargada cada segmento, bajando también los segmentos "prefetch"
 * mientras se generan. Salta los anuncios insertados. Los bytes van directo a mpv por stream_cb. */
#include "twv.h"
#include <mpv/stream_cb.h>
#include <stdlib.h>
#include <string.h>

#define GQL_CLIENT "kimne78kx3ncx6brgo4mv6wki5h1ko"
#define GQL_HASH "ed230aa1e33e07eebb8928504583da78a5173989fadfb1ac94be06a04f3cdbe9"
#define BROWSER_UA "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36"
#define LIVE_EDGE 2
#define BUF_MAX (24 << 20)

typedef struct { char *url; gboolean map; } Seg;

struct Hls {
    gint ref;
    int id;
    char *channel, *chain;
    HlsCb cb;
    gpointer ud;
    gboolean stopped;
    GCancellable *cancel;
    /* compartido con el hilo de mpv */
    GMutex mu;
    GCond cv;
    GByteArray *buf;
    gboolean eof;
    /* estado de la lista */
    char *media_url, *map_uri;
    gint64 last_seq;
    gboolean have_content, ready, preroll_told;
    GQueue segs;
    gboolean busy;
    guint reload_src;
    int fails;
    GHashTable *ads_told;
};

static GMutex reg_mu;
static GHashTable *reg; /* id -> Hls */
static int next_id;

static Hls *hls_ref(Hls *h) { g_atomic_int_inc(&h->ref); return h; }
static void seg_free(gpointer p) { Seg *s = p; g_free(s->url); g_free(s); }
void hls_unref(Hls *h) {
    if (!g_atomic_int_dec_and_test(&h->ref)) return;
    g_free(h->channel); g_free(h->chain); g_free(h->media_url); g_free(h->map_uri);
    g_queue_clear_full(&h->segs, seg_free);
    g_byte_array_unref(h->buf);
    g_object_unref(h->cancel);
    g_hash_table_destroy(h->ads_told);
    g_mutex_clear(&h->mu);
    g_cond_clear(&h->cv);
    g_free(h);
}

static void emit(Hls *h, int kind, int val, const char *msg) {
    if (!h->stopped && h->cb) h->cb(h, kind, val, msg, h->ud);
}

/* ---------- salida hacia mpv ---------- */

static void push(Hls *h, const void *d, gsize n) {
    g_mutex_lock(&h->mu);
    if (h->buf->len < BUF_MAX) g_byte_array_append(h->buf, d, n); /* mpv en pausa: no crecer sin límite */
    g_cond_signal(&h->cv);
    g_mutex_unlock(&h->mu);
}

static void finish(Hls *h) {
    g_mutex_lock(&h->mu);
    h->eof = TRUE;
    g_cond_broadcast(&h->cv);
    g_mutex_unlock(&h->mu);
}

static int64_t s_read(void *c, char *out, uint64_t n) {
    Hls *h = c;
    g_mutex_lock(&h->mu);
    while (!h->buf->len && !h->eof) g_cond_wait(&h->cv, &h->mu);
    int64_t r = MIN((uint64_t)h->buf->len, n);
    if (r) {
        memcpy(out, h->buf->data, r);
        g_byte_array_remove_range(h->buf, 0, r);
    }
    g_mutex_unlock(&h->mu);
    return r; /* 0 = fin */
}
static void s_close(void *c) { hls_unref(c); }
static void s_cancel(void *c) { finish(c); }

static int s_open(void *ud, char *uri, mpv_stream_cb_info *info) {
    int id = atoi(uri + strlen("twvhls://"));
    g_mutex_lock(&reg_mu);
    Hls *h = reg ? g_hash_table_lookup(reg, GINT_TO_POINTER(id)) : NULL;
    if (h) hls_ref(h);
    g_mutex_unlock(&reg_mu);
    if (!h) return MPV_ERROR_LOADING_FAILED;
    info->cookie = h;
    info->read_fn = s_read;
    info->close_fn = s_close;
    info->cancel_fn = s_cancel;
    return 0;
}

void hls_register(mpv_handle *mpv) { mpv_stream_cb_add_ro(mpv, "twvhls", NULL, s_open); }

char *hls_uri(Hls *h) { return g_strdup_printf("twvhls://%d", h->id); }

/* ---------- red ---------- */

typedef void (*TextCb)(Hls *h, guint st, char *body);
typedef struct { Hls *h; SoupMessage *m; TextCb cb; } Get;

static void get_done(GObject *src, GAsyncResult *res, gpointer p) {
    Get *g = p;
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
    guint st = soup_message_get_status(g->m);
    char *body = b ? g_strndup(g_bytes_get_data(b, NULL), g_bytes_get_size(b)) : NULL;
    if (!g->h->stopped) g->cb(g->h, b ? st : 0, body);
    g_free(body);
    if (b) g_bytes_unref(b);
    g_object_unref(g->m);
    hls_unref(g->h);
    g_free(g);
}

static void get_text(Hls *h, SoupMessage *m, TextCb cb) {
    SoupMessageHeaders *hd = soup_message_get_request_headers(m);
    soup_message_headers_replace(hd, "User-Agent", BROWSER_UA);
    soup_message_headers_replace(hd, "Referer", "https://player.twitch.tv");
    soup_message_headers_replace(hd, "Origin", "https://player.twitch.tv");
    Get *g = g_new0(Get, 1);
    g->h = hls_ref(h); g->m = m; g->cb = cb;
    soup_session_send_and_read_async(http, m, G_PRIORITY_HIGH, h->cancel, get_done, g);
}

/* ---------- segmentos: se bajan en orden y se pasan a mpv mientras llegan ---------- */

static void pump(Hls *h);

typedef struct { Hls *h; GInputStream *in; guint8 b[64 * 1024]; gboolean map; } Dl;

static void dl_end(Dl *d) {
    Hls *h = d->h;
    if (d->in) g_object_unref(d->in);
    g_free(d);
    h->busy = FALSE;
    if (!h->stopped) pump(h);
    hls_unref(h);
}

static void dl_read(GObject *src, GAsyncResult *res, gpointer p) {
    Dl *d = p;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(src), res, NULL);
    if (n <= 0 || d->h->stopped) { dl_end(d); return; }
    push(d->h, d->b, n);
    if (!d->map && !d->h->ready) {
        d->h->ready = TRUE;
        emit(d->h, HLS_READY, 0, NULL);
    }
    g_input_stream_read_async(d->in, d->b, sizeof d->b, G_PRIORITY_HIGH, d->h->cancel, dl_read, d);
}

static void dl_sent(GObject *src, GAsyncResult *res, gpointer p) {
    Dl *d = p;
    SoupMessage *m = soup_session_get_async_result_message(SOUP_SESSION(src), res);
    d->in = soup_session_send_finish(SOUP_SESSION(src), res, NULL);
    if (!d->in || d->h->stopped || soup_message_get_status(m) != 200) { dl_end(d); return; }
    g_input_stream_read_async(d->in, d->b, sizeof d->b, G_PRIORITY_HIGH, d->h->cancel, dl_read, d);
}

static void pump(Hls *h) {
    if (h->busy || h->stopped) return;
    Seg *s = g_queue_pop_head(&h->segs);
    if (!s) return;
    SoupMessage *m = soup_message_new("GET", s->url);
    if (!m) { seg_free(s); pump(h); return; }
    soup_message_headers_replace(soup_message_get_request_headers(m), "User-Agent", BROWSER_UA);
    h->busy = TRUE;
    Dl *d = g_new0(Dl, 1);
    d->h = hls_ref(h);
    d->map = s->map;
    soup_session_send_async(http, m, G_PRIORITY_HIGH, h->cancel, dl_sent, d);
    g_object_unref(m);
    seg_free(s);
}

/* ---------- lista del video ---------- */

static char *attr(const char *line, const char *key) {
    char k[64];
    g_snprintf(k, sizeof k, "%s=", key);
    const char *p = line;
    while ((p = strstr(p, k))) {
        if (p == line || p[-1] == ',' || p[-1] == ':') break;
        p++;
    }
    if (!p) return NULL;
    p += strlen(k);
    if (*p == '"') { const char *e = strchr(++p, '"'); return e ? g_strndup(p, e - p) : NULL; }
    const char *e = strchr(p, ',');
    return e ? g_strndup(p, e - p) : g_strdup(p);
}

static gint64 iso_ms(const char *s) {
    GDateTime *d = s ? g_date_time_new_from_iso8601(s, NULL) : NULL;
    if (!d) return 0;
    gint64 r = g_date_time_to_unix_usec(d) / 1000;
    g_date_time_unref(d);
    return r;
}

typedef struct { char *url; gint64 date, dur; gboolean ad, prefetch; char *map; } PSeg;
typedef struct { gint64 a, b; } Range;

static void reload(Hls *h);
static gboolean reload_cb(gpointer p) {
    Hls *h = p;
    h->reload_src = 0;
    reload(h);
    return G_SOURCE_REMOVE;
}

static void media_done(Hls *h, guint st, char *body) {
    if (st != 200 || !body || !g_str_has_prefix(body, "#EXTM3U")) {
        if (++h->fails >= 4) { emit(h, HLS_ENDED, 0, NULL); finish(h); return; }
        h->reload_src = g_timeout_add(1000, reload_cb, h);
        return;
    }
    h->fails = 0;
    gint64 seq0 = 0, date = 0, dur = 0;
    gboolean endlist = FALSE, disc = FALSE;
    char *title = NULL, *map = NULL;
    GArray *segs = g_array_new(FALSE, TRUE, sizeof(PSeg));
    GArray *ads = g_array_new(FALSE, FALSE, sizeof(Range));
    char **lines = g_strsplit(body, "\n", -1);
    for (char **l = lines; *l; l++) {
        g_strchomp(*l);
        const char *s = *l;
        if (g_str_has_prefix(s, "#EXT-X-MEDIA-SEQUENCE:")) seq0 = g_ascii_strtoll(s + 22, NULL, 10);
        else if (g_str_has_prefix(s, "#EXT-X-PROGRAM-DATE-TIME:")) date = iso_ms(s + 25);
        else if (g_str_has_prefix(s, "#EXT-X-DISCONTINUITY")) disc = TRUE;
        else if (g_str_has_prefix(s, "#EXT-X-MAP:")) { g_free(map); map = attr(s + 11, "URI"); }
        else if (g_str_has_prefix(s, "#EXTINF:")) {
            dur = (gint64)(g_ascii_strtod(s + 8, NULL) * 1000);
            const char *c = strchr(s, ',');
            g_free(title);
            title = g_strdup(c ? c + 1 : "");
        } else if (g_str_has_prefix(s, "#EXT-X-DATERANGE:")) {
            char *id = attr(s + 17, "ID"), *cl = attr(s + 17, "CLASS");
            if (!g_strcmp0(cl, "twitch-stitched-ad") || (id && g_str_has_prefix(id, "stitched-ad-"))) {
                char *sd = attr(s + 17, "START-DATE"), *du = attr(s + 17, "DURATION");
                char *fill = attr(s + 17, "X-TV-TWITCH-AD-POD-FILLED-DURATION");
                char *cid = attr(s + 17, "X-TV-TWITCH-AD-COMMERCIAL-ID");
                if (!cid) cid = attr(s + 17, "X-TV-TWITCH-AD-ROLL-TYPE");
                double secs = g_ascii_strtod(fill ? fill : du ? du : "0", NULL);
                Range r = {iso_ms(sd), iso_ms(sd) + (gint64)(g_ascii_strtod(du ? du : "0", NULL) * 1000)};
                if (r.a) g_array_append_val(ads, r);
                if (cid && secs > 0 && !g_hash_table_contains(h->ads_told, cid)) {
                    g_hash_table_add(h->ads_told, g_strdup(cid));
                    emit(h, HLS_AD, (int)(secs + 0.999), NULL);
                }
                g_free(sd); g_free(du); g_free(fill); g_free(cid);
            }
            g_free(id); g_free(cl);
        } else if (g_str_has_prefix(s, "#EXT-X-TWITCH-PREFETCH:")) {
            if (!segs->len) continue;
            PSeg *last = &g_array_index(segs, PSeg, segs->len - 1);
            PSeg p = {g_strdup(s + 23), last->date ? last->date + last->dur : 0, last->dur, FALSE, TRUE,
                      g_strdup(map)};
            p.ad = disc || last->ad;
            g_array_append_val(segs, p);
        } else if (g_str_has_prefix(s, "#EXT-X-ENDLIST")) endlist = TRUE;
        else if (*s && *s != '#') {
            PSeg p = {g_strdup(s), date, dur, title && strstr(title, "Amazon"), FALSE, g_strdup(map)};
            if (!p.ad) disc = FALSE; /* tras contenido normal, ya no se arrastra la discontinuidad del anuncio */
            g_array_append_val(segs, p);
            date = 0;
        }
    }
    g_strfreev(lines);
    for (guint i = 0; i < segs->len; i++) { /* anuncios por rango de fechas */
        PSeg *p = &g_array_index(segs, PSeg, i);
        for (guint j = 0; j < ads->len && !p->ad; j++) {
            Range *r = &g_array_index(ads, Range, j);
            if (p->date && p->date >= r->a && p->date < r->b) p->ad = TRUE;
        }
    }
    gboolean content = FALSE;
    for (guint i = 0; i < segs->len; i++) content |= !g_array_index(segs, PSeg, i).ad;
    if (!content && !h->have_content && !h->preroll_told && segs->len) {
        h->preroll_told = TRUE;
        emit(h, HLS_PREROLL, 0, NULL);
    }
    /* primera carga: empezar a LIVE_EDGE segmentos del final, como streamlink en baja latencia */
    gint64 from = h->last_seq < 0 ? seq0 + MAX(0, (gint64)segs->len - LIVE_EDGE) : h->last_seq + 1;
    if (h->last_seq >= 0 && from < seq0) from = seq0; /* nos quedamos atrás: saltar al principio */
    for (guint i = 0; i < segs->len; i++) {
        PSeg *p = &g_array_index(segs, PSeg, i);
        gint64 seq = seq0 + i;
        if (seq < from) continue;
        h->last_seq = seq;
        if (p->ad) continue;
        h->have_content = TRUE;
        if (p->map && g_strcmp0(p->map, h->map_uri)) {
            g_free(h->map_uri);
            h->map_uri = g_strdup(p->map);
            Seg *m = g_new0(Seg, 1);
            m->url = g_strdup(p->map);
            m->map = TRUE;
            g_queue_push_tail(&h->segs, m);
        }
        Seg *sg = g_new0(Seg, 1);
        sg->url = g_strdup(p->url);
        g_queue_push_tail(&h->segs, sg);
    }
    /* recargar al ritmo de los segmentos (≈2 s) */
    gint64 wait = segs->len ? g_array_index(segs, PSeg, segs->len - 1).dur : 2000;
    for (guint i = 0; i < segs->len; i++) {
        PSeg *p = &g_array_index(segs, PSeg, i);
        g_free(p->url); g_free(p->map);
    }
    g_array_free(segs, TRUE);
    g_array_free(ads, TRUE);
    g_free(title); g_free(map);
    pump(h);
    if (endlist) { emit(h, HLS_ENDED, 0, NULL); finish(h); return; }
    h->reload_src = g_timeout_add(CLAMP(wait, 500, 4000), reload_cb, h);
}

static void reload(Hls *h) {
    if (h->stopped) return;
    SoupMessage *m = soup_message_new("GET", h->media_url);
    if (!m) { emit(h, HLS_ERROR, 0, "URL de video inválida"); return; }
    get_text(h, m, media_done);
}

/* ---------- lista maestra: calidades ---------- */

static int q_rank(const char *n) {
    if (!strcmp(n, "audio_only")) return 0;
    int hh = 0, f = 0;
    if (!strchr(n, 'p') || sscanf(n, "%dp%d", &hh, &f) < 1) return -1;
    return hh * 1000 + (f ? f : 30);
}

static void master_done(Hls *h, guint st, char *body) {
    if (st == 404) { emit(h, HLS_OFFLINE, 0, NULL); finish(h); return; }
    if (st != 200 || !body || !g_str_has_prefix(body, "#EXTM3U")) {
        char *e = g_strdup_printf("Twitch rechazó la lista de video (%u)", st);
        emit(h, HLS_ERROR, st, e);
        g_free(e);
        return;
    }
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free), *urls = g_ptr_array_new_with_free_func(g_free);
    GHashTable *media_names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    char **lines = g_strsplit(body, "\n", -1);
    for (char **l = lines; *l; l++) {
        g_strchomp(*l);
        if (g_str_has_prefix(*l, "#EXT-X-MEDIA:")) { /* formato viejo: NAME en EXT-X-MEDIA */
            char *gid = attr(*l + 13, "GROUP-ID"), *nm = attr(*l + 13, "NAME");
            if (gid && nm) g_hash_table_replace(media_names, gid, nm);
            else { g_free(gid); g_free(nm); }
        } else if (g_str_has_prefix(*l, "#EXT-X-STREAM-INF:") && l[1]) {
            char *nm = attr(*l + 18, "IVS-NAME");
            if (!nm) nm = attr(*l + 18, "STABLE-VARIANT-ID");
            if (!nm) {
                char *v = attr(*l + 18, "VIDEO");
                const char *mn = v ? g_hash_table_lookup(media_names, v) : NULL;
                nm = g_strdup(mn ? mn : v);
                g_free(v);
            }
            if (nm) {
                char *sp = strchr(nm, ' '); /* "1080p60 (source)" */
                if (sp) *sp = 0;
                if (!g_ascii_strcasecmp(nm, "audio") || !g_ascii_strcasecmp(nm, "Audio")) { g_free(nm); nm = g_strdup("audio_only"); }
                g_strchomp(l[1]);
                if (q_rank(nm) >= 0) { g_ptr_array_add(names, nm); g_ptr_array_add(urls, g_strdup(l[1])); }
                else g_free(nm);
            }
        }
    }
    g_strfreev(lines);
    g_hash_table_destroy(media_names);
    if (!names->len) {
        emit(h, HLS_ERROR, 0, "La lista de Twitch no trae calidades");
    } else {
        g_ptr_array_add(names, NULL);
        emit(h, HLS_QUALITIES, names->len - 1, (const char *)names->pdata);
        g_ptr_array_set_size(names, names->len - 1);
        int pick = -1;
        char **chain = g_strsplit(h->chain, ",", -1);
        for (char **c = chain; *c && pick < 0; c++)
            for (guint i = 0; i < names->len; i++) {
                if (!strcmp(names->pdata[i], *c)) { pick = i; break; }
                if (!strcmp(*c, "best")) { /* la de mayor resolución */
                    int b = -1;
                    for (guint j = 0; j < names->len; j++)
                        if (strcmp(names->pdata[j], "audio_only") && (b < 0 || q_rank(names->pdata[j]) > q_rank(names->pdata[b]))) b = j;
                    pick = b;
                    break;
                }
            }
        g_strfreev(chain);
        if (pick < 0) pick = 0;
        h->media_url = g_strdup(urls->pdata[pick]);
        emit(h, HLS_PICKED, pick, names->pdata[pick]);
        reload(h);
    }
    g_ptr_array_unref(names);
    g_ptr_array_unref(urls);
}

/* ---------- token de reproducción ---------- */

static void token_done(Hls *h, guint st, char *body) {
    JsonParser *jp = json_parser_new();
    JsonObject *tok = NULL;
    gboolean offline = FALSE;
    if (body && json_parser_load_from_data(jp, body, -1, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(jp))) {
        JsonObject *d = jobj(json_node_get_object(json_parser_get_root(jp)), "data");
        if (d && json_object_has_member(d, "streamPlaybackAccessToken")) {
            JsonNode *n = json_object_get_member(d, "streamPlaybackAccessToken");
            if (JSON_NODE_HOLDS_OBJECT(n)) tok = json_node_get_object(n);
            else offline = TRUE; /* null: canal offline o inexistente */
        }
    }
    if (offline) { emit(h, HLS_OFFLINE, 0, NULL); finish(h); }
    else if (!tok || !jstr(tok, "value") || !jstr(tok, "signature")) {
        char *e = g_strdup_printf("Twitch no dio el token de video (%u)", st);
        emit(h, HLS_ERROR, st, e);
        g_free(e);
    } else {
        char *t = g_uri_escape_string(jstr(tok, "value"), NULL, FALSE);
        char *u = g_strdup_printf("https://usher.ttvnw.net/api/v2/channel/hls/%s.m3u8?platform=web&p=%d"
                                  "&allow_source=true&allow_audio_only=true&playlist_include_framerate=true"
                                  "&multigroup_video=true&supported_codecs=h264&fast_bread=true&sig=%s&token=%s",
                                  h->channel, g_random_int_range(0, 999999), jstr(tok, "signature"), t);
        SoupMessage *m = soup_message_new("GET", u);
        if (m) get_text(h, m, master_done);
        else emit(h, HLS_ERROR, 0, "URL de usher inválida");
        g_free(t); g_free(u);
    }
    g_object_unref(jp);
}

Hls *hls_start(const char *channel, const char *chain, HlsCb cb, gpointer ud) {
    Hls *h = g_new0(Hls, 1);
    h->ref = 1;
    h->channel = g_ascii_strdown(channel, -1);
    h->chain = g_strdup(chain);
    h->cb = cb; h->ud = ud;
    h->cancel = g_cancellable_new();
    h->buf = g_byte_array_new();
    h->last_seq = -1;
    h->ads_told = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_mutex_init(&h->mu);
    g_cond_init(&h->cv);
    g_queue_init(&h->segs);
    g_mutex_lock(&reg_mu);
    if (!reg) reg = g_hash_table_new(NULL, NULL);
    h->id = ++next_id;
    g_hash_table_insert(reg, GINT_TO_POINTER(h->id), h);
    g_mutex_unlock(&reg_mu);

    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "operationName"); json_builder_add_string_value(b, "PlaybackAccessToken");
    json_builder_set_member_name(b, "extensions"); json_builder_begin_object(b);
    json_builder_set_member_name(b, "persistedQuery"); json_builder_begin_object(b);
    json_builder_set_member_name(b, "version"); json_builder_add_int_value(b, 1);
    json_builder_set_member_name(b, "sha256Hash"); json_builder_add_string_value(b, GQL_HASH);
    json_builder_end_object(b); json_builder_end_object(b);
    json_builder_set_member_name(b, "variables"); json_builder_begin_object(b);
    json_builder_set_member_name(b, "isLive"); json_builder_add_boolean_value(b, TRUE);
    json_builder_set_member_name(b, "login"); json_builder_add_string_value(b, h->channel);
    json_builder_set_member_name(b, "isVod"); json_builder_add_boolean_value(b, FALSE);
    json_builder_set_member_name(b, "vodID"); json_builder_add_string_value(b, "");
    json_builder_set_member_name(b, "playerType"); json_builder_add_string_value(b, "embed");
    json_builder_set_member_name(b, "platform"); json_builder_add_string_value(b, "site");
    json_builder_end_object(b);
    json_builder_end_object(b);
    JsonGenerator *g = json_generator_new();
    JsonNode *root = json_builder_get_root(b);
    json_generator_set_root(g, root);
    gsize n;
    char *js = json_generator_to_data(g, &n);
    json_node_unref(root);
    g_object_unref(g);
    g_object_unref(b);

    SoupMessage *m = soup_message_new("POST", "https://gql.twitch.tv/gql");
    soup_message_headers_replace(soup_message_get_request_headers(m), "Client-ID", GQL_CLIENT);
    GBytes *body = g_bytes_new_take(js, n);
    soup_message_set_request_body_from_bytes(m, "application/json", body);
    g_bytes_unref(body);
    get_text(h, m, token_done);
    return h;
}

void hls_stop(Hls *h) {
    if (!h || h->stopped) return;
    h->stopped = TRUE;
    g_cancellable_cancel(h->cancel);
    if (h->reload_src) { g_source_remove(h->reload_src); h->reload_src = 0; }
    finish(h);
    g_mutex_lock(&reg_mu);
    g_hash_table_remove(reg, GINT_TO_POINTER(h->id));
    g_mutex_unlock(&reg_mu);
    hls_unref(h);
}

gboolean hls_alive(Hls *h) { return h && !h->stopped && !h->eof; }
