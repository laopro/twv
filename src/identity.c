/* Identidad en el chat, como en twitch.tv: insignia (global y del canal) y color del nombre. */
#include "twv.h"
#include <stdlib.h>
#include <string.h>

static GtkWidget *btn, *btn_lbl, *pop, *body;
static char *my_color;
static guint gen; /* descarta respuestas viejas */

/* colores que Twitch deja elegir sin Prime/Turbo */
static const char *PRESETS[] = {"#FF0000", "#0000FF", "#008000", "#B22222", "#FF7F50", "#9ACD32", "#FF4500", "#2E8B57",
                                "#DAA520", "#D2691E", "#5F9EA0", "#1E90FF", "#FF69B4", "#8A2BE2", "#00FF7F"};

static void load(void);

void identity_set_color(const char *c) {
    if (c != my_color) { g_free(my_color); my_color = g_strdup(c); }
    if (!btn_lbl) return;
    char *m = g_markup_printf_escaped("<span foreground=\"%s\" weight=\"bold\">%s</span>", c && *c ? c : "#bf94ff",
                                      auth.login ? auth.login : "");
    gtk_label_set_markup(GTK_LABEL(btn_lbl), m);
    g_free(m);
}

static void clear(GtkWidget *b) {
    GtkWidget *c;
    while ((c = gtk_widget_get_first_child(b))) gtk_box_remove(GTK_BOX(b), c);
}

static GtkWidget *heading(const char *t) {
    GtkWidget *l = gtk_label_new(t);
    gtk_widget_add_css_class(l, "ptitle");
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_widget_set_margin_top(l, 6);
    return l;
}

static void msg(const char *t) {
    clear(body);
    GtkWidget *l = gtk_label_new(t);
    gtk_label_set_wrap(GTK_LABEL(l), TRUE);
    gtk_widget_add_css_class(l, "dim-label");
    gtk_box_append(GTK_BOX(body), l);
}

/* ---------- mutaciones ---------- */

static void mut_done(JsonNode *r, guint st, gpointer what) {
    JsonObject *o = r && JSON_NODE_HOLDS_OBJECT(r) ? json_node_get_object(r) : NULL;
    JsonArray *e = o ? jarr(o, "errors") : NULL;
    if (!o || (e && json_array_get_length(e))) {
        char *t = g_strdup_printf("No se pudo cambiar %s: %s", (char *)what,
                                  e ? jstr(json_array_get_object_element(e, 0), "message") : "sin respuesta");
        chat_notice(t);
        g_free(t);
    }
    g_free(what);
    load();
}

static void run(const char *q, JsonBuilder *jb, const char *what) {
    gql(q, jb ? json_builder_get_root(jb) : NULL, mut_done, g_strdup(what));
    if (jb) g_object_unref(jb);
    msg("Guardando…");
}

static JsonBuilder *input(const char *k1, const char *v1, const char *k2, const char *v2, const char *k3, const char *v3) {
    JsonBuilder *jb = json_builder_new();
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "i");
    json_builder_begin_object(jb);
    const char *kv[] = {k1, v1, k2, v2, k3, v3};
    for (int i = 0; i < 6; i += 2)
        if (kv[i]) { json_builder_set_member_name(jb, kv[i]); json_builder_add_string_value(jb, kv[i + 1]); }
    json_builder_end_object(jb);
    json_builder_end_object(jb);
    return jb;
}

static void color_clicked(GtkButton *b, gpointer c) {
    identity_set_color(c);
    chat_set_my_color(c);
    run("mutation($i:UpdateChatColorInput!){ updateChatColor(input:$i){ user{ chatColor } } }",
        input("color", c, NULL, NULL, NULL, NULL), "el color");
}

static void hex_activate(GtkEntry *e, gpointer _) {
    const char *t = gtk_editable_get_text(GTK_EDITABLE(e));
    GdkRGBA rgba;
    if (!gdk_rgba_parse(&rgba, t)) return;
    char *c = g_strdup_printf("#%02X%02X%02X", (int)(rgba.red * 255), (int)(rgba.green * 255), (int)(rgba.blue * 255));
    color_clicked(NULL, c);
    g_free(c);
}

static void badge_clicked(GtkButton *b, gpointer _) {
    const char *set = g_object_get_data(G_OBJECT(b), "set"), *ver = g_object_get_data(G_OBJECT(b), "ver");
    gboolean chan = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "chan"));
    const char *cid = events_channel_id();
    if (chan && !cid) return;
    if (!set) {
        if (chan) run("mutation($i:DeselectChannelBadgeInput!){ deselectChannelBadge(input:$i){ user{ id } } }",
                      input("channelID", cid, NULL, NULL, NULL, NULL), "la insignia");
        else run("mutation{ deselectGlobalBadge{ user{ id } } }", NULL, "la insignia");
    } else if (chan) {
        run("mutation($i:SelectChannelBadgeInput!){ selectChannelBadge(input:$i){ user{ id } } }",
            input("badgeSetID", set, "badgeSetVersion", ver, "channelID", cid), "la insignia");
    } else {
        run("mutation($i:SelectGlobalBadgeInput!){ selectGlobalBadge(input:$i){ user{ id } } }",
            input("badgeSetID", set, "badgeSetVersion", ver, NULL, NULL), "la insignia");
    }
}

/* ---------- popover ---------- */

static void swatch_draw(GtkDrawingArea *a, cairo_t *cr, int w, int h, gpointer c) {
    GdkRGBA rgba;
    gdk_rgba_parse(&rgba, c);
    gdk_cairo_set_source_rgba(cr, &rgba);
    cairo_arc(cr, w / 2.0, h / 2.0, MIN(w, h) / 2.0 - 1, 0, 2 * G_PI);
    cairo_fill(cr);
}

static GtkWidget *badge_btn(JsonObject *b, gboolean chan, gboolean sel) {
    GtkWidget *bt = gtk_button_new();
    gtk_widget_add_css_class(bt, "id-badge");
    if (sel) gtk_widget_add_css_class(bt, "sel");
    if (b) {
        char *url = g_strdup(jstr(b, "imageURL"));
        if (url && g_str_has_suffix(url, "/1")) url[strlen(url) - 1] = ui_scale > 1 ? '3' : '2';
        GtkWidget *img = gtk_image_new_from_paintable(url ? emote_get(url, 18, 18) : NULL);
        gtk_image_set_pixel_size(GTK_IMAGE(img), 18);
        gtk_button_set_child(GTK_BUTTON(bt), img);
        g_free(url);
        gtk_widget_set_tooltip_text(bt, jstr(b, "title"));
        g_object_set_data_full(G_OBJECT(bt), "set", g_strdup(jstr(b, "setID")), g_free);
        g_object_set_data_full(G_OBJECT(bt), "ver", g_strdup(jstr(b, "version")), g_free);
    } else {
        gtk_button_set_label(GTK_BUTTON(bt), "Ninguna");
        gtk_widget_set_tooltip_text(bt, "Sin insignia");
    }
    g_object_set_data(G_OBJECT(bt), "chan", GINT_TO_POINTER(chan));
    g_signal_connect(bt, "clicked", G_CALLBACK(badge_clicked), NULL);
    return bt;
}

static gboolean same_badge(JsonObject *a, JsonObject *b) {
    return a && b && !g_strcmp0(jstr(a, "setID"), jstr(b, "setID")) && !g_strcmp0(jstr(a, "version"), jstr(b, "version"));
}

static GtkWidget *flow(void) {
    GtkWidget *f = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(f), GTK_SELECTION_NONE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(f), 8);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(f), FALSE);
    return f;
}

static void got(JsonNode *r, guint st, gpointer g) {
    if (GPOINTER_TO_UINT(g) != gen) return;
    JsonObject *d = r && JSON_NODE_HOLDS_OBJECT(r) ? jobj(json_node_get_object(r), "data") : NULL;
    JsonObject *me = jobj(d, "currentUser");
    if (!me) { msg("No se pudo cargar tu perfil de Twitch"); return; }
    JsonObject *cself = jobj(jobj(d, "user"), "self");
    clear(body);
    identity_set_color(jstr(me, "chatColor"));
    chat_set_my_color(jstr(me, "chatColor"));

    /* vista previa: insignia efectiva + nombre en su color */
    JsonArray *disp = jarr(cself ? cself : me, "displayBadges");
    GString *tag = g_string_new(NULL);
    for (guint i = 0; disp && i < json_array_get_length(disp); i++) {
        JsonObject *b = json_array_get_object_element(disp, i);
        g_string_append_printf(tag, "%s%s/%s", tag->len ? "," : "", jstr(b, "setID"), jstr(b, "version"));
    }
    MsgSpec ms = {.text = "Hola 👋", .name = jstr(me, "displayName"),
                  .color = jstr(me, "chatColor"), .badges_tag = tag->str};
    GtkWidget *pv = twv_msg_new(&ms);
    gtk_widget_add_css_class(pv, "id-preview");
    gtk_box_append(GTK_BOX(body), pv);
    g_string_free(tag, TRUE);

    /* insignias globales */
    JsonArray *ga = jarr(me, "availableBadges");
    JsonObject *gsel = jobj(me, "selectedBadge");
    GHashTable *global = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gtk_box_append(GTK_BOX(body), heading("INSIGNIA GLOBAL"));
    GtkWidget *f = flow();
    gtk_flow_box_append(GTK_FLOW_BOX(f), badge_btn(NULL, FALSE, !gsel));
    for (guint i = 0; ga && i < json_array_get_length(ga); i++) {
        JsonObject *b = json_array_get_object_element(ga, i);
        g_hash_table_add(global, g_strdup_printf("%s/%s", jstr(b, "setID"), jstr(b, "version")));
        gtk_flow_box_append(GTK_FLOW_BOX(f), badge_btn(b, FALSE, same_badge(b, gsel)));
    }
    gtk_box_append(GTK_BOX(body), f);

    /* insignias de este canal (suscripción, bits, etc.) */
    JsonArray *ca = cself ? jarr(cself, "availableBadges") : NULL;
    JsonObject *csel = cself ? jobj(cself, "selectedBadge") : NULL;
    GtkWidget *cf = flow();
    int nc = 0;
    for (guint i = 0; ca && i < json_array_get_length(ca); i++) {
        JsonObject *b = json_array_get_object_element(ca, i);
        char *k = g_strdup_printf("%s/%s", jstr(b, "setID"), jstr(b, "version"));
        if (!g_hash_table_contains(global, k)) {
            if (!nc++) gtk_flow_box_append(GTK_FLOW_BOX(cf), badge_btn(NULL, TRUE, !csel));
            gtk_flow_box_append(GTK_FLOW_BOX(cf), badge_btn(b, TRUE, same_badge(b, csel)));
        }
        g_free(k);
    }
    g_hash_table_destroy(global);
    if (nc) {
        gtk_box_append(GTK_BOX(body), heading("INSIGNIA EN ESTE CANAL"));
        gtk_box_append(GTK_BOX(body), cf);
    } else g_object_ref_sink(cf), g_object_unref(cf);

    /* color del nombre */
    gtk_box_append(GTK_BOX(body), heading("COLOR DEL NOMBRE"));
    GtkWidget *cfl = flow();
    for (guint i = 0; i < G_N_ELEMENTS(PRESETS); i++) {
        GtkWidget *b = gtk_button_new();
        gtk_widget_add_css_class(b, "id-color");
        if (!g_ascii_strcasecmp(PRESETS[i], jstr(me, "chatColor") ? jstr(me, "chatColor") : "")) gtk_widget_add_css_class(b, "sel");
        GtkWidget *da = gtk_drawing_area_new();
        gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(da), 20);
        gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(da), 20);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), swatch_draw, (gpointer)PRESETS[i], NULL);
        gtk_button_set_child(GTK_BUTTON(b), da);
        g_signal_connect(b, "clicked", G_CALLBACK(color_clicked), (gpointer)PRESETS[i]);
        gtk_flow_box_append(GTK_FLOW_BOX(cfl), b);
    }
    gtk_box_append(GTK_BOX(body), cfl);
    gboolean free_color = json_object_get_boolean_member_with_default(me, "hasPrime", FALSE) ||
                          json_object_get_boolean_member_with_default(me, "hasTurbo", FALSE);
    if (free_color) {
        GtkWidget *e = gtk_entry_new();
        gtk_entry_set_placeholder_text(GTK_ENTRY(e), "Color propio: #RRGGBB y Enter");
        gtk_entry_set_max_length(GTK_ENTRY(e), 7);
        g_signal_connect(e, "activate", G_CALLBACK(hex_activate), NULL);
        gtk_box_append(GTK_BOX(body), e);
    } else {
        GtkWidget *l = gtk_label_new("Con Prime o Turbo puedes usar cualquier color");
        gtk_widget_add_css_class(l, "pnext");
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_box_append(GTK_BOX(body), l);
    }
}

static void load(void) {
    if (!auth.token) { msg("Inicia sesión para editar tu identidad en el chat"); return; }
    const char *cid = events_channel_id();
    const char *me = "currentUser{ displayName chatColor hasPrime hasTurbo selectedBadge{ setID version } "
                     "availableBadges{ setID version title imageURL } displayBadges{ setID version } }";
    char *q = cid ? g_strdup_printf("query($id:ID!){ %s user(id:$id){ self{ selectedBadge{ setID version } "
                                    "availableBadges{ setID version title imageURL } displayBadges{ setID version } } } }", me)
                  : g_strdup_printf("{ %s }", me);
    JsonNode *vars = NULL;
    if (cid) {
        JsonBuilder *jb = json_builder_new();
        json_builder_begin_object(jb);
        json_builder_set_member_name(jb, "id");
        json_builder_add_string_value(jb, cid);
        json_builder_end_object(jb);
        vars = json_builder_get_root(jb);
        g_object_unref(jb);
    }
    gql(q, vars, got, GUINT_TO_POINTER(++gen));
    g_free(q);
}

static void on_show(GtkPopover *p, gpointer _) {
    if (!gtk_widget_get_first_child(body)) msg("Cargando…");
    load();
}

void identity_refresh(void) {
    gtk_widget_set_visible(btn, auth.token != NULL);
    identity_set_color(my_color);
}

GtkWidget *identity_button(void) {
    btn = gtk_menu_button_new();
    gtk_widget_add_css_class(btn, "pts-btn");
    gtk_menu_button_set_direction(GTK_MENU_BUTTON(btn), GTK_ARROW_UP);
    btn_lbl = gtk_label_new("");
    gtk_label_set_ellipsize(GTK_LABEL(btn_lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(btn_lbl), 14);
    gtk_menu_button_set_child(GTK_MENU_BUTTON(btn), btn_lbl);
    gtk_widget_set_tooltip_text(btn, "Tu identidad en el chat: insignia y color");
    pop = gtk_popover_new();
    gtk_widget_add_css_class(pop, "pts-pop");
    gtk_popover_set_offset(GTK_POPOVER(pop), -90, 0); /* el botón está pegado al borde: abrir hacia adentro */
    body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_size_request(body, 300, -1);
    gtk_popover_set_child(GTK_POPOVER(pop), body);
    g_signal_connect(pop, "show", G_CALLBACK(on_show), NULL);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(btn), pop);
    identity_refresh();
    if (g_getenv("TWV_IDTEST")) g_timeout_add_seconds_once(atoi(g_getenv("TWV_IDTEST")), (GSourceOnceFunc)gtk_menu_button_popup, btn);
    return btn;
}
