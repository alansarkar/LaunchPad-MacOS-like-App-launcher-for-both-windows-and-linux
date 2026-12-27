/*
 * launchpad.c - macOS-style full-screen application launcher (GTK4, plain C)
 *
 * Build:
 *   gcc -O2 -Wall -o launchpad launchpad.c \
 *       $(pkg-config --cflags --libs gtk4 gio-unix-2.0)
 *
 * Run:
 *   ./launchpad                      open the launcher (run again to close it)
 *   ./launchpad --daemon             preload hidden; later runs open instantly
 *   ./launchpad --client             tell the running daemon to show/hide (no GTK startup)
 *   ./launchpad --cols 8 --rows 4    fixed grid size (default: fits the screen)
 *   ./launchpad --alpha 0.9          background opacity 0.0 - 1.0 (default 0.80)
 *
 * Keys: type to search, Enter launches first result, Esc clears/closes.
 *
 * Two layout modes (button next to the search box, or Ctrl+M; remembered in
 * ~/.config/launchpad/mode):
 *   horizontal  paged grid: PgUp/PgDn, Left/Right, mouse wheel or swipe
 *               flips between pages (the dots at the bottom show the page).
 *   vertical    one continuous grid: mouse wheel, touch drag, scrollbar or
 *               PgUp/PgDn scrolls up and down.
 *
 * Context menu: right-click an app (or long-press on a touch screen) for
 *   - Add to Favorites / Remove from Favorites
 *       favorites are shown first, marked with a star, and saved in
 *       ~/.config/launchpad/favorites; the star button next to the search box
 *       shows only your favorites.
 *   - Add to Desktop
 *       copies the app's .desktop file into your Desktop folder and marks it
 *       executable/trusted so it can be double-clicked.
 *
 * Why it starts fast: only the first page of tiles is built before the window
 * is shown; the remaining pages are built in low-priority idle callbacks (or
 * immediately if you jump to them), and search text is only prepared on the
 * first search. With --daemon the whole window is kept in memory.
 */

#include <gtk/gtk.h>
#include <gio/gdesktopappinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/stat.h>

#define APP_ID    "dev.local.Launchpad"
#define COL_GAP   24
#define ROW_GAP   18

static const char CSS_FORMAT[] =
    "window.launchpad, window.launchpad.background {"
    "  background-color: rgba(14, 16, 24, %s);"
    "}"
    ".lp-search {"
    "  min-height: 38px; padding: 0 14px; border-radius: 12px;"
    "  border: 1px solid rgba(255,255,255,0.20);"
    "  background-color: rgba(255,255,255,0.14);"
    "  color: #ffffff; box-shadow: none;"
    "}"
    ".lp-search text { color: #ffffff; }"
    ".lp-search image { color: rgba(255,255,255,0.70); }"
    ".lp-search:focus-within {"
    "  background-color: rgba(255,255,255,0.20);"
    "  border-color: rgba(255,255,255,0.40);"
    "}"
    "button.tile {"
    "  background: transparent; border: none; border-radius: 20px;"
    "  box-shadow: none; padding: 8px;"
    "}"
    "button.tile:hover  { background-color: rgba(255,255,255,0.12); }"
    "button.tile:active { background-color: rgba(255,255,255,0.22); }"
    "button.tile:focus-visible {"
    "  background-color: rgba(255,255,255,0.16);"
    "  outline: 2px solid rgba(255,255,255,0.55); outline-offset: -2px;"
    "}"
    "button.tile > box > label {"
    "  color: #ffffff; font-size: %dpx;"
    "  text-shadow: 0 1px 3px rgba(0,0,0,0.7);"
    "}"
    ".lp-empty { color: rgba(255,255,255,0.6); font-size: 18px; }"
    "button.tile label.lp-star {"
    "  color: #ffd54a; font-size: 20px;"
    "  text-shadow: 0 1px 3px rgba(0,0,0,0.8);"
    "}"
    "button.lp-iconbtn {"
    "  min-height: 38px; min-width: 38px; margin-left: 10px; padding: 0;"
    "  border-radius: 12px; box-shadow: none;"
    "  border: 1px solid rgba(255,255,255,0.20);"
    "  background: rgba(255,255,255,0.14);"
    "  color: rgba(255,255,255,0.70); font-size: 17px;"
    "}"
    "button.lp-iconbtn:hover { background-color: rgba(255,255,255,0.22); }"
    "button.lp-favtoggle:checked {"
    "  background-color: rgba(255,255,255,0.30); color: #ffd54a;"
    "}"
    ".lp-status {"
    "  color: #ffffff; font-size: 13px; padding: 5px 16px;"
    "  border-radius: 10px; background-color: rgba(255,255,255,0.16);"
    "}"
    "button.dot {"
    "  min-width: 9px; min-height: 9px; padding: 0; margin: 0 5px;"
    "  border: none; border-radius: 5px; box-shadow: none;"
    "  background-color: rgba(255,255,255,0.35);"
    "}"
    "button.dot:hover  { background-color: rgba(255,255,255,0.60); }"
    "button.dot.active { background-color: #ffffff; }";

/* ------------------------------------------------------------------ data */

typedef struct {
    GAppInfo *info;
    char     *name_fold;   /* casefolded display name (sorting, ranking)   */
    char     *blob;        /* casefolded search text, built on first search */
    gboolean  fav;         /* listed in the favorites file                  */
} Entry;

typedef struct {           /* per-tile data for the right-click menu        */
    Entry     *e;
    GtkWidget *pop;        /* popover, created on first use                 */
    GtkWidget *fav_btn;    /* menu button whose label depends on e->fav     */
} TileCtx;

typedef struct {
    int    rank;
    Entry *e;
} Scored;

static int     opt_cols  = 0;
static int     opt_rows  = 0;
static int     opt_mode  = 0;           /* 0 = saved choice, 1 = horizontal, 2 = vertical */
static int     icon_px   = 96;          /* --icon N; tile size follows from it */
static int     tile_w    = 160;
static int     tile_h    = 162;
static double  opt_alpha = 0.80;
static gboolean opt_daemon = FALSE;
static gboolean opt_client = FALSE;

static struct {
    GtkApplication *app;
    GtkWidget *win, *entry, *stack, *dots, *favtoggle, *modebtn, *status, *open_pop;
    GtkWidget *vscroll, *vgrid;  /* vertical mode: scrolled window + its grid */
    GHashTable *favs;        /* favorite desktop-file IDs (char*, owned)  */
    GPtrArray *entries;      /* Entry*, owned                         */
    GPtrArray *items;        /* Entry*, borrowed (current view)       */
    GPtrArray *dot_buttons;  /* GtkWidget*, borrowed                  */
    gboolean  *built;        /* per-page "already built" flags        */
    int        cols, rows, page, pages;
    gboolean   searching, dirty, preload_only, fav_only;
    gboolean   vertical;     /* TRUE = continuous vertical scroll, FALSE = pages */
    gboolean   keep_scroll;  /* next populate() keeps the vertical scroll position */
    guint      vnext;        /* vertical mode: index of the next tile to build */
    double     scroll_acc;
    gint64     last_flip;
    guint      idle_id, status_id;
    gulong     search_handler, fav_handler;
} S;

static void populate(void);
static void go_to(int n);
static void toggle_favorite(Entry *e);
static void add_to_desktop(Entry *e);

/* ------------------------------------------------------------- favorites */

static char *fav_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "launchpad", "favorites", NULL);
}

static void load_favorites(void)
{
    S.favs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    char *path = fav_path(), *text = NULL;
    if (g_file_get_contents(path, &text, NULL, NULL)) {
        char **lines = g_strsplit(text, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *id = g_strstrip(lines[i]);
            if (*id)
                g_hash_table_add(S.favs, g_strdup(id));
        }
        g_strfreev(lines);
        g_free(text);
    }
    g_free(path);
}

static gboolean save_favorites(void)
{
    GString *out = g_string_new(NULL);
    GHashTableIter it;
    gpointer key;
    g_hash_table_iter_init(&it, S.favs);
    while (g_hash_table_iter_next(&it, &key, NULL)) {
        g_string_append(out, key);
        g_string_append_c(out, '\n');
    }

    char *path = fav_path();
    char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    gboolean ok = g_file_set_contents(path, out->str, (gssize)out->len, NULL);
    g_free(dir);
    g_free(path);
    g_string_free(out, TRUE);
    return ok;
}

/* ------------------------------------------------------------------- mode */

static char *mode_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "launchpad", "mode", NULL);
}

static void load_mode(void)
{
    if (opt_mode) {                      /* --mode on the command line wins */
        S.vertical = (opt_mode == 2);
        return;
    }
    char *path = mode_path(), *text = NULL;
    if (g_file_get_contents(path, &text, NULL, NULL)) {
        S.vertical = g_str_has_prefix(g_strstrip(text), "vertical");
        g_free(text);
    }
    g_free(path);
}

static void save_mode(void)
{
    char *path = mode_path();
    char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    g_file_set_contents(path, S.vertical ? "vertical\n" : "horizontal\n", -1, NULL);
    g_free(dir);
    g_free(path);
}

/* ---------------------------------------------------------- status message */

static gboolean status_hide(gpointer data)
{
    (void)data;
    S.status_id = 0;
    if (S.status)
        gtk_widget_set_opacity(S.status, 0.0);
    return G_SOURCE_REMOVE;
}

static void show_status(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void show_status(const char *fmt, ...)
{
    if (!S.status)
        return;
    va_list ap;
    va_start(ap, fmt);
    char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    gtk_label_set_text(GTK_LABEL(S.status), msg);
    gtk_widget_set_opacity(S.status, 1.0);
    g_free(msg);

    if (S.status_id)
        g_source_remove(S.status_id);
    S.status_id = g_timeout_add(2500, status_hide, NULL);
}

/* --------------------------------------------------------------- entries */

static void entry_free(gpointer p)
{
    Entry *e = p;
    g_object_unref(e->info);
    g_free(e->name_fold);
    g_free(e->blob);
    g_free(e);
}

static Entry *entry_new(GAppInfo *info)
{
    const char *name = g_app_info_get_display_name(info);
    Entry *e = g_new0(Entry, 1);
    e->info = g_object_ref(info);
    e->name_fold = g_utf8_casefold(name ? name : "", -1);
    const char *id = g_app_info_get_id(info);
    e->fav = id && S.favs && g_hash_table_contains(S.favs, id);
    return e;
}

static const char *entry_blob(Entry *e)
{
    if (!e->blob) {
        GString *s = g_string_new(g_app_info_get_display_name(e->info));
        const char *d = g_app_info_get_description(e->info);
        const char *id = g_app_info_get_id(e->info);
        if (d)  { g_string_append_c(s, ' '); g_string_append(s, d); }
        if (id) { g_string_append_c(s, ' '); g_string_append(s, id); }
        if (G_IS_DESKTOP_APP_INFO(e->info)) {
            GDesktopAppInfo *di = G_DESKTOP_APP_INFO(e->info);
            const char *gen = g_desktop_app_info_get_generic_name(di);
            const char * const *kw = g_desktop_app_info_get_keywords(di);
            if (gen) { g_string_append_c(s, ' '); g_string_append(s, gen); }
            for (int i = 0; kw && kw[i]; i++) {
                g_string_append_c(s, ' ');
                g_string_append(s, kw[i]);
            }
        }
        e->blob = g_utf8_casefold(s->str, -1);
        g_string_free(s, TRUE);
    }
    return e->blob;
}

static gint cmp_entry(gconstpointer a, gconstpointer b)
{
    const Entry *x = *(Entry * const *)a;
    const Entry *y = *(Entry * const *)b;
    if (x->fav != y->fav)                /* favorites first */
        return y->fav - x->fav;
    return strcmp(x->name_fold, y->name_fold);
}

static gint cmp_scored(gconstpointer a, gconstpointer b)
{
    const Scored *x = a, *y = b;
    if (x->rank != y->rank)
        return x->rank - y->rank;
    if (x->e->fav != y->e->fav)
        return y->e->fav - x->e->fav;
    return strcmp(x->e->name_fold, y->e->name_fold);
}

static void load_entries(void)
{
    GList *all = g_app_info_get_all();
    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);

    for (GList *l = all; l; l = l->next) {
        GAppInfo *a = l->data;
        if (!g_app_info_should_show(a))
            continue;
        const char *id = g_app_info_get_id(a);
        if (id) {
            if (g_hash_table_contains(seen, id))
                continue;
            g_hash_table_add(seen, (gpointer)id);
        }
        g_ptr_array_add(S.entries, entry_new(a));
    }
    g_hash_table_destroy(seen);
    g_list_free_full(all, g_object_unref);
    g_ptr_array_sort(S.entries, cmp_entry);
}

/* ---------------------------------------------------------------- launch */

static void launch(GAppInfo *info)
{
    GError *err = NULL;
    GdkAppLaunchContext *ctx =
        gdk_display_get_app_launch_context(gtk_widget_get_display(S.win));

    if (!g_app_info_launch(info, NULL, G_APP_LAUNCH_CONTEXT(ctx), &err)) {
        g_printerr("Could not launch %s: %s\n",
                   g_app_info_get_display_name(info), err->message);
        g_error_free(err);
        g_object_unref(ctx);
        return;
    }
    g_object_unref(ctx);
    gtk_window_close(GTK_WINDOW(S.win));
}

static void on_tile_clicked(GtkButton *b, gpointer info)
{
    (void)b;
    launch(G_APP_INFO(info));
}

/* ------------------------------------------------------------ add to desktop */

static void add_to_desktop(Entry *e)
{
    const char *name = g_app_info_get_display_name(e->info);
    if (!name) name = "App";

    const char *src = G_IS_DESKTOP_APP_INFO(e->info)
        ? g_desktop_app_info_get_filename(G_DESKTOP_APP_INFO(e->info)) : NULL;
    if (!src) {
        show_status("Can't add %s to the Desktop", name);
        return;
    }

    const char *special = g_get_user_special_dir(G_USER_DIRECTORY_DESKTOP);
    char *dir  = special ? g_strdup(special)
                         : g_build_filename(g_get_home_dir(), "Desktop", NULL);
    char *base = g_path_get_basename(src);
    char *dst  = g_build_filename(dir, base, NULL);
    GFile *from = g_file_new_for_path(src);
    GFile *to   = g_file_new_for_path(dst);
    GError *err = NULL;

    if (g_file_query_exists(to, NULL)) {
        show_status("%s is already on the Desktop", name);
    } else if (g_mkdir_with_parents(dir, 0755) != 0) {
        show_status("Could not create %s", dir);
    } else if (!g_file_copy(from, to, G_FILE_COPY_NONE, NULL, NULL, NULL, &err)) {
        show_status("Could not add to Desktop: %s", err->message);
        g_error_free(err);
    } else {
        chmod(dst, 0755);                /* KDE, XFCE, ...: executable = trusted */
        g_file_set_attribute_string(to, "metadata::trusted", "true",
                                    G_FILE_QUERY_INFO_NONE, NULL, NULL); /* GNOME */
        show_status("Added %s to the Desktop", name);
    }

    g_object_unref(from);
    g_object_unref(to);
    g_free(dst);
    g_free(base);
    g_free(dir);
}

/* ----------------------------------------------------------------- tiles */

/* ------------------------------------------------------------- tile menu */

static void on_tile_destroy(GtkWidget *w, gpointer data)
{
    (void)w;
    TileCtx *c = data;
    if (c->pop) {                        /* a parented popover must be unparented */
        if (S.open_pop == c->pop)
            S.open_pop = NULL;
        gtk_widget_unparent(c->pop);
        c->pop = NULL;
    }
}

static void on_pop_closed(GtkPopover *p, gpointer data)
{
    (void)data;
    if (S.open_pop == GTK_WIDGET(p))
        S.open_pop = NULL;
}

static gboolean fav_idle(gpointer data)
{
    toggle_favorite(data);               /* after the menu is gone: it rebuilds the tiles */
    return G_SOURCE_REMOVE;
}

static void on_menu_fav(GtkButton *b, gpointer data)
{
    (void)b;
    TileCtx *c = data;
    gtk_popover_popdown(GTK_POPOVER(c->pop));
    g_timeout_add(150, fav_idle, c->e);  /* let the menu button finish its click */
}

static void on_menu_desktop(GtkButton *b, gpointer data)
{
    (void)b;
    TileCtx *c = data;
    gtk_popover_popdown(GTK_POPOVER(c->pop));
    add_to_desktop(c->e);
}

static void build_menu(GtkWidget *tile, TileCtx *c)
{
    GtkWidget *pop = gtk_popover_new();
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    gtk_widget_set_halign(pop, GTK_ALIGN_START);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    c->fav_btn = gtk_button_new_with_label("Add to Favorites");
    GtkWidget *desk = gtk_button_new_with_label("Add to Desktop");
    GtkWidget *items[2] = { c->fav_btn, desk };
    for (int i = 0; i < 2; i++) {
        gtk_widget_add_css_class(items[i], "flat");
        gtk_widget_set_halign(gtk_button_get_child(GTK_BUTTON(items[i])),
                              GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(box), items[i]);
    }
    g_signal_connect(c->fav_btn, "clicked", G_CALLBACK(on_menu_fav), c);
    g_signal_connect(desk, "clicked", G_CALLBACK(on_menu_desktop), c);
    gtk_widget_set_sensitive(desk, G_IS_DESKTOP_APP_INFO(c->e->info));

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_widget_set_parent(pop, tile);
    g_signal_connect(pop, "closed", G_CALLBACK(on_pop_closed), NULL);
    c->pop = pop;
}

static void show_tile_menu(GtkWidget *tile, TileCtx *c, double x, double y)
{
    if (!c->pop)
        build_menu(tile, c);
    gtk_button_set_label(GTK_BUTTON(c->fav_btn),
                         c->e->fav ? "Remove from Favorites" : "Add to Favorites");
    GdkRectangle r = { (int)x, (int)y, 1, 1 };
    gtk_popover_set_pointing_to(GTK_POPOVER(c->pop), &r);
    S.open_pop = c->pop;
    gtk_popover_popup(GTK_POPOVER(c->pop));
}

static void on_tile_press(GtkGesture *g, int n_press, double x, double y,
                          gpointer data)
{
    (void)n_press;
    gtk_gesture_set_state(g, GTK_EVENT_SEQUENCE_CLAIMED);
    show_tile_menu(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)),
                   data, x, y);
}

static void on_tile_longpress(GtkGesture *g, double x, double y, gpointer data)
{
    gtk_gesture_set_state(g, GTK_EVENT_SEQUENCE_CLAIMED);  /* no click afterwards */
    show_tile_menu(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)),
                   data, x, y);
}

/* ----------------------------------------------------------------- tiles */

static GtkWidget *make_tile(Entry *e)
{
    GAppInfo *info = e->info;
    const char *name = g_app_info_get_display_name(info);
    const char *desc = g_app_info_get_description(info);
    GIcon *icon = g_app_info_get_icon(info);

    GtkWidget *btn = gtk_button_new();
    gtk_widget_add_css_class(btn, "tile");
    gtk_widget_set_size_request(btn, tile_w, tile_h);
    gtk_widget_set_tooltip_text(btn, desc ? desc : name);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);

    GtkWidget *img = gtk_image_new();
    if (icon)
        gtk_image_set_from_gicon(GTK_IMAGE(img), icon);
    else
        gtk_image_set_from_icon_name(GTK_IMAGE(img), "application-x-executable");
    gtk_image_set_pixel_size(GTK_IMAGE(img), icon_px);
    if (e->fav) {                        /* small star in the icon's corner */
        GtkWidget *ov = gtk_overlay_new();
        gtk_widget_set_halign(ov, GTK_ALIGN_CENTER);
        gtk_overlay_set_child(GTK_OVERLAY(ov), img);
        GtkWidget *star = gtk_label_new("\u2605");
        gtk_widget_add_css_class(star, "lp-star");
        gtk_widget_set_halign(star, GTK_ALIGN_END);
        gtk_widget_set_valign(star, GTK_ALIGN_START);
        gtk_widget_set_can_target(star, FALSE);
        gtk_overlay_add_overlay(GTK_OVERLAY(ov), star);
        gtk_box_append(GTK_BOX(box), ov);
    } else {
        gtk_box_append(GTK_BOX(box), img);
    }

    GtkWidget *label = gtk_label_new(name ? name : "?");
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_lines(GTK_LABEL(label), 2);
    gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 16);
    gtk_box_append(GTK_BOX(box), label);

    gtk_button_set_child(GTK_BUTTON(btn), box);
    g_signal_connect(btn, "clicked", G_CALLBACK(on_tile_clicked), info);

    TileCtx *c = g_new0(TileCtx, 1);     /* right-click / long-press menu */
    c->e = e;
    g_object_set_data_full(G_OBJECT(btn), "lp-ctx", c, g_free);
    g_signal_connect(btn, "destroy", G_CALLBACK(on_tile_destroy), c);

    GtkGesture *rc = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rc), GDK_BUTTON_SECONDARY);
    g_signal_connect(rc, "pressed", G_CALLBACK(on_tile_press), c);
    gtk_widget_add_controller(btn, GTK_EVENT_CONTROLLER(rc));

    GtkGesture *lp = gtk_gesture_long_press_new();
    gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(lp), TRUE);
    g_signal_connect(lp, "pressed", G_CALLBACK(on_tile_longpress), c);
    gtk_widget_add_controller(btn, GTK_EVENT_CONTROLLER(lp));
    return btn;
}

static void build_page(int n)
{
    if (n < 0 || n >= S.pages || S.built[n])
        return;

    int per = S.cols * S.rows;
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), COL_GAP);
    gtk_grid_set_row_spacing(GTK_GRID(grid), ROW_GAP);
    gtk_widget_set_halign(grid, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(grid, GTK_ALIGN_CENTER);

    for (int i = 0; i < per; i++) {
        guint idx = (guint)(n * per + i);
        GtkWidget *cell;
        if (idx < S.items->len) {
            Entry *e = g_ptr_array_index(S.items, idx);
            cell = make_tile(e);
        } else {            /* invisible filler keeps the grid size constant */
            cell = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
            gtk_widget_set_size_request(cell, tile_w, tile_h);
        }
        gtk_grid_attach(GTK_GRID(grid), cell, i % S.cols, i / S.cols, 1, 1);
    }

    char name[16];
    g_snprintf(name, sizeof name, "%d", n);
    gtk_stack_add_named(GTK_STACK(S.stack), grid, name);
    S.built[n] = TRUE;
}

/* vertical mode: append one row of tiles to the grid */
static void build_vrow(void)
{
    if (!S.vgrid || S.vnext >= S.items->len)
        return;
    int row = (int)(S.vnext / (guint)S.cols);
    for (int i = 0; i < S.cols && S.vnext < S.items->len; i++, S.vnext++) {
        Entry *e = g_ptr_array_index(S.items, S.vnext);
        gtk_grid_attach(GTK_GRID(S.vgrid), make_tile(e), i, row, 1, 1);
    }
}

static void populate_vertical(GtkWidget *keep)
{
    GtkWidget *sw = keep;
    if (!sw) {
        sw = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_min_content_height(     /* small: a large minimum makes the
            window taller than the screen and the compositor drops fullscreen */
            GTK_SCROLLED_WINDOW(sw), 100);
        gtk_widget_set_hexpand(sw, TRUE);
        gtk_widget_set_vexpand(sw, TRUE);
        gtk_stack_add_named(GTK_STACK(S.stack), sw, "0");
        S.vscroll = sw;
        g_object_add_weak_pointer(G_OBJECT(sw), (gpointer *)&S.vscroll);
    }
    if (!S.keep_scroll)
        gtk_adjustment_set_value(
            gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw)), 0);

    /* Reuse the grid (just swap its tiles) when there is one: replacing the
     * grid would reset the scroll position. */
    GtkWidget *grid = NULL;
    GtkWidget *vp = gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(sw));
    if (vp && GTK_IS_VIEWPORT(vp))
        grid = gtk_viewport_get_child(GTK_VIEWPORT(vp));
    if (grid) {
        /* the focused tile is about to vanish; without this the viewport
         * scrolls to wherever focus lands next (usually the top) */
        GtkWidget *f = S.win ? gtk_window_get_focus(GTK_WINDOW(S.win)) : NULL;
        if (f && gtk_widget_is_ancestor(f, grid))
            gtk_window_set_focus(GTK_WINDOW(S.win), NULL);
        GtkWidget *ch;
        while ((ch = gtk_widget_get_first_child(grid)))
            gtk_grid_remove(GTK_GRID(grid), ch);
    } else {
        grid = gtk_grid_new();
        gtk_grid_set_column_spacing(GTK_GRID(grid), COL_GAP);
        gtk_grid_set_row_spacing(GTK_GRID(grid), ROW_GAP);
        gtk_widget_set_halign(grid, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(grid, GTK_ALIGN_START);
        gtk_widget_set_margin_top(grid, 8);
        gtk_widget_set_margin_bottom(grid, 28);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), grid);
    }
    S.vgrid = grid;
    S.vnext = 0;

    /* a few screens' worth now (everything when the scroll position must be
     * restored); the remaining rows are added while idle */
    guint rows_now = S.keep_scroll ? G_MAXUINT : (guint)(S.rows + 2);
    for (guint r = 0; r < rows_now && S.vnext < S.items->len; r++)
        build_vrow();
}

static gboolean build_rest_idle(gpointer data)
{
    (void)data;
    if (S.vertical) {
        for (int i = 0; i < 3 && S.vnext < S.items->len; i++)
            build_vrow();
        if (S.vnext < S.items->len)
            return G_SOURCE_CONTINUE;
        S.idle_id = 0;
        return G_SOURCE_REMOVE;
    }
    for (int i = 0; i < S.pages; i++) {
        if (!S.built[i]) {
            build_page(i);
            return G_SOURCE_CONTINUE;
        }
    }
    S.idle_id = 0;
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ dots */

static void refresh_dots(void)
{
    for (guint i = 0; i < S.dot_buttons->len; i++) {
        GtkWidget *d = g_ptr_array_index(S.dot_buttons, i);
        if ((int)i == S.page)
            gtk_widget_add_css_class(d, "active");
        else
            gtk_widget_remove_css_class(d, "active");
    }
}

static void on_dot_clicked(GtkButton *b, gpointer data)
{
    (void)b;
    go_to(GPOINTER_TO_INT(data));
}

static void rebuild_dots(void)
{
    GtkWidget *c;
    while ((c = gtk_widget_get_first_child(S.dots)))
        gtk_box_remove(GTK_BOX(S.dots), c);
    g_ptr_array_set_size(S.dot_buttons, 0);

    gtk_widget_set_visible(S.dots, S.pages > 1);
    if (S.pages <= 1)
        return;

    for (int i = 0; i < S.pages; i++) {
        GtkWidget *d = gtk_button_new();
        gtk_widget_add_css_class(d, "dot");
        gtk_widget_set_focusable(d, FALSE);
        g_signal_connect(d, "clicked", G_CALLBACK(on_dot_clicked),
                         GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(S.dots), d);
        g_ptr_array_add(S.dot_buttons, d);
    }
    refresh_dots();
}

/* ---------------------------------------------------------------- paging */

static void go_to(int n)
{
    if (n < 0) n = 0;
    if (n > S.pages - 1) n = S.pages - 1;
    if (n == S.page)
        return;

    build_page(n);                       /* in case the idle pass is behind */
    char name[16];
    g_snprintf(name, sizeof name, "%d", n);
    gtk_stack_set_visible_child_full(
        GTK_STACK(S.stack), name,
        n > S.page ? GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT
                   : GTK_STACK_TRANSITION_TYPE_SLIDE_RIGHT);
    S.page = n;
    refresh_dots();
}

static void populate(void)
{
    if (S.idle_id) {
        g_source_remove(S.idle_id);
        S.idle_id = 0;
    }

    S.vgrid = NULL;

    /* vertical mode keeps its scrolled window, so the scroll position survives */
    GtkWidget *keep = NULL;
    if (S.vertical && S.items->len > 0 && S.vscroll &&
        gtk_widget_get_parent(S.vscroll) == S.stack)
        keep = S.vscroll;

    GtkWidget *c = gtk_widget_get_first_child(S.stack);
    while (c) {
        GtkWidget *next = gtk_widget_get_next_sibling(c);
        if (c != keep)
            gtk_stack_remove(GTK_STACK(S.stack), c);
        c = next;
    }

    int per = S.cols * S.rows;
    S.pages = (S.vertical || !S.items->len)
                  ? 1 : (int)((S.items->len + per - 1) / per);
    g_free(S.built);
    S.built = g_new0(gboolean, S.pages);
    S.page = 0;

    if (S.items->len == 0) {
        GtkWidget *l = gtk_label_new(
            S.searching ? "No applications found" :
            S.fav_only  ? "No favorites yet. Right-click an app to add one."
                        : "No applications");
        gtk_widget_add_css_class(l, "lp-empty");
        gtk_stack_add_named(GTK_STACK(S.stack), l, "0");
        S.built[0] = TRUE;
    } else if (S.vertical) {
        populate_vertical(keep);
        S.built[0] = TRUE;
    } else {
        build_page(0);                   /* only the first page is built now */
    }
    gtk_stack_set_visible_child_full(GTK_STACK(S.stack), "0",
                                     GTK_STACK_TRANSITION_TYPE_NONE);
    rebuild_dots();

    if (S.vertical ? S.vnext < S.items->len : S.pages > 1)  /* rest follows when idle */
        S.idle_id = g_idle_add_full(G_PRIORITY_LOW, build_rest_idle, NULL, NULL);
}

/* ---------------------------------------------------------------- search */

static void show_all(void)
{
    g_ptr_array_set_size(S.items, 0);
    for (guint i = 0; i < S.entries->len; i++) {
        Entry *e = g_ptr_array_index(S.entries, i);
        if (S.fav_only && !e->fav)
            continue;
        g_ptr_array_add(S.items, e);
    }
    S.searching = FALSE;
    populate();
}

static void show_query(const char *q)
{
    GArray *res = g_array_new(FALSE, FALSE, sizeof(Scored));

    for (guint i = 0; i < S.entries->len; i++) {
        Entry *e = g_ptr_array_index(S.entries, i);
        if (S.fav_only && !e->fav)
            continue;
        Scored s = { 0, e };
        if (g_str_has_prefix(e->name_fold, q))   s.rank = 0;
        else if (strstr(e->name_fold, q))        s.rank = 1;
        else if (strstr(entry_blob(e), q))       s.rank = 2;
        else continue;
        g_array_append_val(res, s);
    }
    g_array_sort(res, cmp_scored);

    g_ptr_array_set_size(S.items, 0);
    for (guint i = 0; i < res->len; i++)
        g_ptr_array_add(S.items, g_array_index(res, Scored, i).e);
    g_array_free(res, TRUE);

    S.searching = TRUE;
    populate();
}

/* rebuild the view from the search box text and the favorites filter */
static void apply_current(void)
{
    char *raw = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(S.entry))));
    if (!*raw) {
        show_all();
    } else {
        char *q = g_utf8_casefold(raw, -1);
        show_query(q);
        g_free(q);
    }
    g_free(raw);
}

static void on_search_changed(GtkSearchEntry *entry, gpointer data)
{
    (void)entry; (void)data;
    apply_current();
}

static void on_fav_filter_toggled(GtkToggleButton *b, gpointer data)
{
    (void)data;
    S.fav_only = gtk_toggle_button_get_active(b);
    apply_current();
}

/* like apply_current(), but stays on the page the person was looking at */
static void refresh_keep_page(void)
{
    if (S.vertical) {                    /* stay at the same scroll position */
        S.keep_scroll = TRUE;
        apply_current();
        S.keep_scroll = FALSE;
        return;
    }
    int keep = S.page;
    apply_current();
    if (keep > S.pages - 1)
        keep = S.pages - 1;
    if (keep > 0) {
        build_page(keep);
        char name[16];
        g_snprintf(name, sizeof name, "%d", keep);
        gtk_stack_set_visible_child_full(GTK_STACK(S.stack), name,
                                         GTK_STACK_TRANSITION_TYPE_NONE);
        S.page = keep;
        refresh_dots();
    }
}

static void update_mode_button(void)
{
    gtk_button_set_label(GTK_BUTTON(S.modebtn),
                         S.vertical ? "\u2195" : "\u2194");
    gtk_widget_set_tooltip_text(S.modebtn, S.vertical
        ? "Vertical scrolling (click for horizontal pages, Ctrl+M)"
        : "Horizontal pages (click for vertical scrolling, Ctrl+M)");
}

static void toggle_mode(void)
{
    /* declared below */
    extern void lp_refullscreen_soon(void);
    S.vertical = !S.vertical;
    save_mode();
    update_mode_button();
    apply_current();
    show_status(S.vertical ? "Vertical scrolling" : "Horizontal pages");
    lp_refullscreen_soon();
}

static void on_mode_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    toggle_mode();
}

static void toggle_favorite(Entry *e)
{
    const char *id = g_app_info_get_id(e->info);
    const char *name = g_app_info_get_display_name(e->info);
    if (!name) name = "App";
    if (!id) {
        show_status("%s can't be added to Favorites", name);
        return;
    }

    gboolean now_fav = !e->fav;
    if (now_fav)
        g_hash_table_add(S.favs, g_strdup(id));
    else
        g_hash_table_remove(S.favs, id);
    e->fav = now_fav;
    gboolean saved = save_favorites();

    g_ptr_array_sort(S.entries, cmp_entry);     /* favorites first */
    refresh_keep_page();

    if (!saved)
        show_status("Could not save favorites");
    else
        show_status(now_fav ? "Added %s to Favorites"
                            : "Removed %s from Favorites", name);
}

static void on_entry_activate(GtkSearchEntry *entry, gpointer data)
{
    (void)entry; (void)data;
    if (S.items->len > 0)
        launch(((Entry *)g_ptr_array_index(S.items, 0))->info);
}

static void silent_clear_entry(void)
{
    g_signal_handler_block(S.entry, S.search_handler);
    gtk_editable_set_text(GTK_EDITABLE(S.entry), "");
    g_signal_handler_unblock(S.entry, S.search_handler);
}

/* switch the favorites filter off without triggering a rebuild; was it on? */
static gboolean clear_fav_filter(void)
{
    gboolean was = S.fav_only;
    if (was) {
        S.fav_only = FALSE;
        g_signal_handler_block(S.favtoggle, S.fav_handler);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(S.favtoggle), FALSE);
        g_signal_handler_unblock(S.favtoggle, S.fav_handler);
    }
    return was;
}

static void reset_view(void)
{
    gboolean was_fav = clear_fav_filter();
    silent_clear_entry();
    if (S.searching || S.page != 0 || was_fav)
        show_all();
    else if (S.vertical && S.vscroll)    /* back to the top */
        gtk_adjustment_set_value(
            gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(S.vscroll)), 0);
}

static void reload_entries(void)
{
    g_ptr_array_set_size(S.items, 0);
    g_ptr_array_set_size(S.entries, 0);
    load_entries();
    clear_fav_filter();
    silent_clear_entry();
    show_all();
}

/* --------------------------------------------------------- input handlers */

/* vertical mode: scroll by (almost) one screen */
static void vscroll_pages(double dir)
{
    if (!S.vscroll)
        return;
    while (S.vnext < S.items->len)       /* make sure the rows exist */
        build_vrow();
    GtkAdjustment *a =
        gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(S.vscroll));
    gtk_adjustment_set_value(a, gtk_adjustment_get_value(a) +
                                dir * gtk_adjustment_get_page_size(a) * 0.9);
}

static gboolean on_key(GtkEventControllerKey *ctrl, guint keyval, guint keycode,
                       GdkModifierType state, gpointer data)
{
    (void)ctrl; (void)keycode; (void)state; (void)data;

    if (keyval == GDK_KEY_Escape) {
        if (S.open_pop) {                /* Esc closes an open menu first */
            gtk_popover_popdown(GTK_POPOVER(S.open_pop));
            return TRUE;
        }
        if (*gtk_editable_get_text(GTK_EDITABLE(S.entry)) || S.fav_only)
            reset_view();
        else
            gtk_window_close(GTK_WINDOW(S.win));
        return TRUE;
    }
    if ((state & GDK_CONTROL_MASK) && (keyval == GDK_KEY_m || keyval == GDK_KEY_M)) {
        toggle_mode();
        return TRUE;
    }
    if (keyval == GDK_KEY_Page_Down || keyval == GDK_KEY_Page_Up) {
        double dir = keyval == GDK_KEY_Page_Down ? 1 : -1;
        if (S.vertical)
            vscroll_pages(dir);
        else
            go_to(S.page + (int)dir);
        return TRUE;
    }

    if (!S.vertical && (keyval == GDK_KEY_Left || keyval == GDK_KEY_Right)) {
        GtkWidget *f = gtk_window_get_focus(GTK_WINDOW(S.win));
        gboolean on_tile = f && GTK_IS_BUTTON(f) &&
                           gtk_widget_has_css_class(f, "tile");
        if (!on_tile) {
            go_to(S.page + (keyval == GDK_KEY_Right ? 1 : -1));
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean on_scroll(GtkEventControllerScroll *c, double dx, double dy,
                          gpointer data)
{
    (void)c; (void)data;
    if (S.vertical)                      /* the scrolled window scrolls itself */
        return FALSE;
    gint64 now = g_get_monotonic_time();
    if (now - S.last_flip < 400000)      /* 0.4 s cool-down */
        return TRUE;

    S.scroll_acc += dx + dy;
    if (S.scroll_acc >= 1.5 || S.scroll_acc <= -1.5) {
        go_to(S.page + (S.scroll_acc > 0 ? 1 : -1));
        S.scroll_acc = 0;
        S.last_flip = now;
    }
    return TRUE;
}

static void on_scroll_end(GtkEventControllerScroll *c, gpointer data)
{
    (void)c; (void)data;
    S.scroll_acc = 0;
}

static void on_swipe(GtkGestureSwipe *g, double vx, double vy, gpointer data)
{
    (void)g; (void)data;
    if (S.vertical)
        return;
    if (vx > 300 || vx < -300) {
        double ax = vx < 0 ? -vx : vx, ay = vy < 0 ? -vy : vy;
        if (ax > ay)
            go_to(S.page + (vx < 0 ? 1 : -1));
    }
}

static void on_bg_released(GtkGestureClick *g, int n_press, double x, double y,
                           gpointer root)
{
    (void)g; (void)n_press;
    GtkWidget *p = gtk_widget_pick(GTK_WIDGET(root), x, y, GTK_PICK_DEFAULT);
    if (!p || p == GTK_WIDGET(root) || GTK_IS_BOX(p) || GTK_IS_GRID(p) ||
        GTK_IS_STACK(p) || GTK_IS_VIEWPORT(p) || GTK_IS_SCROLLED_WINDOW(p))
        gtk_window_close(GTK_WINDOW(S.win));
}

static gboolean on_close_request(GtkWindow *w, gpointer data)
{
    (void)data;
    if (opt_daemon) {                    /* keep everything loaded, just hide */
        gtk_widget_set_visible(GTK_WIDGET(w), FALSE);
        return TRUE;
    }
    if (S.status_id) {
        g_source_remove(S.status_id);
        S.status_id = 0;
    }
    S.status = NULL;
    S.win = NULL;
    return FALSE;
}

/* ---------------------------------------------------------------- window */

static void auto_grid(int *cols, int *rows)
{
    *cols = 7; *rows = 4;
    GListModel *mons = gdk_display_get_monitors(gdk_display_get_default());
    if (g_list_model_get_n_items(mons) == 0)
        return;
    GdkMonitor *m = g_list_model_get_item(mons, 0);
    GdkRectangle geo;
    gdk_monitor_get_geometry(m, &geo);
    g_object_unref(m);

    int c = (int)(geo.width  * 0.82) / (tile_w + COL_GAP);
    int r = (int)(geo.height * 0.66) / (tile_h + ROW_GAP);
    *cols = c < 4 ? 4 : (c > 10 ? 10 : c);
    *rows = r < 2 ? 2 : (r > 6 ? 6 : r);
}

static gboolean refullscreen_idle(gpointer data)
{
    (void)data;
    if (S.win && gtk_widget_get_visible(S.win) &&
        !gtk_window_is_fullscreen(GTK_WINDOW(S.win)))
        gtk_window_fullscreen(GTK_WINDOW(S.win));
    return G_SOURCE_REMOVE;
}

void lp_refullscreen_soon(void)
{
    g_idle_add(refullscreen_idle, NULL);
}

static void on_fullscreen_changed(GObject *w, GParamSpec *p, gpointer data)
{
    (void)p; (void)data;
    if (!gtk_window_is_fullscreen(GTK_WINDOW(w)))
        g_idle_add(refullscreen_idle, NULL);
}

static void create_window(void)
{
    int ac, ar;
    auto_grid(&ac, &ar);
    S.cols = opt_cols > 0 ? opt_cols : ac;
    S.rows = opt_rows > 0 ? opt_rows : ar;

    S.win = gtk_application_window_new(S.app);
    gtk_window_set_title(GTK_WINDOW(S.win), "Launchpad");
    gtk_window_set_decorated(GTK_WINDOW(S.win), FALSE);
    gtk_widget_add_css_class(S.win, "launchpad");

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_window_set_child(GTK_WINDOW(S.win), root);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_halign(top, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(top, 56);
    gtk_widget_set_margin_bottom(top, 12);

    S.entry = gtk_search_entry_new();
    gtk_widget_add_css_class(S.entry, "lp-search");
#if GTK_CHECK_VERSION(4, 10, 0)
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(S.entry), "Search");
#endif
    gtk_editable_set_width_chars(GTK_EDITABLE(S.entry), 30);
    gtk_search_entry_set_key_capture_widget(GTK_SEARCH_ENTRY(S.entry), S.win);
    S.search_handler = g_signal_connect(S.entry, "search-changed",
                                        G_CALLBACK(on_search_changed), NULL);
    g_signal_connect(S.entry, "activate", G_CALLBACK(on_entry_activate), NULL);
    gtk_box_append(GTK_BOX(top), S.entry);

    S.favtoggle = gtk_toggle_button_new_with_label("\u2605");
    gtk_widget_add_css_class(S.favtoggle, "lp-iconbtn");
    gtk_widget_add_css_class(S.favtoggle, "lp-favtoggle");
    gtk_widget_set_focus_on_click(S.favtoggle, FALSE);
    gtk_widget_set_tooltip_text(S.favtoggle, "Show only favorites");
    S.fav_handler = g_signal_connect(S.favtoggle, "toggled",
                                     G_CALLBACK(on_fav_filter_toggled), NULL);
    gtk_box_append(GTK_BOX(top), S.favtoggle);

    S.modebtn = gtk_button_new();        /* horizontal pages <-> vertical scroll */
    gtk_widget_add_css_class(S.modebtn, "lp-iconbtn");
    gtk_widget_set_focus_on_click(S.modebtn, FALSE);
    g_signal_connect(S.modebtn, "clicked", G_CALLBACK(on_mode_clicked), NULL);
    update_mode_button();
    gtk_box_append(GTK_BOX(top), S.modebtn);
    gtk_box_append(GTK_BOX(root), top);

    S.stack = gtk_stack_new();
    gtk_stack_set_transition_duration(GTK_STACK(S.stack), 260);
    gtk_widget_set_hexpand(S.stack, TRUE);
    gtk_widget_set_vexpand(S.stack, TRUE);
    gtk_box_append(GTK_BOX(root), S.stack);

    S.status = gtk_label_new(" ");       /* transient feedback, faded out when idle */
    gtk_widget_add_css_class(S.status, "lp-status");
    gtk_widget_set_halign(S.status, GTK_ALIGN_CENTER);
    gtk_widget_set_opacity(S.status, 0.0);
    gtk_widget_set_can_target(S.status, FALSE);
    gtk_box_append(GTK_BOX(root), S.status);

    S.dots = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_halign(S.dots, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(S.dots, 8);
    gtk_widget_set_margin_bottom(S.dots, 36);
    gtk_box_append(GTK_BOX(root), S.dots);

    /* input */
    GtkEventController *key = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);
    g_signal_connect(key, "key-pressed", G_CALLBACK(on_key), NULL);
    gtk_widget_add_controller(S.win, key);

    GtkEventController *scroll =
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    g_signal_connect(scroll, "scroll", G_CALLBACK(on_scroll), NULL);
    g_signal_connect(scroll, "scroll-end", G_CALLBACK(on_scroll_end), NULL);
    gtk_widget_add_controller(S.win, scroll);

    GtkGesture *swipe = gtk_gesture_swipe_new();
    gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(swipe), TRUE);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(swipe),
                                               GTK_PHASE_CAPTURE);
    g_signal_connect(swipe, "swipe", G_CALLBACK(on_swipe), NULL);
    gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(swipe));

    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 1);
    g_signal_connect(click, "released", G_CALLBACK(on_bg_released), root);
    gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(click));

    g_signal_connect(S.win, "close-request", G_CALLBACK(on_close_request), NULL);
    g_signal_connect(S.win, "notify::fullscreened",
                     G_CALLBACK(on_fullscreen_changed), NULL);

    load_entries();
    show_all();
    gtk_window_fullscreen(GTK_WINDOW(S.win));
}

static void show_window(void)
{
    if (S.dirty) {                       /* apps were installed/removed */
        S.dirty = FALSE;
        reload_entries();
    } else {
        reset_view();
    }
    gtk_window_fullscreen(GTK_WINDOW(S.win));   /* state can be lost while hidden */
    gtk_window_present(GTK_WINDOW(S.win));
    gtk_widget_grab_focus(S.entry);
}

/* ----------------------------------------------------------- application */

static void on_apps_changed(GAppInfoMonitor *m, gpointer data)
{
    (void)m; (void)data;
    S.dirty = TRUE;
}

static void on_startup(GApplication *app, gpointer data)
{
    (void)data;
    char abuf[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(abuf, sizeof abuf, "%.2f", opt_alpha);
    int label_px = 12 + (icon_px - 64) / 16;      /* label grows with the icons */
    if (label_px < 11) label_px = 11;
    if (label_px > 20) label_px = 20;
    char *css = g_strdup_printf(CSS_FORMAT, abuf, label_px);

    GtkCssProvider *provider = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(provider, css);
#else
    gtk_css_provider_load_from_data(provider, css, -1);
#endif
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
    g_free(css);

    S.app = GTK_APPLICATION(app);
    load_favorites();
    load_mode();
    S.entries = g_ptr_array_new_with_free_func(entry_free);
    S.items = g_ptr_array_new();
    S.dot_buttons = g_ptr_array_new();
    S.preload_only = opt_daemon;

    if (opt_daemon) {
        g_application_hold(app);         /* stay alive with the window hidden */
        g_signal_connect(g_app_info_monitor_get(), "changed",
                         G_CALLBACK(on_apps_changed), NULL);
    }
}

static void on_activate(GApplication *app, gpointer data)
{
    (void)app; (void)data;

    if (!S.win) {
        create_window();
        if (S.preload_only) {            /* --daemon: build now, show later */
            S.preload_only = FALSE;
            return;
        }
        gtk_window_present(GTK_WINDOW(S.win));
        gtk_widget_grab_focus(S.entry);
        return;
    }
    if (gtk_widget_get_visible(S.win))
        gtk_window_close(GTK_WINDOW(S.win));   /* run again = toggle off */
    else
        show_window();
}

/* ------------------------------------------------------------------ main */

static void usage(const char *prog)
{
    printf("Usage: %s [--icon N] [--mode horizontal|vertical] [--cols N] [--rows N]\n"
           "          [--alpha 0.0-1.0] [--daemon | --client]\n"
           "  --icon N    icon size in pixels (default 96)\n"
           "  --mode M    horizontal (pages) or vertical (scroll); default: last used\n"
           "  --cols N    icons per row (default: fit the screen)\n"
           "  --rows N    rows per page, horizontal mode (default: fit the screen)\n"
           "  --alpha X   background opacity (default 0.80)\n"
           "  --daemon    preload hidden; later runs show/hide instantly\n"
           "  --client    tell the running --daemon to show/hide (instant, no GTK startup)\n",
           prog);
}

/* --client: ask the running daemon to toggle, using GIO only (no GTK) */
static int run_client(void)
{
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) {
        fprintf(stderr, "No session bus: %s\n", err->message);
        g_error_free(err);
        return 1;
    }

    GVariantBuilder pd;
    g_variant_builder_init(&pd, G_VARIANT_TYPE("a{sv}"));
    const char *tok = g_getenv("XDG_ACTIVATION_TOKEN");
    if (!tok) tok = g_getenv("DESKTOP_STARTUP_ID");
    if (tok) {
        g_variant_builder_add(&pd, "{sv}", "activation-token", g_variant_new_string(tok));
        g_variant_builder_add(&pd, "{sv}", "desktop-startup-id", g_variant_new_string(tok));
    }

    GVariant *r = g_dbus_connection_call_sync(
        bus, APP_ID, "/dev/local/Launchpad",
        "org.freedesktop.Application", "Activate",
        g_variant_new("(a{sv})", &pd),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    g_object_unref(bus);
    if (!r) {
        fprintf(stderr, "Daemon not running (start it with --daemon): %s\n",
                err->message);
        g_error_free(err);
        return 1;
    }
    g_variant_unref(r);
    return 0;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--cols") && i + 1 < argc)
            opt_cols = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rows") && i + 1 < argc)
            opt_rows = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--icon") && i + 1 < argc)
            icon_px = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "horizontal"))    opt_mode = 1;
            else if (!strcmp(m, "vertical")) opt_mode = 2;
            else {
                fprintf(stderr, "Unknown mode: %s\n", m);
                usage(argv[0]);
                return 1;
            }
        }
        else if (!strcmp(argv[i], "--alpha") && i + 1 < argc)
            opt_alpha = g_ascii_strtod(argv[++i], NULL);
        else if (!strcmp(argv[i], "--daemon"))
            opt_daemon = TRUE;
        else if (!strcmp(argv[i], "--client"))
            opt_client = TRUE;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }
    if (opt_client)
        return run_client();
    if (icon_px < 32)  icon_px = 32;
    if (icon_px > 256) icon_px = 256;
    tile_w = icon_px + 64;
    tile_h = icon_px + 66;
    if (opt_alpha < 0.0) opt_alpha = 0.0;
    if (opt_alpha > 1.0) opt_alpha = 1.0;

#if GLIB_CHECK_VERSION(2, 74, 0)
    GApplicationFlags flags = G_APPLICATION_DEFAULT_FLAGS;
#else
    GApplicationFlags flags = G_APPLICATION_FLAGS_NONE;
#endif
    GtkApplication *app = gtk_application_new(APP_ID, flags);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);

    char *args[] = { argv[0], NULL };    /* our options are already parsed */
    int status = g_application_run(G_APPLICATION(app), 1, args);
    g_object_unref(app);
    return status;
}
