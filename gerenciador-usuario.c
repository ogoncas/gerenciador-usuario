/*
 * Gerenciador de Usuário — substituto simples do Mugshot para o XFCE.
 *
 * Altera a foto de perfil, o nome de exibição e o e-mail do usuário atual.
 *
 *  - A foto é gravada em ~/.face (usada por Whisker Menu, etc.) e enviada ao
 *    AccountsService (org.freedesktop.Accounts), que é de onde o LightDM
 *    (gtk-greeter, slick-greeter...) lê a imagem exibida na tela de login.
 *  - Se o AccountsService não estiver disponível, usa o ~/.face como
 *    alternativa e libera a leitura para o usuário "lightdm" via ACL.
 *
 * Compilar: make        Instalar: sudo make install
 */

#include <gtk/gtk.h>
#include <gio/gio.h>
#include <math.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define APP_NAME   "Gerenciador de Usuário"
#define AVATAR_VIEW 112   /* tamanho do avatar na janela */
#define CROP_SIZE   288   /* tamanho da área de recorte */
#define OUT_SIZE    256   /* tamanho final da foto salva */
#define THUMB_SIZE  88    /* miniaturas da galeria */
#define RESPONSE_IMPORT 1 /* botão "Importar arquivo" */

typedef struct {
    GtkWidget *window;
    GtkWidget *avatar;
    GtkWidget *entry_name;
    GtkWidget *entry_email;
    GtkWidget *btn_remove;
    GtkWidget *status;

    GdkPixbuf *photo;          /* foto atual (ou nova, ainda não aplicada) */
    gboolean   photo_changed;
    gboolean   photo_removed;

    gchar *username;
    gchar *orig_name;
    gchar *orig_email;
    gchar *face_path;
} App;

/* ------------------------------------------------------------------ */
/* Utilidades                                                          */
/* ------------------------------------------------------------------ */

static void set_status(App *app, const gchar *msg, gboolean error)
{
    gchar *markup = g_markup_printf_escaped("<span foreground=\"%s\">%s</span>",
                                            error ? "#d94c4c" : "#4caf70", msg);
    gtk_label_set_markup(GTK_LABEL(app->status), markup);
    g_free(markup);
}

static void update_buttons(App *app)
{
    gtk_widget_set_sensitive(app->btn_remove, app->photo != NULL);
}

/* ------------------------------------------------------------------ */
/* AccountsService (D-Bus do sistema)                                  */
/* ------------------------------------------------------------------ */

static GDBusProxy *accounts_user_proxy(const gchar *username, GError **err)
{
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, err);
    if (!bus)
        return NULL;

    GVariant *ret = g_dbus_connection_call_sync(
        bus, "org.freedesktop.Accounts", "/org/freedesktop/Accounts",
        "org.freedesktop.Accounts", "FindUserByName",
        g_variant_new("(s)", username), G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, err);
    if (!ret) {
        g_object_unref(bus);
        return NULL;
    }

    const gchar *path = NULL;
    g_variant_get(ret, "(&o)", &path);

    GDBusProxy *proxy = g_dbus_proxy_new_sync(
        bus, G_DBUS_PROXY_FLAGS_NONE, NULL, "org.freedesktop.Accounts", path,
        "org.freedesktop.Accounts.User", NULL, err);

    g_variant_unref(ret);
    g_object_unref(bus);
    return proxy;
}

static gboolean accounts_call(GDBusProxy *proxy, const gchar *method,
                              const gchar *value, GError **err)
{
    GVariant *ret = g_dbus_proxy_call_sync(proxy, method,
                                           g_variant_new("(s)", value),
                                           G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                                           30000, NULL, err);
    if (!ret)
        return FALSE;
    g_variant_unref(ret);
    return TRUE;
}

static gchar *accounts_get_string(GDBusProxy *proxy, const gchar *prop)
{
    GVariant *v = g_dbus_proxy_get_cached_property(proxy, prop);
    if (!v)
        return NULL;
    gchar *s = g_strdup(g_variant_get_string(v, NULL));
    g_variant_unref(v);
    return s;
}

/* ------------------------------------------------------------------ */
/* Avatar (desenho circular)                                           */
/* ------------------------------------------------------------------ */

static gboolean avatar_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
    App *app = data;
    int size = AVATAR_VIEW;

    cairo_arc(cr, size / 2.0, size / 2.0, size / 2.0 - 1, 0, 2 * G_PI);
    cairo_clip_preserve(cr);

    if (app->photo) {
        GdkPixbuf *scaled = gdk_pixbuf_scale_simple(app->photo, size, size,
                                                    GDK_INTERP_BILINEAR);
        gdk_cairo_set_source_pixbuf(cr, scaled, 0, 0);
        cairo_paint(cr);
        g_object_unref(scaled);
    } else {
        GtkIconTheme *theme = gtk_icon_theme_get_default();
        GdkPixbuf *icon = gtk_icon_theme_load_icon(theme, "avatar-default", size,
                                                   GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
        if (!icon)
            icon = gtk_icon_theme_load_icon(theme, "user-info", size,
                                            GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
        cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.25);
        cairo_fill_preserve(cr);
        if (icon) {
            gdk_cairo_set_source_pixbuf(cr, icon, 0, 0);
            cairo_paint(cr);
            g_object_unref(icon);
        }
    }

    cairo_reset_clip(cr);
    cairo_arc(cr, size / 2.0, size / 2.0, size / 2.0 - 1, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.6);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Diálogo de recorte                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    GdkPixbuf *src;
    double base;      /* escala que faz a imagem cobrir o quadrado */
    double zoom;      /* 1.0 .. 4.0 */
    double ox, oy;    /* canto superior esquerdo da imagem na área */
    double drag_x, drag_y, drag_ox, drag_oy;
    gboolean dragging;
    GtkWidget *area;
} Crop;

static void crop_clamp(Crop *c)
{
    double s = c->base * c->zoom;
    double iw = gdk_pixbuf_get_width(c->src) * s;
    double ih = gdk_pixbuf_get_height(c->src) * s;
    c->ox = CLAMP(c->ox, CROP_SIZE - iw, 0);
    c->oy = CLAMP(c->oy, CROP_SIZE - ih, 0);
}

static void crop_paint_image(Crop *c, cairo_t *cr)
{
    double s = c->base * c->zoom;
    cairo_save(cr);
    cairo_translate(cr, c->ox, c->oy);
    cairo_scale(cr, s, s);
    gdk_cairo_set_source_pixbuf(cr, c->src, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);
    cairo_restore(cr);
}

static gboolean crop_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
    Crop *c = data;
    crop_paint_image(c, cr);

    /* escurece o que ficará fora do círculo */
    cairo_save(cr);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_rectangle(cr, 0, 0, CROP_SIZE, CROP_SIZE);
    cairo_arc(cr, CROP_SIZE / 2.0, CROP_SIZE / 2.0, CROP_SIZE / 2.0 - 2, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
    cairo_fill(cr);
    cairo_restore(cr);

    cairo_arc(cr, CROP_SIZE / 2.0, CROP_SIZE / 2.0, CROP_SIZE / 2.0 - 2, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.8);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);
    return TRUE;
}

static gboolean crop_press(GtkWidget *w, GdkEventButton *e, gpointer data)
{
    Crop *c = data;
    if (e->button == 1) {
        c->dragging = TRUE;
        c->drag_x = e->x; c->drag_y = e->y;
        c->drag_ox = c->ox; c->drag_oy = c->oy;
    }
    return TRUE;
}

static gboolean crop_release(GtkWidget *w, GdkEventButton *e, gpointer data)
{
    ((Crop *)data)->dragging = FALSE;
    return TRUE;
}

static gboolean crop_motion(GtkWidget *w, GdkEventMotion *e, gpointer data)
{
    Crop *c = data;
    if (!c->dragging)
        return TRUE;
    c->ox = c->drag_ox + (e->x - c->drag_x);
    c->oy = c->drag_oy + (e->y - c->drag_y);
    crop_clamp(c);
    gtk_widget_queue_draw(c->area);
    return TRUE;
}

static void crop_zoom_changed(GtkRange *range, gpointer data)
{
    Crop *c = data;
    double old = c->base * c->zoom;
    double cx = (CROP_SIZE / 2.0 - c->ox) / old;
    double cy = (CROP_SIZE / 2.0 - c->oy) / old;

    c->zoom = gtk_range_get_value(range);
    double s = c->base * c->zoom;
    c->ox = CROP_SIZE / 2.0 - cx * s;
    c->oy = CROP_SIZE / 2.0 - cy * s;
    crop_clamp(c);
    gtk_widget_queue_draw(c->area);
}

static gboolean crop_scroll(GtkWidget *w, GdkEventScroll *e, gpointer data)
{
    GtkRange *range = GTK_RANGE(g_object_get_data(G_OBJECT(w), "zoom-scale"));
    double v = gtk_range_get_value(range);
    if (e->direction == GDK_SCROLL_UP)
        gtk_range_set_value(range, v + 0.15);
    else if (e->direction == GDK_SCROLL_DOWN)
        gtk_range_set_value(range, v - 0.15);
    return TRUE;
}

/* Retorna a foto recortada (OUT_SIZE x OUT_SIZE) ou NULL se cancelado. */
static GdkPixbuf *crop_dialog(GtkWindow *parent, GdkPixbuf *src)
{
    Crop c = { 0 };
    c.src = src;
    c.zoom = 1.0;
    c.base = MAX((double)CROP_SIZE / gdk_pixbuf_get_width(src),
                 (double)CROP_SIZE / gdk_pixbuf_get_height(src));
    c.ox = (CROP_SIZE - gdk_pixbuf_get_width(src) * c.base) / 2;
    c.oy = (CROP_SIZE - gdk_pixbuf_get_height(src) * c.base) / 2;

    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "Ajustar foto", parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Cancelar", GTK_RESPONSE_CANCEL, "_Usar foto", GTK_RESPONSE_OK, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);

    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_box_set_spacing(GTK_BOX(box), 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);

    c.area = gtk_drawing_area_new();
    gtk_widget_set_size_request(c.area, CROP_SIZE, CROP_SIZE);
    gtk_widget_set_halign(c.area, GTK_ALIGN_CENTER);
    gtk_widget_add_events(c.area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                  GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK);
    g_signal_connect(c.area, "draw", G_CALLBACK(crop_draw), &c);
    g_signal_connect(c.area, "button-press-event", G_CALLBACK(crop_press), &c);
    g_signal_connect(c.area, "button-release-event", G_CALLBACK(crop_release), &c);
    g_signal_connect(c.area, "motion-notify-event", G_CALLBACK(crop_motion), &c);
    g_signal_connect(c.area, "scroll-event", G_CALLBACK(crop_scroll), &c);
    gtk_box_pack_start(GTK_BOX(box), c.area, FALSE, FALSE, 0);

    GtkWidget *hint = gtk_label_new("Arraste para posicionar e use o controle para ampliar.");
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "dim-label");
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);

    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1.0, 4.0, 0.05);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_range_set_value(GTK_RANGE(scale), 1.0);
    g_object_set_data(G_OBJECT(c.area), "zoom-scale", scale);
    g_signal_connect(scale, "value-changed", G_CALLBACK(crop_zoom_changed), &c);
    gtk_box_pack_start(GTK_BOX(box), scale, FALSE, FALSE, 0);

    gtk_widget_show_all(dlg);
    int resp = gtk_dialog_run(GTK_DIALOG(dlg));

    GdkPixbuf *result = NULL;
    if (resp == GTK_RESPONSE_OK) {
        cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                           OUT_SIZE, OUT_SIZE);
        cairo_t *cr = cairo_create(surf);
        cairo_scale(cr, (double)OUT_SIZE / CROP_SIZE, (double)OUT_SIZE / CROP_SIZE);
        crop_paint_image(&c, cr);
        cairo_destroy(cr);
        result = gdk_pixbuf_get_from_surface(surf, 0, 0, OUT_SIZE, OUT_SIZE);
        cairo_surface_destroy(surf);
    }
    gtk_widget_destroy(dlg);
    return result;
}

/* ------------------------------------------------------------------ */
/* Escolha da foto                                                     */
/* ------------------------------------------------------------------ */

static void show_error(GtkWindow *parent, const gchar *msg)
{
    GtkWidget *d = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR,
                                          GTK_BUTTONS_CLOSE, "%s", msg);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

/* "Importar arquivo": escolhe uma imagem qualquer e abre o recorte.
 * Retorna NULL se o usuário cancelar ou a imagem não abrir. */
static GdkPixbuf *import_file(GtkWindow *parent)
{
    GtkWidget *fc = gtk_file_chooser_dialog_new(
        "Importar arquivo", parent, GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Cancelar", GTK_RESPONSE_CANCEL, "_Abrir", GTK_RESPONSE_ACCEPT, NULL);

    GtkFileFilter *f = gtk_file_filter_new();
    gtk_file_filter_set_name(f, "Imagens");
    gtk_file_filter_add_pixbuf_formats(f);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(fc), f);

    const gchar *pics = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    if (pics && g_file_test(pics, G_FILE_TEST_IS_DIR))
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(fc), pics);

    gchar *filename = NULL;
    if (gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT)
        filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(fc));
    gtk_widget_destroy(fc);

    if (!filename)
        return NULL;

    GError *err = NULL;
    GdkPixbuf *raw = gdk_pixbuf_new_from_file(filename, &err);
    g_free(filename);
    if (!raw) {
        show_error(parent, err ? err->message : "Não foi possível abrir a imagem.");
        g_clear_error(&err);
        return NULL;
    }

    GdkPixbuf *oriented = gdk_pixbuf_apply_embedded_orientation(raw);
    g_object_unref(raw);

    GdkPixbuf *cropped = crop_dialog(parent, oriented);
    g_object_unref(oriented);
    return cropped;
}

/* ------------------------------------------------------------------ */
/* Galeria de avatares                                                 */
/* ------------------------------------------------------------------ */

/* Procura a pasta "avatars" a partir de onde o programa está:
 *   <pasta do executável>/avatars                  (rodando sem instalar)
 *   <prefixo>/share/gerenciador-usuario/avatars    (após make install) */
static gchar *find_avatars_dir(void)
{
    gchar *exe = g_file_read_link("/proc/self/exe", NULL);
    if (!exe)
        return NULL;
    gchar *bindir = g_path_get_dirname(exe);
    gchar *prefix = g_path_get_dirname(bindir);
    g_free(exe);

    gchar *dir = g_build_filename(bindir, "avatars", NULL);
    if (!g_file_test(dir, G_FILE_TEST_IS_DIR)) {
        g_free(dir);
        dir = g_build_filename(prefix, "share", "gerenciador-usuario", "avatars", NULL);
    }
    g_free(bindir);
    g_free(prefix);
    return dir;
}

/* Carrega a imagem já quadrada (corte central) em OUT_SIZE x OUT_SIZE. */
static GdkPixbuf *load_avatar(const gchar *path)
{
    int w = 0, h = 0;
    if (!gdk_pixbuf_get_file_info(path, &w, &h) || w <= 0 || h <= 0)
        return NULL;

    double k = (double)OUT_SIZE / MIN(w, h);
    GdkPixbuf *raw = gdk_pixbuf_new_from_file_at_size(path, (int)ceil(w * k),
                                                      (int)ceil(h * k), NULL);
    if (!raw)
        return NULL;
    GdkPixbuf *img = gdk_pixbuf_apply_embedded_orientation(raw);
    g_object_unref(raw);

    int iw = gdk_pixbuf_get_width(img), ih = gdk_pixbuf_get_height(img);
    int s = MIN(iw, ih);
    GdkPixbuf *sub = gdk_pixbuf_new_subpixbuf(img, (iw - s) / 2, (ih - s) / 2, s, s);
    GdkPixbuf *out = gdk_pixbuf_scale_simple(sub, OUT_SIZE, OUT_SIZE, GDK_INTERP_BILINEAR);
    g_object_unref(sub);
    g_object_unref(img);
    return out;
}

static gint compare_names(gconstpointer a, gconstpointer b)
{
    return g_utf8_collate(a, b);
}

/* Preenche a grade com as imagens da pasta; retorna quantas entraram. */
static int fill_gallery(GtkFlowBox *flow, const gchar *dirpath)
{
    GDir *dir = dirpath ? g_dir_open(dirpath, 0, NULL) : NULL;
    if (!dir)
        return 0;

    GList *names = NULL;
    const gchar *n;
    while ((n = g_dir_read_name(dir)))
        names = g_list_prepend(names, g_strdup(n));
    g_dir_close(dir);
    names = g_list_sort(names, compare_names);

    int count = 0;
    for (GList *l = names; l; l = l->next) {
        gchar *path = g_build_filename(dirpath, l->data, NULL);
        GdkPixbuf *pix = load_avatar(path);   /* ignora o que não for imagem */
        g_free(path);
        if (!pix)
            continue;

        GdkPixbuf *thumb = gdk_pixbuf_scale_simple(pix, THUMB_SIZE, THUMB_SIZE,
                                                   GDK_INTERP_BILINEAR);
        GtkWidget *img = gtk_image_new_from_pixbuf(thumb);
        g_object_unref(thumb);
        g_object_set_data_full(G_OBJECT(img), "avatar", pix, g_object_unref);
        gtk_widget_set_margin_top(img, 4);
        gtk_widget_set_margin_bottom(img, 4);
        gtk_widget_set_margin_start(img, 4);
        gtk_widget_set_margin_end(img, 4);
        gtk_container_add(GTK_CONTAINER(flow), img);
        count++;
    }
    g_list_free_full(names, g_free);
    return count;
}

static void gallery_selection_changed(GtkFlowBox *flow, gpointer dlg)
{
    GList *sel = gtk_flow_box_get_selected_children(flow);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(dlg), GTK_RESPONSE_OK, sel != NULL);
    g_list_free(sel);
}

static void gallery_activated(GtkFlowBox *flow, GtkFlowBoxChild *child, gpointer dlg)
{
    gtk_dialog_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
}

/* Retorna a foto escolhida ou importada, ou NULL se cancelado. */
static GdkPixbuf *avatar_dialog(GtkWindow *parent)
{
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "Escolher foto de perfil", parent,
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Importar arquivo…", RESPONSE_IMPORT,
        "_Cancelar", GTK_RESPONSE_CANCEL, "_Usar foto", GTK_RESPONSE_OK, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(dlg), GTK_RESPONSE_OK, FALSE);
    gtk_window_set_default_size(GTK_WINDOW(dlg), 480, 400);

    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(box), 14);

    GtkWidget *flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_SINGLE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(flow), FALSE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 8);
    gtk_widget_set_valign(flow, GTK_ALIGN_START);
    g_signal_connect(flow, "selected-children-changed",
                     G_CALLBACK(gallery_selection_changed), dlg);
    g_signal_connect(flow, "child-activated", G_CALLBACK(gallery_activated), dlg);

    gchar *dir = find_avatars_dir();
    if (fill_gallery(GTK_FLOW_BOX(flow), dir) > 0) {
        GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_container_add(GTK_CONTAINER(scroll), flow);
        gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);
    } else {
        gtk_widget_destroy(flow);
        gchar *msg = g_strdup_printf("Nenhum avatar encontrado em:\n%s",
                                     dir ? dir : "(pasta desconhecida)");
        GtkWidget *empty = gtk_label_new(msg);
        g_free(msg);
        gtk_label_set_justify(GTK_LABEL(empty), GTK_JUSTIFY_CENTER);
        gtk_label_set_line_wrap(GTK_LABEL(empty), TRUE);
        gtk_label_set_line_wrap_mode(GTK_LABEL(empty), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(empty), 48);
        gtk_box_pack_start(GTK_BOX(box), empty, TRUE, TRUE, 0);
    }
    g_free(dir);
    gtk_widget_show_all(dlg);

    GdkPixbuf *result = NULL;
    while (!result) {
        int resp = gtk_dialog_run(GTK_DIALOG(dlg));
        if (resp == RESPONSE_IMPORT) {
            result = import_file(GTK_WINDOW(dlg));   /* cancelou: volta à galeria */
        } else if (resp == GTK_RESPONSE_OK) {
            GList *sel = gtk_flow_box_get_selected_children(GTK_FLOW_BOX(flow));
            if (sel) {
                GtkWidget *img = gtk_bin_get_child(GTK_BIN(sel->data));
                result = g_object_ref(g_object_get_data(G_OBJECT(img), "avatar"));
                g_list_free(sel);
            }
        } else {
            break;
        }
    }
    gtk_widget_destroy(dlg);
    return result;
}

static void on_choose_photo(GtkButton *b, gpointer data)
{
    App *app = data;

    GdkPixbuf *chosen = avatar_dialog(GTK_WINDOW(app->window));
    if (!chosen)
        return;

    g_clear_object(&app->photo);
    app->photo = chosen;
    app->photo_changed = TRUE;
    app->photo_removed = FALSE;
    gtk_widget_queue_draw(app->avatar);
    update_buttons(app);
    set_status(app, "Foto selecionada. Clique em Aplicar para salvar.", FALSE);
}

static void on_remove_photo(GtkButton *b, gpointer data)
{
    App *app = data;
    g_clear_object(&app->photo);
    app->photo_changed = FALSE;
    app->photo_removed = TRUE;
    gtk_widget_queue_draw(app->avatar);
    update_buttons(app);
    set_status(app, "Foto removida. Clique em Aplicar para confirmar.", FALSE);
}

/* ------------------------------------------------------------------ */
/* Aplicar                                                             */
/* ------------------------------------------------------------------ */

/* Alternativa sem AccountsService: o greeter lê ~/.face, então o usuário
 * "lightdm" precisa conseguir atravessar a pasta pessoal. */
static void allow_lightdm_read_home(void)
{
    if (!getpwnam("lightdm") || !g_find_program_in_path("setfacl"))
        return;
    gchar *argv[] = { "setfacl", "-m", "u:lightdm:--x", (gchar *)g_get_home_dir(), NULL };
    g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                 G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL, NULL, NULL);
}

static void on_apply(GtkButton *b, gpointer data)
{
    App *app = data;
    GString *log = g_string_new(NULL);
    gboolean failed = FALSE;

    const gchar *name  = gtk_entry_get_text(GTK_ENTRY(app->entry_name));
    const gchar *email = gtk_entry_get_text(GTK_ENTRY(app->entry_email));

    GError *err = NULL;
    GDBusProxy *proxy = accounts_user_proxy(app->username, &err);
    gboolean have_accounts = (proxy != NULL);
    g_clear_error(&err);

    /* ---- foto ---- */
    if (app->photo_changed && app->photo) {
        if (!gdk_pixbuf_save(app->photo, app->face_path, "png", &err, NULL)) {
            g_string_append_printf(log, "Foto: %s. ", err->message);
            g_clear_error(&err);
            failed = TRUE;
        } else {
            chmod(app->face_path, 0644);
            gboolean ok = FALSE;
            if (have_accounts)
                ok = accounts_call(proxy, "SetIconFile", app->face_path, &err);
            if (!ok) {
                g_clear_error(&err);
                allow_lightdm_read_home();
            }
            app->photo_changed = FALSE;
        }
    } else if (app->photo_removed) {
        unlink(app->face_path);
        if (have_accounts) {
            accounts_call(proxy, "SetIconFile", "", &err);
            g_clear_error(&err);
        }
        app->photo_removed = FALSE;
    }

    /* ---- nome de exibição ---- */
    if (g_strcmp0(name, app->orig_name) != 0) {
        if (!have_accounts) {
            g_string_append(log, "Nome: AccountsService indisponível. ");
            failed = TRUE;
        } else if (!accounts_call(proxy, "SetRealName", name, &err)) {
            g_string_append_printf(log, "Nome: %s. ", err->message);
            g_clear_error(&err);
            failed = TRUE;
        } else {
            g_free(app->orig_name);
            app->orig_name = g_strdup(name);
        }
    }

    /* ---- e-mail ---- */
    if (g_strcmp0(email, app->orig_email) != 0) {
        if (!have_accounts) {
            g_string_append(log, "E-mail: AccountsService indisponível. ");
            failed = TRUE;
        } else if (!accounts_call(proxy, "SetEmail", email, &err)) {
            g_string_append_printf(log, "E-mail: %s. ", err->message);
            g_clear_error(&err);
            failed = TRUE;
        } else {
            g_free(app->orig_email);
            app->orig_email = g_strdup(email);
        }
    }

    if (failed)
        set_status(app, log->str, TRUE);
    else
        set_status(app, "Alterações aplicadas.", FALSE);

    g_string_free(log, TRUE);
    if (proxy)
        g_object_unref(proxy);
}

static void on_close(GtkButton *b, gpointer data)
{
    gtk_widget_destroy(((App *)data)->window);
}

/* ------------------------------------------------------------------ */
/* Interface                                                           */
/* ------------------------------------------------------------------ */

static GtkWidget *labeled_row(GtkWidget *grid, int row, const gchar *text, GtkWidget *w)
{
    GtkWidget *l = gtk_label_new(text);
    gtk_widget_set_halign(l, GTK_ALIGN_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "dim-label");
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    gtk_widget_set_hexpand(w, TRUE);
    gtk_grid_attach(GTK_GRID(grid), w, 1, row, 1, 1);
    return w;
}

static void load_current(App *app)
{
    struct passwd *pw = getpwuid(getuid());
    app->username = g_strdup(pw ? pw->pw_name : g_get_user_name());
    app->face_path = g_build_filename(g_get_home_dir(), ".face", NULL);

    GError *err = NULL;
    GDBusProxy *proxy = accounts_user_proxy(app->username, &err);
    g_clear_error(&err);

    if (proxy) {
        app->orig_name  = accounts_get_string(proxy, "RealName");
        app->orig_email = accounts_get_string(proxy, "Email");
        g_object_unref(proxy);
    }
    if (!app->orig_name) {
        gchar **parts = g_strsplit(pw && pw->pw_gecos ? pw->pw_gecos : "", ",", 2);
        app->orig_name = g_strdup(parts[0] ? parts[0] : "");
        g_strfreev(parts);
    }
    if (!app->orig_email)
        app->orig_email = g_strdup("");

    if (g_file_test(app->face_path, G_FILE_TEST_EXISTS)) {
        GdkPixbuf *p = gdk_pixbuf_new_from_file(app->face_path, NULL);
        if (p) {
            GdkPixbuf *sq = gdk_pixbuf_apply_embedded_orientation(p);
            g_object_unref(p);
            int w = gdk_pixbuf_get_width(sq), h = gdk_pixbuf_get_height(sq);
            int s = MIN(w, h);
            GdkPixbuf *sub = gdk_pixbuf_new_subpixbuf(sq, (w - s) / 2, (h - s) / 2, s, s);
            app->photo = gdk_pixbuf_copy(sub);
            g_object_unref(sub);
            g_object_unref(sq);
        }
    }
}

static void activate(GtkApplication *gapp, gpointer data)
{
    App *app = data;
    load_current(app);

    app->window = gtk_application_window_new(gapp);
    gtk_window_set_title(GTK_WINDOW(app->window), APP_NAME);
    gtk_window_set_default_size(GTK_WINDOW(app->window), 440, -1);
    gtk_window_set_resizable(GTK_WINDOW(app->window), FALSE);
    gtk_window_set_icon_name(GTK_WINDOW(app->window), "preferences-desktop-user");

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 18);
    gtk_container_add(GTK_CONTAINER(app->window), vbox);

    /* topo: avatar + botões */
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_box_pack_start(GTK_BOX(vbox), top, FALSE, FALSE, 0);

    app->avatar = gtk_drawing_area_new();
    gtk_widget_set_size_request(app->avatar, AVATAR_VIEW, AVATAR_VIEW);
    g_signal_connect(app->avatar, "draw", G_CALLBACK(avatar_draw), app);
    gtk_box_pack_start(GTK_BOX(top), app->avatar, FALSE, FALSE, 0);

    GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_valign(side, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(top), side, TRUE, TRUE, 0);

    GtkWidget *title = gtk_label_new(NULL);
    gchar *tm = g_markup_printf_escaped("<big><b>%s</b></big>", app->username);
    gtk_label_set_markup(GTK_LABEL(title), tm);
    g_free(tm);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(side), title, FALSE, FALSE, 0);

    GtkWidget *btn_photo = gtk_button_new_with_mnemonic("_Alterar foto…");
    g_signal_connect(btn_photo, "clicked", G_CALLBACK(on_choose_photo), app);
    gtk_box_pack_start(GTK_BOX(side), btn_photo, FALSE, FALSE, 0);

    app->btn_remove = gtk_button_new_with_mnemonic("_Remover foto");
    g_signal_connect(app->btn_remove, "clicked", G_CALLBACK(on_remove_photo), app);
    gtk_box_pack_start(GTK_BOX(side), app->btn_remove, FALSE, FALSE, 0);

    /* campos */
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_box_pack_start(GTK_BOX(vbox), grid, FALSE, FALSE, 0);

    GtkWidget *user_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(user_entry), app->username);
    gtk_widget_set_sensitive(user_entry, FALSE);
    labeled_row(grid, 0, "Usuário", user_entry);

    app->entry_name = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(app->entry_name), app->orig_name);
    gtk_entry_set_activates_default(GTK_ENTRY(app->entry_name), TRUE);
    labeled_row(grid, 1, "Nome de exibição", app->entry_name);

    app->entry_email = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(app->entry_email), app->orig_email);
    gtk_entry_set_input_purpose(GTK_ENTRY(app->entry_email), GTK_INPUT_PURPOSE_EMAIL);
    gtk_entry_set_activates_default(GTK_ENTRY(app->entry_email), TRUE);
    labeled_row(grid, 2, "E-mail", app->entry_email);

    /* status */
    app->status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(app->status), TRUE);
    gtk_widget_set_halign(app->status, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(vbox), app->status, FALSE, FALSE, 0);

    /* botões */
    GtkWidget *bbox = gtk_button_box_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_button_box_set_layout(GTK_BUTTON_BOX(bbox), GTK_BUTTONBOX_END);
    gtk_box_set_spacing(GTK_BOX(bbox), 8);
    gtk_box_pack_start(GTK_BOX(vbox), bbox, FALSE, FALSE, 0);

    GtkWidget *btn_close = gtk_button_new_with_mnemonic("_Fechar");
    g_signal_connect(btn_close, "clicked", G_CALLBACK(on_close), app);
    gtk_container_add(GTK_CONTAINER(bbox), btn_close);

    GtkWidget *btn_apply = gtk_button_new_with_mnemonic("_Aplicar");
    gtk_style_context_add_class(gtk_widget_get_style_context(btn_apply),
                                GTK_STYLE_CLASS_SUGGESTED_ACTION);
    gtk_widget_set_can_default(btn_apply, TRUE);
    g_signal_connect(btn_apply, "clicked", G_CALLBACK(on_apply), app);
    gtk_container_add(GTK_CONTAINER(bbox), btn_apply);
    gtk_window_set_default(GTK_WINDOW(app->window), btn_apply);

    update_buttons(app);
    gtk_widget_show_all(app->window);
}

#if !GLIB_CHECK_VERSION(2, 74, 0)
#define G_APPLICATION_DEFAULT_FLAGS G_APPLICATION_FLAGS_NONE
#endif

int main(int argc, char **argv)
{
    App app = { 0 };
    GtkApplication *gapp = gtk_application_new("io.github.gerenciadorusuario",
                                               G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(gapp, "activate", G_CALLBACK(activate), &app);
    g_set_application_name(APP_NAME);
    int status = g_application_run(G_APPLICATION(gapp), argc, argv);
    g_object_unref(gapp);
    return status;
}
