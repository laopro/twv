/* Que el sistema sepa que hay un video reproduciéndose:
 *  - MPRIS (org.mpris.MediaPlayer2.twv): controles multimedia y "media playing"
 *  - Wayland idle-inhibit sobre la ventana que muestra el video
 *  - org.freedesktop.ScreenSaver.Inhibit, portal (gtk_application_inhibit) y logind "idle"
 * Así no se bloquea ni se suspende mientras ves un stream. */
#include "twv.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include <gdk/wayland/gdkwayland.h>
#include <gio/gunixfdlist.h>
#include <string.h>
#include <unistd.h>

static GtkApplication *app;
static GDBusConnection *bus;
static guint mpris_reg[2];
static gboolean playing;
static char *chan, *title;
static guint ss_cookie, gtk_cookie;
static int logind_fd = -1;
static GtkWindow *surf_win;
static struct zwp_idle_inhibit_manager_v1 *wl_mgr;
static struct zwp_idle_inhibitor_v1 *wl_inh;

/* ---------------- Wayland idle-inhibit ---------------- */

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v) {
    if (!strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name))
        wl_mgr = wl_registry_bind(r, name, &zwp_idle_inhibit_manager_v1_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_l = {reg_global, reg_remove};

static void wl_setup(void) {
    GdkDisplay *gd = gdk_display_get_default();
    if (!GDK_IS_WAYLAND_DISPLAY(gd)) return;
    struct wl_display *d = gdk_wayland_display_get_wl_display(gd);
    struct wl_event_queue *q = wl_display_create_queue(d);
    struct wl_display *w = wl_proxy_create_wrapper(d);
    wl_proxy_set_queue((struct wl_proxy *)w, q);
    struct wl_registry *r = wl_display_get_registry(w);
    wl_registry_add_listener(r, &reg_l, NULL);
    wl_display_roundtrip_queue(d, q);
    wl_registry_destroy(r);
    wl_proxy_wrapper_destroy(w);
    if (wl_mgr) wl_proxy_set_queue((struct wl_proxy *)wl_mgr, NULL);
    wl_event_queue_destroy(q);
}

static void wl_update(void) {
    if (wl_inh) { zwp_idle_inhibitor_v1_destroy(wl_inh); wl_inh = NULL; }
    if (playing && wl_mgr && surf_win) {
        GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(surf_win));
        if (s && GDK_IS_WAYLAND_SURFACE(s))
            wl_inh = zwp_idle_inhibit_manager_v1_create_inhibitor(wl_mgr, gdk_wayland_surface_get_wl_surface(s));
    }
    GdkDisplay *gd = gdk_display_get_default();
    if (GDK_IS_WAYLAND_DISPLAY(gd)) wl_display_flush(gdk_wayland_display_get_wl_display(gd));
}

/* ---------------- ScreenSaver / logind / portal ---------------- */

static void ss_done(GObject *src, GAsyncResult *res, gpointer _) {
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    if (!v) return;
    guint c;
    g_variant_get(v, "(u)", &c);
    g_variant_unref(v);
    if (playing && !ss_cookie) ss_cookie = c;
    else g_dbus_connection_call(bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                "org.freedesktop.ScreenSaver", "UnInhibit", g_variant_new("(u)", c),
                                NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL, NULL);
}

static void logind_done(GObject *src, GAsyncResult *res, gpointer _) {
    GUnixFDList *fds = NULL;
    GVariant *v = g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(src), &fds, res, NULL);
    if (v) {
        int fd = fds ? g_unix_fd_list_get(fds, 0, NULL) : -1;
        if (playing && logind_fd < 0) logind_fd = fd;
        else if (fd >= 0) close(fd);
        g_variant_unref(v);
    }
    g_clear_object(&fds);
}

static void inhibit_update(void) {
    if (playing) {
        if (bus && !ss_cookie)
            g_dbus_connection_call(bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                   "org.freedesktop.ScreenSaver", "Inhibit",
                                   g_variant_new("(ss)", "twv", "Viendo un stream"), G_VARIANT_TYPE("(u)"),
                                   G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, ss_done, NULL);
        if (!gtk_cookie && app_window())
            gtk_cookie = gtk_application_inhibit(app, app_window(),
                                                 GTK_APPLICATION_INHIBIT_IDLE | GTK_APPLICATION_INHIBIT_SUSPEND,
                                                 "Viendo un stream");
        if (logind_fd < 0) {
            GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
            if (sys) {
                g_dbus_connection_call_with_unix_fd_list(
                    sys, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                    "Inhibit", g_variant_new("(ssss)", "idle", "twv", "Viendo un stream", "block"),
                    G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, logind_done, NULL);
                g_object_unref(sys);
            }
        }
    } else {
        if (ss_cookie && bus) {
            g_dbus_connection_call(bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                   "org.freedesktop.ScreenSaver", "UnInhibit", g_variant_new("(u)", ss_cookie),
                                   NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL, NULL);
            ss_cookie = 0;
        }
        if (gtk_cookie) { gtk_application_uninhibit(app, gtk_cookie); gtk_cookie = 0; }
        if (logind_fd >= 0) { close(logind_fd); logind_fd = -1; }
    }
    wl_update();
}

/* ---------------- MPRIS ---------------- */

static const char *XML =
    "<node>"
    "<interface name='org.mpris.MediaPlayer2'>"
    "<method name='Raise'/><method name='Quit'/>"
    "<property name='CanQuit' type='b' access='read'/><property name='CanRaise' type='b' access='read'/>"
    "<property name='HasTrackList' type='b' access='read'/><property name='Identity' type='s' access='read'/>"
    "<property name='DesktopEntry' type='s' access='read'/>"
    "<property name='SupportedUriSchemes' type='as' access='read'/>"
    "<property name='SupportedMimeTypes' type='as' access='read'/>"
    "</interface>"
    "<interface name='org.mpris.MediaPlayer2.Player'>"
    "<method name='Play'/><method name='Pause'/><method name='PlayPause'/><method name='Stop'/>"
    "<method name='Next'/><method name='Previous'/>"
    "<method name='Seek'><arg type='x' direction='in'/></method>"
    "<method name='SetPosition'><arg type='o' direction='in'/><arg type='x' direction='in'/></method>"
    "<method name='OpenUri'><arg type='s' direction='in'/></method>"
    "<property name='PlaybackStatus' type='s' access='read'/>"
    "<property name='Metadata' type='a{sv}' access='read'/>"
    "<property name='Rate' type='d' access='read'/><property name='Volume' type='d' access='read'/>"
    "<property name='Position' type='x' access='read'/>"
    "<property name='MinimumRate' type='d' access='read'/><property name='MaximumRate' type='d' access='read'/>"
    "<property name='CanGoNext' type='b' access='read'/><property name='CanGoPrevious' type='b' access='read'/>"
    "<property name='CanPlay' type='b' access='read'/><property name='CanPause' type='b' access='read'/>"
    "<property name='CanSeek' type='b' access='read'/><property name='CanControl' type='b' access='read'/>"
    "</interface></node>";

static GVariant *metadata(void) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "mpris:trackid",
                          g_variant_new_object_path("/io/github/laopro/twv/stream"));
    g_variant_builder_add(&b, "{sv}", "xesam:title",
                          g_variant_new_string(title && *title ? title : (chan ? chan : "twv")));
    const char *artist[] = {chan ? chan : "Twitch", NULL};
    g_variant_builder_add(&b, "{sv}", "xesam:artist", g_variant_new_strv(artist, -1));
    if (chan) {
        char *u = g_strdup_printf("https://twitch.tv/%s", chan);
        g_variant_builder_add(&b, "{sv}", "xesam:url", g_variant_new_string(u));
        g_free(u);
    }
    return g_variant_builder_end(&b);
}

static GVariant *get_prop(GDBusConnection *c, const char *s, const char *p, const char *iface,
                          const char *prop, GError **e, gpointer _) {
    if (!strcmp(prop, "PlaybackStatus")) return g_variant_new_string(playing ? "Playing" : "Paused");
    if (!strcmp(prop, "Metadata")) return metadata();
    if (!strcmp(prop, "Identity")) return g_variant_new_string("twv");
    if (!strcmp(prop, "DesktopEntry")) return g_variant_new_string("io.github.laopro.twv");
    if (!strcmp(prop, "SupportedUriSchemes") || !strcmp(prop, "SupportedMimeTypes"))
        return g_variant_new_strv(NULL, 0);
    if (!strcmp(prop, "Position")) return g_variant_new_int64(0);
    if (!strcmp(prop, "Rate") || !strcmp(prop, "MinimumRate") || !strcmp(prop, "MaximumRate") ||
        !strcmp(prop, "Volume"))
        return g_variant_new_double(1.0);
    if (!strcmp(prop, "HasTrackList") || !strcmp(prop, "CanGoNext") || !strcmp(prop, "CanGoPrevious") ||
        !strcmp(prop, "CanSeek"))
        return g_variant_new_boolean(FALSE);
    return g_variant_new_boolean(TRUE);
}

static void call(GDBusConnection *c, const char *s, const char *p, const char *iface, const char *m,
                 GVariant *args, GDBusMethodInvocation *inv, gpointer _) {
    if (!strcmp(m, "Raise") && app_window()) gtk_window_present(app_window());
    else if (!strcmp(m, "Quit") && app_window()) gtk_window_close(app_window());
    else if (!strcmp(m, "PlayPause")) video_set_paused(playing);
    else if (!strcmp(m, "Pause") || !strcmp(m, "Stop")) video_set_paused(TRUE);
    else if (!strcmp(m, "Play")) video_set_paused(FALSE);
    g_dbus_method_invocation_return_value(inv, NULL);
}

static void emit_changed(void) {
    if (!bus || !mpris_reg[1]) return;
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "PlaybackStatus", g_variant_new_string(playing ? "Playing" : "Paused"));
    g_variant_builder_add(&b, "{sv}", "Metadata", metadata());
    g_dbus_connection_emit_signal(bus, NULL, "/org/mpris/MediaPlayer2", "org.freedesktop.DBus.Properties",
                                  "PropertiesChanged",
                                  g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2.Player", &b, NULL), NULL);
}

void media_init(GtkApplication *a) {
    app = a;
    wl_setup();
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    static const GDBusInterfaceVTable vt = {call, get_prop, NULL};
    GDBusNodeInfo *ni = g_dbus_node_info_new_for_xml(XML, NULL);
    for (int i = 0; i < 2; i++)
        mpris_reg[i] = g_dbus_connection_register_object(bus, "/org/mpris/MediaPlayer2", ni->interfaces[i],
                                                         &vt, NULL, NULL, NULL);
    g_dbus_node_info_unref(ni);
    char *name = g_strdup_printf("org.mpris.MediaPlayer2.twv.instance%d", getpid());
    g_bus_own_name_on_connection(bus, name, G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
    g_free(name);
}

void media_set_playing(gboolean p) {
    if (p == playing) return;
    playing = p;
    inhibit_update();
    emit_changed();
}

void media_set_info(const char *channel, const char *stream_title) {
    if (!g_strcmp0(channel, chan) && !g_strcmp0(stream_title, title)) return;
    g_free(chan); g_free(title);
    chan = g_strdup(channel);
    title = g_strdup(stream_title);
    emit_changed();
}

/* ventana que muestra el video (principal o PiP) */
void media_set_window(GtkWindow *w) {
    surf_win = w;
    wl_update();
}

void media_shutdown(void) {
    playing = FALSE;
    inhibit_update();
}
