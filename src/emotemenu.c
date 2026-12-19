/* Menú de emotes (como el de Chatterino): pestañas Tuyos (Twitch) / Canal / Global, con búsqueda.
 * GtkGridView: solo se crean y cargan las celdas visibles aunque el canal tenga mil emotes. */
#include "twv.h"
#include <string.h>
#include <stdlib.h>

/* ---- un emote del menú ---- */
#define TWV_TYPE_EMO_ITEM (twv_emo_item_get_type())
G_DECLARE_FINAL_TYPE(TwvEmoItem, twv_emo_item, TWV, EMO_ITEM, GObject)
struct _TwvEmoItem {
    GObject parent;
    char *name, *url, *tip, *key;
    int w, h, prov;
};
G_DEFINE_FINAL_TYPE(TwvEmoItem, twv_emo_item, G_TYPE_OBJECT)
static void item_finalize(GObject *o) {
    TwvEmoItem *i = TWV_EMO_ITEM(o);
    g_free(i->name); g_free(i->url); g_free(i->tip); g_free(i->key);
    G_OBJECT_CLASS(twv_emo_item_parent_class)->finalize(o);
}
static void twv_emo_item_class_init(TwvEmoItemClass *k) { G_OBJECT_CLASS(k)->finalize = item_finalize; }
static void twv_emo_item_init(TwvEmoItem *i) {}

static GtkEntry *target;
static GtkWidget *pop, *search, *stack, *empty_lbl[3];
static GListStore *stores[3];
static GtkCustomFilter *filters[3];
static char *query;

static void add_item(const char *name, const EmoteRef *e, gpointer store) {
    TwvEmoItem *i = g_object_new(TWV_TYPE_EMO_ITEM, NULL);
    i->name = g_strdup(name);
    i->url = g_strdup(e->url);
    i->w = e->w; i->h = e->h; i->prov = e->prov;
    i->key = g_utf8_casefold(name, -1);
    i->tip = e->prov == 3 ? g_strdup_printf("%s\n%s", name, e->owner ? e->owner : "Emote de Twitch")
                          : g_strdup_printf("%s\n%s %s%s%s", name, e->global ? "Global de" : "Canal ·",
                                            emote_provider_name(e->prov), e->owner ? "\nDe: " : "",
                                            e->owner ? e->owner : "");
    g_list_store_append(store, i);
    g_object_unref(i);
}

static int item_cmp(gconstpointer a, gconstpointer b, gpointer _) {
    const TwvEmoItem *x = a, *y = b;
    if (x->prov != y->prov) return x->prov - y->prov; /* agrupados: 7TV, BTTV, FFZ */
    return strcmp(x->key, y->key);
}

static void refill(void) {
    static const int scope[3] = {2, 0, 1};
    for (int t = 0; t < 3; t++) {
        g_list_store_remove_all(stores[t]);
        emotes_foreach(scope[t], add_item, stores[t]);
        g_list_store_sort(stores[t], item_cmp, NULL);
        gtk_widget_set_visible(empty_lbl[t], g_list_model_get_n_items(G_LIST_MODEL(stores[t])) == 0);
    }
}

static gboolean match(gpointer item, gpointer _) {
    return !query || !*query || strstr(TWV_EMO_ITEM(item)->key, query);
}

static void search_changed(GtkSearchEntry *e, gpointer _) {
    g_free(query);
    query = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(e)), -1);
    for (int t = 0; t < 3; t++) gtk_filter_changed(GTK_FILTER(filters[t]), GTK_FILTER_CHANGE_DIFFERENT);
}

static void setup(GtkListItemFactory *f, GtkListItem *li, gpointer _) {
    GtkWidget *p = gtk_image_new(); /* tamaño fijo: los emotes anchos no agrandan la celda */
    gtk_image_set_pixel_size(GTK_IMAGE(p), 30);
    gtk_widget_set_size_request(p, 34, 34);
    gtk_list_item_set_child(li, p);
}
static void bind(GtkListItemFactory *f, GtkListItem *li, gpointer _) {
    TwvEmoItem *i = gtk_list_item_get_item(li);
    GtkWidget *p = gtk_list_item_get_child(li);
    gtk_image_set_from_paintable(GTK_IMAGE(p), emote_get(i->url, i->w, i->h));
    gtk_widget_set_tooltip_text(p, i->tip);
}
static void unbind(GtkListItemFactory *f, GtkListItem *li, gpointer _) {
    gtk_image_clear(GTK_IMAGE(gtk_list_item_get_child(li))); /* el emote se puede liberar */
}

/* insertar el emote donde está el cursor, con espacios alrededor */
static void insert_name(const char *name) {
    GtkEditable *ed = GTK_EDITABLE(target);
    int pos = gtk_editable_get_position(ed);
    const char *t = gtk_editable_get_text(ed);
    const char *at = g_utf8_offset_to_pointer(t, pos);
    gboolean need_l = pos > 0 && at[-1] != ' ';
    char *ins = g_strdup_printf("%s%s ", need_l ? " " : "", name);
    gtk_editable_insert_text(ed, ins, -1, &pos);
    gtk_editable_set_position(ed, pos);
    g_free(ins);
}

static void activated(GtkGridView *g, guint pos, gpointer _) {
    GListModel *m = G_LIST_MODEL(gtk_grid_view_get_model(g));
    TwvEmoItem *i = g_list_model_get_item(m, pos);
    if (i) { insert_name(i->name); g_object_unref(i); }
}

static GtkWidget *tab(int t, const char *empty) {
    stores[t] = g_list_store_new(TWV_TYPE_EMO_ITEM);
    filters[t] = gtk_custom_filter_new(match, NULL, NULL);
    GtkFilterListModel *fm = gtk_filter_list_model_new(G_LIST_MODEL(stores[t]), GTK_FILTER(g_object_ref(filters[t])));
    GtkListItemFactory *f = gtk_signal_list_item_factory_new();
    g_signal_connect(f, "setup", G_CALLBACK(setup), NULL);
    g_signal_connect(f, "bind", G_CALLBACK(bind), NULL);
    g_signal_connect(f, "unbind", G_CALLBACK(unbind), NULL);
    GtkWidget *g = gtk_grid_view_new(GTK_SELECTION_MODEL(gtk_no_selection_new(G_LIST_MODEL(fm))), f);
    gtk_grid_view_set_max_columns(GTK_GRID_VIEW(g), 7);
    gtk_grid_view_set_min_columns(GTK_GRID_VIEW(g), 7);
    gtk_grid_view_set_single_click_activate(GTK_GRID_VIEW(g), TRUE);
    gtk_widget_add_css_class(g, "emo-grid");
    g_signal_connect(g, "activate", G_CALLBACK(activated), NULL);
    GtkWidget *sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sc), g);
    gtk_widget_set_vexpand(sc, TRUE);
    GtkWidget *ov = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(ov), sc);
    empty_lbl[t] = gtk_label_new(empty);
    gtk_label_set_wrap(GTK_LABEL(empty_lbl[t]), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(empty_lbl[t]), 28);
    gtk_label_set_justify(GTK_LABEL(empty_lbl[t]), GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class(empty_lbl[t], "dim-label");
    gtk_widget_set_margin_start(empty_lbl[t], 20);
    gtk_widget_set_margin_end(empty_lbl[t], 20);
    gtk_overlay_add_overlay(GTK_OVERLAY(ov), empty_lbl[t]);
    return ov;
}

static void on_show(GtkWidget *w, gpointer _) {
    refill();
    static gboolean first = TRUE;
    if (first) { gtk_stack_set_visible_child_name(GTK_STACK(stack), "chan"); first = FALSE; }
    gtk_editable_set_text(GTK_EDITABLE(search), "");
    gtk_widget_grab_focus(search);
}

static void on_closed(GtkPopover *p, gpointer _) { gtk_widget_grab_focus(GTK_WIDGET(target)); }

static void icon_press(GtkEntry *e, GtkEntryIconPosition pos, gpointer _) {
    if (pos != GTK_ENTRY_ICON_SECONDARY) return;
    GdkRectangle a;
    gtk_entry_get_icon_area(e, pos, &a);
    /* el chat está pegado al borde derecho: abrir hacia la izquierda para no salirse de la ventana */
    a.x = gtk_widget_get_width(GTK_WIDGET(e)) - 200;
    a.width = 1;
    gtk_popover_set_pointing_to(GTK_POPOVER(pop), &a);
    gtk_popover_popup(GTK_POPOVER(pop));
}

void emote_menu_attach(GtkEntry *entry) {
    target = entry;
    gtk_entry_set_icon_from_icon_name(entry, GTK_ENTRY_ICON_SECONDARY, "face-smile-symbolic");
    gtk_entry_set_icon_tooltip_text(entry, GTK_ENTRY_ICON_SECONDARY, "Emotes");
    g_signal_connect(entry, "icon-press", G_CALLBACK(icon_press), NULL);

    pop = gtk_popover_new();
    gtk_widget_add_css_class(pop, "emo-pop");
    gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_TOP);
    gtk_widget_set_parent(pop, GTK_WIDGET(entry));
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_size_request(box, 290, 380);
    search = gtk_search_entry_new();
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(search), "Buscar emote");
    g_signal_connect(search, "search-changed", G_CALLBACK(search_changed), NULL);
    stack = gtk_stack_new();
    gtk_stack_add_titled(GTK_STACK(stack), tab(0, "Aquí salen tus emotes de Twitch (suscripciones, seguidor y globales).\n"
                                                   "Si está vacío, cierra sesión y vuelve a entrar para dar el permiso."), "mine", "Tuyos");
    gtk_stack_add_titled(GTK_STACK(stack), tab(1, "Este canal no tiene emotes de 7TV, BTTV ni FFZ"), "chan", "Canal");
    gtk_stack_add_titled(GTK_STACK(stack), tab(2, "Cargando…"), "glob", "Global");
    gtk_stack_set_visible_child_name(GTK_STACK(stack), "chan");
    GtkWidget *sw = gtk_stack_switcher_new();
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(sw), GTK_STACK(stack));
    gtk_widget_set_halign(sw, GTK_ALIGN_CENTER);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_hexpand(search, TRUE);
    GtkWidget *rl = gtk_button_new_from_icon_name("view-refresh-symbolic");
    gtk_widget_add_css_class(rl, "flat");
    gtk_widget_set_tooltip_text(rl, "Recargar emotes del canal (se actualizan solos; esto es por si acaso)");
    g_signal_connect(rl, "clicked", G_CALLBACK(emotes_reload), NULL);
    gtk_box_append(GTK_BOX(top), search);
    gtk_box_append(GTK_BOX(top), rl);
    gtk_box_append(GTK_BOX(box), top);
    gtk_box_append(GTK_BOX(box), sw);
    gtk_box_append(GTK_BOX(box), stack);
    gtk_popover_set_child(GTK_POPOVER(pop), box);
    g_signal_connect(pop, "show", G_CALLBACK(on_show), NULL);
    g_signal_connect(pop, "closed", G_CALLBACK(on_closed), NULL);
    if (g_getenv("TWV_EMOTEST")) g_timeout_add_seconds_once(atoi(g_getenv("TWV_EMOTEST")), (GSourceOnceFunc)emote_menu_popup, NULL);
}

void emote_menu_popup(void) { if (pop) icon_press(target, GTK_ENTRY_ICON_SECONDARY, NULL); }
