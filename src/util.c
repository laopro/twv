#include "twv.h"
#include <string.h>
#include <glib/gstdio.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

Auth auth;
SoupSession *http;
int ui_scale = 1;
static SoupCache *cache;
static GKeyFile *config;

/* ---------------- HTTP ---------------- */

void http_init(void) {
    http = soup_session_new_with_options("user-agent", "twv/1.0", "max-conns-per-host", 6, NULL);
    char *dir = g_build_filename(g_get_user_cache_dir(), "twv", "http", NULL);
    cache = soup_cache_new(dir, SOUP_CACHE_SINGLE_USER);
    soup_cache_set_max_size(cache, 96 * 1024 * 1024);
    soup_session_add_feature(http, SOUP_SESSION_FEATURE(cache));
    soup_cache_load(cache);
    g_free(dir);
}

void http_shutdown(void) {
    soup_cache_flush(cache);
    soup_cache_dump(cache);
}

typedef struct {
    SoupMessage *msg;
    JsonCb jcb;
    BytesCb bcb;
    gpointer ud;
} Req;

static void req_done(GObject *src, GAsyncResult *res, gpointer p) {
    Req *r = p;
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
    guint st = soup_message_get_status(r->msg);
    if (r->bcb) {
        r->bcb((b && st == 200) ? b : NULL, r->ud);
    } else if (r->jcb) {
        JsonParser *jp = json_parser_new();
        JsonNode *root = NULL;
        gsize n = 0;
        const char *d = b ? g_bytes_get_data(b, &n) : NULL;
        if (d && n && json_parser_load_from_data(jp, d, n, NULL)) root = json_parser_get_root(jp);
        r->jcb(root, st, r->ud);
        g_object_unref(jp);
    }
    if (b) g_bytes_unref(b);
    g_object_unref(r->msg);
    g_free(r);
}

void http_json(const char *method, const char *url, int mode, const char *form, JsonCb cb,
               gpointer ud) {
    SoupMessage *m = form ? soup_message_new_from_encoded_form(method, url, g_strdup(form))
                          : soup_message_new(method, url);
    if (!m) { cb(NULL, 0, ud); return; }
    SoupMessageHeaders *h = soup_message_get_request_headers(m);
    if (mode & HTTP_FRESH) soup_message_headers_replace(h, "Cache-Control", "no-cache");
    mode &= ~HTTP_FRESH;
    if (mode == AUTH_HELIX && auth.token) {
        char *a = g_strconcat("Bearer ", auth.token, NULL);
        soup_message_headers_replace(h, "Authorization", a);
        soup_message_headers_replace(h, "Client-Id", TV_CLIENT_ID);
        g_free(a);
    } else if (mode == AUTH_OAUTH && auth.token) {
        char *a = g_strconcat("OAuth ", auth.token, NULL);
        soup_message_headers_replace(h, "Authorization", a);
        g_free(a);
    }
    Req *r = g_new0(Req, 1);
    r->msg = m; r->jcb = cb; r->ud = ud;
    soup_session_send_and_read_async(http, m, G_PRIORITY_DEFAULT, NULL, req_done, r);
}

/* GQL de Twitch: con sesión usa el token (cliente TV), sin sesión el cliente web anónimo */
void gql(const char *query, JsonNode *vars, JsonCb cb, gpointer ud) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "query");
    json_builder_add_string_value(b, query);
    if (vars) {
        json_builder_set_member_name(b, "variables");
        json_builder_add_value(b, vars);
    }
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
    SoupMessageHeaders *h = soup_message_get_request_headers(m);
    if (auth.token) {
        char *a = g_strconcat("OAuth ", auth.token, NULL);
        soup_message_headers_replace(h, "Authorization", a);
        soup_message_headers_replace(h, "Client-Id", TV_CLIENT_ID);
        g_free(a);
    } else soup_message_headers_replace(h, "Client-Id", "kimne78kx3ncx6brgo4mv6wki5h1ko");
    GBytes *body = g_bytes_new_take(js, n);
    soup_message_set_request_body_from_bytes(m, "application/json", body);
    g_bytes_unref(body);
    Req *r = g_new0(Req, 1);
    r->msg = m; r->jcb = cb; r->ud = ud;
    soup_session_send_and_read_async(http, m, G_PRIORITY_DEFAULT, NULL, req_done, r);
}

void http_bytes(const char *url, BytesCb cb, gpointer ud) {
    SoupMessage *m = soup_message_new("GET", url);
    if (!m) { cb(NULL, ud); return; }
    Req *r = g_new0(Req, 1);
    r->msg = m; r->bcb = cb; r->ud = ud;
    soup_session_send_and_read_async(http, m, G_PRIORITY_LOW, NULL, req_done, r);
}

const char *jstr(JsonObject *o, const char *k) {
    if (!o || !json_object_has_member(o, k)) return NULL;
    JsonNode *n = json_object_get_member(o, k);
    return JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING
               ? json_node_get_string(n) : NULL;
}

JsonArray *jarr(JsonObject *o, const char *k) {
    if (!o || !json_object_has_member(o, k)) return NULL;
    JsonNode *n = json_object_get_member(o, k);
    return JSON_NODE_HOLDS_ARRAY(n) ? json_node_get_array(n) : NULL;
}

JsonObject *jobj(JsonObject *o, const char *k) {
    if (!o || !json_object_has_member(o, k)) return NULL;
    JsonNode *n = json_object_get_member(o, k);
    return JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n) : NULL;
}

char *fmt_points(long n) {
    char raw[32], out[64];
    g_snprintf(raw, sizeof raw, "%ld", n < 0 ? -n : n);
    int len = strlen(raw), o = 0;
    if (n < 0) out[o++] = '-';
    for (int i = 0; i < len; i++) {
        if (i && (len - i) % 3 == 0) { memcpy(out + o, " ", 3); o += 3; }
        out[o++] = raw[i];
    }
    out[o] = 0;
    return g_strdup(out);
}

void open_url(GtkWidget *w, const char *url) {
    GtkUriLauncher *l = gtk_uri_launcher_new(url);
    GtkRoot *root = w ? gtk_widget_get_root(w) : NULL;
    gtk_uri_launcher_launch(l, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, NULL, NULL);
    g_object_unref(l);
}

/* ---------------- config ---------------- */

char *cfg_file(const char *name) {
    char *dir = g_build_filename(g_get_user_config_dir(), "twv", NULL);
    g_mkdir_with_parents(dir, 0700);
    char *p = g_build_filename(dir, name, NULL);
    g_free(dir);
    return p;
}

GKeyFile *cfg(void) {
    if (!config) {
        config = g_key_file_new();
        char *p = cfg_file("config.ini");
        g_key_file_load_from_file(config, p, G_KEY_FILE_NONE, NULL);
        g_free(p);
    }
    return config;
}

void cfg_save(void) {
    char *p = cfg_file("config.ini");
    g_key_file_save_to_file(cfg(), p, NULL);
    g_free(p);
}

/* ---------------- auth ---------------- */

static void auth_set(const char *login, const char *id, const char *tok, const char *scopes) {
    g_free(auth.login); g_free(auth.user_id); g_free(auth.token); g_free(auth.scopes);
    auth.login = g_strdup(login); auth.user_id = g_strdup(id);
    auth.token = g_strdup(tok); auth.scopes = g_strdup(scopes ? scopes : "");
}

static void auth_write(void) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "login");   json_builder_add_string_value(b, auth.login);
    json_builder_set_member_name(b, "user_id"); json_builder_add_string_value(b, auth.user_id);
    json_builder_set_member_name(b, "token");   json_builder_add_string_value(b, auth.token);
    json_builder_set_member_name(b, "scopes");  json_builder_add_string_value(b, auth.scopes);
    json_builder_end_object(b);
    JsonGenerator *g = json_generator_new();
    JsonNode *root = json_builder_get_root(b);
    json_generator_set_root(g, root);
    char *p = cfg_file("auth.json");
    json_generator_to_file(g, p, NULL);
    g_chmod(p, 0600);
    g_free(p);
    json_node_unref(root);
    g_object_unref(g); g_object_unref(b);

    /* misma sesión para el miner de puntos */
    char *py = python_path();
    char *ck = cookie_path(auth.login);
    char *argv[] = {py, "-I", "-c",
                    "import pickle,sys,os;os.makedirs(os.path.dirname(sys.argv[3]),exist_ok=True);"
                    "pickle.dump([{'name':'auth-token','value':sys.argv[1]},"
                    "{'name':'persistent','value':sys.argv[2]}],open(sys.argv[3],'wb'))",
                    auth.token, auth.user_id, ck, NULL};
    g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL, NULL, NULL);
    char *uf = g_build_filename(g_get_user_config_dir(), "tw", NULL);
    g_mkdir_with_parents(uf, 0700);
    char *ufile = g_build_filename(uf, "usuario", NULL);
    char *line = g_strconcat(auth.login, "\n", NULL);
    g_file_set_contents(ufile, line, -1, NULL);
    g_free(line); g_free(ufile); g_free(uf); g_free(py); g_free(ck);
}

/* valida un token de forma síncrona (solo al arrancar) */
static gboolean validate_sync(const char *tok) {
    SoupMessage *m = soup_message_new("GET", "https://id.twitch.tv/oauth2/validate");
    char *a = g_strconcat("OAuth ", tok, NULL);
    soup_message_headers_replace(soup_message_get_request_headers(m), "Authorization", a);
    g_free(a);
    GBytes *b = soup_session_send_and_read(http, m, NULL, NULL);
    gboolean ok = FALSE;
    if (b && soup_message_get_status(m) == 200) {
        JsonParser *jp = json_parser_new();
        gsize n;
        const char *d = g_bytes_get_data(b, &n);
        if (json_parser_load_from_data(jp, d, n, NULL)) {
            JsonObject *o = json_node_get_object(json_parser_get_root(jp));
            GString *sc = g_string_new(NULL);
            JsonArray *arr = jarr(o, "scopes");
            for (guint i = 0; arr && i < json_array_get_length(arr); i++)
                g_string_append_printf(sc, "%s%s", i ? " " : "", json_array_get_string_element(arr, i));
            auth_set(jstr(o, "login"), jstr(o, "user_id"), tok, sc->str);
            g_string_free(sc, TRUE);
            ok = TRUE;
        }
        g_object_unref(jp);
    }
    if (b) g_bytes_unref(b);
    g_object_unref(m);
    return ok;
}

gboolean auth_load(void) {
    char *p = cfg_file("auth.json");
    JsonParser *jp = json_parser_new();
    gboolean ok = FALSE;
    if (json_parser_load_from_file(jp, p, NULL)) {
        JsonObject *o = json_node_get_object(json_parser_get_root(jp));
        if (jstr(o, "token")) {
            auth_set(jstr(o, "login"), jstr(o, "user_id"), jstr(o, "token"), jstr(o, "scopes"));
            ok = TRUE;
        }
    }
    g_object_unref(jp);
    g_free(p);
    if (ok) return TRUE;

    /* primera vez: reutiliza la sesión del miner si existe */
    char *uf = g_build_filename(g_get_user_config_dir(), "tw", "usuario", NULL);
    char *user = NULL;
    if (g_file_get_contents(uf, &user, NULL, NULL)) {
        g_strstrip(user);
        char *py = python_path();
        char *ck = cookie_path(user);
        char *argv[] = {py, "-I", "-c",
                        "import pickle,sys;c=pickle.load(open(sys.argv[1],'rb'));"
                        "print([x['value'] for x in c if x['name']=='auth-token'][0])",
                        ck, NULL};
        char *out = NULL;
        if (g_file_test(ck, G_FILE_TEST_EXISTS) &&
            g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL,
                         NULL, NULL) && out) {
            g_strstrip(out);
            if (*out && validate_sync(out)) { auth_write(); ok = TRUE; }
        }
        g_free(out); g_free(py); g_free(ck);
    }
    g_free(user); g_free(uf);
    return ok;
}

gboolean auth_can_send(void) {
    return auth.token && auth.scopes && strstr(auth.scopes, "chat:edit");
}

/* --- login por código (twitch.tv/activate) --- */

typedef struct {
    GtkWindow *win;
    GtkLabel *code, *status;
    GtkWidget *open_btn;
    char *device_code, *uri, *tok;
    int interval;
    gboolean dead, pending;
    GCallback done;
    gpointer ud;
} Login;

static gboolean login_check_dead(Login *l) {
    l->pending = FALSE;
    if (!l->dead) return FALSE;
    g_free(l->device_code); g_free(l->uri); g_free(l->tok);
    g_free(l);
    return TRUE;
}

static void login_poll(Login *l);

static void login_validated(JsonNode *root, guint st, gpointer p) {
    Login *l = p;
    if (login_check_dead(l)) return;
    JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
    if (st != 200 || !o) { gtk_label_set_text(l->status, "Error validando la sesión"); return; }
    GString *sc = g_string_new(NULL);
    JsonArray *arr = jarr(o, "scopes");
    for (guint i = 0; arr && i < json_array_get_length(arr); i++)
        g_string_append_printf(sc, "%s%s", i ? " " : "", json_array_get_string_element(arr, i));
    auth_set(jstr(o, "login"), jstr(o, "user_id"), l->tok, sc->str);
    g_string_free(sc, TRUE);
    auth_write();
    GCallback done = l->done;
    gpointer ud = l->ud;
    l->pending = TRUE; /* evita que destroy libere; lo liberamos aquí */
    gtk_window_destroy(l->win);
    l->dead = TRUE;
    login_check_dead(l);
    if (done) ((void (*)(gpointer))done)(ud);
}

static void login_token(JsonNode *root, guint st, gpointer p) {
    Login *l = p;
    if (login_check_dead(l)) return;
    JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
    if (st == 200 && o && jstr(o, "access_token")) {
        l->tok = g_strdup(jstr(o, "access_token"));
        gtk_label_set_text(l->status, "¡Listo! Validando…");
        char *old = auth.token;
        auth.token = l->tok;
        l->pending = TRUE;
        http_json("GET", "https://id.twitch.tv/oauth2/validate", AUTH_OAUTH, NULL, login_validated, l);
        auth.token = old;
        return;
    }
    const char *msg = o ? jstr(o, "message") : NULL;
    if (msg && (g_str_equal(msg, "authorization_pending") || g_str_equal(msg, "slow_down"))) {
        login_poll(l);
        return;
    }
    gtk_label_set_text(l->status, "El código expiró o fue rechazado. Cierra y vuelve a intentar.");
}

static gboolean login_tick(gpointer p) {
    Login *l = p;
    if (login_check_dead(l)) return G_SOURCE_REMOVE;
    char *form = soup_form_encode("client_id", TV_CLIENT_ID, "scopes", TWV_SCOPES, "device_code",
                                  l->device_code, "grant_type",
                                  "urn:ietf:params:oauth:grant-type:device_code", NULL);
    l->pending = TRUE;
    http_json("POST", "https://id.twitch.tv/oauth2/token", AUTH_NONE, form, login_token, l);
    g_free(form);
    return G_SOURCE_REMOVE;
}

static void login_poll(Login *l) {
    l->pending = TRUE;
    g_timeout_add_seconds(MAX(l->interval, 2), login_tick, l);
}

static void login_device(JsonNode *root, guint st, gpointer p) {
    Login *l = p;
    if (login_check_dead(l)) return;
    JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
    if (st != 200 || !o || !jstr(o, "device_code")) {
        gtk_label_set_text(l->status, "No se pudo pedir el código a Twitch");
        return;
    }
    l->device_code = g_strdup(jstr(o, "device_code"));
    l->uri = g_strdup(jstr(o, "verification_uri"));
    l->interval = json_object_get_int_member_with_default(o, "interval", 5);
    gtk_label_set_text(l->code, jstr(o, "user_code"));
    gtk_widget_set_sensitive(l->open_btn, TRUE);
    gtk_label_set_text(l->status, "Esperando que autorices en el navegador…");
    login_poll(l);
}

static void login_open(GtkButton *b, Login *l) {
    if (l->uri) open_url(GTK_WIDGET(b), l->uri);
}

static void login_destroy(GtkWidget *w, Login *l) {
    l->dead = TRUE;
    if (!l->pending) { l->pending = TRUE; login_check_dead(l); }
}

void auth_login(GtkWindow *parent, GCallback done, gpointer ud) {
    Login *l = g_new0(Login, 1);
    l->done = done; l->ud = ud;
    l->win = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(l->win, "Iniciar sesión en Twitch");
    gtk_window_set_transient_for(l->win, parent);
    gtk_window_set_modal(l->win, TRUE);
    gtk_window_set_default_size(l->win, 380, -1);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_add_css_class(box, "login");
    GtkWidget *t = gtk_label_new("Abre twitch.tv/activate e ingresa este código:");
    gtk_label_set_wrap(GTK_LABEL(t), TRUE);
    l->code = GTK_LABEL(gtk_label_new("…"));
    gtk_label_set_selectable(l->code, TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(l->code), "login-code");
    l->open_btn = gtk_button_new_with_label("Abrir twitch.tv/activate");
    gtk_widget_add_css_class(l->open_btn, "suggested-action");
    gtk_widget_set_sensitive(l->open_btn, FALSE);
    g_signal_connect(l->open_btn, "clicked", G_CALLBACK(login_open), l);
    l->status = GTK_LABEL(gtk_label_new("Pidiendo código…"));
    gtk_widget_add_css_class(GTK_WIDGET(l->status), "dim-label");
    gtk_label_set_wrap(l->status, TRUE);
    gtk_box_append(GTK_BOX(box), t);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(l->code));
    gtk_box_append(GTK_BOX(box), l->open_btn);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(l->status));
    gtk_window_set_child(l->win, box);
    g_signal_connect(l->win, "destroy", G_CALLBACK(login_destroy), l);
    gtk_window_present(l->win);

    char *form = soup_form_encode("client_id", TV_CLIENT_ID, "scopes", TWV_SCOPES, NULL);
    l->pending = TRUE;
    http_json("POST", "https://id.twitch.tv/oauth2/device", AUTH_NONE, form, login_device, l);
    g_free(form);
}

/* ---------------- procesos ---------------- */

static void child_setup(gpointer _) { prctl(PR_SET_PDEATHSIG, SIGKILL); }

/* como g_subprocess_new, pero el hijo muere si twv muere */
GSubprocess *spawn(GSubprocessFlags flags, GError **err, const char *arg0, ...) {
    GPtrArray *a = g_ptr_array_new();
    va_list ap;
    va_start(ap, arg0);
    for (const char *s = arg0; s; s = va_arg(ap, const char *)) g_ptr_array_add(a, (gpointer)s);
    va_end(ap);
    g_ptr_array_add(a, NULL);
    GSubprocessLauncher *l = g_subprocess_launcher_new(flags);
    g_subprocess_launcher_set_child_setup(l, child_setup, NULL, NULL);
    GSubprocess *p = g_subprocess_launcher_spawnv(l, (const char *const *)a->pdata, err);
    g_object_unref(l);
    g_ptr_array_free(a, TRUE);
    return p;
}

int free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), port = 0;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof sa;
    if (fd >= 0 && !bind(fd, (struct sockaddr *)&sa, sizeof sa) &&
        !getsockname(fd, (struct sockaddr *)&sa, &len))
        port = ntohs(sa.sin_port);
    if (fd >= 0) close(fd);
    return port;
}

/* ---------------- rutas (portables para el AppImage) ---------------- */

/* estado del miner (venv + cookies): el de twitch-miner si ya existe, si no ~/.local/share/twv */
const char *state_dir(void) {
    static char *d;
    if (!d) {
        char *legacy = g_build_filename(g_get_home_dir(), MINER_DIR, NULL);
        char *lv = g_build_filename(legacy, ".venv", "bin", "python", NULL);
        if (g_file_test(lv, G_FILE_TEST_IS_EXECUTABLE)) d = legacy;
        else { g_free(legacy); d = g_build_filename(g_get_user_data_dir(), "twv", NULL); }
        g_free(lv);
        g_mkdir_with_parents(d, 0700);
    }
    return d;
}

char *state_path(const char *rel) { return g_build_filename(state_dir(), rel, NULL); }

/* archivos de la app (miner_bridge.py, miner/) */
const char *data_dir(void) {
    static char *d;
    if (!d) {
        const char *ad = g_getenv("APPDIR");
        d = ad ? g_build_filename(ad, "usr", "share", "twv", NULL) : g_strdup(TWV_DIR);
    }
    return d;
}

char *python_path(void) { return state_path(".venv/bin/python"); }

char *cookie_path(const char *login) {
    char *f = g_strconcat(login, ".pkl", NULL);
    char *p = g_build_filename(state_dir(), "cookies", f, NULL);
    g_free(f);
    return p;
}

const char *streamlink_path(void) {
    static char *p;
    if (!p) {
        p = g_find_program_in_path("streamlink");
        if (!p) p = state_path(".venv/bin/streamlink");
    }
    return p;
}

gboolean deps_ready(void) {
    char *py = python_path();
    gboolean ok = g_file_test(py, G_FILE_TEST_IS_EXECUTABLE) &&
                  g_file_test(streamlink_path(), G_FILE_TEST_IS_EXECUTABLE);
    g_free(py);
    return ok;
}
