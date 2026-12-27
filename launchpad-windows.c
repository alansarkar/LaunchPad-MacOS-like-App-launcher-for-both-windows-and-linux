/*
 * launchpad.c - macOS-style full-screen application launcher (GTK4, plain C)
 *               Windows 10 / 11 port.
 *
 * Build (MSYS2 UCRT64 shell on Windows):
 *   pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-gtk4 \
 *             mingw-w64-ucrt-x86_64-pkgconf
 *   gcc -O2 -Wall -mwindows -o launchpad.exe launchpad.c \
 *       $(pkg-config --cflags --libs gtk4) \
 *       -lole32 -loleaut32 -luuid -lshell32 -lshlwapi -lcomctl32
 *
 * Run:
 *   launchpad.exe                      open the launcher (run again to close it);
 *                                      the first copy stays in the background,
 *                                      so later runs open instantly
 *   launchpad.exe --daemon             start hidden in the background (sign-in)
 *   launchpad.exe --no-daemon          old behaviour: exit when the window closes
 *   launchpad.exe --cols 8 --rows 4    fixed grid size (default: fits the screen)
 *   launchpad.exe --alpha 0.9          background opacity 0.0 - 1.0 (default 0.80)
 *
 * Keys: type to search, Enter launches first result, Esc clears/closes.
 *
 * Applications are read from the same list as the Start menu's "All apps"
 * (the shell:AppsFolder virtual folder), so both classic desktop programs and
 * Microsoft Store / UWP apps are shown, with their real Windows icons.
 *
 * Two layout modes (button next to the search box, or Ctrl+M; remembered in
 * %LOCALAPPDATA%\launchpad\mode):
 *   horizontal  paged grid: PgUp/PgDn, Left/Right, mouse wheel or swipe
 *               flips between pages (the dots at the bottom show the page).
 *   vertical    one continuous grid: mouse wheel, touch drag, scrollbar or
 *               PgUp/PgDn scrolls up and down.
 *
 * Context menu: right-click an app (or long-press on a touch screen) for
 *   - Add to Favorites / Remove from Favorites
 *       favorites are shown first, marked with a star, and saved in
 *       %LOCALAPPDATA%\launchpad\favorites; the star button next to the
 *       search box shows only your favorites.
 *   - Add to Desktop
 *       creates a shortcut (.lnk) to the app on your Desktop.
 *
 * Single instance: a named mutex identifies the running copy. If none is
 * running, launchpad.exe becomes the background instance (as with --daemon,
 * but it also opens the window). Otherwise it signals the running copy
 * through a named event (toggle show/hide) and exits. The background copy
 * keeps the window in memory and picks up Start-menu changes automatically.
 *
 * Why it starts fast: only the first page of tiles is built before the window
 * is shown; the remaining pages are built in low-priority idle callbacks (or
 * immediately if you jump to them), icons are extracted lazily while idle and
 * cached, and search text is only prepared on the first search.
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00             /* Windows 10 */
#endif
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <knownfolders.h>
#include <initguid.h>                   /* defines IID_IImageList here */
#include <commoncontrols.h>

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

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
    char     *name;        /* display name (UTF-8)                          */
    char     *id;          /* AppsFolder parsing name: AUMID or path (UTF-8) */
    PIDLIST_ABSOLUTE pidl; /* shell item, used to launch / icon / shortcut  */
    char     *name_fold;   /* casefolded display name (sorting, ranking)   */
    char     *blob;        /* casefolded search text, built on first search */
    GdkTexture *tex;       /* icon, extracted on first use                  */
    gboolean  tex_failed;  /* icon extraction failed, use a fallback        */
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
static gboolean opt_daemon = TRUE;     /* first instance stays resident     */
static gboolean opt_hidden = FALSE;    /* --daemon: start hidden (preload)  */
static int     icon_req  = 96;          /* icon pixels requested from Windows (HiDPI) */

#define MUTEX_NAME  L"Local\\dev.local.Launchpad.instance"
#define EVENT_NAME  L"Local\\dev.local.Launchpad.toggle"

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
    GQueue     icon_jobs;    /* GtkImage* (ref'd) waiting for their icon  */
    guint      icon_idle;
    gint64     loaded_at;    /* when the app list was last read          */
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
    g_free(e->name);
    g_free(e->id);
    if (e->pidl)
        CoTaskMemFree(e->pidl);
    g_clear_object(&e->tex);
    g_free(e->name_fold);
    g_free(e->blob);
    g_free(e);
}

static Entry *entry_new(const char *name, const char *id, PIDLIST_ABSOLUTE pidl)
{
    Entry *e = g_new0(Entry, 1);
    e->name = g_strdup(name ? name : "");
    e->id = g_strdup(id);
    e->pidl = pidl;                      /* takes ownership */
    e->name_fold = g_utf8_casefold(e->name, -1);
    e->fav = id && S.favs && g_hash_table_contains(S.favs, id);
    return e;
}

static const char *entry_blob(Entry *e)
{
    if (!e->blob) {
        GString *s = g_string_new(e->name);
        if (e->id) {
            /* "Microsoft.WindowsCalculator_8wekyb3d8bbwe!App" or
             * "{6D809377-...}\notepad.exe": the last path part / package name
             * is useful for searching ("notepad", "calculator", ...) */
            char *base = g_path_get_basename(e->id);
            g_string_append_c(s, ' ');
            g_string_append(s, base);
            g_free(base);
            g_string_append_c(s, ' ');
            g_string_append(s, e->id);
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

/* The Start menu also lists uninstallers, readme files, help files and web
 * links; a launcher is nicer without them (like NoDisplay= on Linux). */
static gboolean should_show(const char *name_fold, const char *id)
{
    if (strstr(name_fold, "uninstall") || strstr(name_fold, "deinstall"))
        return FALSE;
    if (!id)
        return TRUE;
    if (g_str_has_prefix(id, "http://") || g_str_has_prefix(id, "https://"))
        return FALSE;
    static const char *const skip_ext[] = {
        ".txt", ".rtf", ".pdf", ".chm", ".hlp", ".htm", ".html", ".url",
        ".md", ".log", ".ini", ".xml", NULL
    };
    char *id_fold = g_ascii_strdown(id, -1);
    gboolean ok = TRUE;
    for (int i = 0; skip_ext[i] && ok; i++)
        if (g_str_has_suffix(id_fold, skip_ext[i]))
            ok = FALSE;
    g_free(id_fold);
    return ok;
}

static char *item_string(IShellItem *it, SIGDN kind)
{
    LPWSTR w = NULL;
    if (FAILED(IShellItem_GetDisplayName(it, kind, &w)) || !w)
        return NULL;
    char *u = g_utf16_to_utf8((const gunichar2 *)w, -1, NULL, NULL, NULL);
    CoTaskMemFree(w);
    return u;
}

/* Fallback: walk the Start-menu folders for .lnk shortcuts. */
static void scan_start_menu_dir(const WCHAR *dir, GHashTable *seen, int depth)
{
    WCHAR pat[MAX_PATH * 2];
    _snwprintf(pat, G_N_ELEMENTS(pat), L"%ls\\*", dir);
    pat[G_N_ELEMENTS(pat) - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        WCHAR full[MAX_PATH * 2];
        _snwprintf(full, G_N_ELEMENTS(full), L"%ls\\%ls", dir, fd.cFileName);
        full[G_N_ELEMENTS(full) - 1] = 0;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth < 4)
                scan_start_menu_dir(full, seen, depth + 1);
            continue;
        }
        size_t n = wcslen(fd.cFileName);
        if (n < 5 || _wcsicmp(fd.cFileName + n - 4, L".lnk"))
            continue;
        char *base = g_utf16_to_utf8((gunichar2 *)fd.cFileName, (glong)(n - 4),
                                     NULL, NULL, NULL);
        char *path = g_utf16_to_utf8((gunichar2 *)full, -1, NULL, NULL, NULL);
        char *fold = g_utf8_casefold(base ? base : "", -1);
        if (base && path && should_show(fold, NULL) &&
            !g_hash_table_contains(seen, fold)) {     /* user + all-users copies */
            PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(full);
            if (pidl) {
                g_hash_table_add(seen, g_strdup(fold));
                g_ptr_array_add(S.entries, entry_new(base, path, pidl));
            }
        }
        g_free(fold);
        g_free(base);
        g_free(path);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void load_start_menu_shortcuts(void)
{
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    const KNOWNFOLDERID *ids[2] = { &FOLDERID_Programs, &FOLDERID_CommonPrograms };
    for (int i = 0; i < 2; i++) {
        PWSTR dir = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(ids[i], 0, NULL, &dir)))
            scan_start_menu_dir(dir, seen, 0);
        CoTaskMemFree(dir);
    }
    g_hash_table_destroy(seen);
}

/* Enumerate shell:AppsFolder - the same list as Start > All apps, including
 * Store/UWP apps. */
static void load_entries(void)
{
    IShellItem *folder = NULL;
    IEnumShellItems *en = NULL;
    HRESULT hr = SHGetKnownFolderItem(&FOLDERID_AppsFolder, KF_FLAG_DEFAULT,
                                      NULL, &IID_IShellItem, (void **)&folder);
    if (SUCCEEDED(hr))
        hr = IShellItem_BindToHandler(folder, NULL, &BHID_EnumItems,
                                      &IID_IEnumShellItems, (void **)&en);
    if (FAILED(hr)) {
        g_printerr("AppsFolder unavailable (0x%08lx), reading Start-menu shortcuts\n",
                   (unsigned long)hr);
        if (folder) IShellItem_Release(folder);
        load_start_menu_shortcuts();
        g_ptr_array_sort(S.entries, cmp_entry);
        S.loaded_at = g_get_monotonic_time();
        return;
    }

    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    IShellItem *it;
    ULONG got;
    while (IEnumShellItems_Next(en, 1, &it, &got) == S_OK && got == 1) {
        char *name = item_string(it, SIGDN_NORMALDISPLAY);
        char *id   = item_string(it, SIGDN_PARENTRELATIVEPARSING);
        char *fold = g_utf8_casefold(name ? name : "", -1);
        PIDLIST_ABSOLUTE pidl = NULL;

        if (name && *name && should_show(fold, id) &&
            !(id && g_hash_table_contains(seen, id)) &&
            SUCCEEDED(SHGetIDListFromObject((IUnknown *)it, &pidl))) {
            if (id)
                g_hash_table_add(seen, g_strdup(id));
            g_ptr_array_add(S.entries, entry_new(name, id, pidl));
        }
        g_free(fold);
        g_free(name);
        g_free(id);
        IShellItem_Release(it);
    }
    g_hash_table_destroy(seen);
    IEnumShellItems_Release(en);
    IShellItem_Release(folder);
    g_ptr_array_sort(S.entries, cmp_entry);
    S.loaded_at = g_get_monotonic_time();
}

/* ----------------------------------------------------------------- icons */

/* Read an HBITMAP as top-down 32-bit BGRA. */
static guchar *bitmap_bits(HBITMAP hb, int *w_out, int *h_out)
{
    BITMAP bm;
    if (!GetObjectW(hb, sizeof bm, &bm) || bm.bmWidth <= 0 || bm.bmHeight == 0)
        return NULL;
    int w = bm.bmWidth, h = bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight;
    BITMAPINFO bi = { 0 };
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;          /* top-down rows */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    guchar *buf = g_malloc((gsize)w * h * 4);
    HDC dc = GetDC(NULL);
    int ok = GetDIBits(dc, hb, 0, (UINT)h, buf, &bi, DIB_RGB_COLORS);
    ReleaseDC(NULL, dc);
    if (!ok) {
        g_free(buf);
        return NULL;
    }
    *w_out = w;
    *h_out = h;
    return buf;
}

static gboolean has_alpha(const guchar *buf, gsize len)
{
    for (gsize i = 3; i < len; i += 4)
        if (buf[i])
            return TRUE;
    return FALSE;
}

/* BGRA buffer -> texture (takes ownership). Premultiplied unless a colour
 * channel exceeds its alpha. */
static GdkTexture *bgra_texture(guchar *buf, int w, int h)
{
    gsize len = (gsize)w * h * 4;
    gboolean premul = TRUE;
    for (gsize i = 0; i < len && premul; i += 4) {
        guchar a = buf[i + 3];
        if (buf[i] > a || buf[i + 1] > a || buf[i + 2] > a)
            premul = FALSE;
    }
    GBytes *bytes = g_bytes_new_take(buf, len);
    GdkTexture *tex = gdk_memory_texture_new(w, h,
                          premul ? GDK_MEMORY_B8G8R8A8_PREMULTIPLIED
                                 : GDK_MEMORY_B8G8R8A8,
                          bytes, (gsize)w * 4);
    g_bytes_unref(bytes);
    return tex;
}

/* Preferred: the shell's image factory (same icon the Start menu shows,
 * including Store-app tiles, at any size up to 256 px). */
static GdkTexture *icon_from_factory(PIDLIST_ABSOLUTE pidl, int px)
{
    IShellItemImageFactory *f = NULL;
    if (FAILED(SHCreateItemFromIDList(pidl, &IID_IShellItemImageFactory,
                                      (void **)&f)))
        return NULL;
    SIZE sz = { px, px };
    HBITMAP hb = NULL;
    HRESULT hr = IShellItemImageFactory_GetImage(f, sz,
                     SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hb);
    if (FAILED(hr) || !hb)
        hr = IShellItemImageFactory_GetImage(f, sz, SIIGBF_RESIZETOFIT, &hb);
    IShellItemImageFactory_Release(f);
    if (FAILED(hr) || !hb)
        return NULL;

    int w, h;
    guchar *buf = bitmap_bits(hb, &w, &h);
    DeleteObject(hb);
    if (!buf)
        return NULL;
    if (!has_alpha(buf, (gsize)w * h * 4)) {
        /* no alpha channel at all: usually means an empty/opaque bitmap we
         * can't mask properly; let the image-list path below handle it */
        g_free(buf);
        return NULL;
    }
    return bgra_texture(buf, w, h);
}

/* HICON -> texture, using the AND mask when the icon has no alpha channel */
static GdkTexture *hicon_texture(HICON hi)
{
    ICONINFO ii;
    if (!GetIconInfo(hi, &ii))
        return NULL;
    GdkTexture *tex = NULL;
    int w, h, mw, mh;
    guchar *buf = ii.hbmColor ? bitmap_bits(ii.hbmColor, &w, &h) : NULL;
    if (buf) {
        gsize len = (gsize)w * h * 4;
        if (!has_alpha(buf, len)) {
            guchar *mask = ii.hbmMask ? bitmap_bits(ii.hbmMask, &mw, &mh) : NULL;
            for (gsize i = 0; i < len; i += 4)
                buf[i + 3] = (mask && mw == w && mh >= h && mask[i]) ? 0 : 255;
            if (mask)                    /* masked pixels must be black now */
                for (gsize i = 0; i < len; i += 4)
                    if (!buf[i + 3])
                        buf[i] = buf[i + 1] = buf[i + 2] = 0;
            g_free(mask);
        }
        tex = bgra_texture(buf, w, h);
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask)  DeleteObject(ii.hbmMask);
    return tex;
}

/* Fallback: the system image list (works for every file the Explorer can
 * show, but only in fixed sizes: 48 or 256 px). */
static GdkTexture *icon_from_image_list(PIDLIST_ABSOLUTE pidl, int px)
{
    SHFILEINFOW fi = { 0 };
    if (!SHGetFileInfoW((LPCWSTR)pidl, 0, &fi, sizeof fi,
                        SHGFI_PIDL | SHGFI_SYSICONINDEX))
        return NULL;

    int lists[2] = { px > 48 ? SHIL_JUMBO : SHIL_EXTRALARGE, SHIL_EXTRALARGE };
    for (int i = 0; i < 2; i++) {
        IImageList *il = NULL;
        HICON hi = NULL;
        if (FAILED(SHGetImageList(lists[i], &IID_IImageList, (void **)&il)) || !il)
            continue;
        HRESULT hr = IImageList_GetIcon(il, fi.iIcon, ILD_TRANSPARENT, &hi);
        IImageList_Release(il);
        if (SUCCEEDED(hr) && hi) {
            GdkTexture *tex = hicon_texture(hi);
            DestroyIcon(hi);
            if (tex)
                return tex;
        }
    }
    return NULL;
}

static GdkTexture *load_icon_texture(PIDLIST_ABSOLUTE pidl, int px)
{
    if (!pidl)
        return NULL;
    GdkTexture *tex = icon_from_factory(pidl, px);
    return tex ? tex : icon_from_image_list(pidl, px);
}

static void set_tile_icon(GtkWidget *img, Entry *e)
{
    if (e->tex)
        gtk_image_set_from_paintable(GTK_IMAGE(img), GDK_PAINTABLE(e->tex));
    else
        gtk_image_set_from_icon_name(GTK_IMAGE(img), "application-x-executable");
    gtk_image_set_pixel_size(GTK_IMAGE(img), icon_px);
}

/* icons are extracted a few at a time while idle so the window appears at once */
static gboolean icon_idle_cb(gpointer data)
{
    (void)data;
    gint64 until = g_get_monotonic_time() + 8000;      /* ~8 ms per slice */
    GtkWidget *img;
    while ((img = g_queue_pop_head(&S.icon_jobs))) {
        Entry *e = g_object_get_data(G_OBJECT(img), "lp-entry");
        if (e && gtk_widget_get_root(img)) {           /* still on screen */
            if (!e->tex && !e->tex_failed) {
                e->tex = load_icon_texture(e->pidl, icon_req);
                e->tex_failed = (e->tex == NULL);
            }
            set_tile_icon(img, e);
        }
        g_object_unref(img);
        if (g_get_monotonic_time() > until)
            return G_SOURCE_CONTINUE;
    }
    S.icon_idle = 0;
    return G_SOURCE_REMOVE;
}

static void queue_icon(GtkWidget *img, Entry *e)
{
    if (e->tex || e->tex_failed) {
        set_tile_icon(img, e);
        return;
    }
    gtk_image_set_pixel_size(GTK_IMAGE(img), icon_px);  /* keeps the layout */
    g_object_set_data(G_OBJECT(img), "lp-entry", e);
    g_queue_push_tail(&S.icon_jobs, g_object_ref(img));
    if (!S.icon_idle)                    /* before the LOW-priority page builder */
        S.icon_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, icon_idle_cb,
                                      NULL, NULL);
}

static void clear_icon_jobs(void)        /* before Entry structs are freed */
{
    GtkWidget *img;
    while ((img = g_queue_pop_head(&S.icon_jobs))) {
        g_object_set_data(G_OBJECT(img), "lp-entry", NULL);
        g_object_unref(img);
    }
}

/* ---------------------------------------------------------------- launch */

static void close_launcher(void)
{
    if (S.win)
        gtk_window_close(GTK_WINDOW(S.win));
}

static void launch(Entry *e)
{
    SHELLEXECUTEINFOW sei = { 0 };
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI | SEE_MASK_ASYNCOK;
    sei.lpIDList = e->pidl;
    sei.nShow = SW_SHOWNORMAL;

    if (!e->pidl || !ShellExecuteExW(&sei)) {
        char *msg = g_win32_error_message((gint)GetLastError());
        g_printerr("Could not launch %s: %s\n", e->name, msg);
        show_status("Could not launch %s", e->name);
        g_free(msg);
        return;
    }
    close_launcher();
}

static void on_tile_clicked(GtkButton *b, gpointer data)
{
    (void)b;
    launch(data);
}

/* ------------------------------------------------------------ add to desktop */

/* characters Windows does not allow in file names */
static gunichar2 *safe_file_name(const char *name)
{
    char *s = g_strdup(name);
    for (char *p = s; *p; p++)
        if (strchr("<>:\"/\\|?*", *p) || (unsigned char)*p < 32)
            *p = '_';
    gunichar2 *w = g_utf8_to_utf16(s, -1, NULL, NULL, NULL);
    g_free(s);
    return w;
}

static void add_to_desktop(Entry *e)
{
    const char *name = *e->name ? e->name : "App";
    PWSTR desk = NULL;
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_Desktop, 0, NULL, &desk))) {
        show_status("Could not find the Desktop folder");
        return;
    }
    gunichar2 *fname = safe_file_name(name);
    WCHAR path[MAX_PATH * 2];
    _snwprintf(path, G_N_ELEMENTS(path), L"%ls\\%ls.lnk", desk, (WCHAR *)fname);
    path[G_N_ELEMENTS(path) - 1] = 0;
    CoTaskMemFree(desk);
    g_free(fname);

    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
        show_status("%s is already on the Desktop", name);
        return;
    }

    /* A shortcut that points at the shell item works for classic programs
     * and Store apps alike. */
    IShellLinkW *link = NULL;
    IPersistFile *pf = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IShellLinkW, (void **)&link);
    if (SUCCEEDED(hr))
        hr = IShellLinkW_SetIDList(link, e->pidl);
    if (SUCCEEDED(hr))
        hr = IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&pf);
    if (SUCCEEDED(hr))
        hr = IPersistFile_Save(pf, path, TRUE);

    if (SUCCEEDED(hr)) {
        SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, path, NULL);
        show_status("Added %s to the Desktop", name);
    } else {
        char *msg = g_win32_error_message((gint)(hr & 0xFFFF));
        show_status("Could not add to Desktop: %s", msg);
        g_free(msg);
    }
    if (pf)   IPersistFile_Release(pf);
    if (link) IShellLinkW_Release(link);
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
    gtk_widget_set_sensitive(desk, c->e->pidl != NULL);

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
    const char *name = e->name;

    GtkWidget *btn = gtk_button_new();
    gtk_widget_add_css_class(btn, "tile");
    gtk_widget_set_size_request(btn, tile_w, tile_h);
    gtk_widget_set_tooltip_text(btn, name);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);

    GtkWidget *img = gtk_image_new();
    queue_icon(img, e);                  /* real icon arrives when idle */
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
    g_signal_connect(btn, "clicked", G_CALLBACK(on_tile_clicked), e);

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
        gtk_scrolled_window_set_min_content_height(     /* never collapse */
            GTK_SCROLLED_WINDOW(sw), S.rows * (tile_h + ROW_GAP));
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
    S.vertical = !S.vertical;
    save_mode();
    update_mode_button();
    apply_current();
    show_status(S.vertical ? "Vertical scrolling" : "Horizontal pages");
}

static void on_mode_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    toggle_mode();
}

static void toggle_favorite(Entry *e)
{
    const char *id = e->id;
    const char *name = *e->name ? e->name : "App";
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
        launch(g_ptr_array_index(S.items, 0));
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
    clear_icon_jobs();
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
        GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(w));
        HWND hwnd = surf && GDK_IS_WIN32_SURFACE(surf)
                    ? gdk_win32_surface_get_handle(surf) : NULL;
        gtk_widget_set_visible(GTK_WIDGET(w), FALSE);
        if (hwnd && IsWindowVisible(hwnd))  /* GTK can leave a fullscreen */
            ShowWindow(hwnd, SW_HIDE);      /* surface on screen         */
        /* Store apps don't touch the Start-menu folders we watch, so refresh
         * a stale list now, while hidden, instead of when it's opened. */
        if (S.dirty || g_get_monotonic_time() - S.loaded_at > 120 * G_USEC_PER_SEC) {
            S.dirty = FALSE;
            reload_entries();
        }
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
#if GTK_CHECK_VERSION(4, 14, 0)
    double scale = gdk_monitor_get_scale(m);
#else
    double scale = gdk_monitor_get_scale_factor(m);
#endif
    g_object_unref(m);
    icon_req = (int)ceil(icon_px * (scale > 1.0 ? scale : 1.0));
    if (icon_req > 256) icon_req = 256;  /* largest size Windows icons have */

    int c = (int)(geo.width  * 0.82) / (tile_w + COL_GAP);
    int r = (int)(geo.height * 0.66) / (tile_h + ROW_GAP);
    *cols = c < 4 ? 4 : (c > 10 ? 10 : c);
    *rows = r < 2 ? 2 : (r > 6 ? 6 : r);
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

    load_entries();
    show_all();
    gtk_window_fullscreen(GTK_WINDOW(S.win));
}

/* gtk_window_present() alone may only flash the taskbar button on Windows
 * (foreground lock); bring the window to the front explicitly. */
static void present_window(void)
{
    gtk_window_present(GTK_WINDOW(S.win));
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(S.win));
    if (surf && GDK_IS_WIN32_SURFACE(surf)) {
        HWND hwnd = gdk_win32_surface_get_handle(surf);
        if (hwnd) {
            static HWND iconed;          /* taskbar / Alt+Tab icon, set once */
            if (iconed != hwnd) {
                HINSTANCE mod = GetModuleHandleW(NULL);
                HICON big = LoadImageW(mod, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXICON),
                                       GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
                HICON sm  = LoadImageW(mod, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXSMICON),
                                       GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
                if (big) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)big);
                if (sm)  SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)sm);
                iconed = hwnd;
            }
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            SetActiveWindow(hwnd);
        }
    }
    gtk_widget_grab_focus(S.entry);
}

static void show_window(void)
{
    if (S.dirty) {                       /* apps were installed/removed */
        S.dirty = FALSE;
        reload_entries();
    } else {
        reset_view();
    }
    present_window();
}

/* ------------------------------------------------- single instance (Win32) */

static HANDLE toggle_event;              /* signalled by a second launchpad.exe */
static HANDLE instance_mutex;

static void on_activate(GApplication *app, gpointer data);

static gboolean toggle_idle(gpointer data)
{
    (void)data;
    on_activate(G_APPLICATION(S.app), NULL);
    return G_SOURCE_REMOVE;
}

static gboolean dirty_idle(gpointer data)
{
    (void)data;
    S.dirty = TRUE;
    return G_SOURCE_REMOVE;
}

/* Waits for "toggle" requests and for changes in the Start-menu folders
 * (installs / uninstalls), and forwards them to the GTK main loop. */
static gpointer watcher_thread(gpointer data)
{
    gboolean watch_apps = GPOINTER_TO_INT(data);
    HANDLE h[3];
    DWORD n = 0;
    h[n++] = toggle_event;
    if (watch_apps) {
        const KNOWNFOLDERID *ids[2] = { &FOLDERID_Programs, &FOLDERID_CommonPrograms };
        for (int i = 0; i < 2; i++) {
            PWSTR dir = NULL;
            if (SUCCEEDED(SHGetKnownFolderPath(ids[i], 0, NULL, &dir))) {
                HANDLE c = FindFirstChangeNotificationW(dir, TRUE,
                    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                    FILE_NOTIFY_CHANGE_LAST_WRITE);
                if (c != INVALID_HANDLE_VALUE)
                    h[n++] = c;
            }
            CoTaskMemFree(dir);
        }
    }
    for (;;) {
        DWORD r = WaitForMultipleObjects(n, h, FALSE, INFINITE);
        if (r == WAIT_OBJECT_0) {
            g_idle_add(toggle_idle, NULL);
        } else if (r > WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + n) {
            g_idle_add(dirty_idle, NULL);
            FindNextChangeNotification(h[r - WAIT_OBJECT_0]);
            Sleep(500);                  /* installers write many files */
        } else {
            break;
        }
    }
    return NULL;
}

/* TRUE if we are the first instance; otherwise the running one was told to
 * toggle its window and this process should exit. */
static gboolean claim_instance(void)
{
    instance_mutex = CreateMutexW(NULL, FALSE, MUTEX_NAME);
    if (instance_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, EVENT_NAME);
        if (ev) {
            /* we were started by the user, so we may hand the right to take
             * the foreground to the running instance */
            AllowSetForegroundWindow(ASFW_ANY);
            SetEvent(ev);
            CloseHandle(ev);
        }
        return FALSE;
    }
    toggle_event = CreateEventW(NULL, FALSE, FALSE, EVENT_NAME);  /* auto-reset */
    return TRUE;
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
    S.preload_only = opt_hidden;

    if (opt_daemon)
        g_application_hold(app);         /* stay alive with the window hidden */
    if (toggle_event)
        g_thread_unref(g_thread_new("launchpad-watch", watcher_thread,
                                    GINT_TO_POINTER(opt_daemon)));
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
        present_window();
        return;
    }
    if (gtk_widget_get_visible(S.win))
        gtk_window_close(GTK_WINDOW(S.win));   /* run again = toggle off */
    else
        show_window();
}

/* ------------------------------------------------------------------ main */

/* launchpad.exe is a GUI program (-mwindows): print to the console it was
 * started from if there is one, otherwise show a message box. */
static void report(gboolean error, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void report(gboolean error, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    if (GetConsoleWindow() || AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE *f = freopen("CONOUT$", "w", error ? stderr : stdout);
        if (f) {
            fputs(msg, f);
            fflush(f);
        }
    } else {
        gunichar2 *w = g_utf8_to_utf16(msg, -1, NULL, NULL, NULL);
        MessageBoxW(NULL, (WCHAR *)w, L"Launchpad",
                    MB_OK | (error ? MB_ICONERROR : MB_ICONINFORMATION));
        g_free(w);
    }
    g_free(msg);
}

static const char USAGE[] =
    "Usage: launchpad.exe [--icon N] [--mode horizontal|vertical] [--cols N]\n"
    "          [--rows N] [--alpha 0.0-1.0] [--daemon | --no-daemon]\n"
    "  --icon N    icon size in pixels (default 96)\n"
    "  --mode M    horizontal (pages) or vertical (scroll); default: last used\n"
    "  --cols N    icons per row (default: fit the screen)\n"
    "  --rows N    rows per page, horizontal mode (default: fit the screen)\n"
    "  --alpha X   background opacity (default 0.80)\n"
    "  --daemon    start hidden in the background (e.g. at sign-in)\n"
    "  --no-daemon don't stay in the background: exit when closed\n"
    "\n"
    "The first launchpad.exe keeps running in the background after its window\n"
    "closes; running launchpad.exe again just shows/hides that window.\n";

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
                report(TRUE, "Unknown mode: %s\n\n%s", m, USAGE);
                return 1;
            }
        }
        else if (!strcmp(argv[i], "--alpha") && i + 1 < argc)
            opt_alpha = g_ascii_strtod(argv[++i], NULL);
        else if (!strcmp(argv[i], "--daemon"))
            opt_hidden = TRUE;
        else if (!strcmp(argv[i], "--no-daemon"))
            opt_daemon = FALSE;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            report(FALSE, "%s", USAGE);
            return 0;
        } else {
            report(TRUE, "Unknown option: %s\n\n%s", argv[i], USAGE);
            return 1;
        }
    }
    if (icon_px < 32)  icon_px = 32;
    if (icon_px > 256) icon_px = 256;
    icon_req = icon_px;
    tile_w = icon_px + 64;
    tile_h = icon_px + 66;
    if (opt_alpha < 0.0) opt_alpha = 0.0;
    if (opt_alpha > 1.0) opt_alpha = 1.0;

#if GLIB_CHECK_VERSION(2, 74, 0)
    GApplicationFlags flags = G_APPLICATION_DEFAULT_FLAGS;
#else
    GApplicationFlags flags = G_APPLICATION_FLAGS_NONE;
#endif
    /* Uniqueness is handled with a Win32 mutex/event (GApplication's own
     * uses D-Bus, which Windows doesn't have). */
    if (!claim_instance())
        return 0;                        /* the running copy toggles its window */
    flags |= G_APPLICATION_NON_UNIQUE;

    /* the shell APIs (app list, icons, shortcuts) need COM, single-threaded */
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    GtkApplication *app = gtk_application_new(APP_ID, flags);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);

    char *args[] = { argv[0], NULL };    /* our options are already parsed */
    int status = g_application_run(G_APPLICATION(app), 1, args);
    g_object_unref(app);
    CoUninitialize();
    if (instance_mutex)
        CloseHandle(instance_mutex);
    return status;
}
