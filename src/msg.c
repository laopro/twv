/* Un mensaje de chat: PangoLayout + emotes como PangoAttrShape. Sin widgets hijos. */
#include "twv.h"
#include <string.h>

#define PS PANGO_SCALE
#define OBJ "\xef\xbf\xbc" /* U+FFFC */

typedef struct {
    int idx;
    GdkPaintable *p;
    gulong s_size, s_cont;
    char *title, *sub, *big; /* tooltip: nombre, de dónde es / autor, imagen grande */
    int w, h;
} Shape;

static void shape_clear(Shape *s) {
    g_signal_handler_disconnect(s->p, s->s_size);
    g_signal_handler_disconnect(s->p, s->s_cont);
    g_object_unref(s->p);
    g_free(s->title); g_free(s->sub); g_free(s->big);
}

typedef struct {
    int start, end;
    char *url;
} Link;

struct _TwvMsg {
    GtkWidget parent;
    GString *text;
    PangoAttrList *base;
    GArray *shapes; /* Shape */
    GArray *links;  /* Link */
    PangoLayout *layout;
    int lay_w;
    gboolean dirty;
    MsgSpec spec; /* copia, para reconstruir cuando cargan los emotes */
};

G_DEFINE_FINAL_TYPE(TwvMsg, twv_msg, GTK_TYPE_WIDGET)

static void rebuild_attrs(TwvMsg *m) {
    PangoAttrList *l = pango_attr_list_copy(m->base);
    for (guint i = 0; i < m->shapes->len; i++) {
        Shape *s = &g_array_index(m->shapes, Shape, i);
        int w = gdk_paintable_get_intrinsic_width(s->p), h = gdk_paintable_get_intrinsic_height(s->p);
        if (w <= 0) w = 28;
        if (h <= 0) h = 28;
        int d = MIN(5, h / 6);
        PangoRectangle r = {0, -(h - d) * PS, w * PS, h * PS};
        PangoAttribute *a = pango_attr_shape_new(&r, &r);
        a->start_index = s->idx;
        a->end_index = s->idx + 3;
        pango_attr_list_insert(l, a);
    }
    pango_layout_set_attributes(m->layout, l);
    pango_attr_list_unref(l);
    m->dirty = FALSE;
}

static void ensure_layout(TwvMsg *m, int width) {
    if (!m->layout) {
        m->layout = gtk_widget_create_pango_layout(GTK_WIDGET(m), m->text->str);
        pango_layout_set_wrap(m->layout, PANGO_WRAP_WORD_CHAR);
        m->dirty = TRUE;
        m->lay_w = -1;
    }
    if (m->dirty) rebuild_attrs(m);
    if (width != m->lay_w) {
        pango_layout_set_width(m->layout, width > 0 ? width * PS : -1);
        m->lay_w = width;
    }
}

static void msg_measure(GtkWidget *w, GtkOrientation o, int for_size, int *min, int *nat, int *mb,
                        int *nb) {
    TwvMsg *m = TWV_MSG(w);
    if (o == GTK_ORIENTATION_HORIZONTAL) {
        *min = 40;
        *nat = 200;
        return;
    }
    ensure_layout(m, for_size);
    int h;
    pango_layout_get_pixel_size(m->layout, NULL, &h);
    *min = *nat = h;
}

static GtkSizeRequestMode msg_mode(GtkWidget *w) { return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH; }

static void msg_snapshot(GtkWidget *w, GtkSnapshot *s) {
    TwvMsg *m = TWV_MSG(w);
    ensure_layout(m, gtk_widget_get_width(w));
    GdkRGBA c;
    gtk_widget_get_color(w, &c);
    gtk_snapshot_append_layout(s, m->layout, &c);
    if (!m->shapes->len) return;
    PangoLayoutIter *it = pango_layout_get_iter(m->layout);
    guint next = 0;
    do {
        PangoLayoutRun *run = pango_layout_iter_get_run_readonly(it);
        if (!run) continue;
        int off = run->item->offset;
        for (guint i = next; i < m->shapes->len; i++) {
            Shape *sh = &g_array_index(m->shapes, Shape, i);
            if (sh->idx != off) continue;
            PangoRectangle r;
            pango_layout_iter_get_run_extents(it, NULL, &r);
            gtk_snapshot_save(s);
            gtk_snapshot_translate(s, &GRAPHENE_POINT_INIT((float)r.x / PS, (float)r.y / PS));
            gdk_paintable_snapshot(sh->p, s, (double)r.width / PS, (double)r.height / PS);
            gtk_snapshot_restore(s);
            next = i + 1;
            break;
        }
    } while (pango_layout_iter_next_run(it));
    pango_layout_iter_free(it);
}

static void msg_css_changed(GtkWidget *w, GtkCssStyleChange *ch) {
    TwvMsg *m = TWV_MSG(w);
    GTK_WIDGET_CLASS(twv_msg_parent_class)->css_changed(w, ch);
    g_clear_object(&m->layout);
    gtk_widget_queue_resize(w);
}

static void msg_dispose(GObject *o) {
    TwvMsg *m = TWV_MSG(o);
    for (guint i = 0; m->shapes && i < m->shapes->len; i++) {
        shape_clear(&g_array_index(m->shapes, Shape, i));
    }
    if (m->shapes) g_array_set_size(m->shapes, 0);
    G_OBJECT_CLASS(twv_msg_parent_class)->dispose(o);
}

static void spec_free(MsgSpec *s);
static void msg_finalize(GObject *o) {
    TwvMsg *m = TWV_MSG(o);
    spec_free(&m->spec);
    for (guint i = 0; i < m->links->len; i++) g_free(g_array_index(m->links, Link, i).url);
    g_array_free(m->links, TRUE);
    g_array_free(m->shapes, TRUE);
    g_string_free(m->text, TRUE);
    pango_attr_list_unref(m->base);
    g_clear_object(&m->layout);
    G_OBJECT_CLASS(twv_msg_parent_class)->finalize(o);
}

/* tooltip al pasar el mouse por un emote o insignia: imagen grande, nombre y de dónde es (como Chatterino) */
static gboolean msg_query_tooltip(GtkWidget *w, int x, int y, gboolean kb, GtkTooltip *tip) {
    TwvMsg *m = TWV_MSG(w);
    if (!m->layout || !m->shapes->len) return FALSE;
    int idx, tr;
    if (!pango_layout_xy_to_index(m->layout, x * PS, y * PS, &idx, &tr)) return FALSE;
    for (guint i = 0; i < m->shapes->len; i++) {
        Shape *s = &g_array_index(m->shapes, Shape, i);
        if (s->idx != idx || !s->title) continue;
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        if (s->big) {
            int k = s->h <= 20 ? 4 : 3, bw = MIN(s->w * k, 3 * 112), bh = MIN(s->h * k, 112);
            GtkWidget *pic = gtk_picture_new_for_paintable(emote_get(s->big, bw, bh));
            gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_CONTAIN);
            gtk_widget_set_size_request(pic, bw, bh);
            gtk_widget_set_halign(pic, GTK_ALIGN_CENTER);
            gtk_box_append(GTK_BOX(box), pic);
        }
        GtkWidget *t = gtk_label_new(s->title);
        gtk_widget_add_css_class(t, "heading");
        gtk_box_append(GTK_BOX(box), t);
        if (s->sub) {
            GtkWidget *l = gtk_label_new(s->sub);
            gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_CENTER);
            gtk_widget_add_css_class(l, "dim-label");
            gtk_box_append(GTK_BOX(box), l);
        }
        gtk_tooltip_set_custom(tip, box);
        return TRUE;
    }
    return FALSE;
}

static void twv_msg_class_init(TwvMsgClass *k) {
    GtkWidgetClass *wc = GTK_WIDGET_CLASS(k);
    wc->measure = msg_measure;
    wc->get_request_mode = msg_mode;
    wc->snapshot = msg_snapshot;
    wc->query_tooltip = msg_query_tooltip;
    wc->css_changed = msg_css_changed;
    G_OBJECT_CLASS(k)->dispose = msg_dispose;
    G_OBJECT_CLASS(k)->finalize = msg_finalize;
    gtk_widget_class_set_css_name(wc, "msg");
}

static void twv_msg_init(TwvMsg *m) {
    m->text = g_string_new(NULL);
    m->base = pango_attr_list_new();
    m->shapes = g_array_new(FALSE, FALSE, sizeof(Shape));
    m->links = g_array_new(FALSE, FALSE, sizeof(Link));
    gtk_widget_set_has_tooltip(GTK_WIDGET(m), TRUE);
}

/* ---------- construcción ---------- */

static void on_size(GdkPaintable *p, TwvMsg *m) {
    m->dirty = TRUE;
    gtk_widget_queue_resize(GTK_WIDGET(m));
}
static void on_cont(GdkPaintable *p, TwvMsg *m) { gtk_widget_queue_draw(GTK_WIDGET(m)); }

static void add_shape_tip(TwvMsg *m, GdkPaintable *p, char *title, char *sub, const char *big, int w, int h) {
    Shape s = {(int)m->text->len, p, 0, 0, title, sub, g_strdup(big), w, h};
    g_object_ref(p); /* el emote vive mientras algún mensaje lo use */
    s.s_size = g_signal_connect(p, "invalidate-size", G_CALLBACK(on_size), m);
    s.s_cont = g_signal_connect(p, "invalidate-contents", G_CALLBACK(on_cont), m);
    g_array_append_val(m->shapes, s);
    g_string_append(m->text, OBJ);
}

static void attr_at(TwvMsg *m, PangoAttribute *a, int start) {
    a->start_index = start;
    a->end_index = m->text->len;
    pango_attr_list_insert(m->base, a);
}

static void name_color(const char *hex, const char *name, PangoColor *out) {
    static const char *pal[] = {"#ff7f50", "#1e90ff", "#00ff7f", "#9acd32", "#daa520", "#ff69b4",
                                "#5f9ea0", "#2e8b57", "#d2691e", "#8a2be2", "#b22222", "#ff4500"};
    if (!hex || !*hex || !pango_color_parse(out, hex))
        pango_color_parse(out, pal[g_str_hash(name ? name : "") % G_N_ELEMENTS(pal)]);
    /* aclarar colores oscuros para fondo oscuro */
    double r = out->red / 65535.0, g = out->green / 65535.0, b = out->blue / 65535.0;
    double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    if (lum < 0.45) {
        double k = (0.45 - lum) / (1 - lum + 1e-6);
        out->red = (r + (1 - r) * k) * 65535;
        out->green = (g + (1 - g) * k) * 65535;
        out->blue = (b + (1 - b) * k) * 65535;
    }
}

static void add_word(TwvMsg *m, const char *w, int n) {
    char *word = g_strndup(w, n);
    EmoteRef e;
    gboolean found = emote_lookup(word, &e);
    if (g_getenv("TWV_DEBUG") && g_strrstr(word, "angel"))
        g_printerr("[twv] palabra '%s' → %s\n", word, found ? e.url : "NO encontrado");
    if (found) {
        char *sub = g_strdup_printf("%s %s%s%s", e.global ? "Emote global de" : "Emote del canal de",
                                    emote_provider_name(e.prov), e.owner ? "\nDe: " : "", e.owner ? e.owner : "");
        add_shape_tip(m, emote_get(e.url, e.w, e.h), g_strdup(word), sub, e.big, e.w ? e.w : 28, e.h ? e.h : 28);
    } else if (g_str_has_prefix(word, "http://") || g_str_has_prefix(word, "https://") ||
               g_str_has_prefix(word, "www.")) {
        int st = m->text->len;
        g_string_append(m->text, word);
        Link l = {st, (int)m->text->len,
                  g_str_has_prefix(word, "www.") ? g_strconcat("https://", word, NULL) : g_strdup(word)};
        g_array_append_val(m->links, l);
        attr_at(m, pango_attr_underline_new(PANGO_UNDERLINE_SINGLE), st);
        attr_at(m, pango_attr_foreground_new(0xbfff, 0x9fff, 0xffff), st);
    } else if (word[0] == '@' && n > 1) {
        int st = m->text->len;
        g_string_append(m->text, word);
        attr_at(m, pango_attr_weight_new(PANGO_WEIGHT_BOLD), st);
    } else {
        g_string_append(m->text, word);
    }
    g_free(word);
}

static void add_text(TwvMsg *m, const char *t, int n) {
    const char *p = t, *end = t + n;
    while (p < end) {
        const char *sp = p;
        while (sp < end && *sp != ' ') sp++;
        if (sp > p) add_word(m, p, sp - p);
        if (sp < end) g_string_append_c(m->text, ' ');
        p = sp + 1;
    }
}

typedef struct { glong s, e; char *id; } TwEm;
static int twem_cmp(const void *a, const void *b) {
    return ((const TwEm *)a)->s - ((const TwEm *)b)->s;
}

static void add_message(TwvMsg *m, const char *text, const char *emotes) {
    GArray *em = g_array_new(FALSE, FALSE, sizeof(TwEm));
    if (emotes && *emotes) {
        char **sets = g_strsplit(emotes, "/", -1);
        for (char **s = sets; *s; s++) {
            char *colon = strchr(*s, ':');
            if (!colon) continue;
            char *id = g_strndup(*s, colon - *s);
            char **rs = g_strsplit(colon + 1, ",", -1);
            for (char **r = rs; *r; r++) {
                TwEm t = {0, 0, g_strdup(id)};
                if (sscanf(*r, "%ld-%ld", &t.s, &t.e) == 2) g_array_append_val(em, t);
                else g_free(t.id);
            }
            g_strfreev(rs);
            g_free(id);
        }
        g_strfreev(sets);
        g_array_sort(em, twem_cmp);
    }
    glong ncp = g_utf8_strlen(text, -1), cp = 0;
    const char *p = text;
    for (guint i = 0; i < em->len; i++) {
        TwEm *t = &g_array_index(em, TwEm, i);
        if (t->s < cp || t->e >= ncp) continue;
        const char *a = g_utf8_offset_to_pointer(p, t->s - cp);
        add_text(m, p, a - p);
        char *url = g_strdup_printf("https://static-cdn.jtvnw.net/emoticons/v2/%s/default/dark/%s",
                                    t->id, ui_scale > 1 ? "2.0" : "1.0");
        const char *b = g_utf8_offset_to_pointer(a, t->e - t->s + 1);
        char *big = g_strdup_printf("https://static-cdn.jtvnw.net/emoticons/v2/%s/default/dark/3.0", t->id);
        add_shape_tip(m, emote_get(url, 28, 28), g_strndup(a, b - a), g_strdup("Emote de Twitch"), big, 28, 28);
        g_free(big);
        g_free(url);
        p = b;
        cp = t->e + 1;
    }
    add_text(m, p, strlen(p));
    for (guint i = 0; i < em->len; i++) g_free(g_array_index(em, TwEm, i).id);
    g_array_free(em, TRUE);
}

static void build(TwvMsg *m, const MsgSpec *s) {
    if (s->kind) gtk_widget_add_css_class(GTK_WIDGET(m), s->kind);
    if (s->system) {
        int st = m->text->len;
        g_string_append(m->text, s->system);
        attr_at(m, pango_attr_foreground_new(0xc000, 0xc000, 0xd000), st);
        attr_at(m, pango_attr_style_new(PANGO_STYLE_ITALIC), st);
        if (s->text && *s->text) g_string_append_c(m->text, '\n');
        gtk_widget_add_css_class(GTK_WIDGET(m), "system");
    }
    if (s->notice && s->text) {
        int st = m->text->len;
        g_string_append(m->text, s->text);
        attr_at(m, pango_attr_foreground_new(0xa000, 0xa000, 0xb000), st);
        return;
    }
    if (!s->text || !*s->text) return;

    if (s->badges_tag && *s->badges_tag) {
        char **bs = g_strsplit(s->badges_tag, ",", 4);
        for (char **b = bs; *b; b++) {
            char *slash = strchr(*b, '/');
            if (!slash) continue;
            *slash = 0;
            char *u = NULL, *title = NULL, *big = NULL;
            if (badge_info(*b, slash + 1, &u, &title, &big)) {
                add_shape_tip(m, emote_get(u, 18, 18), title, g_strdup("Insignia"), big, 18, 18);
                g_string_append_c(m->text, ' ');
                g_free(u);
                g_free(big);
            }
        }
        g_strfreev(bs);
    }
    PangoColor col;
    name_color(s->color, s->name, &col);
    int st = m->text->len;
    g_string_append(m->text, s->name ? s->name : "?");
    attr_at(m, pango_attr_weight_new(PANGO_WEIGHT_BOLD), st);
    if (!s->action) attr_at(m, pango_attr_foreground_new(col.red, col.green, col.blue), st);
    g_string_append(m->text, s->action ? " " : ": ");
    int ms = m->text->len;
    if (s->action) attr_at(m, pango_attr_foreground_new(col.red, col.green, col.blue), st);
    add_message(m, s->text, s->emotes_tag);
    if (s->action) attr_at(m, pango_attr_style_new(PANGO_STYLE_ITALIC), ms);
    if (s->highlight) gtk_widget_add_css_class(GTK_WIDGET(m), "mention");
    return;
}

static void clear_content(TwvMsg *m) {
    for (guint i = 0; i < m->shapes->len; i++) {
        shape_clear(&g_array_index(m->shapes, Shape, i));
    }
    g_array_set_size(m->shapes, 0);
    for (guint i = 0; i < m->links->len; i++) g_free(g_array_index(m->links, Link, i).url);
    g_array_set_size(m->links, 0);
    g_string_truncate(m->text, 0);
    pango_attr_list_unref(m->base);
    m->base = pango_attr_list_new();
    g_clear_object(&m->layout);
}

static void spec_free(MsgSpec *s) {
    g_free((char *)s->text); g_free((char *)s->emotes_tag); g_free((char *)s->badges_tag);
    g_free((char *)s->name); g_free((char *)s->color); g_free((char *)s->system);
}

GtkWidget *twv_msg_new(const MsgSpec *s) {
    TwvMsg *m = g_object_new(TWV_TYPE_MSG, NULL);
    m->spec = *s;
    m->spec.text = g_strdup(s->text);
    m->spec.emotes_tag = g_strdup(s->emotes_tag);
    m->spec.badges_tag = g_strdup(s->badges_tag);
    m->spec.name = g_strdup(s->name);
    m->spec.color = g_strdup(s->color);
    m->spec.system = g_strdup(s->system);
    build(m, &m->spec);
    return GTK_WIDGET(m);
}

/* volver a armar el mensaje (emotes recién cargados o activados/desactivados) */
void twv_msg_rebuild(TwvMsg *m) {
    clear_content(m);
    gtk_widget_remove_css_class(GTK_WIDGET(m), "mention");
    gtk_widget_remove_css_class(GTK_WIDGET(m), "system");
    build(m, &m->spec);
    gtk_widget_queue_resize(GTK_WIDGET(m));
}

void twv_msg_set_deleted(TwvMsg *m) { gtk_widget_add_css_class(GTK_WIDGET(m), "deleted"); }

/* clic en enlaces: lo maneja chat.c vía esta función */
const char *twv_msg_link_at(TwvMsg *m, double x, double y) {
    if (!m->layout || !m->links->len) return NULL;
    int idx, tr;
    if (!pango_layout_xy_to_index(m->layout, x * PS, y * PS, &idx, &tr)) return NULL;
    for (guint i = 0; i < m->links->len; i++) {
        Link *l = &g_array_index(m->links, Link, i);
        if (idx >= l->start && idx < l->end) return l->url;
    }
    return NULL;
}
