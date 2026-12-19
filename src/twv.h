#pragma once
#include <gtk/gtk.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

#define TV_CLIENT_ID "ue6666qo983tsx6so1t0vnawi233wa"
#define TWV_SCOPES "channel_read chat:read chat:edit user_blocks_edit user_blocks_read " \
                   "user_follows_edit user_read user:read:follows user:read:emotes"
#define MINER_DIR  ".local/share/twitch-miner"

/* ---- util.c ---- */
typedef struct {
    char *login, *user_id, *token, *scopes;
} Auth;
extern Auth auth;
extern SoupSession *http;
extern int ui_scale; /* 1 o 2: resolución de emotes */

typedef void (*JsonCb)(JsonNode *root, guint status, gpointer ud);
typedef void (*BytesCb)(GBytes *bytes, gpointer ud);
void http_init(void);
void http_shutdown(void);
enum { AUTH_NONE, AUTH_HELIX, AUTH_OAUTH, HTTP_FRESH = 0x100 /* | modo: sin caché */ };
void http_json(const char *method, const char *url, int auth_mode, const char *form,
               JsonCb cb, gpointer ud);
void http_bytes(const char *url, BytesCb cb, gpointer ud);
void gql(const char *query, JsonNode *vars /* se adueña; o NULL */, JsonCb cb, gpointer ud);
char *cfg_file(const char *name);
GKeyFile *cfg(void);
void cfg_save(void);
gboolean auth_load(void);
gboolean auth_can_send(void);
void auth_login(GtkWindow *parent, GCallback done, gpointer ud);
void open_url(GtkWidget *w, const char *url);
const char *jstr(JsonObject *o, const char *k);
JsonArray *jarr(JsonObject *o, const char *k);
JsonObject *jobj(JsonObject *o, const char *k);
char *fmt_points(long n);
GSubprocess *spawn(GSubprocessFlags flags, GError **err, const char *arg0, ...) G_GNUC_NULL_TERMINATED;
int free_port(void);
const char *state_dir(void);
char *state_path(const char *rel);
const char *data_dir(void);
char *python_path(void);
char *cookie_path(const char *login);
const char *streamlink_path(void);
gboolean deps_ready(void);

/* ---- emote.c ---- */
GdkPaintable *emote_get(const char *url, int w_hint, int h_hint);
void emotes_global(void);
void emotes_channel(const char *room_id);
typedef struct {
    const char *url; int w, h;
    const char *big, *owner; /* imagen grande para el tooltip, autor */
    int prov;                /* 0 7TV, 1 BTTV, 2 FFZ, 3 Twitch */
    gboolean global;
} EmoteRef;
gboolean emote_lookup(const char *name, EmoteRef *out);
typedef void (*EmoteFn)(const char *name, const EmoteRef *e, gpointer ud);
void emotes_foreach(int scope, EmoteFn fn, gpointer ud); /* 0 canal, 1 globales, 2 tus emotes de Twitch */
const char *emote_provider_name(int prov);
gboolean badge_info(const char *set, const char *ver, char **url, char **title, char **big);
void emotes_twitch_sets(const char *emote_sets);   /* GLOBALUSERSTATE */
void emotes_twitch_user(const char *broadcaster_id); /* con user:read:emotes */
void emote_set_animate(gboolean on);
void emotes_reload(void); /* recarga manual (botón) */
void emote_set_provider(int p, gboolean on); /* 0 7TV, 1 BTTV, 2 FFZ */
/* added: NULL en la primera carga del canal; en recargas, nombres nuevos separados por espacio */
void emotes_on_loaded(void (*cb)(int n7tv, int nbttv, int nffz, const char *added));

/* ---- msg.c (widget de un mensaje) ---- */
#define TWV_TYPE_MSG (twv_msg_get_type())
G_DECLARE_FINAL_TYPE(TwvMsg, twv_msg, TWV, MSG, GtkWidget)
typedef struct {
    const char *text;        /* mensaje */
    const char *emotes_tag;  /* tag "emotes" de IRC */
    const char *badges_tag;
    const char *name;        /* display-name */
    const char *color;       /* #rrggbb o NULL */
    const char *system;      /* texto de sistema (subs, etc.) o NULL */
    gboolean action, highlight, notice;
    const char *kind;        /* clase CSS extra (literal estático), p. ej. "milestone" */
} MsgSpec;
GtkWidget *twv_msg_new(const MsgSpec *s);
void twv_msg_set_deleted(TwvMsg *m);
const char *twv_msg_link_at(TwvMsg *m, double x, double y);
void twv_msg_rebuild(TwvMsg *m);

/* ---- chat.c ---- */
GtkWidget *chat_new(void);
void chat_join(const char *channel);
void chat_relogin(void);
void chat_notice(const char *t);
void chat_rebuild_all(void);
void chat_add_spec(const MsgSpec *s);
void chat_set_my_color(const char *c);

/* ---- identity.c: tu insignia y color en el chat ---- */
GtkWidget *identity_button(void);
void identity_refresh(void);
void identity_set_color(const char *c);

/* ---- emotemenu.c ---- */
void emote_menu_attach(GtkEntry *entry);
void emote_menu_popup(void);

/* ---- social.c: seguir y suscripción ---- */
GtkWidget *social_widget(void);
void social_set_channel(const char *login);
void social_set_userstate(const char *badges, const char *badge_info);
gboolean social_following(gint64 *since_us);
gboolean social_known(void);
gboolean social_subscribed(void);
void social_on_change(void (*cb)(void));

/* ---- events.c: fijados, encuestas, predicciones y racha (arriba del chat) ---- */
GtkWidget *events_new(void);
void events_set_channel(const char *login, const char *id);
void events_refresh_soon(void);
void events_share_streak(void);
const char *events_channel_id(void);

/* ---- video.c ---- */
GtkWidget *video_new(GtkWindow *win);
void video_play(const char *channel);
void video_shutdown(void);
void video_toggle_fullscreen(void);

/* ---- points.c ---- */
GtkWidget *points_new(void);
GtkWidget *points_button(void); /* saldo compacto junto al chat; el detalle va en su ventanita */
void points_start(const char *channel);
void points_stop(void);
void points_set_streak(int n, const char *state, int next, gboolean can_share);

/* ---- media.c ---- */
void media_init(GtkApplication *a);
void media_set_playing(gboolean p);
void media_set_info(const char *channel, const char *stream_title);
void media_set_window(GtkWindow *w);
void media_shutdown(void);
void video_set_paused(gboolean p);

/* ---- main.c ---- */
void app_switch_channel(const char *channel);
GtkWindow *app_window(void);
void app_set_fullscreen(gboolean fs);
void app_toggle_chat(void);

/* hls.c — cliente HLS de Twitch (baja latencia) que alimenta a mpv sin streamlink */
typedef struct Hls Hls;
enum { HLS_QUALITIES, HLS_PICKED, HLS_READY, HLS_AD, HLS_PREROLL, HLS_OFFLINE, HLS_ENDED, HLS_ERROR };
typedef void (*HlsCb)(Hls *h, int kind, int val, const char *msg, gpointer ud);
struct mpv_handle;
void hls_register(struct mpv_handle *mpv);
Hls *hls_start(const char *channel, const char *quality_chain, HlsCb cb, gpointer ud);
void hls_stop(Hls *h);
void hls_unref(Hls *h);
char *hls_uri(Hls *h);
gboolean hls_alive(Hls *h);
