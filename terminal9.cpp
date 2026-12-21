// terminal9 - C++ terminal emulator built on VTE (the same engine xfce4-terminal uses)
//
// Features: tabs, Terminator-style splits (paned tree inside each tab),
// menubar + context menu, font zoom, scrollback, edge wrap + reflow,
// Shift+Arrow keyboard selection.
//
// Keys:  Ctrl+Shift+T new tab        Ctrl+Shift+W close pane   Ctrl+Shift+Q quit
//        Ctrl+Shift+O split side-by-side        Ctrl+Shift+E split top/bottom
//        Alt+Arrow   move focus between panes
//        Shift+Arrow select text
//        Ctrl+Shift+C copy          Ctrl+Shift+V paste
//        Ctrl+Shift+B close all windows spawned from this window
//        Ctrl+Shift+N close all other windows
//        Ctrl+Alt+N   open new window
//        Ctrl+plus/minus/0          font zoom in/out/reset
//        F11 fullscreen             F12 roll up to titlebar / restore

#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#include <gtk/gtkx.h>
#endif
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib-unix.h>
#include <gmodule.h>
#include <vte/vte.h>
#include <algorithm>
#include <cstring>
#include <signal.h>
#include <dirent.h>
#include <stdarg.h>
#include <string>
#include <termios.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/stat.h>
#include <vector>
#include "history_store.hpp"
#include "plugins/terminal9-native-plugin.h"

static const char *TERMINAL9_VERSION = "3.1";
static const char *FONT_NAME = "Monospace 10";
static const gint SCROLLBACK_LINES = 10000;

struct App {
    GtkWidget *window;
    GtkWidget *notebook;
};

static App app;
static gint normal_width = 900, normal_height = 550;
static double font_scale = 1.0;
static bool clientweb_embed_mode = false;
static bool clientweb_embed_supported = false;
static gchar *clientweb_app_path = nullptr;
static gchar *clientweb_url = nullptr;
static bool clientweb_private = false;
static GPid clientweb_child_pid = 0;

struct LoadedNativePlugin {
    GModule *module = nullptr;
    const Terminal9NativePluginV1 *plugin = nullptr;
    std::string path;
};

struct NativeWindowPluginOwner {
    const Terminal9NativePluginV1 *plugin;
    gpointer instance_data;
};

static std::vector<LoadedNativePlugin> g_native_plugins;
static Terminal9NativeHostV1 g_native_host {};

// appearance (shared by every pane)
static GdkRGBA g_fg = {0.9725, 0.8941, 0.3608, 1};   // rgb(248,228,92)
static GdkRGBA g_bg = {0.0824, 0.5059, 0.1098, 1};   // rgb(21,129,28)
static char   *g_bgimg = nullptr;   // path to background picture, or nullptr
static char    g_self_id[32] = "";  // this window's pid, stamped on spawned shells
static bool    g_ram_exit_requested = false;
static bool    g_app_shutdown_requested = false;
static constexpr char EDITOR_ACTIVE[] = "vte.ext.terminal9.editor";

static bool debug_logging_enabled()
{
    const char *value = g_getenv("TERMINAL9_DEBUG");
    return value && *value && strcmp(value, "0") != 0;
}

// Pane lifecycle log: always on, tiny volume, lives next to network.log so a
// failed pane swap or spawn can be diagnosed after the fact.
static void gui_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_autofree gchar *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    const char *state = g_getenv("XDG_STATE_HOME");
    g_autofree gchar *base = g_strdup(state && *state ? state
        : g_build_filename(g_get_home_dir(), ".local", "state", nullptr));
    g_autofree gchar *dir = g_build_filename(base, "terminal9", nullptr);
    g_mkdir_with_parents(dir, 0700);
    g_autofree gchar *path = g_build_filename(dir, "gui.log", nullptr);
    struct stat st {};
    if (stat(path, &st) == 0 && st.st_size > 512 * 1024) {
        // keep the file bounded: truncate to the last 256 KiB
        gchar *tail = nullptr;
        gsize len = 0;
        if (g_file_get_contents(path, &tail, &len, nullptr) && len > 256 * 1024) {
            gchar *cut = tail + (len - 256 * 1024);
            while (*cut && *cut != '\n') cut++;
            g_file_set_contents(path, cut, -1, nullptr);
        }
        g_free(tail);
    }
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s terminal9-gui[%ld]: %s\n",
            g_date_time_format(g_date_time_new_now_local(), "%F %T"),
            (long)getpid(), msg);
    fclose(f);
}

static gboolean spawn_clientweb_plug(gpointer data)
{
#ifdef GDK_WINDOWING_X11
    GtkWidget *socket = GTK_WIDGET(data);
    if (!GTK_IS_SOCKET(socket) || !gtk_widget_get_realized(socket))
        return G_SOURCE_REMOVE;

    GtkWidget *label = GTK_WIDGET(g_object_get_data(
        G_OBJECT(socket), "clientweb-error-label"));
    if (!clientweb_app_path ||
        !g_file_test(clientweb_app_path, G_FILE_TEST_IS_EXECUTABLE)) {
        if (label) {
            gtk_label_set_text(GTK_LABEL(label),
                "ClientWeb app not found. Set CLIENTWEB_LAUNCHER or CLIENTWEB_PLUGIN_ROOT.");
            gtk_widget_show(label);
            gtk_widget_hide(socket);
        }
        return G_SOURCE_REMOVE;
    }

    gchar plug_id[32];
    g_snprintf(plug_id, sizeof plug_id, "%lu",
               static_cast<unsigned long>(gtk_socket_get_id(GTK_SOCKET(socket))));
    gchar **envv = g_get_environ();
    envv = g_environ_setenv(envv, "CLIENTWEB_GTK_PLUG_ID", plug_id, TRUE);
    const gchar *uri = clientweb_url && *clientweb_url
        ? clientweb_url : "about:blank";
    const gchar *argv_private[] = {
        clientweb_app_path, "--private", uri, nullptr
    };
    const gchar *argv_normal[] = {
        clientweb_app_path, uri, nullptr
    };
    GError *error = nullptr;
    gboolean ok = g_spawn_async(
        nullptr,
        const_cast<gchar **>(clientweb_private ? argv_private : argv_normal),
        envv, G_SPAWN_DO_NOT_REAP_CHILD, nullptr, nullptr,
        &clientweb_child_pid, &error);
    g_strfreev(envv);
    if (!ok) {
        if (label) {
            gtk_label_set_text(GTK_LABEL(label), error ? error->message
                : "Could not start the ClientWeb application.");
            gtk_widget_show(label);
            gtk_widget_hide(socket);
        }
        g_clear_error(&error);
        return G_SOURCE_REMOVE;
    }
        if (label)
            gtk_widget_hide(label);
    gui_log("embedded ClientWeb started pid=%ld socket=%s private=%d",
            static_cast<long>(clientweb_child_pid), plug_id, clientweb_private);
    g_child_watch_add(clientweb_child_pid, +[](GPid pid, gint, gpointer) {
        g_spawn_close_pid(pid);
        clientweb_child_pid = 0;
        if (app.window && GTK_IS_WIDGET(app.window))
            gtk_widget_destroy(app.window);
    }, nullptr);
#else
    (void)data;
#endif
    return G_SOURCE_REMOVE;
}

static void terminate_clientweb_plug()
{
    if (clientweb_child_pid > 0) {
        kill(clientweb_child_pid, SIGTERM);
        clientweb_child_pid = 0;
    }
}

static void vm_image_prefetch_done(GObject *source, GAsyncResult *result, gpointer)
{
    auto *process = G_SUBPROCESS(source);
    gchar *output = nullptr;
    gchar *errors = nullptr;
    GError *error = nullptr;
    gboolean communicated = g_subprocess_communicate_utf8_finish(
        process, result, &output, &errors, &error);
    if (!communicated) {
        gui_log("VM image startup check failed: %s",
                error ? error->message : "could not read helper output");
    } else if (!g_subprocess_get_successful(process)) {
        gui_log("VM image startup check failed: %s",
                errors && *errors ? errors : (output ? output : "no details"));
    } else {
        gui_log("VM image startup check complete: %s",
                output && *output ? output : "image is ready");
    }
    g_clear_error(&error);
    g_free(output);
    g_free(errors);
    g_object_unref(process);
}

static void start_vm_image_prefetch(void)
{
    if (g_strcmp0(g_getenv("TERMINAL9_RAM_SESSION"), "1") == 0)
        return;

    g_autofree gchar *executable = g_file_read_link("/proc/self/exe", nullptr);
    g_autofree gchar *bin = executable ? g_path_get_dirname(executable) : nullptr;
    g_autofree gchar *local = bin
        ? g_build_filename(bin, "network", "vm-session.py", nullptr) : nullptr;
    g_autofree gchar *source = nullptr;
    if (!local || !g_file_test(local, G_FILE_TEST_IS_REGULAR)) {
        const char *source_root = g_getenv("TERMINAL9_SOURCE_ROOT");
        if (source_root)
            source = g_build_filename(source_root, "network", "vm-session.py", nullptr);
    }
    const char *helper = local && g_file_test(local, G_FILE_TEST_IS_REGULAR)
        ? local
        : source && g_file_test(source, G_FILE_TEST_IS_REGULAR)
            ? source : "/usr/libexec/terminal9-network/vm-session";
    if (!g_file_test(helper, G_FILE_TEST_IS_REGULAR)) {
        gui_log("VM image startup check skipped: helper is missing (%s)", helper);
        return;
    }

    const gchar *argv[] = {"/usr/bin/python3", "-I", helper, "--prefetch-image", nullptr};
    GError *error = nullptr;
    GSubprocess *process = g_subprocess_newv(
        argv, static_cast<GSubprocessFlags>(
            G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE), &error);
    if (!process) {
        gui_log("VM image startup check could not start: %s",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        return;
    }
    gui_log("checking for the Debian VM image in the background");
    g_subprocess_communicate_utf8_async(
        process, nullptr, nullptr, vm_image_prefetch_done, nullptr);
}

static const char *show_session_auth_error(GtkWidget *leaf, const char *message)
{
    GtkWidget *dialog = gtk_message_dialog_new(
        GTK_WINDOW(gtk_widget_get_toplevel(leaf)),
        GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s",
        "Terminal9 could not verify the password");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", message);
    gtk_window_set_title(GTK_WINDOW(dialog), "Session authentication failed");
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    return message;
}

static const char *verify_session_password(GtkWidget *leaf, const char *session)
{
    static char failure[512];
    g_autofree gchar *executable = g_file_read_link("/proc/self/exe", nullptr);
    g_autofree gchar *bin = executable ? g_path_get_dirname(executable) : nullptr;
    g_autofree gchar *local = bin
        ? g_build_filename(bin, "network", "session-auth.py", nullptr) : nullptr;
    g_autofree gchar *source = nullptr;
    if (!local || !g_file_test(local, G_FILE_TEST_IS_REGULAR)) {
        const char *source_root = g_getenv("TERMINAL9_SOURCE_ROOT");
        if (source_root)
            source = g_build_filename(source_root, "network", "session-auth.py", nullptr);
    }
    const char *helper = local && g_file_test(local, G_FILE_TEST_IS_REGULAR)
        ? local
        : source && g_file_test(source, G_FILE_TEST_IS_REGULAR)
            ? source : "/usr/libexec/terminal9-network/session-auth";
    if (!g_file_test(helper, G_FILE_TEST_IS_REGULAR)) {
        g_snprintf(failure, sizeof failure, "Password verification helper is missing");
        gui_log("%s password verification unavailable: helper is missing", session);
        return show_session_auth_error(leaf, failure);
    }

    gchar *argv[] = {const_cast<gchar *>("/usr/bin/python3"),
                     const_cast<gchar *>("-I"),
                     const_cast<gchar *>(helper),
                     const_cast<gchar *>(session),
                     nullptr};
    gchar *output = nullptr;
    gchar *errors = nullptr;
    gint status = 0;
    GError *error = nullptr;
    gboolean spawned = g_spawn_sync(nullptr, argv, nullptr, G_SPAWN_SEARCH_PATH,
                                    nullptr, nullptr, &output, &errors, &status, &error);
    gboolean verified = spawned && g_spawn_check_wait_status(status, &error);
    if (!verified) {
        const char *detail = errors && *errors ? errors
            : error && error->message ? error->message
            : "password prompt canceled or failed";
        g_strlcpy(failure, detail, sizeof failure);
        g_strstrip(failure);
        if (!*failure)
            g_strlcpy(failure, "password prompt canceled or failed", sizeof failure);
        gui_log("%s password verification failed: %s", session, failure);
    } else {
        gui_log("%s password verified", session);
    }
    g_clear_error(&error);
    g_free(output);
    g_free(errors);
    return verified ? nullptr : show_session_auth_error(leaf, failure);
}

static bool selection_debug_enabled()
{
    const char *value = g_getenv("TERMINAL9_DEBUG_SELECTION");
    return value && g_str_equal(value, "1");
}

static constexpr char VM_READY[] = "vte.ext.terminal9.vmready";

static void register_editor_property()
{
    // VTE registers its built-in property IDs during class initialization.
    gpointer terminal_class = g_type_class_ref(VTE_TYPE_TERMINAL);
    vte_install_termprop(EDITOR_ACTIVE, VTE_PROPERTY_BOOL, VTE_PROPERTY_FLAG_NONE);
    vte_install_termprop(VM_READY, VTE_PROPERTY_BOOL, VTE_PROPERTY_FLAG_NONE);
    vte_install_termprop("vte.ext.terminal9.pausefailed", VTE_PROPERTY_VALUELESS, VTE_PROPERTY_FLAG_NONE);
    g_type_class_unref(terminal_class);
}

// The anchor and moving end are caret positions in the terminal buffer.
// The selection covers the cells from the earlier caret up to the later caret.
struct Cell {
    long col, row;
};

static bool operator<(Cell a, Cell b)
{
    return a.row < b.row || (a.row == b.row && a.col < b.col);
}

struct Sel {
    Cell anchor, end;
    Cell mouse_anchor, mouse_end;
    long preferred_col;
    bool extending;
    bool editor_selection;
    bool mouse_ready, mouse_tracking;

    bool has_range() const { return extending && (anchor < end || end < anchor); }
};

// paint the pane's background picture stretched to fill
static gboolean draw_pane_bg(GtkWidget *w, cairo_t *cr, gpointer)
{
    cairo_surface_t *s = static_cast<cairo_surface_t *>(
        g_object_get_data(G_OBJECT(w), "img"));
    if (!s)
        return FALSE;
    double iw = cairo_image_surface_get_width(s);
    double ih = cairo_image_surface_get_height(s);
    if (iw < 1 || ih < 1)
        return FALSE;
    cairo_scale(cr, gtk_widget_get_allocated_width(w)  / iw,
                    gtk_widget_get_allocated_height(w) / ih);
    cairo_set_source_surface(cr, s, 0, 0);
    cairo_paint(cr);
    return FALSE;
}

static Sel *sel_for(GtkWidget *leaf)
{
    Sel *s = static_cast<Sel *>(g_object_get_data(G_OBJECT(leaf), "sel"));
    if (!s) {
        s = g_new0(Sel, 1);
        g_object_set_data_full(G_OBJECT(leaf), "sel", s, g_free);
    }
    return s;
}

// clickable bounds of the shell cursor's row: *start = first content column (past any
// shell prompt), *end = last real character column. Prompts are detected by
// a trailing "$ ", "# ", "% " or "> " marker so they are never treated as
// selectable text. NB: end_col is EXCLUSIVE in same-row ranges, so we
// extract to `cols` to actually see the last cell.
static void clickable_line_bounds(VteTerminal *vte, long row, long cols,
                        long *start, long *end)
{
    *start = 0;
    *end = 0;
    gsize len = 0;
    gchar *txt = vte_terminal_get_text_range_format(vte, VTE_FORMAT_TEXT,
                                                    row, 0, row, cols, &len);
    if (!txt || len == 0) { g_free(txt); return; }
    const char *lim = txt + len;
    const char *e = lim;
    while (e > txt && (e[-1] == ' ' || e[-1] == '\t' ||
                       e[-1] == '\n' || e[-1] == '\r'))
        e--;
    long c = 0, content = 0, ps = 0;
    for (const char *p = txt; p < lim; p++) {
        if (p + 1 < lim && (*p == '$' || *p == '#' ||
                            *p == '%' || *p == '>') && p[1] == ' ')
            ps = c + 2;                       // content begins past "X "
        if (((unsigned char)*p & 0xC0) != 0x80) {
            c++;                              // utf-8 chars -> cells
            if (p < e) content = c;
        }
    }
    *end = content > 0 ? content - 1 : 0;
    *start = ps;
    g_free(txt);
}

static gsize range_length(VteTerminal *vte, Cell start, Cell end)
{
    gsize length = 0;
    g_free(vte_terminal_get_text_range_format(vte, VTE_FORMAT_TEXT,
        start.row, start.col, end.row, end.col, &length));
    return length;
}

// Find the last occupied column using VTE's cell ranges. Counting UTF-8
// characters would put the caret inside wide glyphs and tab stops.
static long row_end(VteTerminal *vte, long row, long cols)
{
    gsize size = range_length(vte, {0, row}, {cols, row});
    if (!size)
        return 0;
    long first = 1, last = cols;
    while (first < last) {
        long mid = first + (last - first) / 2;
        if (range_length(vte, {0, row}, {mid, row}) < size)
            first = mid + 1;
        else
            last = mid;
    }

    g_autofree gchar *glyph = vte_terminal_get_text_range_format(
        vte, VTE_FORMAT_TEXT, row, first - 1, row, first, nullptr);
    if (!glyph || !*glyph)
        return first;
    if (*glyph == '\t')
        return std::min(cols, ((first - 1) / 8 + 1) * 8);
    gunichar ch = g_utf8_get_char(glyph);
    bool wide = g_unichar_iswide(ch) ||
        (vte_terminal_get_cjk_ambiguous_width(vte) == 2 && g_unichar_iswide_cjk(ch));
    return std::min(cols, first + wide);
}

static long before_glyph(VteTerminal *vte, long row, long col)
{
    while (col > 0 && !range_length(vte, {col, row}, {col + 1, row}))
        --col;
    return col;
}

static long after_glyph(VteTerminal *vte, long row, long col, long end)
{
    ++col;
    while (col < end && !range_length(vte, {col, row}, {col + 1, row}))
        ++col;
    return col;
}

static bool has_line_break(VteTerminal *vte, long row, long cols)
{
    return range_length(vte, {cols, row}, {0, row + 1}) != 0;
}

static GtkBorder terminal_padding(GtkWidget *term)
{
    GtkBorder padding;
    GtkStyleContext *style = gtk_widget_get_style_context(term);
    gtk_style_context_get_padding(style, gtk_style_context_get_state(style), &padding);
    return padding;
}

static gboolean draw_sel_highlight(GtkWidget *term, cairo_t *cr, gpointer leaf_p)
{
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    if (!s->extending || s->editor_selection)
        return FALSE;

    VteTerminal *vte = VTE_TERMINAL(term);
    double cw = vte_terminal_get_char_width(vte);
    double ch = vte_terminal_get_char_height(vte);
    long cols = vte_terminal_get_column_count(vte);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
    double offset = gtk_adjustment_get_value(scroll);
    long rows = vte_terminal_get_row_count(vte);
    GtkBorder padding = terminal_padding(term);
    Cell start = std::min(s->anchor, s->end);
    Cell end = std::max(s->anchor, s->end);

    cairo_save(cr);
    cairo_translate(cr, padding.left, padding.top);
    cairo_rectangle(cr, 0, 0, cols * cw, rows * ch);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, 0.35, 0.6, 1.0, 0.35);
    for (long row = std::max(start.row, static_cast<long>(offset));
         row <= end.row && row < offset + rows; ++row) {
        long left = row == start.row ? start.col : 0;
        long right = row == end.row ? end.col : row_end(vte, row, cols);
        // A selected hard line break gets one highlighted cell, even on an empty row.
        if (row < end.row && right < cols && has_line_break(vte, row, cols))
            ++right;
        if (right > left)
            cairo_rectangle(cr, left * cw, (row - offset) * ch, (right - left) * cw, ch);
    }
    cairo_fill(cr);
    // Output has no editable cursor. Show a caret at the moving edge instead.
    cairo_set_source_rgba(cr, 0.76, 0.86, 1.0, 1.0);
    cairo_rectangle(cr, std::min(s->end.col * cw, cols * cw - 2),
                    (s->end.row - offset) * ch, 2, ch);
    cairo_fill(cr);
    cairo_restore(cr);
    return FALSE;
}

static bool copy_sel_to(GtkWidget *term, const Sel *s, GdkAtom which)
{
    if (!s->has_range())
        return false;
    Cell start = std::min(s->anchor, s->end);
    Cell end = std::max(s->anchor, s->end);
    g_autofree gchar *text = vte_terminal_get_text_range_format(VTE_TERMINAL(term),
        VTE_FORMAT_TEXT, start.row, start.col, end.row, end.col, nullptr);
    if (!text || !*text)
        return false;
    gtk_clipboard_set_text(gtk_widget_get_clipboard(term, which), text, -1);
    return true;
}

static void clear_keyboard_selection(GtkWidget *term, Sel *s)
{
    if (s->extending)
        gtk_widget_queue_draw(term);
    s->extending = s->editor_selection = false;
    s->mouse_ready = s->mouse_tracking = false;
}

static long last_content_row(VteTerminal *vte, GtkAdjustment *scroll, long cols)
{
    long cursor_row;
    vte_terminal_get_cursor_position(vte, nullptr, &cursor_row);
    long row = static_cast<long>(gtk_adjustment_get_upper(scroll)) - 1;
    while (row > cursor_row && !range_length(vte, {0, row}, {cols, row}))
        --row;
    return row;
}

static void extend_keyboard_selection(GtkWidget *term, Sel *s, guint key)
{
    VteTerminal *vte = VTE_TERMINAL(term);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
    long cols = vte_terminal_get_column_count(vte);
    long first_row = static_cast<long>(gtk_adjustment_get_lower(scroll));
    long last_row = last_content_row(vte, scroll, cols);
    if (!s->extending || s->anchor.row < first_row || s->anchor.row > last_row) {
        vte_terminal_unselect_all(vte);
        Cell cursor;
        vte_terminal_get_cursor_position(vte, &cursor.col, &cursor.row);
        long top = static_cast<long>(gtk_adjustment_get_value(scroll));
        long bottom = top + vte_terminal_get_row_count(vte) - 1;
        cursor.row = std::min(std::clamp(cursor.row, top, bottom), last_row);
        long end = row_end(vte, cursor.row, cols);
        cursor.col = std::clamp(cursor.col, 0L, end);
        if (cursor.col < end)
            cursor.col = before_glyph(vte, cursor.row, cursor.col);
        // A click in output is a selection caret, not the shell's input cursor.
        // Keep a mouse drag's direction so Shift+Arrow extends its moving end.
        if (s->mouse_ready && s->mouse_anchor.row >= first_row &&
            s->mouse_anchor.row <= last_row &&
            s->mouse_end.row >= first_row && s->mouse_end.row <= last_row) {
            s->anchor = s->mouse_anchor;
            s->end = s->mouse_end;
        } else {
            s->anchor = s->end = cursor;
        }
        s->mouse_ready = false;
        s->preferred_col = s->end.col;
        s->extending = true;
    }

    bool had_range = s->has_range();
    Cell &at = s->end;
    at.row = std::clamp(at.row, first_row, last_row);
    long end = row_end(vte, at.row, cols);
    at.col = std::min(at.col, end);
    switch (key) {
    case GDK_KEY_Left:
        if (at.col > 0) {
            at.col = before_glyph(vte, at.row, at.col - 1);
        } else if (at.row > first_row) {
            --at.row;
            at.col = row_end(vte, at.row, cols);
            if (at.col > 0 && !has_line_break(vte, at.row, cols))
                at.col = before_glyph(vte, at.row, at.col - 1);
        }
        s->preferred_col = at.col;
        break;
    case GDK_KEY_Right:
        if (at.col < end) {
            at.col = after_glyph(vte, at.row, at.col, end);
        } else if (at.row < last_row) {
            bool hard_break = has_line_break(vte, at.row, cols);
            ++at.row;
            at.col = 0;
            long next_end = row_end(vte, at.row, cols);
            if (!hard_break && next_end > 0)
                at.col = after_glyph(vte, at.row, 0, next_end);
        }
        s->preferred_col = at.col;
        break;
    case GDK_KEY_Up:
    case GDK_KEY_Down:
        at.row = std::clamp(at.row + (key == GDK_KEY_Up ? -1 : 1), first_row, last_row);
        end = row_end(vte, at.row, cols);
        at.col = std::min(s->preferred_col, end);
        if (at.col < end)
            at.col = before_glyph(vte, at.row, at.col);
        break;
    }

    gtk_adjustment_clamp_page(scroll, at.row, at.row + 1);
    gtk_widget_queue_draw(term);
    if (!copy_sel_to(term, s, GDK_SELECTION_PRIMARY) && had_range)
        gtk_clipboard_clear(gtk_widget_get_clipboard(term, GDK_SELECTION_PRIMARY));
}

static void editor_property_changed(VteTerminal *vte, const char *, gpointer)
{
    gboolean active = FALSE;
    bool known = vte_terminal_get_termprop_bool(vte, EDITOR_ACTIVE, &active);
    g_printerr("terminal9[%ld] selection: pane=%p editor=%s\n",
               static_cast<long>(getpid()), static_cast<void *>(vte),
               !known ? "unset" : active ? "active" : "inactive");
}

static void editor_cursor_moved(VteTerminal *vte, GtkWidget *leaf)
{
    Sel *s = sel_for(leaf);
    if (!s->editor_selection)
        return;
    bool had_range = s->has_range();
    vte_terminal_get_cursor_position(vte, &s->end.col, &s->end.row);
    if (!copy_sel_to(GTK_WIDGET(vte), s, GDK_SELECTION_PRIMARY) && had_range)
        gtk_clipboard_clear(gtk_widget_get_clipboard(GTK_WIDGET(vte), GDK_SELECTION_PRIMARY));
}

static bool select_in_editor(VteTerminal *vte, Sel *s, guint key)
{
    gboolean active = FALSE;
    bool known = vte_terminal_get_termprop_bool(vte, EDITOR_ACTIVE, &active);
    Cell cursor;
    vte_terminal_get_cursor_position(vte, &cursor.col, &cursor.row);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
    double top = gtk_adjustment_get_value(scroll);
    long rows = vte_terminal_get_row_count(vte);
    const char *reason = !known ? "editor-marker-unset" : !active ? "editor-inactive" :
        (s->extending && !s->editor_selection) ? "output-selection-in-progress" :
        (s->mouse_ready && (s->mouse_end < cursor || cursor < s->mouse_end ||
                            s->mouse_anchor < cursor || cursor < s->mouse_anchor)) ?
        "mouse-output-anchor" : nullptr;
    if (selection_debug_enabled()) {
        g_printerr("terminal9[%ld] selection: pane=%p key=%s route=%s cursor=%ld,%ld top=%.2f rows=%ld\n",
                   static_cast<long>(getpid()), static_cast<void *>(vte), gdk_keyval_name(key),
                   reason ? reason : "editor", cursor.col, cursor.row, top, rows);
    }
    if (reason)
        return false;
    // The editor cursor can be outside the viewport after clear or scrolling.
    // Keep routing keys to the editor and bring its row into view when possible.
    if (cursor.row < top || cursor.row >= top + rows)
        gtk_adjustment_clamp_page(scroll, cursor.row, cursor.row + 1);
    if (!s->editor_selection) {
        vte_terminal_unselect_all(vte);
        s->anchor = s->end = cursor;
        s->extending = s->editor_selection = true;
        s->mouse_ready = false;
    }
    // Let the line editor move point, mark and paint the selected input. Plain
    // arrows would also move point, but would not select (or replace) text.
    char sequence[] = "\033[1;2A";
    sequence[5] = key == GDK_KEY_Up ? 'A' : key == GDK_KEY_Down ? 'B' :
                  key == GDK_KEY_Right ? 'C' : 'D';
    vte_terminal_feed_child(vte, sequence, sizeof sequence - 1);
    return true;
}

static Cell pointer_cell(GtkWidget *term, double x, double y, bool nearest_edge)
{
    VteTerminal *vte = VTE_TERMINAL(term);
    GtkBorder padding = terminal_padding(term);
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term));
    long cols = vte_terminal_get_column_count(vte);
    long top = static_cast<long>(gtk_adjustment_get_value(scroll));
    long row = top + static_cast<long>(std::max(0.0, y - padding.top) /
                                      vte_terminal_get_char_height(vte));
    row = std::clamp(row, static_cast<long>(gtk_adjustment_get_lower(scroll)),
                    last_content_row(vte, scroll, cols));
    double column = std::max(0.0, x - padding.left) / vte_terminal_get_char_width(vte);
    long col = std::min(static_cast<long>(column + (nearest_edge ? 0.5 : 0.0)),
                        row_end(vte, row, cols));
    if (col < row_end(vte, row, cols))
        col = before_glyph(vte, row, col);
    return {col, row};
}

static gboolean on_term_release(GtkWidget *term, GdkEventButton *ev, gpointer leaf_p)
{
    if (ev->button == GDK_BUTTON_MIDDLE) return TRUE;
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    if (ev->button == 1 && s->mouse_tracking) {
        s->mouse_end = pointer_cell(term, ev->x, ev->y, true);
        s->mouse_ready = true;
        s->mouse_tracking = false;
    }
    return FALSE;
}

enum class PastePolicy { Allow, Confirm, Reject };

// Never try to repair a command by silently deleting control characters.
static PastePolicy paste_policy(const char *text)
{
    if (!text || !g_utf8_validate(text, -1, nullptr))
        return PastePolicy::Reject;
    PastePolicy policy = PastePolicy::Allow;
    for (const char *p = text; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (c == '\t') continue;
        if (c == '\n' || c == 0x2028 || c == 0x2029)
            policy = PastePolicy::Confirm;
        else if (g_unichar_iscntrl(c) || c == 0x061c || c == 0x200e ||
                 c == 0x200f || (c >= 0x202a && c <= 0x202e) ||
                 (c >= 0x2066 && c <= 0x2069))
            return PastePolicy::Reject;
    }
    return policy;
}

// VTE's vte_terminal_paste_text rewrites every LF to CR (pastify_string),
// which collapses pasted line breaks for apps that distinguish them. For
// multiline text feed the bytes ourselves instead: real LF wrapped in
// bracketed-paste markers for raw-mode readers (shells, editors — the
// markers keep newlines literal instead of executing each line), and plain
// LF for canonical line readers (cat, python input(), ...) where escape
// markers would be stored as literal input bytes.
static gboolean pane_pty_is_raw(VteTerminal *term)
{
    VtePty *pty = vte_terminal_get_pty(term);
    if (!pty) return FALSE;
    int fd = vte_pty_get_fd(pty);
    struct termios tio;
    if (fd < 0 || tcgetattr(fd, &tio) != 0) return FALSE;
    return (tio.c_lflag & ICANON) == 0;
}

static void terminal9_paste_text(GtkWidget *widget, const char *text)
{
    VteTerminal *term = VTE_TERMINAL(widget);
    gsize nls = 0, crs = 0;
    for (const char *p = text; *p; ++p) {
        if (*p == '\n') ++nls;
        else if (*p == '\r') ++crs;
    }
    if (!nls) {
        gui_log("paste: %zu bytes, newlines=0 cr=%zu -> vte_terminal_paste_text",
                strlen(text), crs);
        vte_terminal_paste_text(term, text);
        return;
    }
    gboolean raw = pane_pty_is_raw(term);
    GString *out = g_string_sized_new(strlen(text) + 16);
    if (raw) {
        g_string_append(out, "\x1b[200~");
        g_string_append(out, text);
        g_string_append(out, "\x1b[201~");
    } else {
        g_string_append(out, text);
    }
    gui_log("paste: %zu bytes newlines=%zu cr=%zu raw=%d -> feed_child %zu bytes",
            strlen(text), nls, crs, (int)raw, out->len);
    vte_terminal_feed_child(term, out->str, out->len);
    g_string_free(out, TRUE);
}

static void request_paste(GtkWidget *term, GdkAtom selection)
{
    // The target pane may close while the clipboard owner is responding.
    auto *target = g_new(GWeakRef, 1);
    g_weak_ref_init(target, term);
    gtk_clipboard_request_text(gtk_widget_get_clipboard(term, selection),
        +[](GtkClipboard *, const gchar *text, gpointer data) {
            auto *ref = static_cast<GWeakRef *>(data);
            g_autoptr(GtkWidget) t = GTK_WIDGET(g_weak_ref_get(ref));
            g_weak_ref_clear(ref);
            g_free(ref);
            if (!t || !gtk_widget_get_realized(t) || !text || !*text) return;
            auto policy = paste_policy(text);
            gui_log("paste request: %zu bytes policy=%d", text ? strlen(text) : 0, (int)policy);
            if (policy == PastePolicy::Reject) {
                GtkWidget *warning = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(t)),
                    GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE,
                    "Paste blocked: the text contains hidden control characters.");
                gtk_window_set_title(GTK_WINDOW(warning), "Paste blocked");
                g_signal_connect(warning, "response", G_CALLBACK(gtk_widget_destroy), nullptr);
                gtk_widget_show(warning);
                return;
            }
            g_autofree gchar *opt_out = g_build_filename(g_get_user_config_dir(),
                "terminal9", "multiline-paste-confirmation-off", nullptr);
            if (policy == PastePolicy::Confirm && !g_file_test(opt_out, G_FILE_TEST_IS_REGULAR)) {
                GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(t)),
                    GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                    GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE, "Paste text containing line breaks?");
                gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                    "Some shells may run commands immediately. Only paste text you trust.");
                gtk_dialog_add_buttons(GTK_DIALOG(dlg), "_Cancel", GTK_RESPONSE_CANCEL,
                                       "_Paste", GTK_RESPONSE_ACCEPT, nullptr);
                gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_CANCEL);
                gtk_window_set_title(GTK_WINDOW(dlg), "Confirm paste");
                g_object_ref_sink(dlg);
                gint response = gtk_dialog_run(GTK_DIALOG(dlg));
                gtk_widget_destroy(dlg);
                g_object_unref(dlg);
                if (response != GTK_RESPONSE_ACCEPT || !gtk_widget_get_realized(t)) return;
            }
            terminal9_paste_text(t, text);
        }, target);
}

// primary click: clear our highlight, and if the click lands on a real
// character of the cursor's row, move the shell cursor there by feeding
// readline arrow keys; blank cells, the prompt and other rows do nothing
static gboolean on_term_click(GtkWidget *t, GdkEventButton *ev, gpointer leaf_p)
{
    if (ev->button == GDK_BUTTON_MIDDLE) {
        if (ev->type == GDK_BUTTON_PRESS) {
            gboolean enabled = FALSE;
            g_object_get(gtk_widget_get_settings(t), "gtk-enable-primary-paste", &enabled, nullptr);
            if (enabled) request_paste(t, GDK_SELECTION_PRIMARY);
        }
        return TRUE;
    }
    Sel *s = sel_for(GTK_WIDGET(leaf_p));
    // Opening the context menu must not discard the text it is about to copy.
    if (ev->button != 1)
        return FALSE;
    clear_keyboard_selection(t, s);
    if (ev->type == GDK_BUTTON_PRESS &&
        !(ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK))) {
        VteTerminal *vte = VTE_TERMINAL(t);
        GtkBorder padding = terminal_padding(t);
        GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(vte));
        long cols = vte_terminal_get_column_count(vte);
        long col = (ev->x - padding.left) / vte_terminal_get_char_width(vte);
        long row = static_cast<long>(gtk_adjustment_get_value(scroll)) +
                   static_cast<long>((ev->y - padding.top) / vte_terminal_get_char_height(vte));
        // Blank space must not become a scrollback selection anchor.
        if (ev->x >= padding.left && ev->y >= padding.top && col < cols &&
            row <= last_content_row(vte, scroll, cols) && col < row_end(vte, row, cols)) {
            s->mouse_anchor = s->mouse_end = pointer_cell(t, ev->x, ev->y, true);
            s->mouse_tracking = true;
        }
        gtk_widget_grab_focus(t);
    }
    if (ev->type != GDK_BUTTON_PRESS || ev->button != 1 ||
        (ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK)))
        return FALSE;
    VteTerminal *v = VTE_TERMINAL(t);
    double cw = vte_terminal_get_char_width(v);
    double ch = vte_terminal_get_char_height(v);
    if (cw < 1 || ch < 1)
        return FALSE;
    long off = (long)gtk_adjustment_get_value(
        gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(v)));
    GtkBorder padding = terminal_padding(t);
    if (ev->x < padding.left || ev->y < padding.top)
        return FALSE;
    long col = (long)((ev->x - padding.left) / cw);
    long row = off + (long)((ev->y - padding.top) / ch);
    long ls, le;
    clickable_line_bounds(v, row, vte_terminal_get_column_count(v), &ls, &le);
    if (col < ls || col > le)
        return FALSE;                       // blank space or prompt
    glong ccol = 0, crow = 0;
    vte_terminal_get_cursor_position(v, &ccol, &crow);
    if (crow != row)
        return FALSE;                       // cursor lives on a different row
    long d = col - ccol;
    const char *seq = d > 0 ? "\e[C" : "\e[D";
    for (long i = 0; i < (d > 0 ? d : -d); i++)
        vte_terminal_feed_child(v, seq, 3);
    return FALSE;
}

// File managers provide URI lists. Insert local paths as shell arguments, never
// as commands, and use VTE's paste API so bracketed-paste mode is respected.
static gchar *file_drop_text(gchar **uris)
{
    GString *text = g_string_new(nullptr);
    for (gchar **uri = uris; uri && *uri; ++uri) {
        g_autofree gchar *host = nullptr;
        g_autofree gchar *path = g_filename_from_uri(*uri, &host, nullptr);
        if (!path || (host && *host &&
            g_ascii_strcasecmp(host, "localhost") != 0 &&
            g_ascii_strcasecmp(host, g_get_host_name()) != 0) ||
            !g_utf8_validate(path, -1, nullptr))
            continue;
        if (strchr(path, '\t') || paste_policy(path) != PastePolicy::Allow)
            continue;
        g_autofree gchar *quoted = g_shell_quote(path);
        g_string_append(text, quoted);
        g_string_append_c(text, ' ');
    }
    return g_string_free(text, FALSE);
}

static gboolean on_file_drop(GtkWidget *term, GdkDragContext *context,
                             gint, gint, guint time, gpointer)
{
    GdkAtom target = gtk_drag_dest_find_target(term, context, nullptr);
    if (target == GDK_NONE) {
        gtk_drag_finish(context, FALSE, FALSE, time);
        return TRUE;
    }
    gtk_drag_get_data(term, context, target, time);
    return TRUE;
}

static void on_file_drop_received(GtkWidget *term, GdkDragContext *context,
                                 gint, gint, GtkSelectionData *data,
                                 guint, guint time, gpointer leaf_p)
{
    g_auto(GStrv) uris = gtk_selection_data_get_uris(data);
    g_signal_stop_emission_by_name(term, "drag-data-received");
    g_autofree gchar *text = file_drop_text(uris);
    bool accepted = text && *text;
    if (accepted) {
        clear_keyboard_selection(term, sel_for(GTK_WIDGET(leaf_p)));
        vte_terminal_unselect_all(VTE_TERMINAL(term));
        gtk_widget_grab_focus(term);
        GtkWidget *window = gtk_widget_get_toplevel(term);
        if (GTK_IS_WINDOW(window))
            gtk_window_present_with_time(GTK_WINDOW(window), time);
        terminal9_paste_text(term, text);
    }
    gtk_drag_finish(context, accepted, FALSE, time);
}

static gboolean is_modifier_key(guint kv)
{
    switch (kv) {
    case GDK_KEY_Shift_L:   case GDK_KEY_Shift_R:
    case GDK_KEY_Control_L: case GDK_KEY_Control_R:
    case GDK_KEY_Alt_L:     case GDK_KEY_Alt_R:
    case GDK_KEY_Meta_L:    case GDK_KEY_Meta_R:
    case GDK_KEY_Super_L:   case GDK_KEY_Super_R:
    case GDK_KEY_Hyper_L:   case GDK_KEY_Hyper_R:
    case GDK_KEY_ISO_Level3_Shift: case GDK_KEY_Mode_switch:
    case GDK_KEY_Caps_Lock: case GDK_KEY_Num_Lock:
    case GDK_KEY_Scroll_Lock:
        return TRUE;
    }
    return FALSE;
}

static void close_other_windows();
static void close_child_windows();
static void new_window();

// ------------------------------------------------------ user shortcuts
// Every rebindable key binding lives in g_sc. Both key handlers dispatch
// through shortcut_for_event(), so a user override applies everywhere the
// binding is checked. Bindings persist in ~/.config/terminal9/shortcuts.conf.

enum ShortcutIdx {
    SC_NEW_TAB, SC_NEW_WINDOW, SC_CLOSE_PANE, SC_QUIT_WINDOW,
    SC_SPLIT_H, SC_SPLIT_V, SC_FOCUS_PANES,
    SC_COPY, SC_PASTE, SC_CLOSE_CHILD, SC_CLOSE_OTHER,
    SC_SELECT_TEXT,
    SC_ZOOM_IN, SC_ZOOM_OUT, SC_ZOOM_RESET,
    SC_PREFS, SC_FULLSCREEN, SC_ROLLUP,
    SC_COUNT
};

struct ShortcutAction {
    const char *id;          // key used in shortcuts.conf
    const char *label;       // description shown in the dialog / 9help
    const char *def;         // default binding, gtk accelerator format
    bool arrow_group = false;        // bound mods apply to all four arrow keys
    bool def_any_mods = false;       // default fires regardless of modifiers (F11)
    guint key = 0, key2 = 0; // key2: second accepted keyval (zoom '=' / '+')
    GdkModifierType mods = (GdkModifierType)0;
    bool any_mods = false;
};

// order must match the ShortcutIdx enum
static ShortcutAction g_sc[SC_COUNT] = {
    {"new-tab",     "New tab",                                "<Control><Shift>t"},
    {"new-window",  "New window",                             "<Control><Alt>n"},
    {"close-pane",  "Close pane / tab",                       "<Control><Shift>w"},
    {"quit-window", "Quit window",                            "<Control><Shift>q"},
    {"split-h",     "Split horizontally (side by side)",      "<Control><Shift>o"},
    {"split-v",     "Split vertically (top / bottom)",        "<Control><Shift>e"},
    {"focus-panes", "Move focus between panes",               "<Alt>Right", true},
    {"copy",        "Copy selection",                         "<Control><Shift>c"},
    {"paste",       "Paste",                                  "<Control><Shift>v"},
    {"close-child", "Close windows spawned from this window", "<Control><Shift>b"},
    {"close-other", "Close all other windows",                "<Control><Shift>n"},
    {"select-text", "Select text (arrows wrap across lines)", "<Shift>Right", true},
    {"zoom-in",     "Zoom in",                                "<Control>equal"},
    {"zoom-out",    "Zoom out",                               "<Control>minus"},
    {"zoom-reset",  "Reset zoom",                             "<Control>0"},
    {"prefs",       "Preferences",                            "<Control><Shift>p"},
    {"fullscreen",  "Fullscreen",                             "F11", false, true},
    {"rollup",      "Roll up to titlebar / restore",          "F12"},
};

static const GdkModifierType SC_MOD_MASK = static_cast<GdkModifierType>(
    GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK);

static void shortcuts_reset()
{
    for (int i = 0; i < SC_COUNT; i++) {
        ShortcutAction &a = g_sc[i];
        guint k = 0;
        GdkModifierType m = (GdkModifierType)0;
        gtk_accelerator_parse(a.def, &k, &m);
        a.key = k;
        a.key2 = i == SC_ZOOM_IN ? GDK_KEY_plus : 0;
        a.mods = m;
        a.any_mods = a.def_any_mods;
    }
}

static gchar *shortcuts_path()
{
    return g_build_filename(g_get_user_config_dir(), "terminal9",
                            "shortcuts.conf", nullptr);
}

static void load_shortcuts()
{
    shortcuts_reset();
    g_autofree gchar *path = shortcuts_path();
    g_autofree gchar *text = nullptr;
    if (!g_file_get_contents(path, &text, nullptr, nullptr))
        return;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    for (gchar **lp = lines; *lp; lp++) {
        gchar *eq = strchr(*lp, '=');
        if (!eq) continue;
        *eq = '\0';
        const gchar *id = g_strstrip(*lp), *accel = g_strstrip(eq + 1);
        for (int i = 0; i < SC_COUNT; i++) {
            ShortcutAction &a = g_sc[i];
            if (strcmp(a.id, id)) continue;
            guint k = 0;
            GdkModifierType m = (GdkModifierType)0;
            gtk_accelerator_parse(accel, &k, &m);
            if (!k) break;
            a.key = k;
            a.key2 = 0;
            a.mods = m;
            a.any_mods = a.def_any_mods && !strcmp(accel, a.def);
            break;
        }
    }
}

static void save_shortcuts()
{
    GString *out = g_string_new(nullptr);
    for (int i = 0; i < SC_COUNT; i++) {
        const ShortcutAction &a = g_sc[i];
        g_autofree gchar *name = gtk_accelerator_name(a.key, a.mods);
        g_string_append_printf(out, "%s=%s\n", a.id, name);
    }
    g_autofree gchar *path = shortcuts_path();
    g_autofree gchar *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_file_set_contents(path, out->str, out->len, nullptr);
    g_string_free(out, TRUE);
}

// Returns the action index bound to this key event, or -1.
static int shortcut_for_event(GdkEventKey *ev)
{
    GdkModifierType mask = static_cast<GdkModifierType>(ev->state & SC_MOD_MASK);
    for (int i = 0; i < SC_COUNT; i++) {
        const ShortcutAction &a = g_sc[i];
        if (a.arrow_group) {
            if (mask != a.mods) continue;
            switch (ev->keyval) {
            case GDK_KEY_Left: case GDK_KEY_Right:
            case GDK_KEY_Up:   case GDK_KEY_Down:
                return i;
            }
            continue;
        }
        if (!a.any_mods && mask != a.mods) continue;
        guint k = gdk_keyval_to_upper(ev->keyval);
        if (k == gdk_keyval_to_upper(a.key) ||
            (a.key2 && k == gdk_keyval_to_upper(a.key2)))
            return i;
    }
    return -1;
}

static bool sc_is(GdkEventKey *ev, int i)
{
    return shortcut_for_event(ev) == i;
}

// Shift+Arrow keyboard selection, handled on the VTE widget itself.
// (connected before VTE's default handler - otherwise VTE encodes the
//  arrows to the pty and our window-level handler never sees them)
static gboolean on_term_key_press(GtkWidget *term, GdkEventKey *ev, gpointer leaf_p)
{
    if (!term || !VTE_IS_TERMINAL(term) || !leaf_p)
        return FALSE;
    GtkWidget *leaf = GTK_WIDGET(leaf_p);
    VteTerminal *vte = VTE_TERMINAL(term);
    Sel *s = sel_for(leaf);

    GdkModifierType mods = static_cast<GdkModifierType>(
        ev->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_MOD1_MASK));

    if (sc_is(ev, SC_PASTE) ||
        (mods == GDK_SHIFT_MASK && (ev->keyval == GDK_KEY_Insert || ev->keyval == GDK_KEY_KP_Insert))) {
        request_paste(term, GDK_SELECTION_CLIPBOARD);
        return TRUE;
    }
    if (sc_is(ev, SC_CLOSE_CHILD)) {
        close_child_windows();
        return TRUE;
    }
    if (sc_is(ev, SC_CLOSE_OTHER)) {
        close_other_windows();
        return TRUE;
    }
    if (sc_is(ev, SC_NEW_WINDOW)) {
        new_window();
        return TRUE;
    }

    if (sc_is(ev, SC_COPY)) {
        if (!copy_sel_to(term, s, GDK_SELECTION_CLIPBOARD))
            vte_terminal_copy_clipboard_format(vte, VTE_FORMAT_TEXT);
        return TRUE;
    }

    if (sc_is(ev, SC_SELECT_TEXT)) {
        if (!select_in_editor(vte, s, ev->keyval))
            extend_keyboard_selection(term, s, ev->keyval);
        return TRUE;
    }

    bool dismiss = ev->keyval == GDK_KEY_Escape && s->has_range();
    if (dismiss && s->editor_selection)
        vte_terminal_feed_child(vte, "\007", 1); // ble.sh: cancel the active mark
    if (!is_modifier_key(ev->keyval))
        clear_keyboard_selection(term, s);
    return dismiss;
}

// ---------------------------------------------------------------- spawning

static void close_leaf(GtkWidget *leaf);
static GList *page_leaves(GtkWidget *page);
static void apply_appearance_to(GtkWidget *leaf);
enum PaneMode { PANE_REGULAR, PANE_NETNS, PANE_SANDBOX, PANE_VM, PANE_VM_GUI };
static bool pane_is_vm(int mode) { return mode == PANE_VM || mode == PANE_VM_GUI; }
static GtkWidget *make_leaf(int mode, const char *workspace, bool kodachi = false);
static GtkWidget *leaf_term(GtkWidget *leaf);
static gboolean replace_child(GtkWidget *parent, GtkWidget *child, GtkWidget *repl);
static gchar *sandbox_conf_get(const char *dir, const char *key);

static gboolean restore_sandbox_pane(GtkWidget *sandbox, GtkWidget *regular)
{
    GtkWidget *parent = sandbox ? gtk_widget_get_parent(sandbox) : nullptr;
    if (!parent || !regular)
        return FALSE;

    g_object_ref(sandbox);
    if (!replace_child(parent, sandbox, regular)) {
        g_object_unref(sandbox);
        return FALSE;
    }
    g_object_set_data(G_OBJECT(sandbox), "closing", GINT_TO_POINTER(1));
    gtk_widget_destroy(sandbox);
    g_object_unref(sandbox);
    gtk_widget_grab_focus(leaf_term(regular));
    return TRUE;
}

// The Bash process owns both memory-only history and the authenticated
// history helper. Park that exact pane, never a password or a vault key.
static GtkWidget *parked_shell(GtkWidget *vm)
{
    return GTK_WIDGET(g_object_get_data(G_OBJECT(vm), "parked-shell"));
}

static GtkWidget *vm_parent(GtkWidget *shell)
{
    GtkWidget *parent = gtk_widget_get_parent(shell);
    return parent && parked_shell(parent) == shell ? parent : nullptr;
}

static void detach_shell(GtkWidget *vm, GtkWidget *shell)
{
    // GUI progress is drawn on the returning shell, which outlives the VM.
    if (auto *status = GTK_WIDGET(g_object_get_data(G_OBJECT(vm), "workspace-status")))
        gtk_widget_destroy(status);
    auto *marker = static_cast<const char *>(g_object_get_data(G_OBJECT(shell), "vm-marker"));
    if (marker && g_object_get_data(G_OBJECT(vm), "host-visible"))
        unlink(marker);
    g_object_set_data(G_OBJECT(vm), "parked-shell", nullptr);
    g_object_set_data(G_OBJECT(vm), "host-visible", nullptr);
    gtk_container_remove(GTK_CONTAINER(vm), shell);
    gtk_widget_set_no_show_all(shell, FALSE);
    auto *header = GTK_WIDGET(g_object_get_data(G_OBJECT(shell), "header"));
    gtk_widget_set_no_show_all(header, FALSE);
}

static gboolean enter_workspace(GtkWidget *leaf, GtkWidget *vm)
{
    g_autoptr(GtkWidget) held = GTK_WIDGET(g_object_ref(leaf));
    int mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(leaf), "pane-mode"));
    GtkWidget *shell = (mode == PANE_REGULAR || mode == PANE_NETNS) ? leaf : parked_shell(leaf);
    if (!replace_child(gtk_widget_get_parent(leaf), leaf, vm))
        return FALSE;
    if (shell) {
        g_autoptr(GtkWidget) keep = GTK_WIDGET(g_object_ref(shell));
        if (shell != leaf)
            detach_shell(leaf, shell);
        gtk_widget_hide(shell);
        gtk_widget_set_no_show_all(shell, TRUE);
        gtk_box_pack_start(GTK_BOX(vm), shell, TRUE, TRUE, 0);
        g_object_set_data(G_OBJECT(vm), "parked-shell", shell);
        // The original socket must keep accepting requests while hidden.
        gtk_widget_realize(shell);
    }
    if (shell != leaf) {
        g_object_set_data(G_OBJECT(leaf), "closing", GINT_TO_POINTER(1));
        gtk_widget_destroy(leaf);
    }
    gtk_widget_grab_focus(leaf_term(vm));
    return TRUE;
}

static void on_child_exited(VteTerminal * /*term*/, gint status, gpointer leaf_wp)
{
    GtkWidget *leaf = leaf_wp ? *(GtkWidget **)leaf_wp : nullptr;
    gui_log("child-exited status=%d leaf=%p", status, (void*)leaf);
    if (debug_logging_enabled()) {
        g_print("terminal9: child-exited status=%d leaf=%p\n", status, (void*)leaf);
        fflush(stdout);
    }
    if (g_app_shutdown_requested || !leaf || g_object_get_data(G_OBJECT(leaf), "closing"))
        return;

    if (g_getenv("TERMINAL9_RAM_SESSION") &&
        g_str_equal(g_getenv("TERMINAL9_RAM_SESSION"), "1")) {
        if (g_ram_exit_requested)
            return;
        g_ram_exit_requested = true;
        GtkWidget *window = app.window;
        app.window = nullptr;
        app.notebook = nullptr;
        if (window)
            gtk_widget_destroy(window);
        gtk_main_quit();
        return;
    }

    if (GtkWidget *vm = vm_parent(leaf)) {
        // The original shell exited independently (e.g. Ctrl+D).
        g_autoptr(GtkWidget) keep = GTK_WIDGET(g_object_ref(leaf));
        detach_shell(vm, leaf);
        gtk_widget_destroy(leaf);
        return;
    }
    int mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(leaf), "pane-mode"));
    if ((mode == PANE_SANDBOX || pane_is_vm(mode)) &&
        app.window && app.notebook &&
        GTK_IS_WINDOW(app.window) && GTK_IS_NOTEBOOK(app.notebook) &&
        !gtk_widget_in_destruction(app.window) &&
        !gtk_widget_in_destruction(app.notebook)) {
        GtkWidget *parent = gtk_widget_get_parent(leaf);
        if (parent) {
            GtkWidget *next = parked_shell(leaf);
            g_autoptr(GtkWidget) keep = next ? GTK_WIDGET(g_object_ref(next)) : nullptr;
            if (next) {
                detach_shell(leaf, next);
                gui_log("restoring original host shell and history");
            } else {
                next = make_leaf(PANE_REGULAR, nullptr);
            }
            if (next && restore_sandbox_pane(leaf, next)) {
                gui_log("sandbox child exited; restored regular pane");
                return;
            }
            if (next) {
                g_object_set_data(G_OBJECT(next), "closing", GINT_TO_POINTER(1));
                gtk_widget_destroy(next);
            }
            gui_log("could not restore regular pane after sandbox exit");
        }
    }
    close_leaf(leaf);
}

// runs in the forked child before exec: undo the SIGHUP ignore that
// terminal9 sets for itself so spawned shells behave normally (Ctrl+C works,
// hangup still kills the shell when its window closes)
static void reset_child_signals(gpointer)
{
    signal(SIGHUP, SIG_DFL);
    signal(SIGINT, SIG_DFL);
}

// Resolve the Bash startup file relative to either an installed or a build-tree binary.
static gchar *data_file_path(const char *name)
{
    const char *resource_root = g_getenv("TERMINAL9_RESOURCE_ROOT");
    if (resource_root && *resource_root) {
        gchar *path = g_build_filename(resource_root, name, nullptr);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
            return path;
        g_free(path);
    }
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", nullptr);
    if (!exe)
        return nullptr;

    g_autofree gchar *bin_dir = g_path_get_dirname(exe);
    const char *data_dirs[] = {"../share/terminal9", "shell"};
    for (const char *data_dir : data_dirs) {
        gchar *path = g_build_filename(bin_dir, data_dir, name, nullptr);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
            return path;
        g_free(path);
    }
    return nullptr;
}

static gchar *bash_startup_path()
{
    return data_file_path("terminal9.bashrc");
}

static void on_shell_spawned(VteTerminal *term, GPid pid, GError *error, gpointer)
{
    if (!error && pid > 0)
        g_object_set_data(G_OBJECT(term), "child-pid",
                          GINT_TO_POINTER((gint)pid));
    if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_printerr("terminal9[%ld]: failed to start shell: %s\n",
                   static_cast<long>(getpid()), error->message);
        g_autofree gchar *message = g_strdup_printf(
            "Terminal9 could not start the protected shell: %s\r\n",
            error->message ? error->message : "unknown error");
        vte_terminal_feed(VTE_TERMINAL(term), message, -1);
    }
}

static GtkWidget *spawn_term(int mode, const char *endpoint, const char *workspace_dir)
{
    GtkWidget *term = vte_terminal_new();
    VteTerminal *vte = VTE_TERMINAL(term);

    vte_terminal_set_scrollback_lines(vte, SCROLLBACK_LINES);
    vte_terminal_set_allow_hyperlink(vte, FALSE);
    vte_terminal_set_enable_sixel(vte, FALSE);
    g_signal_connect(term, "paste-clipboard", G_CALLBACK(+[](GtkWidget *t, gpointer) {
        g_signal_stop_emission_by_name(t, "paste-clipboard");
        request_paste(t, GDK_SELECTION_CLIPBOARD);
    }), nullptr);
    vte_terminal_set_scroll_on_output(vte, FALSE);
    vte_terminal_set_scroll_on_keystroke(vte, TRUE);
    vte_terminal_set_rewrap_on_resize(vte, TRUE);   // edge-wrap + reflow
    vte_terminal_set_mouse_autohide(vte, TRUE);
    vte_terminal_set_audible_bell(vte, TRUE);
    vte_terminal_set_font_scale(vte, font_scale);

    PangoFontDescription *font = pango_font_description_from_string(FONT_NAME);
    vte_terminal_set_font(vte, font);
    pango_font_description_free(font);

    vte_terminal_set_colors(vte, &g_fg, &g_bg, nullptr, 0);

    const char *shell = g_getenv("SHELL");
    if (!shell || !*shell)
        shell = "/bin/bash";

    g_autofree gchar *shell_name = g_path_get_basename(shell);
    g_autofree gchar *startup = g_str_equal(shell_name, "bash") ? bash_startup_path() : nullptr;
    g_autofree gchar *shell_arg = g_strdup(shell);
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", nullptr);
    g_autofree gchar *bin = self ? g_path_get_dirname(self) : nullptr;
    // Stamp the shell so Terminal9 can identify windows spawned from this pane.
    char **envv = g_get_environ();
    if (endpoint) envv = g_environ_setenv(envv, "TERMINAL9_PANE_SOCKET", endpoint, TRUE);
    if (mode == PANE_SANDBOX && workspace_dir)
        envv = g_environ_setenv(envv, "TERMINAL9_SANDBOX_DIR", workspace_dir, TRUE);
    if (pane_is_vm(mode) && workspace_dir)
        envv = g_environ_setenv(envv, "TERMINAL9_VM_DIR", workspace_dir, TRUE);
    if (self)
        envv = g_environ_setenv(envv, "TERMINAL9_BIN", self, TRUE);
    gui_log("spawn_term mode=%d endpoint=%s workspace_dir=%s", mode,
            endpoint ? endpoint : "(none)", workspace_dir ? workspace_dir : "(none)");
    envv = g_environ_unsetenv(envv, "TERMINAL9_CLIENTWEB_EMBED_SUPPORTED");
    if (mode == PANE_REGULAR && clientweb_embed_supported)
        envv = g_environ_setenv(envv, "TERMINAL9_CLIENTWEB_EMBED_SUPPORTED",
                                "1", TRUE);
    envv = g_environ_unsetenv(envv, "TERMINAL9_NATIVE_PLUGIN_SUPPORTED");
    if (mode == PANE_REGULAR)
        envv = g_environ_setenv(envv, "TERMINAL9_NATIVE_PLUGIN_SUPPORTED",
                                "1", TRUE);
    if (startup && self)
        envv = g_environ_setenv(envv, "TERMINAL9_HISTORY_BIN", self, TRUE);
    envv = g_environ_setenv(envv, "TERM9_OWNER", g_self_id, TRUE);
    // A workspace restored with private output marks its pane env so plugin
    // windows spawned inside inherit the marking — broker-side via the lease
    // writer's environ (TERMINAL9_PANE_PRIVATE), app-side via the same var.
    if (workspace_dir) {
        g_autofree gchar *priv = sandbox_conf_get(workspace_dir, "private");
        if (g_strcmp0(priv, "on") == 0)
            envv = g_environ_setenv(envv, "TERMINAL9_PANE_PRIVATE", "1", TRUE);
    }

    const char *source_root = g_getenv("TERMINAL9_SOURCE_ROOT");
    g_autofree gchar *source_launcher = source_root
        ? g_build_filename(source_root, "network", "launch.py", nullptr) : nullptr;
    g_autofree gchar *local_launcher = bin ? g_build_filename(bin, "network", "launch.py", nullptr) : nullptr;
    const char *launcher = local_launcher && g_file_test(local_launcher, G_FILE_TEST_IS_REGULAR)
        ? local_launcher
        : source_launcher && g_file_test(source_launcher, G_FILE_TEST_IS_REGULAR)
            ? source_launcher
            : g_getenv("TERMINAL9_LAUNCHER") ? g_getenv("TERMINAL9_LAUNCHER")
                : "/usr/libexec/terminal9-network/launch";
    g_autofree gchar *local_ram = bin ? g_build_filename(bin, "network", "ram-session.py", nullptr) : nullptr;
    g_autofree gchar *source_ram = source_root
        ? g_build_filename(source_root, "network", "ram-session.py", nullptr) : nullptr;
    const char *ram_launcher = local_ram && g_file_test(local_ram, G_FILE_TEST_IS_REGULAR)
        ? local_ram
        : source_ram && g_file_test(source_ram, G_FILE_TEST_IS_REGULAR)
            ? source_ram
            : g_getenv("TERMINAL9_RAM_LAUNCHER") ? g_getenv("TERMINAL9_RAM_LAUNCHER")
                : "/usr/libexec/terminal9-network/ram-session";
    if (local_launcher && g_file_test(local_launcher, G_FILE_TEST_IS_REGULAR)) {
        g_autofree gchar *resource_root = g_build_filename(bin, "shell", nullptr);
        envv = g_environ_setenv(envv, "TERMINAL9_SOURCE_ROOT", bin, TRUE);
        envv = g_environ_setenv(envv, "TERMINAL9_RESOURCE_ROOT", resource_root, TRUE);
    } else if (!g_getenv("TERMINAL9_RESOURCE_ROOT")) {
        envv = g_environ_setenv(envv, "TERMINAL9_RESOURCE_ROOT", "/usr/share/terminal9", TRUE);
    }
    envv = g_environ_setenv(envv, "TERMINAL9_LAUNCHER", launcher, TRUE);
    envv = g_environ_setenv(envv, "TERMINAL9_RAM_LAUNCHER", ram_launcher, TRUE);
    if (!g_file_test(launcher, G_FILE_TEST_IS_REGULAR)) {
        g_printerr("terminal9[%ld]: network launcher is missing: %s\n",
                   static_cast<long>(getpid()), launcher);
        vte_terminal_feed(vte,
            "Terminal9 network launcher is not installed. Run: sudo make install-network\r\n",
            -1);
        g_strfreev(envv);
        return term;
    }
    const char *argv[8] = {"/usr/bin/python3", "-I", launcher};
    int n = 3;
    if (mode == PANE_SANDBOX)
        argv[n++] = "--sandbox";
    else if (mode == PANE_VM_GUI)
        argv[n++] = "--vm-gui";
    else if (mode == PANE_VM)
        argv[n++] = "--vm";
    else if (mode == PANE_NETNS) {
        argv[n++] = "--netns";
        argv[n++] = shell_arg;
    } else
        argv[n++] = shell_arg;
    if (startup) {
        argv[n++] = "--rcfile";
        argv[n++] = startup;
    }
    argv[n] = nullptr;
    gui_log("spawn_term argv: %s %s %s %s", argv[0], argv[1], argv[2],
            n > 3 ? argv[3] : "");
    int lease[2];
    if (pipe2(lease, O_CLOEXEC) != 0) {
        vte_terminal_feed(vte, "Cannot create network policy lease; shell not started.\r\n", -1);
        g_strfreev(envv);
        return term;
    }
    // VTE takes ownership of fd_array entries and closes them once the child
    // has spawned. Hand it a disposable duplicate of the lease read end:
    // passing lease[0] itself let VTE close that fd number, after which
    // pipe2() could recycle it into a LATER pane's lease — and the older
    // pane's destroy handler would then close() the new pane's lease write
    // end, killing its broker before the shell could start.
    int lease_child = fcntl(lease[0], F_DUPFD_CLOEXEC, 0);
    if (lease_child < 0) {
        vte_terminal_feed(vte, "Cannot duplicate network policy lease; shell not started.\r\n", -1);
        close(lease[0]); close(lease[1]);
        g_strfreev(envv);
        return term;
    }
    // Keep BOTH lease fds open until the pane dies: VTE's async spawn may
    // not have consumed fd_array yet.
    int *lease_fds = g_new(int, 2);
    lease_fds[0] = lease[0]; lease_fds[1] = lease[1];
    g_signal_connect(term, "destroy", G_CALLBACK(+[](GtkWidget *w, gpointer data) {
        gui_log("lease destroy: term=%p fds=%d,%d", (void *)w,
                static_cast<int *>(data)[0], static_cast<int *>(data)[1]);
        int *fds = static_cast<int *>(data);
        close(fds[0]); close(fds[1]); g_free(fds);
    }), lease_fds);
    const int child_fd = 3;
    int fd_array[1] = {lease_child};
    vte_terminal_spawn_with_fds_async(
        vte, VTE_PTY_DEFAULT, g_get_home_dir(),
        argv, envv, fd_array, 1, &child_fd, 1,
        G_SPAWN_DEFAULT,
        reset_child_signals, nullptr, nullptr,
        -1, nullptr, on_shell_spawned, nullptr);
    g_strfreev(envv);

    return term;
}

// ---------------------------------------------------------------- sandbox workspace

static gchar *sandbox_root(void)
{
    return g_build_filename(g_get_user_data_dir(), "terminal9", "sandboxes", nullptr);
}

static gchar *vm_root(void)
{
    return g_build_filename(g_get_user_data_dir(), "terminal9", "vms", nullptr);
}

static gchar *sandbox_conf_path(const char *dir)
{
    return g_build_filename(dir, "sandbox.conf", nullptr);
}

// Read one key from a sandbox.conf; nullptr when absent.
static gchar *sandbox_conf_get(const char *dir, const char *key)
{
    g_autofree gchar *path = sandbox_conf_path(dir);
    gchar *data = nullptr;
    gsize len = 0;
    if (!g_file_get_contents(path, &data, &len, nullptr))
        return nullptr;
    g_autofree gchar *k = g_strdup_printf("%s=", key);
    gchar *save = nullptr;
    for (gchar *line = strtok_r(data, "\n", &save); line; line = strtok_r(nullptr, "\n", &save)) {
        if (line[0] == '#') continue;
        gchar *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        if (g_strcmp0(g_strstrip(line), key) == 0) {
            gchar *v = g_strdup(g_strstrip(eq + 1));
            g_free(data);
            return v;
        }
    }
    g_free(data);
    return nullptr;
}

// Merge one key=value into sandbox.conf, preserving comments and other keys.
static void sandbox_conf_set(const char *dir, const char *key, const char *value)
{
    g_autofree gchar *path = sandbox_conf_path(dir);
    gchar *data = nullptr;
    gsize len = 0;
    gboolean existed = g_file_get_contents(path, &data, &len, nullptr);
    g_autoptr(GString) out = g_string_new(
        existed ? "" : "# Terminal9 sandbox state — managed by Terminal9; safe to delete.\n");
    g_autofree gchar *prefix = g_strdup_printf("%s=", key);
    gboolean done = FALSE;
    if (existed) {
        g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
        for (gchar **it = lines; it && *it; ++it) {
            gchar *s = g_strstrip(*it);
            if (!done && s[0] != '#' && g_str_has_prefix(s, prefix)) {
                g_string_append_printf(out, "%s=%s\n", key, value);
                done = TRUE;
            } else
                g_string_append_printf(out, "%s\n", *it);
        }
        g_free(data);
    }
    if (!done) g_string_append_printf(out, "%s=%s\n", key, value);
    if (g_file_set_contents(path, out->str, -1, nullptr))
        chmod(path, 0600);
}

static void sandbox_conf_init(const char *dir)
{
    g_autofree gchar *name = g_path_get_basename(dir);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree gchar *stamp = g_date_time_format_iso8601(now);
    g_autofree gchar *text = g_strdup_printf(
        "# Terminal9 sandbox state — managed by Terminal9; safe to delete.\n"
        "name=%s\ncreated=%s\nsaved=0\nnet=off\nprivate=off\n", name, stamp);
    g_autofree gchar *path = sandbox_conf_path(dir);
    if (g_file_set_contents(path, text, -1, nullptr))
        chmod(path, 0600);
}

static void refresh_leaf_title(GtkWidget *leaf);
static void refresh_window_title();

// Set or clear the pane's private-output mode (scrollback off + label).
static void apply_private(GtkWidget *leaf, bool on)
{
    GtkWidget *term = leaf_term(leaf);
    if (term)
        vte_terminal_set_scrollback_lines(VTE_TERMINAL(term), on ? 0 : SCROLLBACK_LINES);
    g_object_set_data(G_OBJECT(leaf), "private", GINT_TO_POINTER(on));
    refresh_leaf_title(leaf);
}

// ---------------------------------------------------------------- panes

// Header text = title-base · pane id · "private" — the pane id appears once
// the brokered launch lands the shell in its cgroup.
static gchar *compose_leaf_title(GtkWidget *leaf)
{
    const char *base = static_cast<const char *>(
        g_object_get_data(G_OBJECT(leaf), "title-base"));
    const char *pane = static_cast<const char *>(
        g_object_get_data(G_OBJECT(leaf), "title-pane"));
    const bool priv =
        g_object_get_data(G_OBJECT(leaf), "private") != nullptr;
    return g_strdup_printf("%s%s%s%s",
        base ? base : "terminal9",
        pane && *pane ? " · " : "", pane && *pane ? pane : "",
        priv ? " · private" : "");
}

static void refresh_leaf_title(GtkWidget *leaf)
{
    auto *label = GTK_LABEL(g_object_get_data(G_OBJECT(leaf), "title-label"));
    if (!label)
        return;
    g_autofree gchar *text = compose_leaf_title(leaf);
    gtk_label_set_text(label, text);
    refresh_window_title();
}

struct PaneIdPoll { GWeakRef leaf; int ticks; };

static void pane_id_poll_free(gpointer data)
{
    auto *p = static_cast<PaneIdPoll *>(data);
    g_weak_ref_clear(&p->leaf);
    g_free(p);
}

static gboolean pane_id_poll(gpointer data)
{
    auto *p = static_cast<PaneIdPoll *>(data);
    GtkWidget *leaf = static_cast<GtkWidget *>(g_weak_ref_get(&p->leaf));
    if (!leaf)
        return G_SOURCE_REMOVE;
    gboolean keep = G_SOURCE_CONTINUE;
    GtkWidget *term = static_cast<GtkWidget *>(
        g_object_get_data(G_OBJECT(leaf), "term"));
    GPid pid = term ? (GPid)(gintptr)g_object_get_data(G_OBJECT(term),
                                                      "child-pid") : 0;
    if (pid > 0) {
        g_autofree gchar *cgpath =
            g_strdup_printf("/proc/%ld/cgroup", (long)pid);
        g_autofree gchar *cg = nullptr;
        if (g_file_get_contents(cgpath, &cg, nullptr, nullptr) && cg) {
            g_strchomp(cg);
            const char *id = strrchr(cg, '/');
            id = id ? id + 1 : cg;
            if (g_str_has_prefix(id, "pane")) {
                // cgroup leaves use pane_XXXXXXXX; show the pane name form
                // pane-XXXXXXXX so it matches the approval popups
                g_autofree gchar *shown = g_strdup(id);
                if (shown[4] == '_')
                    shown[4] = '-';
                g_object_set_data_full(G_OBJECT(leaf), "title-pane",
                                       g_strdup(shown), g_free);
                refresh_leaf_title(leaf);
                keep = G_SOURCE_REMOVE;
            }
        }
    }
    if (keep == G_SOURCE_CONTINUE && ++p->ticks >= 160)
        keep = G_SOURCE_REMOVE;
    g_object_unref(leaf);
    return keep;
}

// a leaf = [header: pane title + close X] over [vte + scrollbar], tagged with "term"
static void start_pane_service(GtkWidget *leaf, const char *dir, const char *path);
static bool g_startup_splash_pending = true;
static void load_native_plugins();

static gboolean draw_startup_splash(GtkWidget *w, cairo_t *cr, gpointer)
{
    auto *pb = static_cast<GdkPixbuf *>(
        g_object_get_data(G_OBJECT(w), "pixbuf"));
    if (!pb)
        return FALSE;
    double iw = gdk_pixbuf_get_width(pb);
    double ih = gdk_pixbuf_get_height(pb);
    double aw = gtk_widget_get_allocated_width(w);
    double ah = gtk_widget_get_allocated_height(w);
    double scale = MIN(0.6 * aw / iw, 0.4 * ah / ih);
    if (scale > 1.0)
        scale = 1.0;
    cairo_translate(cr, (aw - iw * scale) / 2.0, (ah - ih * scale) / 2.0);
    cairo_scale(cr, scale, scale);
    gdk_cairo_set_source_pixbuf(cr, pb, 0, 0);
    cairo_paint(cr);
    return FALSE;
}

static void add_startup_splash(GtkWidget *ovl)
{
    g_autofree gchar *path = data_file_path("terminal9_shell_logo.png");
    if (!path) {
        gui_log("startup splash: terminal9_shell_logo.png not found, skipped");
        return;
    }
    g_autoptr(GdkPixbuf) pb = gdk_pixbuf_new_from_file(path, nullptr);
    if (!pb) {
        gui_log("startup splash: failed to load %s, skipped", path);
        return;
    }
    GtkWidget *da = gtk_drawing_area_new();
    gtk_widget_set_halign(da, GTK_ALIGN_FILL);
    gtk_widget_set_valign(da, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(da, TRUE);
    gtk_widget_set_vexpand(da, TRUE);
    gtk_widget_set_can_focus(da, FALSE);
    g_object_set_data_full(G_OBJECT(da), "pixbuf", g_object_ref(pb), g_object_unref);
    g_signal_connect(da, "draw", G_CALLBACK(draw_startup_splash), nullptr);
    gtk_overlay_add_overlay(GTK_OVERLAY(ovl), da);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(ovl), da, TRUE);
    gtk_widget_show(da);
    gui_log("startup splash: showing %s", path);

    auto *ref = g_new(GWeakRef, 1);
    g_weak_ref_init(ref, da);
    g_timeout_add_seconds(5, +[](gpointer data) -> gboolean {
        auto *ref = static_cast<GWeakRef *>(data);
        g_autoptr(GtkWidget) da = GTK_WIDGET(g_weak_ref_get(ref));
        g_weak_ref_clear(ref);
        g_free(ref);
        if (da) {
            gui_log("startup splash: removed after 5 seconds");
            gtk_widget_destroy(da);
        } else {
            gui_log("startup splash: widget already gone, nothing to remove");
        }
        return G_SOURCE_REMOVE;
    }, ref);
}

// Keep progress outside the PTY. Once the initial prompt arrives, remove
// the indicator and its signal handlers for the lifetime of this pane.
static void vm_loading_output(VteTerminal *term, GtkWidget *label)
{
    long col, row;
    vte_terminal_get_cursor_position(term, &col, &row);
    g_autofree gchar *line = vte_terminal_get_text_range_format(
        term, VTE_FORMAT_TEXT, row, 0, row, col, nullptr);
    if (line) {
        g_strchomp(line);
        if (g_str_has_suffix(line, "login:") || g_str_has_suffix(line, "Password:") ||
            g_str_has_suffix(line, "$") || g_str_has_suffix(line, "#")) {
            gui_log("VM loading indicator cleared at console prompt");
            gtk_widget_destroy(label);
            return;
        }
    }
    gtk_widget_set_opacity(label, 0);
    auto *last = static_cast<gint64 *>(g_object_get_data(G_OBJECT(label), "last-output"));
    *last = g_get_monotonic_time();
}

static void vm_prompt_ready(VteTerminal *term, const char *property, GtkWidget *label)
{
    gboolean ready = FALSE;
    if (vte_terminal_get_termprop_bool(term, property, &ready) && ready) {
        gui_log("VM loading indicator cleared by %s", property);
        gtk_widget_destroy(label);
    }
}

// Clearing scrollback resets the adjustment to zero, but VTE continues
// counting absolute rows. Remember the new origin on the terminal itself.
static void reset_terminal(GtkWidget *term, gboolean tabs, gboolean clear)
{
    VteTerminal *vte = VTE_TERMINAL(term);
    vte_terminal_reset(vte, tabs, clear);
    if (clear) {
        long col, row;
        vte_terminal_get_cursor_position(vte, &col, &row);
        g_object_set_data(G_OBJECT(term), "scroll-origin", GSIZE_TO_POINTER(row));
    }
}

static double cursor_view_row(GtkWidget *term, long row)
{
    auto *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term));
    long origin = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(term), "scroll-origin"));
    return row - origin - gtk_adjustment_get_value(scroll);
}

// Paint only the temporary status. VTE keeps ownership of the actual
// cursor, terminal contents, input handling and scrollback.
static gboolean draw_cursor_status(GtkWidget *layer, cairo_t *cr, GtkWidget *term)
{
    VteTerminal *vte = VTE_TERMINAL(term);
    long col, row;
    vte_terminal_get_cursor_position(vte, &col, &row);
    double visible_row = cursor_view_row(term, row);
    if (visible_row < 0 || visible_row >= vte_terminal_get_row_count(vte))
        return FALSE;

    const char *text = static_cast<const char *>(g_object_get_data(G_OBJECT(layer), "status-text"));
    const long cells = strlen(text);
    const long cols = vte_terminal_get_column_count(vte);
    if (col + cells > cols) {
        // Wrap at the right edge, or right-align on the last visible row.
        if (visible_row + 1 < vte_terminal_get_row_count(vte)) {
            ++visible_row;
            col = 0;
        } else {
            col = std::max(0L, cols - cells);
        }
    }
    GtkBorder padding = terminal_padding(term);
    double cw = vte_terminal_get_char_width(vte);
    double ch = vte_terminal_get_char_height(vte);
    g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(term, text);
    pango_layout_set_font_description(layout, vte_terminal_get_font(vte));
    int width, height;
    pango_layout_get_pixel_size(layout, &width, &height);
    if (!width || !height)
        return FALSE;
    cairo_save(cr);
    cairo_translate(cr, padding.left + col * cw, padding.top + visible_row * ch);
    cairo_rectangle(cr, 0, 0, cells * cw, ch);
    gdk_cairo_set_source_rgba(cr, &g_bg);
    cairo_fill(cr);
    cairo_scale(cr, cells * cw / width, ch / height);
    gdk_cairo_set_source_rgba(cr, &g_fg);
    cairo_move_to(cr, 0, 0);
    pango_cairo_show_layout(cr, layout);
    cairo_restore(cr);
    return FALSE;
}

static GtkWidget *add_blinking_status(GtkWidget *term, const char *text)
{
    auto *overlay = GTK_OVERLAY(gtk_widget_get_parent(term));
    GtkWidget *layer = gtk_drawing_area_new();
    gtk_widget_set_has_window(layer, FALSE);
    g_object_set_data_full(G_OBJECT(layer), "status-text", g_strdup(text), g_free);
    gtk_overlay_add_overlay(overlay, layer);
    gtk_overlay_set_overlay_pass_through(overlay, layer, TRUE);
    g_signal_connect_object(layer, "draw", G_CALLBACK(draw_cursor_status), term, G_CONNECT_DEFAULT);
    g_signal_connect_object(term, "cursor-moved", G_CALLBACK(gtk_widget_queue_draw), layer, G_CONNECT_SWAPPED);
    g_signal_connect_object(gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term)), "value-changed",
                            G_CALLBACK(gtk_widget_queue_draw), layer, G_CONNECT_SWAPPED);
    gtk_widget_show(layer);
    guint timer = g_timeout_add(500, +[](gpointer data) -> gboolean {
        auto *last = static_cast<gint64 *>(g_object_get_data(G_OBJECT(data), "last-output"));
        if (!last || g_get_monotonic_time() - *last >= 500000) {
            GtkWidget *layer = GTK_WIDGET(data);
            gtk_widget_set_opacity(layer, gtk_widget_get_opacity(layer) > 0 ? 0 : 1);
        }
        return G_SOURCE_CONTINUE;
    }, layer);
    g_signal_connect(layer, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer id) {
        g_source_remove(GPOINTER_TO_UINT(id));
    }), GUINT_TO_POINTER(timer));
    return layer;
}

static GtkWidget *add_vm_loading(GtkWidget *term, bool opening = false)
{
    GtkWidget *layer = add_blinking_status(term, opening ? "Opening" : "Loading");
    gtk_widget_set_opacity(layer, 0);
    auto *last = g_new(gint64, 1);
    *last = g_get_monotonic_time();
    g_object_set_data_full(G_OBJECT(layer), "last-output", last, g_free);
    g_signal_connect_object(term, "contents-changed", G_CALLBACK(vm_loading_output), layer, G_CONNECT_DEFAULT);
    g_signal_connect_object(term, "termprop-changed::vte.ext.terminal9.editor",
                            G_CALLBACK(vm_prompt_ready), layer, G_CONNECT_DEFAULT);
    g_signal_connect_object(term, "termprop-changed::vte.ext.terminal9.vmready",
                            G_CALLBACK(vm_prompt_ready), layer, G_CONNECT_DEFAULT);
    return layer;
}

static GtkWidget *make_leaf(int mode = PANE_REGULAR, const char *workspace = nullptr, bool kodachi)
{
    g_autofree char *dir = g_dir_make_tmp("terminal9-pane-XXXXXX", nullptr);
    g_autofree char *path = dir ? g_build_filename(dir, "ui", nullptr) : nullptr;
    // Sandboxes and VMs get separate workspaces so their saved state and
    // cleanup never confuse host directories with qcow2 disk overlays.
    g_autofree char *ws = nullptr;
    bool ws_kept = false;
    if (mode == PANE_SANDBOX || pane_is_vm(mode)) {
        if (workspace && g_file_test(workspace, G_FILE_TEST_IS_DIR)) {
            ws = g_strdup(workspace);
            ws_kept = true;
            gui_log("make_leaf workspace open mode=%d path=%s", mode, ws);
        } else {
            g_autofree char *base = pane_is_vm(mode) ? vm_root() : sandbox_root();
            g_mkdir_with_parents(base, 0700);
            g_chmod(base, 0700);
            ws = g_build_filename(base,
                pane_is_vm(mode) ? "terminal9-vm-XXXXXX" : "terminal9-sandbox-XXXXXX",
                nullptr);
            if (!g_mkdtemp_full(ws, 0700)) {
                g_clear_pointer(&ws, g_free);
                gui_log("make_leaf workspace: mkdtemp failed mode=%d", mode);
            } else {
                if (mode == PANE_SANDBOX) {
                    for (const char *sub : {"share", "usr-local", "opt", "srv"}) {
                        g_autofree char *subdir = g_build_filename(ws, sub, nullptr);
                        g_mkdir_with_parents(subdir, 0755);
                    }
                }
                sandbox_conf_init(ws);
                if (kodachi)
                    sandbox_conf_set(ws, "guest", "kodachi");
                if (pane_is_vm(mode))
                    sandbox_conf_set(ws, "gui",
                                     mode == PANE_VM_GUI ? "1" : "0");
                gui_log("make_leaf workspace mode=%d path=%s", mode, ws);
            }
        }
    }
    gui_log("make_leaf mode=%d spawning term", mode);
    GtkWidget *term = spawn_term(mode, path, ws);
    GtkWidget *leaf = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data(G_OBJECT(leaf), "term", term);

    // slim pane header with close button on the right
    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    g_object_set_data(G_OBJECT(leaf), "header", hdr);
    if (path)
        g_object_set_data_full(G_OBJECT(leaf), "vm-marker", g_strconcat(path, ".vm", nullptr), g_free);
    gtk_style_context_add_class(gtk_widget_get_style_context(hdr), "panehdr");
    // Terminal output is untrusted; don't copy program-supplied titles into the UI.
    g_autofree gchar *base = mode == PANE_SANDBOX
        ? (ws ? g_strdup_printf("terminal9 · sandbox · %s", ws)
                 : g_strdup("terminal9 · sandbox"))
        : pane_is_vm(mode)
            ? (ws ? g_strdup_printf("terminal9 · VM · %s", ws)
                     : g_strdup("terminal9 · VM"))
        : mode == PANE_NETNS ? g_strdup("terminal9 · netns") : g_strdup("terminal9");
    GtkWidget *title = gtk_label_new(base);
    g_object_set_data_full(G_OBJECT(leaf), "title-base", g_strdup(base), g_free);
    g_object_set_data(G_OBJECT(leaf), "title-label", title);
    g_object_set_data(G_OBJECT(leaf), "pane-mode", GINT_TO_POINTER(mode));
    if (ws) {
        const char *dir_key = pane_is_vm(mode) ? "vm-dir" : "sandbox-dir";
        const char *kept_key = pane_is_vm(mode) ? "vm-kept" : "sandbox-kept";
        g_object_set_data_full(G_OBJECT(leaf), dir_key, g_strdup(ws), g_free);
        if (ws_kept)
            g_object_set_data(G_OBJECT(leaf), kept_key, GINT_TO_POINTER(1));
        // Delete the whole workspace when this pane is destroyed — pane
        // close, shell exit, or window teardown all destroy the leaf — unless
        // it was saved or opened from the saved collection ("sandbox-kept").
        g_signal_connect(leaf, "destroy", G_CALLBACK(+[](GtkWidget *self, gpointer data) {
            int pane_mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(self), "pane-mode"));
            const char *kept_key = pane_is_vm(pane_mode) ? "vm-kept" : "sandbox-kept";
            if (g_object_get_data(G_OBJECT(self), kept_key))
                return;
            const char *path = static_cast<const char *>(data);
            gui_log("workspace cleanup: rm -rf %s", path);
            g_autofree gchar *cmd = g_strdup_printf("/bin/rm -rf -- %s", g_shell_quote(path));
            g_spawn_command_line_async(cmd, nullptr);
            g_free(const_cast<char*>(path));
        }), g_strdup(ws));
    }
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(hdr), title, TRUE, TRUE, 4);
    GtkWidget *x = gtk_button_new_from_icon_name("window-close-symbolic",
                                               GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(x), GTK_RELIEF_NONE);
    gtk_widget_set_can_focus(x, FALSE);
    gtk_widget_set_tooltip_text(x, "Close pane");
    gtk_box_pack_end(GTK_BOX(hdr), x, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(leaf), hdr, FALSE, FALSE, 0);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

    g_object_set_data(G_OBJECT(leaf), "body", body);
    // overlay: background picture underneath, terminal on top
    GtkWidget *ovl = gtk_overlay_new();
    GtkWidget *bgda = gtk_drawing_area_new();
    gtk_container_add(GTK_CONTAINER(ovl), bgda);
    g_signal_connect(bgda, "draw", G_CALLBACK(draw_pane_bg), nullptr);
    gtk_widget_set_halign(term, GTK_ALIGN_FILL);
    gtk_widget_set_valign(term, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(term, TRUE);
    gtk_widget_set_vexpand(term, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(ovl), term);
    if (pane_is_vm(mode) || ws_kept) {
        GtkWidget *loading = add_vm_loading(term, ws_kept);
        g_object_set_data(G_OBJECT(leaf), "loading", loading);
        g_signal_connect_object(loading, "destroy", G_CALLBACK(+[](GtkWidget *, GtkWidget *pane) {
            g_object_set_data(G_OBJECT(pane), "loading", nullptr);
        }), leaf, G_CONNECT_DEFAULT);
    }
    if (g_startup_splash_pending) {
        g_startup_splash_pending = false;
        add_startup_splash(ovl);
    }

    GtkWidget *scroll = gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL,
        gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term)));
    gtk_box_pack_start(GTK_BOX(body), ovl, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(body), scroll, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(leaf), body, TRUE, TRUE, 0);

    g_object_set_data(G_OBJECT(leaf), "bgda", bgda);
    g_signal_connect_after(term, "draw", G_CALLBACK(draw_sel_highlight), leaf);
    g_signal_connect(term, "button-press-event",
                     G_CALLBACK(on_term_click), leaf);
    g_signal_connect(term, "button-release-event",
                     G_CALLBACK(on_term_release), leaf);
    g_signal_connect_swapped(gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term)),
                             "value-changed", G_CALLBACK(gtk_widget_queue_draw), term);
    g_signal_connect(term, "key-press-event", G_CALLBACK(on_term_key_press), leaf);
    g_signal_connect(term, "cursor-moved", G_CALLBACK(editor_cursor_moved), leaf);
    if (selection_debug_enabled())
        g_signal_connect(term, "termprop-changed::vte.ext.terminal9.editor",
                         G_CALLBACK(editor_property_changed), nullptr);
    GtkTargetEntry file_targets[] = {
        {const_cast<gchar *>("text/uri-list"), 0, 0}
    };
    gtk_drag_dest_set(term, static_cast<GtkDestDefaults>(
        GTK_DEST_DEFAULT_MOTION | GTK_DEST_DEFAULT_HIGHLIGHT),
        file_targets, G_N_ELEMENTS(file_targets), GDK_ACTION_COPY);
    g_signal_connect(term, "drag-drop", G_CALLBACK(on_file_drop), nullptr);
    g_signal_connect(term, "drag-data-received", G_CALLBACK(on_file_drop_received), leaf);
    // weak-ref the leaf for child-exited: it auto-NULLs when the leaf is
    // destroyed, so a late signal can't reach dead memory. (never freed -
    // freeing it here would itself be a use-after-free for late signals)
    GtkWidget **leaf_wp = g_new0(GtkWidget *, 1);
    *leaf_wp = leaf;
    g_object_add_weak_pointer(G_OBJECT(leaf), (gpointer *)leaf_wp);
    g_signal_connect(term, "child-exited", G_CALLBACK(on_child_exited), leaf_wp);
    g_signal_connect(term, "focus-in-event", G_CALLBACK(+[](GtkWidget *,
        GdkEvent *, gpointer) { refresh_window_title(); return FALSE; }),
        nullptr);
    g_signal_connect_swapped(x, "clicked", G_CALLBACK(close_leaf), leaf);
    apply_appearance_to(leaf);
    if (path) start_pane_service(leaf, dir, path);
    // Put the pane id in the header once the brokered launch lands the
    // shell in its pane-* cgroup (polls; no-op when unbrokered).
    auto *pp = g_new0(PaneIdPoll, 1);
    g_weak_ref_init(&pp->leaf, leaf);
    g_timeout_add_full(G_PRIORITY_DEFAULT, 250, pane_id_poll, pp,
                       pane_id_poll_free);
    return leaf;
}

static GtkWidget *current_page()
{
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);
    return gtk_notebook_get_nth_page(nb, gtk_notebook_get_current_page(nb));
}

// climb from the focused widget to its leaf (the box carrying "term")
static GtkWidget *focused_leaf()
{
    if (!app.window || !GTK_IS_WINDOW(app.window))
        return nullptr;
    GtkWidget *w = gtk_window_get_focus(GTK_WINDOW(app.window));
    while (w && GTK_IS_WIDGET(w) && !g_object_get_data(G_OBJECT(w), "term"))
        w = gtk_widget_get_parent(w);
    if (w && vm_parent(w))
        return vm_parent(w);
    return (w && GTK_IS_WIDGET(w)) ? w : nullptr;
}

// Window title mirrors the focused pane's header (pane id included); it
// refreshes whenever a leaf title changes or a pane takes focus. Plugin and
// clientweb-embed windows own their titles, so they're skipped.
static void refresh_window_title()
{
    if (!app.window || !GTK_IS_WINDOW(app.window))
        return;
    if (clientweb_embed_mode || g_getenv("TERMINAL9_WINDOW_PLUGIN"))
        return;
    GtkWidget *leaf = focused_leaf();
    g_autofree gchar *title =
        leaf ? compose_leaf_title(leaf) : g_strdup("terminal9");
    gtk_window_set_title(GTK_WINDOW(app.window), title);
}

static void collect_cb(GtkWidget *w, gpointer data)
{
    GList **out = static_cast<GList **>(data);
    if (g_object_get_data(G_OBJECT(w), "term")) {
        *out = g_list_append(*out, w);
        return;
    }
    if (GTK_IS_CONTAINER(w))
        gtk_container_foreach(GTK_CONTAINER(w), collect_cb, out);
}

static GList *page_leaves(GtkWidget *page)
{
    GList *l = nullptr;
    if (page && GTK_IS_CONTAINER(page))
        gtk_container_foreach(GTK_CONTAINER(page), collect_cb, &l);
    return l;
}

static GtkWidget *leaf_term(GtkWidget *leaf)
{
    if (leaf && g_object_get_data(G_OBJECT(leaf), "host-visible"))
        leaf = parked_shell(leaf);
    return leaf ? GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "term")) : nullptr;
}

static void native_set_window_title(GtkWidget *window, const gchar *title)
{
    if (window && GTK_IS_WINDOW(window) && title)
        gtk_window_set_title(GTK_WINDOW(window), title);
}

static void native_close_window(GtkWidget *window)
{
    if (window && GTK_IS_WINDOW(window)) {
        GtkWidget *plugin = GTK_WIDGET(g_object_get_data(
            G_OBJECT(window), "terminal9-native-plugin-widget"));
        if (plugin && GTK_IS_WIDGET(plugin) &&
            !gtk_widget_in_destruction(plugin))
            gtk_widget_destroy(plugin);
        gtk_widget_destroy(window);
    }
}

static GtkWidget *native_add_menu(GtkWidget *window, const gchar *id,
                                  const gchar *label)
{
    GtkWidget *bar = window ? GTK_WIDGET(g_object_get_data(
        G_OBJECT(window), "terminal9-menubar")) : nullptr;
    if (!bar || !GTK_IS_MENU_BAR(bar))
        return nullptr;
    GList *children = gtk_container_get_children(GTK_CONTAINER(bar));
    for (GList *node = children; node; node = node->next) {
        GtkWidget *item = GTK_WIDGET(node->data);
        const gchar *existing_id = static_cast<const gchar *>(
            g_object_get_data(G_OBJECT(item), "terminal9-menu-id"));
        if (id && g_strcmp0(id, existing_id) == 0) {
            GtkWidget *existing_menu = gtk_menu_item_get_submenu(
                GTK_MENU_ITEM(item));
            g_list_free(children);
            return existing_menu;
        }
    }
    GtkWidget *item = gtk_menu_item_new_with_mnemonic(label ? label : "_Plugin");
    GtkWidget *menu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), menu);
    guint position = g_list_length(children);
    if (g_strcmp0(id, "edit") == 0) {
        position = MIN(position, 1);
    } else {
        for (GList *node = children; node; node = node->next, ++position) {
            if (GTK_IS_MENU_ITEM(node->data) &&
                g_strcmp0(gtk_menu_item_get_label(GTK_MENU_ITEM(node->data)),
                          "_Help") == 0) {
                position = static_cast<guint>(g_list_position(children, node));
                break;
            }
        }
    }
    gtk_menu_shell_insert(GTK_MENU_SHELL(bar), item, position);
    g_list_free(children);
    gtk_widget_show(item);
    return menu;
}

static void native_set_context_menu_populator(
    GtkWidget *window, Terminal9NativeContextMenuPopulateV1 populate,
    gpointer user_data)
{
    if (!window)
        return;
    g_object_set_data(G_OBJECT(window), "terminal9-plugin-context-cb",
                      reinterpret_cast<gpointer>(populate));
    g_object_set_data(G_OBJECT(window), "terminal9-plugin-context-data",
                      user_data);
}

static void native_add_accelerator(GtkWidget *window, GtkWidget *item,
                                   const gchar *accelerator)
{
    GtkAccelGroup *group = window ? GTK_ACCEL_GROUP(g_object_get_data(
        G_OBJECT(window), "terminal9-plugin-accel-group")) : nullptr;
    if (!group || !item || !GTK_IS_MENU_ITEM(item) || !accelerator)
        return;
    guint key = 0;
    GdkModifierType modifiers {};
    gtk_accelerator_parse(accelerator, &key, &modifiers);
    if (key)
        gtk_widget_add_accelerator(item, "activate", group, key, modifiers,
                                   GTK_ACCEL_VISIBLE);
}

static gchar *native_get_plugin_data_dir(const gchar *plugin_id)
{
    if (!plugin_id || !*plugin_id ||
        strspn(plugin_id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
            != strlen(plugin_id))
        return nullptr;
    g_autofree gchar *path = g_build_filename(
        g_get_user_config_dir(), "terminal9", "plugin-data", plugin_id, nullptr);
    if (g_mkdir_with_parents(path, 0700) != 0 || g_chmod(path, 0700) != 0)
        return nullptr;
    return g_strdup(path);
}

static void native_show_message(GtkWidget *parent, const gchar *title,
                                const gchar *message)
{
    GtkWidget *top = parent ? gtk_widget_get_toplevel(parent) : nullptr;
    GtkWidget *dialog = gtk_message_dialog_new(
        top && GTK_IS_WINDOW(top) ? GTK_WINDOW(top) : nullptr,
        GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "%s",
        message ? message : "");
    gtk_window_set_title(GTK_WINDOW(dialog), title ? title : "Terminal9 Plugin");
    g_signal_connect_swapped(dialog, "response",
                             G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

static bool native_plugin_id_is_valid(const gchar *id)
{
    return id && *id &&
        strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
            == strlen(id);
}

static void load_native_plugins()
{
    if (!g_module_supported()) {
        gui_log("native plugins unavailable: GModule is unsupported");
        return;
    }

    g_native_host.abi_version = TERMINAL9_NATIVE_PLUGIN_ABI_VERSION;
    g_native_host.struct_size = sizeof(g_native_host);
    g_native_host.set_window_title = native_set_window_title;
    g_native_host.close_window = native_close_window;
    g_native_host.add_menu = native_add_menu;
    g_native_host.add_accelerator = native_add_accelerator;
    g_native_host.get_plugin_data_dir = native_get_plugin_data_dir;
    g_native_host.show_message = native_show_message;
    g_native_host.set_context_menu_populator =
        native_set_context_menu_populator;

    std::vector<std::string> directories;
    auto add_directory = [&directories](const gchar *path) {
        if (path && *path &&
            std::find(directories.begin(), directories.end(), path) ==
                directories.end())
            directories.emplace_back(path);
    };
    if (const gchar *root = g_getenv("TERMINAL9_RESOURCE_ROOT")) {
        g_autofree gchar *path = g_build_filename(root, "plugins", nullptr);
        add_directory(path);
    }
    if (const gchar *root = g_getenv("TERMINAL9_SOURCE_ROOT")) {
        g_autofree gchar *path = g_build_filename(root, "plugins", nullptr);
        add_directory(path);
    }
    add_directory(g_getenv("TERMINAL9_PLUGIN_DIR"));
    add_directory(g_getenv("TERMINAL9_NATIVE_PLUGIN_DIR"));
    g_autofree gchar *user_plugins = g_build_filename(
        g_get_user_config_dir(), "terminal9", "plugins", nullptr);
    add_directory(user_plugins);

    std::vector<std::string> files;
    for (const std::string &directory : directories) {
        GDir *dir = g_dir_open(directory.c_str(), 0, nullptr);
        if (!dir)
            continue;
        const gchar *entry = nullptr;
        while ((entry = g_dir_read_name(dir))) {
            if (!g_str_has_suffix(entry, ".so"))
                continue;
            g_autofree gchar *path = g_build_filename(
                directory.c_str(), entry, nullptr);
            struct stat st {};
            if (lstat(path, &st) == 0 && S_ISREG(st.st_mode))
                files.emplace_back(path);
        }
        g_dir_close(dir);
    }
    std::sort(files.begin(), files.end());

    for (const std::string &path : files) {
        GModule *module = g_module_open(path.c_str(),
            static_cast<GModuleFlags>(G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL));
        if (!module) {
            gui_log("native plugin load failed path=%s error=%s",
                    path.c_str(), g_module_error());
            continue;
        }
        gpointer symbol = nullptr;
        if (!g_module_symbol(module, TERMINAL9_NATIVE_PLUGIN_ENTRY, &symbol) ||
            !symbol) {
            gui_log("native plugin missing %s path=%s",
                    TERMINAL9_NATIVE_PLUGIN_ENTRY, path.c_str());
            g_module_close(module);
            continue;
        }
        auto init = reinterpret_cast<Terminal9NativePluginInitV1>(symbol);
        const Terminal9NativePluginV1 *plugin = init(&g_native_host);
        const gsize required_size =
            G_STRUCT_OFFSET(Terminal9NativePluginV1, destroy_window_widget) +
            sizeof(plugin->destroy_window_widget);
        if (!plugin || plugin->abi_version !=
                TERMINAL9_NATIVE_PLUGIN_ABI_VERSION ||
            plugin->struct_size < required_size ||
            !native_plugin_id_is_valid(plugin->id) ||
            !plugin->name || !plugin->create_window_widget) {
            gui_log("native plugin rejected (ABI/descriptor invalid) path=%s",
                    path.c_str());
            g_module_close(module);
            continue;
        }
        auto duplicate = std::find_if(g_native_plugins.begin(),
            g_native_plugins.end(), [plugin](const LoadedNativePlugin &loaded) {
                return g_strcmp0(loaded.plugin->id, plugin->id) == 0;
            });
        if (duplicate != g_native_plugins.end()) {
            gui_log("native plugin duplicate id=%s ignored path=%s",
                    plugin->id, path.c_str());
            g_module_close(module);
            continue;
        }
        g_native_plugins.push_back({module, plugin, path});
        gui_log("native plugin loaded id=%s name=%s path=%s",
                plugin->id, plugin->name, path.c_str());
    }
}

static const LoadedNativePlugin *find_native_plugin(const gchar *id)
{
    for (const LoadedNativePlugin &loaded : g_native_plugins)
        if (g_strcmp0(loaded.plugin->id, id) == 0)
            return &loaded;
    return nullptr;
}

// ----------------------------------------------------------- appearance

static gchar *appearance_path(const char *name)
{
    return g_build_filename(g_get_user_config_dir(), "terminal9", name, nullptr);
}

static gchar *read_appearance(const char *name)
{
    g_autofree gchar *path = appearance_path(name);
    gchar *value = nullptr;
    g_file_get_contents(path, &value, nullptr, nullptr);
    return value;
}

static void load_appearance()
{
    auto load_color = [](const char *name, GdkRGBA &color) {
        g_autofree gchar *value = read_appearance(name);
        GdkRGBA parsed;
        if (value && gdk_rgba_parse(&parsed, value))
            color = parsed;
    };
    load_color("text-color", g_fg);
    load_color("background-color", g_bg);
    g_bgimg = read_appearance("background-picture");
    if (g_bgimg && !*g_bgimg)
        g_clear_pointer(&g_bgimg, g_free);
}

// Separate files let independent windows change different settings safely.
static void save_appearance(const char *name, const char *value)
{
    g_autofree gchar *path = appearance_path(name);
    g_autofree gchar *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) < 0) {
        g_warning("terminal9: cannot create %s: %s", dir, g_strerror(errno));
        return;
    }
    g_autoptr(GError) error = nullptr;
    if (!g_file_set_contents_full(path, value, -1, GFileSetContentsFlags(
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE), 0600, &error))
        g_warning("terminal9: cannot save %s: %s", name, error->message);
}

static void apply_appearance_to(GtkWidget *leaf)
{
    GtkWidget *term = leaf_term(leaf);
    if (!term)
        return;
    VteTerminal *vte = VTE_TERMINAL(term);
    GtkWidget *da = GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "bgda"));

    if (g_bgimg && *g_bgimg && da) {
        GError *err = nullptr;
        GdkPixbuf *pb = gdk_pixbuf_new_from_file(g_bgimg, &err);
        if (pb) {
            cairo_surface_t *s = gdk_cairo_surface_create_from_pixbuf(pb, 1, nullptr);
            g_object_unref(pb);
            g_object_set_data_full(G_OBJECT(da), "img", s,
                                   (GDestroyNotify)cairo_surface_destroy);
            GdkRGBA tbg = g_bg;
            tbg.alpha = 0.0;                       // let the picture show through
            vte_terminal_set_colors(vte, &g_fg, &tbg, nullptr, 0);
            vte_terminal_set_clear_background(vte, FALSE);
            gtk_widget_queue_draw(da);
            return;
        }
        g_warning("terminal9: cannot load background image '%s': %s",
                  g_bgimg, err ? err->message : "unknown error");
        if (err)
            g_error_free(err);
    }
    if (da) {
        g_object_set_data(G_OBJECT(da), "img", nullptr);
        gtk_widget_queue_draw(da);
    }
    vte_terminal_set_clear_background(vte, TRUE);
    vte_terminal_set_colors(vte, &g_fg, &g_bg, nullptr, 0);
}

static void apply_appearance_all()
{
    if (!app.notebook)
        return;
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);
    gint n = gtk_notebook_get_n_pages(nb);
    for (gint i = 0; i < n; i++) {
        GList *l = page_leaves(gtk_notebook_get_nth_page(nb, i));
        for (GList *p = l; p; p = p->next)
            apply_appearance_to(GTK_WIDGET(p->data));
        g_list_free(l);
    }
}

// ------------------------------------------------------------ prefs win

static GtkWidget *prefs_win = nullptr;

static void set_background_picture(GtkWidget *clear, gchar *path)
{
    g_free(g_bgimg);
    g_bgimg = path;
    auto *name = GTK_LABEL(g_object_get_data(G_OBJECT(clear), "picture-name"));
    g_autofree gchar *base = path ? g_path_get_basename(path) : nullptr;
    gtk_label_set_text(name, base ? base : "None");
    gtk_widget_set_visible(clear, path != nullptr);
    save_appearance("background-picture", path ? path : "");
    apply_appearance_all();
}

static void show_prefs()
{
    if (prefs_win) {
        gtk_window_present(GTK_WINDOW(prefs_win));
        return;
    }

    prefs_win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(prefs_win), "terminal9 Preferences");
    gtk_window_set_transient_for(GTK_WINDOW(prefs_win), GTK_WINDOW(app.window));
    gtk_window_set_default_size(GTK_WINDOW(prefs_win), 420, -1);
    gtk_container_set_border_width(GTK_CONTAINER(prefs_win), 12);
    g_signal_connect(prefs_win, "delete-event",
                     G_CALLBACK(+[](GtkWidget *w, GdkEvent *, gpointer) -> gboolean {
                         gtk_widget_hide(w);
                         return TRUE;
                     }), nullptr);
    g_signal_connect(prefs_win, "destroy",
                     G_CALLBACK(+[](GtkWidget *, gpointer) {
                         prefs_win = nullptr;
                     }), nullptr);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_container_add(GTK_CONTAINER(prefs_win), grid);

    // text color
    GtkWidget *l1 = gtk_label_new("Text color");
    gtk_widget_set_halign(l1, GTK_ALIGN_START);
    GtkWidget *fgb = gtk_color_button_new_with_rgba(&g_fg);
    gtk_widget_set_hexpand(fgb, TRUE);
    gtk_grid_attach(GTK_GRID(grid), l1,  0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), fgb, 1, 0, 2, 1);
    g_signal_connect(fgb, "color-set",
                     G_CALLBACK(+[](GtkColorButton *b, gpointer) {
                         gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(b), &g_fg);
                         g_autofree gchar *value = gdk_rgba_to_string(&g_fg);
                         save_appearance("text-color", value);
                         apply_appearance_all();
                     }), nullptr);

    // background color (alpha allowed for translucency)
    GtkWidget *l2 = gtk_label_new("Background color");
    gtk_widget_set_halign(l2, GTK_ALIGN_START);
    GtkWidget *bgb = gtk_color_button_new_with_rgba(&g_bg);
    gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(bgb), TRUE);
    gtk_grid_attach(GTK_GRID(grid), l2,  0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), bgb, 1, 1, 2, 1);
    g_signal_connect(bgb, "color-set",
                     G_CALLBACK(+[](GtkColorButton *b, gpointer) {
                         gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(b), &g_bg);
                         g_autofree gchar *value = gdk_rgba_to_string(&g_bg);
                         save_appearance("background-color", value);
                         apply_appearance_all();
                     }), nullptr);

    // background picture: "Choose picture..." opens a dialog with a
    // dedicated "No picture" button; current filename shown beside it
    GtkWidget *l3 = gtk_label_new("Background picture");
    gtk_widget_set_halign(l3, GTK_ALIGN_START);
    GtkWidget *picbtn = gtk_button_new_with_label("Choose picture…");
    GtkWidget *pname = gtk_label_new("None");
    gtk_label_set_ellipsize(GTK_LABEL(pname), PANGO_ELLIPSIZE_START);
    gtk_widget_set_halign(pname, GTK_ALIGN_START);
    gtk_widget_set_hexpand(pname, TRUE);
    if (g_bgimg) {
        g_autofree gchar *base = g_path_get_basename(g_bgimg);
        gtk_label_set_text(GTK_LABEL(pname), base);
    }
    gtk_grid_attach(GTK_GRID(grid), l3,     0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), picbtn, 1, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), pname,  2, 2, 1, 1);
    GtkWidget *clear = gtk_button_new_with_label("No picture");
    gtk_grid_attach(GTK_GRID(grid), clear, 1, 3, 1, 1);
    gtk_widget_set_no_show_all(clear, TRUE);
    gtk_widget_set_visible(clear, g_bgimg != nullptr);
    g_object_set_data(G_OBJECT(clear), "picture-name", pname);
    g_signal_connect(clear, "clicked", G_CALLBACK(+[](GtkWidget *btn, gpointer) {
        set_background_picture(btn, nullptr);
    }), nullptr);

    enum { RESP_NO_PIC = 1 };
    g_signal_connect(picbtn, "clicked",
                     G_CALLBACK(+[](GtkButton *, gpointer clear_button) {
                         GtkWidget *d = gtk_file_chooser_dialog_new(
                             "Background picture",
                             prefs_win ? GTK_WINDOW(prefs_win) : nullptr,
                             GTK_FILE_CHOOSER_ACTION_OPEN,
                             "_No picture", RESP_NO_PIC,
                             "_Cancel",     GTK_RESPONSE_CANCEL,
                             "_Open",       GTK_RESPONSE_ACCEPT,
                             nullptr);
                         GtkFileFilter *flt = gtk_file_filter_new();
                         gtk_file_filter_add_mime_type(flt, "image/*");
                         gtk_file_filter_set_name(flt, "Images");
                         gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), flt);
                         if (g_bgimg)
                             gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(d), g_bgimg);
                         g_signal_connect(d, "response",
                             G_CALLBACK(+[](GtkDialog *dlg, gint resp, gpointer clear) {
                                 if (resp == GTK_RESPONSE_ACCEPT)
                                     set_background_picture(GTK_WIDGET(clear),
                                         gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg)));
                                 else if (resp == RESP_NO_PIC)
                                     set_background_picture(GTK_WIDGET(clear), nullptr);
                                 gtk_widget_destroy(GTK_WIDGET(dlg));
                             }), clear_button);
                         gtk_widget_show_all(d);
                     }), clear);

    gtk_widget_show_all(prefs_win);
}

// replace CHILD inside its parent container with REPL, preserving position
// (ref the child while it's unparented - gtk_container_remove would destroy it)
// returns FALSE (leaving the tree untouched) if the swap isn't possible
static gboolean replace_child(GtkWidget *parent, GtkWidget *child, GtkWidget *repl)
{
    if (!parent || !GTK_IS_CONTAINER(parent) ||
        !child  || !GTK_IS_WIDGET(child)     ||
        !repl   || !GTK_IS_WIDGET(repl)) {
        g_warning("terminal9: split failed - invalid widget tree (parent=%p child=%p repl=%p)",
                  (void *)parent, (void *)child, (void *)repl);
        return FALSE;
    }
    if (gtk_widget_get_parent(child) != parent) {
        g_warning("terminal9: split failed - pane is not a child of its container");
        return FALSE;
    }

    g_object_ref(child);
    g_object_ref(repl);
    if (GTK_IS_PANED(parent)) {
        gboolean first = gtk_paned_get_child1(GTK_PANED(parent)) == child;
        gtk_container_remove(GTK_CONTAINER(parent), child);
        if (first) gtk_paned_pack1(GTK_PANED(parent), repl, TRUE, TRUE);
        else       gtk_paned_pack2(GTK_PANED(parent), repl, TRUE, TRUE);
    } else if (GTK_IS_BOX(parent)) {
        gtk_container_remove(GTK_CONTAINER(parent), child);
        gtk_box_pack_start(GTK_BOX(parent), repl, TRUE, TRUE, 0);
    } else {
        g_object_unref(child);
        g_object_unref(repl);
        g_warning("terminal9: split failed - unsupported parent type %s",
                  G_OBJECT_TYPE_NAME(parent));
        return FALSE;
    }
    g_object_unref(child);
    g_object_unref(repl);
    gtk_widget_show_all(repl);
    return TRUE;
}

static bool pane_confirm(GtkWidget *leaf, const char *question, const char *detail)
{
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(leaf)),
        GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT), GTK_MESSAGE_WARNING,
        GTK_BUTTONS_NONE, "%s", question);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s", detail);
    gtk_dialog_add_buttons(GTK_DIALOG(dlg), "_Cancel", GTK_RESPONSE_CANCEL, "_Continue", GTK_RESPONSE_OK, nullptr);
    gtk_window_set_title(GTK_WINDOW(dlg), question);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_CANCEL);
    g_object_ref_sink(dlg);
    gui_log("pane_confirm asking: %s", question);
    int result = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg); g_object_unref(dlg);
    gui_log("pane_confirm result=%d leaf_realized=%d", result, (int)gtk_widget_get_realized(leaf));
    return result == GTK_RESPONSE_OK && gtk_widget_get_realized(leaf);
}

// Workspace dirs currently bind-mounted by live sandbox panes across every
// tab. Pickers must not offer these: deleting one would empty a running
// sandbox's /work, and opening one twice would double-bind the same host dir.
static GPtrArray *live_sandbox_dirs(void)
{
    GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);
    for (gint i = 0; i < gtk_notebook_get_n_pages(nb); ++i) {
        GList *l = page_leaves(gtk_notebook_get_nth_page(nb, i));
        for (GList *it = l; it; it = it->next) {
            const char *d = static_cast<const char *>(
                g_object_get_data(G_OBJECT(it->data), "sandbox-dir"));
            if (d)
                g_ptr_array_add(dirs, g_strdup(d));
        }
        g_list_free(l);
    }
    return dirs;
}

// Populate a GtkComboBoxText with saved sandboxes ("name — created") and
// return a parallel GPtrArray of workspace dirs. `exclude` lists workspace
// paths to skip (live panes — see live_sandbox_dirs).
static GPtrArray *saved_sandbox_list(GtkWidget *combo, GPtrArray *exclude)
{
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *root = sandbox_root();
    if (GDir *d = g_dir_open(root, 0, nullptr)) {
        const gchar *n;
        while ((n = g_dir_read_name(d))) {
            g_autofree gchar *cdir = g_build_filename(root, n, nullptr);
            if (exclude) {
                gboolean skip = FALSE;
                for (guint i = 0; i < exclude->len; ++i)
                    if (g_strcmp0(cdir, static_cast<const char *>(
                            g_ptr_array_index(exclude, i))) == 0) {
                        skip = TRUE;
                        break;
                    }
                if (skip)
                    continue;
            }
            g_autofree gchar *conf = sandbox_conf_path(cdir);
            if (!g_file_test(conf, G_FILE_TEST_IS_REGULAR))
                continue;
            g_autofree gchar *saved = sandbox_conf_get(cdir, "saved");
            if (g_strcmp0(saved, "1") != 0)
                continue;
            g_autofree gchar *created = sandbox_conf_get(cdir, "created");
            g_autofree gchar *label = g_strdup_printf("%s — %s",
                                                      n, created ? created : "?");
            gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), label);
            g_ptr_array_add(paths, g_strdup(cdir));
        }
        g_dir_close(d);
    }
    return paths;
}

static GPtrArray *live_vm_dirs(void)
{
    GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);
    for (gint i = 0; i < gtk_notebook_get_n_pages(nb); ++i) {
        GList *leaves = page_leaves(gtk_notebook_get_nth_page(nb, i));
        for (GList *it = leaves; it; it = it->next) {
            if (!pane_is_vm(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(it->data), "pane-mode"))))
                continue;
            const char *dir = static_cast<const char *>(
                g_object_get_data(G_OBJECT(it->data), "vm-dir"));
            if (dir)
                g_ptr_array_add(dirs, g_strdup(dir));
        }
        g_list_free(leaves);
    }
    return dirs;
}

static GPtrArray *saved_vm_list(GtkWidget *combo, GPtrArray *exclude)
{
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *root = vm_root();
    if (GDir *d = g_dir_open(root, 0, nullptr)) {
        const gchar *name;
        while ((name = g_dir_read_name(d))) {
            g_autofree gchar *dir = g_build_filename(root, name, nullptr);
            gboolean skip = FALSE;
            for (guint i = 0; exclude && i < exclude->len; ++i)
                if (g_strcmp0(dir, static_cast<const char *>(
                        g_ptr_array_index(exclude, i))) == 0) {
                    skip = TRUE;
                    break;
                }
            if (skip)
                continue;
            g_autofree gchar *conf = sandbox_conf_path(dir);
            g_autofree gchar *saved = sandbox_conf_get(dir, "saved");
            g_autofree gchar *encrypted = g_build_filename(
                dir, "terminal9-vm-encrypted.qcow2", nullptr);
            g_autofree gchar *legacy = g_build_filename(
                dir, "terminal9-vm.qcow2", nullptr);
            if (!g_file_test(conf, G_FILE_TEST_IS_REGULAR) ||
                g_strcmp0(saved, "1") != 0 ||
                (!g_file_test(encrypted, G_FILE_TEST_IS_REGULAR) &&
                 !g_file_test(legacy, G_FILE_TEST_IS_REGULAR)))
                continue;
            g_autofree gchar *created = sandbox_conf_get(dir, "created");
            g_autofree gchar *suspended_marker = g_build_filename(
                dir, ".terminal9-vm-suspended", nullptr);
            g_autofree gchar *guest = sandbox_conf_get(dir, "guest");
            g_autofree gchar *label = g_strdup_printf("%s%s — %s%s",
                g_strcmp0(guest, "kodachi") == 0 ? "[Kodachi] " : "", name, created ? created : "?",
                g_file_test(suspended_marker, G_FILE_TEST_IS_REGULAR)
                    ? " (paused)" : "");
            if (!g_file_test(encrypted, G_FILE_TEST_IS_REGULAR)) {
                gchar *legacy_label = g_strconcat(label, " (unencrypted legacy)", nullptr);
                gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), legacy_label);
                g_free(legacy_label);
            } else {
                gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(combo), label);
            }
            g_ptr_array_add(paths, g_strdup(dir));
        }
        g_dir_close(d);
    }
    return paths;
}

static GtkWidget *workspace_status(GtkWidget *leaf, const char *text)
{
    GtkWidget *label = add_blinking_status(leaf_term(leaf), text);
    g_object_set_data(G_OBJECT(leaf), "workspace-status", label);
    g_signal_connect_object(label, "destroy", G_CALLBACK(+[](GtkWidget *, GtkWidget *pane) {
        g_object_set_data(G_OBJECT(pane), "workspace-status", nullptr);
    }), leaf, G_CONNECT_DEFAULT);
    return label;
}

static const char *save_workspace_named(GtkWidget *leaf)
{
    int mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(leaf), "pane-mode"));
    bool vm = pane_is_vm(mode);
    if (mode != PANE_SANDBOX && !vm)
        return "Save this from a sandbox or VM pane";
    const char *dir_key = vm ? "vm-dir" : "sandbox-dir";
    const char *kept_key = vm ? "vm-kept" : "sandbox-kept";
    const char *dir = static_cast<const char *>(
        g_object_get_data(G_OBJECT(leaf), dir_key));
    if (!dir)
        return "This pane has no workspace to save";
    GtkWidget *dlg = gtk_dialog_new_with_buttons(vm ? "Save VM disk" : "Save sandbox",
        GTK_WINDOW(gtk_widget_get_toplevel(leaf)),
        GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_OK, nullptr);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_container_set_border_width(GTK_CONTAINER(content), 12);
    GtkWidget *lbl = gtk_label_new(vm ? "Save this VM disk as:" : "Save this sandbox as:");
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(content), lbl, FALSE, FALSE, 4);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), g_path_get_basename(dir));
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_box_pack_start(GTK_BOX(content), entry, FALSE, FALSE, 0);
    gtk_widget_show_all(dlg);
    gint res = gtk_dialog_run(GTK_DIALOG(dlg));
    g_autofree gchar *raw = res == GTK_RESPONSE_OK
        ? g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(entry)))) : nullptr;
    gtk_widget_destroy(dlg);
    auto valid = [](const gchar *s) {
        if (!s || !*s || strlen(s) > 64 ||
            g_strcmp0(s, ".") == 0 || g_strcmp0(s, "..") == 0)
            return false;
        for (const gchar *p = s; *p; ++p)
            if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_' && *p != '-')
                return false;
        return true;
    };
    if (!raw || !valid(raw))
        return "Save canceled";
    g_autofree gchar *root = vm ? vm_root() : sandbox_root();
    g_autofree gchar *target = g_build_filename(root, raw, nullptr);
    if (g_strcmp0(dir, target) == 0) {
        // Saving under the workspace's existing name (the dialog default):
        // there is nothing to move. rm -rf + mv here would delete the live
        // bind-mounted workspace and then fail — mark it saved instead.
        sandbox_conf_set(target, "name", raw);
        sandbox_conf_set(target, "saved", "1");
        g_object_set_data(G_OBJECT(leaf), kept_key, GINT_TO_POINTER(1));
        static char same[512];
        g_snprintf(same, sizeof same, "%s saved as '%s'", vm ? "VM" : "Sandbox", raw);
        return same;
    }
    GPtrArray *live = vm ? live_vm_dirs() : live_sandbox_dirs();
    bool target_in_use = false;
    for (guint i = 0; i < live->len; ++i)
        if (g_strcmp0(target, static_cast<const char *>(
                g_ptr_array_index(live, i))) == 0) {
            target_in_use = true;
            break;
        }
    g_ptr_array_unref(live);
    if (target_in_use)
        return "Cannot replace a saved workspace that is open in another pane";
    if (g_file_test(target, G_FILE_TEST_EXISTS) &&
        !pane_confirm(leaf, vm ? "Replace saved VM?" : "Replace saved sandbox?",
            vm ? "A saved VM disk with this name already exists; its workspace will be deleted."
               : "A saved sandbox with this name already exists; its workspace will be deleted."))
        return "Canceled";
    // Both paths are in the same workspace root. Keep recursive deletion
    // off the GTK thread so a large overwrite cannot freeze the indicator.
    g_autofree gchar *staging = nullptr;
    g_autofree gchar *retired = nullptr;
    if (g_file_test(target, G_FILE_TEST_EXISTS)) {
        // Keep the old config out of pickers and use a name users cannot enter.
        staging = g_build_filename(root, ".replaced~XXXXXX", nullptr);
        if (!g_mkdtemp_full(staging, 0700))
            return "Could not prepare workspace replacement";
        retired = g_build_filename(staging, "previous", nullptr);
        if (rename(target, retired) != 0) {
            rmdir(staging);
            return "Could not replace saved workspace";
        }
    }
    if (rename(dir, target) != 0) {
        gui_log("workspace rename failed: %s", g_strerror(errno));
        if (retired && rename(retired, target) != 0) {
            gui_log("Previous workspace retained at %s", retired);
            return "Save failed. Previous workspace retained under .replaced~*";
        }
        if (staging)
            rmdir(staging);
        return "Could not save workspace";
    }
    if (retired) {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GSubprocess) cleanup = g_subprocess_new(
            G_SUBPROCESS_FLAGS_NONE, &error, "/bin/rm", "-rf", "--", staging, nullptr);
        if (!cleanup)
            gui_log("Could not remove replaced workspace %s: %s", retired, error->message);
    }
    sandbox_conf_set(target, "name", raw);
    sandbox_conf_set(target, "saved", "1");
    gui_log("sandbox saved: %s -> %s", dir, target);
    g_object_set_data_full(G_OBJECT(leaf), dir_key, g_strdup(target), g_free);
    g_object_set_data(G_OBJECT(leaf), kept_key, GINT_TO_POINTER(1));
    g_autofree gchar *base2 = g_strdup_printf("terminal9 · %s · %s",
                                              vm ? "VM" : "sandbox", target);
    g_object_set_data_full(G_OBJECT(leaf), "title-base", g_strdup(base2), g_free);
    refresh_leaf_title(leaf);
    static char msg[512];
    g_snprintf(msg, sizeof msg, "%s saved as '%s'", vm ? "VM" : "Sandbox", raw);
    return msg;
}

static const char *pane_action(GtkWidget *leaf, char op)
{
    if (GtkWidget *vm = vm_parent(leaf)) {
        if (!g_object_get_data(G_OBJECT(vm), "host-visible"))
            return "Host pane is waiting for the VM";
        leaf = vm;
    }
    // Menu actions may remove the last container reference during replacement.
    g_autoptr(GtkWidget) held_leaf = GTK_WIDGET(g_object_ref(leaf));
    GtkWidget *term = leaf_term(leaf);
    int mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(leaf), "pane-mode"));
    bool privacy = g_object_get_data(G_OBJECT(leaf), "private");
    gui_log("pane_action op=%c leaf=%p mode=%d privacy=%d term=%p",
            op, (void*)leaf, mode, (int)privacy, (void*)term);
    if (op == 'H' && mode == PANE_VM_GUI && parked_shell(leaf)) {
        GtkWidget *shell = parked_shell(leaf);
        const char *marker = static_cast<const char *>(g_object_get_data(G_OBJECT(shell), "vm-marker"));
        if (!marker || !g_file_set_contents(marker, "", 0, nullptr))
            return "Host unavailable";
        if (auto *loading = GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "loading")))
            gtk_widget_destroy(loading);
        gui_log("VM loading indicator cleared at host prompt");
        GtkWidget *body = GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "body"));
        GtkWidget *header = GTK_WIDGET(g_object_get_data(G_OBJECT(shell), "header"));
        for (auto *widget : {body, header}) {
            gtk_widget_set_no_show_all(widget, TRUE);
            gtk_widget_hide(widget);
        }
        gtk_widget_set_no_show_all(shell, FALSE);
        gtk_widget_show_all(shell);
        g_object_set_data(G_OBJECT(leaf), "host-visible", GINT_TO_POINTER(1));
        if (privacy || g_object_get_data(G_OBJECT(shell), "private"))
            apply_private(leaf, true);
        gtk_widget_grab_focus(leaf_term(shell));
        gui_log("VM ready; showing original protected host shell");
        return marker;
    }
    if (op == '?') return privacy ? "Private output: on" : "Private output: off";
    if (op == 'C') {
        clear_keyboard_selection(term, sel_for(leaf));
        reset_terminal(term, FALSE, TRUE);
        return "Screen and scrollback cleared";
    }
    if (op == 'P' || op == 'p') {
        bool on = op == 'P';
        if (on && !privacy) {
            auto *adj = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term));
            if (gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj) >
                gtk_adjustment_get_page_size(adj)+0.5 &&
                !pane_confirm(leaf, "Enable private output?",
                    "Existing off-screen scrollback will be discarded. The visible screen stays.")) return "Canceled";
        }
        if (!on && privacy &&
            !pane_confirm(leaf, "Disable private output?",
                "New output will be kept in scrollback and can be scrolled back to."))
            return "Canceled";
        apply_private(leaf, on);
        if (g_object_get_data(G_OBJECT(leaf), "host-visible"))
            apply_private(parked_shell(leaf), on);
        return on ? "Private output: on" : "Private output: off";
    }
    if (op == 'N' && mode == PANE_REGULAR &&
        pane_confirm(leaf, "Move this pane to a private network namespace?",
            "The pane's shell is replaced. It receives its own network namespace: "
            "localhost becomes pane-local and network destinations need approval.")) {
        GtkWidget *next = make_leaf(PANE_NETNS);
        if (!replace_child(gtk_widget_get_parent(leaf), leaf, next)) {
            gtk_widget_destroy(next);
            return "Could not replace pane";
        }
        // Mark before destroy: the child's exit must not run close_leaf,
        // which would tear down the whole tab/window on a mode switch.
        g_object_set_data(G_OBJECT(leaf), "closing", GINT_TO_POINTER(1));
        gtk_widget_destroy(leaf);
        gtk_widget_grab_focus(leaf_term(next));
        return "Private network namespace started";
    }
    if (op == 'n') {
        if (mode != PANE_NETNS) return "This pane is not in a network namespace";
        if (!pane_confirm(leaf, "Return this pane to the host network?",
            "The pane's shell is replaced with a regular pane on the host network. "
            "localhost is the host loopback again; outbound destinations still need approval."))
            return "Canceled";
        GtkWidget *next = make_leaf(PANE_REGULAR);
        if (!replace_child(gtk_widget_get_parent(leaf), leaf, next)) {
            gtk_widget_destroy(next);
            return "Could not replace pane";
        }
        // Mark before destroy: the child's exit must not run close_leaf,
        // which would tear down the whole tab/window on a mode switch.
        g_object_set_data(G_OBJECT(leaf), "closing", GINT_TO_POINTER(1));
        gtk_widget_destroy(leaf);
        gtk_widget_grab_focus(leaf_term(next));
        return "Host network pane started";
    }
    if (op == 'S' && mode != PANE_SANDBOX) {
        if (pane_is_vm(mode)) {
            const char *vdir = static_cast<const char *>(
                g_object_get_data(G_OBJECT(leaf), "vm-dir"));
            if (vdir && !g_object_get_data(G_OBJECT(leaf), "vm-kept") &&
                !pane_confirm(leaf, "Replace this unsaved VM?",
                    "Its qcow2 disk will be deleted. Run 9save first to keep it."))
                return "Canceled";
        }
        if (!pane_confirm(leaf, "Replace this pane with a sandbox?",
            "Your host shell stays open in the background. "
            "The sandbox starts offline with a workspace shown in the pane header; run 9save to keep it "
            "and 9open to reopen a saved sandbox. Typing exit returns this pane to a regular shell; "
            "an unsaved workspace is discarded."))
            return "Canceled";
        if (const char *error = verify_session_password(leaf, "9sandbox"))
            return error;
        gui_log("sandbox swap: creating sandbox leaf");
        GtkWidget *next = make_leaf(PANE_SANDBOX);
        gui_log("sandbox swap: new leaf=%p parent=%p", (void*)next, (void*)gtk_widget_get_parent(leaf));
        if (!enter_workspace(leaf, next)) {
            gtk_widget_destroy(next);
            return "Could not replace pane";
        }
        return "Sandbox started";
    }
    const bool kodachi = op == 'K' || op == 'J';
    if (kodachi)
        op = op == 'K' ? 'M' : 'G';
    if ((op == 'M' || op == 'G' || op == 'Q' || op == 'X') &&
        mode == PANE_SANDBOX)
        return "Start and manage VMs from a regular Terminal9 pane, not inside 9sandbox";
    if ((op == 'M' || op == 'G' || op == 'Q' || op == 'X') &&
        g_strcmp0(g_getenv("TERMINAL9_RAM_SESSION"), "1") == 0)
        return "Start and manage VMs from regular Terminal9, not inside 9ram";
    if ((op == 'M' || op == 'G') && pane_is_vm(mode))
        return "This pane is already running a VM";
    if ((op == 'M' || op == 'G') && !pane_is_vm(mode)) {
        const bool gui = op == 'G';
        if (!pane_confirm(leaf, "Replace this pane with a virtual machine?",
            kodachi
            ? "This starts Kodachi from your ISO with outbound "
              "networking and an encrypted workspace. Use 9save to keep changes or 9vmpause "
              "to suspend. Type exit or logout to shut down."
            : gui
            ? "The Debian VM "
              "uses a separate qcow2 disk, has outbound networking enabled, and opens a "
              "graphical display window; the serial console stays in this pane. "
              "Type exit in the guest to return to a regular shell."
            : "The headless Debian VM "
              "uses a separate qcow2 disk and has outbound networking enabled; no host folders "
              "or graphical display are shared. Type exit in the guest to return to a regular shell."))
            return "Canceled";
        GtkWidget *next = make_leaf(gui ? PANE_VM_GUI : PANE_VM, nullptr, kodachi);
        if (!enter_workspace(leaf, next)) {
            gtk_widget_destroy(next);
            return "Could not replace pane";
        }
        return gui ? "Graphical VM starting" : "Headless VM starting";
    }
    if ((op == 'U' || op == 'V' || op == 'O' || op == 'Q') &&
        g_object_get_data(G_OBJECT(leaf), "workspace-status"))
        return "A workspace operation is already in progress";
    if (op == 'U') {
        if (!pane_is_vm(mode))
            return "Run 9vmpause inside a VM pane";
        const char *dir = static_cast<const char *>(
            g_object_get_data(G_OBJECT(leaf), "vm-dir"));
        if (!dir)
            return "This VM pane has no workspace";
        g_autofree gchar *saved = sandbox_conf_get(dir, "saved");
        if (g_strcmp0(saved, "1") != 0) {
            // Naming popup: a paused VM must be saved — otherwise its disk
            // would be discarded when the pane restores to a regular shell.
            g_autoptr(GtkWidget) naming = GTK_WIDGET(g_object_ref(workspace_status(leaf, "Pausing")));
            const char *res = save_workspace_named(leaf);
            gtk_widget_destroy(naming);
            if (!g_object_get_data(G_OBJECT(leaf), "vm-kept"))
                return res;
            dir = static_cast<const char *>(
                g_object_get_data(G_OBJECT(leaf), "vm-dir"));
            if (!dir)
                return "This VM pane has no workspace";
        }
        g_autofree gchar *request = g_build_filename(
            dir, ".terminal9-vmpause-request", nullptr);
        if (g_file_test(request, G_FILE_TEST_EXISTS))
            return "VM pause is already in progress";
        if (!g_file_set_contents(request, "pause\n", -1, nullptr))
            return "Could not request a VM pause";
        chmod(request, 0600);
        g_object_set_data(G_OBJECT(leaf), "vm-kept", GINT_TO_POINTER(1));
        // The command returns before QEMU finishes migration. The pane is
        // replaced on success, but a failed pause leaves it running.
        GtkWidget *pausing = workspace_status(leaf, "Pausing");
        auto *supervisor = GTK_WIDGET(g_object_get_data(G_OBJECT(leaf), "term"));
        g_signal_connect_object(supervisor, "termprop-changed::vte.ext.terminal9.pausefailed",
                                G_CALLBACK(gtk_widget_destroy), pausing, G_CONNECT_SWAPPED);
        gui_log("VM pause requested: %s", dir);
        return "Saving VM memory state; reopen it with 9vmopen";
    }
    if (op == 'V') {
        if (!pane_is_vm(mode) && mode != PANE_SANDBOX)
            return "Save this from a sandbox or VM pane";
        g_autoptr(GtkWidget) saving = GTK_WIDGET(g_object_ref(workspace_status(leaf, "Saving")));
        const char *reply = save_workspace_named(leaf);
        gtk_widget_destroy(saving);
        return reply;
    }
    if (op == 'O' || op == 'Q') {
        bool vm = op == 'Q' || pane_is_vm(mode);
        if (mode == PANE_SANDBOX) {
            const char *dir = static_cast<const char *>(
                g_object_get_data(G_OBJECT(leaf), "sandbox-dir"));
            if (dir && !g_object_get_data(G_OBJECT(leaf), "sandbox-kept") &&
                !pane_confirm(leaf, "Replace this unsaved sandbox?",
                    "Its workspace will be deleted. Run 9save first to keep it."))
                return "Canceled";
        } else if (pane_is_vm(mode)) {
            const char *dir = static_cast<const char *>(
                g_object_get_data(G_OBJECT(leaf), "vm-dir"));
            if (dir && !g_object_get_data(G_OBJECT(leaf), "vm-kept") &&
                !pane_confirm(leaf, "Replace this unsaved VM?",
                    "Its qcow2 disk will be deleted. Run 9save first to keep it."))
                return "Canceled";
        }
        g_autoptr(GtkWidget) combo = GTK_WIDGET(g_object_ref_sink(gtk_combo_box_text_new()));
        GPtrArray *live = vm ? live_vm_dirs() : live_sandbox_dirs();
        GPtrArray *paths = vm ? saved_vm_list(combo, live)
                              : saved_sandbox_list(combo, live);
        g_ptr_array_unref(live);
        if (paths->len == 0) {
            g_ptr_array_unref(paths);
            return vm ? "No saved VM disks" : "No saved sandboxes";
        }
        GtkWidget *dlg = gtk_dialog_new_with_buttons(vm ? "Open saved VM" : "Open sandbox",
            GTK_WINDOW(gtk_widget_get_toplevel(leaf)),
            GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
            "_Cancel", GTK_RESPONSE_CANCEL, "_Open", GTK_RESPONSE_OK, nullptr);
        gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
        GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
        gtk_container_set_border_width(GTK_CONTAINER(content), 12);
        GtkWidget *lbl = gtk_label_new(vm ? "Open a saved VM disk:" : "Open a saved sandbox:");
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(content), lbl, FALSE, FALSE, 4);
        gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
        gtk_box_pack_start(GTK_BOX(content), combo, FALSE, FALSE, 0);
        GtkWidget *opening = workspace_status(leaf, "Opening");
        g_signal_connect_object(dlg, "destroy", G_CALLBACK(gtk_widget_destroy), opening, G_CONNECT_SWAPPED);
        gtk_widget_show_all(dlg);
        gint res = gtk_dialog_run(GTK_DIALOG(dlg));
        int idx = res == GTK_RESPONSE_OK ? gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) : -1;
        g_autofree gchar *chosen = idx >= 0
            ? g_strdup(static_cast<const char *>(g_ptr_array_index(paths, idx))) : nullptr;
        gtk_widget_destroy(dlg);
        g_ptr_array_unref(paths);
        if (!chosen)
            return "Open canceled";
        if (!vm) {
            if (const char *error = verify_session_password(leaf, "9sandbox"))
                return error;
        }
        g_autofree gchar *pname = sandbox_conf_get(chosen, "name");
        g_autofree gchar *vgui = vm ? sandbox_conf_get(chosen, "gui") : nullptr;
        GtkWidget *next = make_leaf(
            vm ? (g_strcmp0(vgui, "1") == 0 ? PANE_VM_GUI : PANE_VM)
               : PANE_SANDBOX,
            chosen);
        g_autofree gchar *priv = sandbox_conf_get(chosen, "private");
        if (g_strcmp0(priv, "on") == 0)
            apply_private(next, true);
        if (!enter_workspace(leaf, next)) {
            gtk_widget_destroy(next);
            return "Could not replace pane";
        }
        gui_log("%s opened: %s", vm ? "VM" : "sandbox", chosen);
        static char msg[512];
        g_snprintf(msg, sizeof msg, "%s '%s' opened", vm ? "VM" : "Sandbox",
                   pname ? pname : chosen);
        return msg;
    }
    if (op == 'D' || op == 'X') {
        bool vm = op == 'X' || pane_is_vm(mode);
        // Delete a saved sandbox workspace. Every live sandbox workspace —
        // in this pane and all others — is excluded: deleting a
        // bind-mounted directory would silently empty a running sandbox.
        g_autoptr(GtkWidget) combo = GTK_WIDGET(g_object_ref_sink(gtk_combo_box_text_new()));
        GPtrArray *live = vm ? live_vm_dirs() : live_sandbox_dirs();
        GPtrArray *paths = vm ? saved_vm_list(combo, live)
                              : saved_sandbox_list(combo, live);
        g_ptr_array_unref(live);
        if (paths->len == 0) {
            g_ptr_array_unref(paths);
            return vm ? "No saved VM disks" : "No saved sandboxes";
        }
        GtkWidget *dlg = gtk_dialog_new_with_buttons(vm ? "Delete saved VM" : "Delete saved sandbox",
            GTK_WINDOW(gtk_widget_get_toplevel(leaf)),
            GtkDialogFlags(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
            "_Cancel", GTK_RESPONSE_CANCEL, "_Delete", GTK_RESPONSE_OK, nullptr);
        gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_CANCEL);
        GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
        gtk_container_set_border_width(GTK_CONTAINER(content), 12);
        GtkWidget *lbl = gtk_label_new(vm ? "Permanently delete a saved VM disk:"
                                          : "Permanently delete a saved sandbox:");
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(content), lbl, FALSE, FALSE, 4);
        gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
        gtk_box_pack_start(GTK_BOX(content), combo, FALSE, FALSE, 0);
        gtk_widget_show_all(dlg);
        gint res = gtk_dialog_run(GTK_DIALOG(dlg));
        int idx = res == GTK_RESPONSE_OK ? gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) : -1;
        g_autofree gchar *chosen = idx >= 0
            ? g_strdup(static_cast<const char *>(g_ptr_array_index(paths, idx))) : nullptr;
        gtk_widget_destroy(dlg);
        g_ptr_array_unref(paths);
        if (!chosen)
            return "Delete canceled";
        g_autofree gchar *pname = sandbox_conf_get(chosen, "name");
        g_autofree gchar *detail = g_strdup_printf(
            "'%s' and everything in it will be permanently deleted.",
            pname ? pname : chosen);
        if (!pane_confirm(leaf, vm ? "Delete saved VM?" : "Delete saved sandbox?", detail))
            return "Delete canceled";
        gui_log("%s delete: rm -rf %s", vm ? "VM" : "sandbox", chosen);
        g_autofree gchar *cmd = g_strdup_printf("/bin/rm -rf -- %s", g_shell_quote(chosen));
        g_spawn_command_line_async(cmd, nullptr);
        static char msg[512];
        g_snprintf(msg, sizeof msg, "%s '%s' deleted", vm ? "VM" : "Sandbox",
                   pname ? pname : chosen);
        return msg;
    }
    return "No change";
}

struct PaneRequest { GWeakRef leaf; GSocketConnection *conn; GSocketService *service; guint timeout; };
static void start_pane_service(GtkWidget *leaf, const char *dir, const char *path)
{
    GSocketService *svc = g_socket_service_new();
    g_autoptr(GSocketAddress) addr = g_unix_socket_address_new(path);
    if (!g_socket_listener_add_address(G_SOCKET_LISTENER(svc), addr, G_SOCKET_TYPE_STREAM,
                                       G_SOCKET_PROTOCOL_DEFAULT, nullptr, nullptr, nullptr)) {
        g_object_unref(svc); rmdir(dir); return;
    }
    g_object_set_data_full(G_OBJECT(svc),"dir",g_strdup(dir),g_free);
    g_object_set_data_full(G_OBJECT(svc),"path",g_strdup(path),g_free);
    g_signal_connect(svc,"incoming",G_CALLBACK(+[](GSocketService *service, GSocketConnection *c,
                                                    GObject *, gpointer l)->gboolean {
        auto *req = new PaneRequest;
        g_weak_ref_init(&req->leaf,l);
        req->conn = G_SOCKET_CONNECTION(g_object_ref(c));
        req->service = G_SOCKET_SERVICE(g_object_ref(service));
        g_socket_service_stop(service); // one bounded request per pane
        g_autoptr(GCancellable) cancel = g_cancellable_new();
        req->timeout = g_timeout_add_full(G_PRIORITY_DEFAULT, 2000, +[](gpointer data)->gboolean {
            g_cancellable_cancel(G_CANCELLABLE(data));
            return G_SOURCE_CONTINUE;
        },g_object_ref(cancel),g_object_unref);
        auto *input = g_io_stream_get_input_stream(G_IO_STREAM(c));
        g_input_stream_read_bytes_async(input,1,G_PRIORITY_DEFAULT,cancel,
            +[](GObject *stream,GAsyncResult *result,gpointer data){
                auto *r=static_cast<PaneRequest*>(data);
                g_source_remove(r->timeout);
                g_autoptr(GBytes) b=g_input_stream_read_bytes_finish(G_INPUT_STREAM(stream),result,nullptr);
                g_autoptr(GtkWidget) leaf=GTK_WIDGET(g_weak_ref_get(&r->leaf));
                gui_log("pane-svc request leaf=%p realized=%d bytes=%zu op=%02x busy=%d",
                        (void*)leaf, leaf ? (int)gtk_widget_get_realized(leaf) : -1,
                        b ? g_bytes_get_size(b) : (gsize)0,
                        (b && g_bytes_get_size(b) == 1) ? *(static_cast<const char*>(g_bytes_get_data(b,nullptr))) : 0,
                        leaf ? (int)(g_object_get_data(G_OBJECT(leaf),"pane-busy") != nullptr) : -1);
                if (leaf && gtk_widget_get_realized(leaf) && b && g_bytes_get_size(b)==1 &&
                    !g_object_get_data(G_OBJECT(leaf),"pane-busy")) {
                    g_object_set_data(G_OBJECT(leaf),"pane-busy",GINT_TO_POINTER(1));
                    auto reply=pane_action(leaf,*static_cast<const char*>(g_bytes_get_data(b,nullptr)));
                    gui_log("pane-svc reply: %.60s", reply);
                    g_object_set_data(G_OBJECT(leaf),"pane-busy",nullptr);
                    g_socket_send(g_socket_connection_get_socket(r->conn),reply,strlen(reply),nullptr,nullptr);
                } else {
                    gui_log("pane-svc request DROPPED (leaf/realized/size/busy check failed)");
                }
                if (leaf && gtk_widget_get_realized(leaf)) g_socket_service_start(r->service);
                g_weak_ref_clear(&r->leaf); g_object_unref(r->conn); g_object_unref(r->service); delete r;
            },req);
        return TRUE;
    }),leaf);
    g_signal_connect(leaf,"destroy",G_CALLBACK(+[](GtkWidget *,gpointer data){
        auto *s=G_SOCKET_SERVICE(data);
        g_socket_service_stop(s); g_socket_listener_close(G_SOCKET_LISTENER(s));
        const char *path = static_cast<const char*>(g_object_get_data(G_OBJECT(s),"path"));
        g_autofree gchar *marker = g_strconcat(path, ".vm", nullptr);
        unlink(marker);
        unlink(path);
        rmdir(static_cast<const char*>(g_object_get_data(G_OBJECT(s),"dir")));
        g_object_unref(s);
    }),svc);
}

// split the focused leaf: HORIZONTAL = side by side, VERTICAL = stacked
static void split_leaf(GtkOrientation orient)
{
    GtkWidget *leaf = focused_leaf();
    if (!leaf) {
        GList *l = page_leaves(current_page());
        leaf = l ? GTK_WIDGET(l->data) : nullptr;
        g_list_free(l);
    }
    if (!leaf || !leaf_term(leaf)) {
        g_warning("terminal9: split failed - no active terminal pane");
        return;
    }

    GtkWidget *parent = gtk_widget_get_parent(leaf);
    if (!parent || !GTK_IS_CONTAINER(parent)) {
        g_warning("terminal9: split failed - pane has no valid container");
        return;
    }

    // keep the leaf alive across the whole operation
    g_object_ref(leaf);

    GtkWidget *newleaf = make_leaf();
    if (!newleaf || !leaf_term(newleaf)) {
        g_warning("terminal9: split failed - could not create terminal");
        g_object_unref(leaf);
        return;
    }

    GtkWidget *paned = gtk_paned_new(orient);
    gtk_paned_set_wide_handle(GTK_PANED(paned), FALSE);

    if (!replace_child(parent, leaf, paned)) {
        gtk_widget_destroy(newleaf);
        g_object_unref(leaf);
        return;
    }
    gtk_paned_pack1(GTK_PANED(paned), leaf, TRUE, TRUE);
    gtk_paned_pack2(GTK_PANED(paned), newleaf, TRUE, TRUE);
    gtk_widget_show_all(paned);

    gtk_widget_grab_focus(leaf_term(newleaf));
    g_object_unref(leaf);
}

// close a leaf; collapse its parent GtkPaned; close the tab if it was the
// page's last pane; destroy the window when the last tab goes away.
//
// Re-entrancy: destroying a leaf tears down its VTE, which can emit
// child-exited -> close_leaf() again on a half-destroyed tree. The "closing"
// tag on the leaf plus the notebook/window validity checks make re-entry a
// no-op.
static void close_leaf(GtkWidget *leaf)
{
    if (!leaf || !GTK_IS_WIDGET(leaf)) {
        g_warning("terminal9: close_leaf on stale leaf %p", (void*)leaf);
        gui_log("close_leaf stale leaf=%p", (void*)leaf);
        return;
    }
    if (g_object_get_data(G_OBJECT(leaf), "closing")) {
        gui_log("close_leaf leaf=%p already closing - ignored", (void*)leaf);
        return;                                   // already closing
    }
    g_object_set_data(G_OBJECT(leaf), "closing", GINT_TO_POINTER(1));

    if (!app.notebook || !GTK_IS_NOTEBOOK(app.notebook) ||
        !app.window   || !GTK_IS_WINDOW(app.window)) {
        g_warning("terminal9: close_leaf during window teardown - quitting");
        gui_log("close_leaf leaf=%p during window teardown -> gtk_main_quit", (void*)leaf);
        gtk_main_quit();
        return;
    }
    GtkNotebook *nb = GTK_NOTEBOOK(app.notebook);

    // climb until the parent is the notebook - that widget IS the page.
    // (get_ancestor(leaf, GTK_TYPE_BOX) wrongly returns the leaf itself,
    // since a leaf is a GtkBox)
    GtkWidget *page = leaf;
    while (page && gtk_widget_get_parent(page) != GTK_WIDGET(nb))
        page = gtk_widget_get_parent(page);
    GtkWidget *parent = gtk_widget_get_parent(leaf);
    gint page_num = page ? gtk_notebook_page_num(nb, page) : -1;

    if (debug_logging_enabled()) {
        g_print("terminal9: close leaf=%p parent=%s page_idx=%d n_pages=%d\n",
                (void*)leaf, parent ? G_OBJECT_TYPE_NAME(parent) : "none",
                page_num, gtk_notebook_get_n_pages(nb));
        fflush(stdout);
    }
    gui_log("close_leaf leaf=%p parent=%s page_idx=%d n_pages=%d",
            (void*)leaf, parent ? G_OBJECT_TYPE_NAME(parent) : "none",
            page_num, gtk_notebook_get_n_pages(nb));

    gtk_widget_destroy(leaf);

    if (parent && GTK_IS_PANED(parent)) {
        // one child remains in parent - hoist it into parent's slot
        GtkWidget *other = gtk_paned_get_child1(GTK_PANED(parent));
        if (!other)
            other = gtk_paned_get_child2(GTK_PANED(parent));
        GtkWidget *gp = gtk_widget_get_parent(parent);
        if (other && gp && GTK_IS_CONTAINER(gp)) {
            // ref the paned: replace_child() removes it from gp, and that
            // final unref would destroy it before our gtk_widget_destroy()
            g_object_ref(other);
            g_object_ref(parent);
            gtk_container_remove(GTK_CONTAINER(parent), other);
            if (!replace_child(gp, parent, other)) {
                gtk_container_add(GTK_CONTAINER(parent), other);
                g_object_unref(other);
                g_object_unref(parent);
                return;
            }
            g_object_unref(other);
            gtk_widget_destroy(parent);
            g_object_unref(parent);
        } else {
            g_warning("terminal9: pane collapse failed - leaving empty paned");
            gtk_widget_destroy(parent);
        }
    } else if (page_num >= 0) {
        // leaf was the page's only terminal -> close just this tab
        gtk_notebook_remove_page(nb, page_num);
        if (gtk_notebook_get_n_pages(nb) == 0) {
            gui_log("close_leaf: last tab gone -> destroying window");
            gtk_widget_destroy(app.window);   // last tab gone -> close window
            app.window = nullptr;
            app.notebook = nullptr;
            return;
        }
    } else {
        g_warning("terminal9: leaf %p not inside a notebook page - ignoring",
                  (void*)leaf);
        return;
    }

    // move focus to some remaining terminal
    GList *l = page_leaves(current_page());
    if (l)
        gtk_widget_grab_focus(leaf_term(GTK_WIDGET(l->data)));
    g_list_free(l);
}

static void close_current_pane()
{
    GtkWidget *leaf = focused_leaf();
    if (leaf)
        close_leaf(leaf);
}

static void focus_pane(int dir)
{
    GList *l = page_leaves(current_page());
    GtkWidget *leaf = focused_leaf();
    if (l && leaf) {
        gint n = g_list_length(l);
        gint i = g_list_index(l, leaf);
        GtkWidget *target = GTK_WIDGET(g_list_nth_data(l, (i + dir + n) % n));
        if (target)
            gtk_widget_grab_focus(leaf_term(target));
    }
    g_list_free(l);
}

// ---------------------------------------------------------------- tabs

static GtkWidget *active_term()
{
    return leaf_term(focused_leaf());
}

static void new_tab()
{
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data(G_OBJECT(page), "is-page", GINT_TO_POINTER(1));

    GtkWidget *leaf = make_leaf();
    gtk_box_pack_start(GTK_BOX(page), leaf, TRUE, TRUE, 0);

    GtkWidget *label = gtk_label_new("terminal9");

    gint n = gtk_notebook_append_page(GTK_NOTEBOOK(app.notebook), page, label);
    gtk_widget_show_all(page);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app.notebook), n);
    gtk_widget_grab_focus(leaf_term(leaf));
}

// ---------------------------------------------------------------- actions

static void zoom_in()    { font_scale *= 1.1; if (GtkWidget *t = active_term()) vte_terminal_set_font_scale(VTE_TERMINAL(t), font_scale); }
static void zoom_out()   { font_scale /= 1.1; if (GtkWidget *t = active_term()) vte_terminal_set_font_scale(VTE_TERMINAL(t), font_scale); }
static void zoom_reset() { font_scale  = 1.0; if (GtkWidget *t = active_term()) vte_terminal_set_font_scale(VTE_TERMINAL(t), font_scale); }

static void do_copy()
{
    GtkWidget *leaf = focused_leaf();
    GtkWidget *t = leaf_term(leaf);
    if (!t)
        return;
    Sel *s = sel_for(leaf);
    if (!copy_sel_to(t, s, GDK_SELECTION_CLIPBOARD))
        vte_terminal_copy_clipboard_format(VTE_TERMINAL(t), VTE_FORMAT_TEXT);
}
static void do_paste()      { if (GtkWidget *t = active_term()) request_paste(t, GDK_SELECTION_CLIPBOARD); }
static void do_select_all() { if (GtkWidget *t = active_term()) vte_terminal_select_all(VTE_TERMINAL(t)); }
// Ctrl+Shift+N: close every OTHER terminal9 window (separate processes),
// keeping only the window this key was pressed in
static void close_other_windows()
{
    pid_t me = getpid();
    DIR *d = opendir("/proc");
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *n = de->d_name;
        if (n[0] < '0' || n[0] > '9')
            continue;
        pid_t pid = (pid_t)atoi(n);
        if (pid <= 1 || pid == me)
            continue;
        char path[64], name[64] = {0};
        snprintf(path, sizeof path, "/proc/%d/comm", pid);
        FILE *f = fopen(path, "re");
        if (!f)
            continue;
        gboolean ours = fgets(name, sizeof name, f) &&
                        (strcmp(name, "terminal9\n") == 0 || strcmp(name, "terminal9") == 0);
        fclose(f);
        if (ours)
            kill(pid, SIGTERM);
    }
    closedir(d);
}

// Ctrl+Shift+B: close every terminal9 window spawned from THIS window,
// directly or transitively. Descendants are identified by the TERM9_OWNER
// env var each window stamps on the shells it spawns; the var survives the
// daemonizing fork/setsid, so the chain works even though children get
// reparented to init.
static void close_child_windows()
{
    pid_t me = getpid();
    DIR *d = opendir("/proc");
    if (!d)
        return;

    // map: live terminal9 window pid -> owner window pid
    GHashTable *owner = g_hash_table_new(g_direct_hash, g_direct_equal);
    struct dirent *de;
    while ((de = readdir(d))) {
        const char *n = de->d_name;
        if (n[0] < '0' || n[0] > '9')
            continue;
        pid_t pid = (pid_t)atoi(n);
        if (pid <= 1 || pid == me)
            continue;
        char path[64], name[64] = {0};
        snprintf(path, sizeof path, "/proc/%d/comm", pid);
        FILE *f = fopen(path, "re");
        if (!f)
            continue;
        gboolean ours = fgets(name, sizeof name, f) &&
                        (strcmp(name, "terminal9\n") == 0 || strcmp(name, "terminal9") == 0);
        fclose(f);
        if (!ours)
            continue;

        snprintf(path, sizeof path, "/proc/%d/environ", pid);
        gchar *env = nullptr;
        gsize len = 0;
        pid_t opid = 0;
        if (g_file_get_contents(path, &env, &len, nullptr)) {
            for (gsize i = 0; i < len; ) {
                const char *s = env + i;
                gsize slen = strnlen(s, len - i);
                if (slen > 12 && strncmp(s, "TERM9_OWNER=", 12) == 0)
                    opid = (pid_t)atoi(s + 12);
                i += slen + 1;
            }
            g_free(env);
        }
        g_hash_table_insert(owner, GINT_TO_POINTER(pid), GINT_TO_POINTER(opid));
    }
    closedir(d);

    // a window is our descendant if walking its owner chain reaches our pid
    GHashTableIter it;
    gpointer k;
    g_hash_table_iter_init(&it, owner);
    while (g_hash_table_iter_next(&it, &k, nullptr)) {
        long cur = GPOINTER_TO_INT(k);
        GHashTable *seen = g_hash_table_new(g_direct_hash, g_direct_equal);
        gboolean descendant = FALSE;
        while (cur > 1 && !g_hash_table_contains(seen, GINT_TO_POINTER(cur))) {
            g_hash_table_add(seen, GINT_TO_POINTER(cur));
            if (cur == (long)me) { descendant = TRUE; break; }
            cur = GPOINTER_TO_INT(g_hash_table_lookup(owner, GINT_TO_POINTER(cur)));
        }
        g_hash_table_destroy(seen);
        if (descendant)
            kill((pid_t)GPOINTER_TO_INT(k), SIGTERM);
    }
    g_hash_table_destroy(owner);
}
static void do_reset(gboolean clear) { if (GtkWidget *t = active_term()) reset_terminal(t, TRUE, clear); }

static void split_h() { split_leaf(GTK_ORIENTATION_HORIZONTAL); }
static void split_v() { split_leaf(GTK_ORIENTATION_VERTICAL); }

static void toggle_fullscreen()
{
    if (gdk_window_get_state(gtk_widget_get_window(app.window)) & GDK_WINDOW_STATE_FULLSCREEN)
        gtk_window_unfullscreen(GTK_WINDOW(app.window));
    else
        gtk_window_fullscreen(GTK_WINDOW(app.window));
}

static void toggle_rollup()
{
    static GdkWindowState state;
    static GWeakRef focus;
    static gulong handler;
    GtkWindow *window = GTK_WINDOW(app.window);
    GtkWidget *content = gtk_bin_get_child(GTK_BIN(window));
    if (handler) {
        g_signal_handler_disconnect(window, handler);
        handler = 0;
    }
    if (gtk_widget_get_visible(content)) {
        gint width, height;
        gtk_window_get_size(window, &width, &height);
        state = gdk_window_get_state(gtk_widget_get_window(app.window));
        g_weak_ref_init(&focus, gtk_window_get_focus(window));
        if (state & GDK_WINDOW_STATE_FULLSCREEN) gtk_window_unfullscreen(window);
        if (state & GDK_WINDOW_STATE_MAXIMIZED) gtk_window_unmaximize(window);
        gtk_widget_hide(content);
        if (state & (GDK_WINDOW_STATE_FULLSCREEN | GDK_WINDOW_STATE_MAXIMIZED)) {
            // Let GTK restore normal decorations before shrinking the content.
            handler = g_signal_connect(window, "window-state-event", G_CALLBACK(+[](
                GtkWidget *w, GdkEventWindowState *event, gpointer data) -> gboolean {
                if (!(event->new_window_state & (GDK_WINDOW_STATE_FULLSCREEN | GDK_WINDOW_STATE_MAXIMIZED))) {
                    g_signal_handler_disconnect(w, handler);
                    handler = 0;
                    if (!gtk_widget_get_visible(gtk_bin_get_child(GTK_BIN(w))))
                        gtk_window_resize(GTK_WINDOW(w), GPOINTER_TO_INT(data), 1);
                }
                return FALSE;
            }), GINT_TO_POINTER(width));
        } else {
            gtk_window_resize(window, width, 1);
        }
    } else {
        gtk_widget_show(content);
        gtk_window_resize(window, normal_width, normal_height);
        if (state & (GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN)) {
            // Let the WM acknowledge the restored normal size before it saves
            // that geometry for the next unmaximize or unfullscreen.
            handler = g_signal_connect(window, "configure-event", G_CALLBACK(+[](
                GtkWidget *w, GdkEventConfigure *, gpointer) -> gboolean {
                g_signal_handler_disconnect(w, handler);
                handler = 0;
                if (state & GDK_WINDOW_STATE_MAXIMIZED) gtk_window_maximize(GTK_WINDOW(w));
                if (state & GDK_WINDOW_STATE_FULLSCREEN) gtk_window_fullscreen(GTK_WINDOW(w));
                return FALSE;
            }), nullptr);
        }
        auto *widget = GTK_WIDGET(g_weak_ref_get(&focus));
        if (widget) {
            gtk_widget_grab_focus(widget);
            g_object_unref(widget);
        }
        g_weak_ref_clear(&focus);
    }
}

static void new_window()
{
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", nullptr);
    if (exe)
        g_spawn_command_line_async(exe, nullptr);
}

static void about_dialog()
{
    gtk_show_about_dialog(GTK_WINDOW(app.window),
                          "program-name", "terminal9",
                          "version", TERMINAL9_VERSION,
                          "comments", "A VTE-based terminal emulator",
                          nullptr);
}

// Help -> Shortcuts: list the effective bindings; click a binding to rebind
// it. Save writes ~/.config/terminal9/shortcuts.conf; Delete removes the file
// and restores the defaults. 9help reads the same file.
static GtkWidget *g_sc_buttons[SC_COUNT];
static int g_sc_capturing = -1;

// "Ctrl+Shift+T" style text for the current binding; arrow groups end in "Arrow"
static gchar *sc_display_label(const ShortcutAction &a)
{
    g_autofree gchar *l = gtk_accelerator_get_label(a.key, a.mods);
    if (!a.arrow_group) return g_steal_pointer(&l);
    gchar *p = strrchr(l, '+');
    if (p) return g_strdup_printf("%.*s+Arrow", (int)(p - l), l);
    return g_strdup("Arrow"); // bare arrow key, no modifiers
}

static void sc_row_refresh(int i)
{
    if (!g_sc_buttons[i]) return;
    g_autofree gchar *l = sc_display_label(g_sc[i]);
    gtk_button_set_label(GTK_BUTTON(g_sc_buttons[i]), l);
}

static gboolean sc_capture_key(GtkWidget *btn, GdkEventKey *ev, gpointer idx_p)
{
    int i = GPOINTER_TO_INT(idx_p);
    if (g_sc_capturing != i) return FALSE;
    if (ev->keyval == GDK_KEY_Escape) {              // cancel the capture
        g_sc_capturing = -1;
        sc_row_refresh(i);
        return TRUE;
    }
    if (is_modifier_key(ev->keyval)) return TRUE;    // keep waiting
    if (g_sc[i].arrow_group &&
        ev->keyval != GDK_KEY_Left && ev->keyval != GDK_KEY_Right &&
        ev->keyval != GDK_KEY_Up   && ev->keyval != GDK_KEY_Down) {
        gtk_button_set_label(GTK_BUTTON(btn), "Press an arrow key combo");
        return TRUE;
    }
    g_sc[i].mods = static_cast<GdkModifierType>(ev->state & SC_MOD_MASK);
    if (!g_sc[i].arrow_group) {
        g_sc[i].key = ev->keyval;
        g_sc[i].key2 = 0;
    }
    g_sc[i].any_mods = false;
    g_sc_capturing = -1;
    sc_row_refresh(i);
    return TRUE;
}

static void sc_capture_start(GtkWidget *btn, gpointer idx_p)
{
    int i = GPOINTER_TO_INT(idx_p);
    if (g_sc_capturing >= 0 && g_sc_capturing != i)
        sc_row_refresh(g_sc_capturing);              // abandon the previous row
    g_sc_capturing = i;
    gtk_button_set_label(GTK_BUTTON(btn), "Press keys… (Esc cancels)");
    gtk_widget_grab_focus(btn);
}

static void sc_dialog_response(GtkWidget *dlg, gint rid, gpointer)
{
    if (rid == GTK_RESPONSE_ACCEPT) {                // Save
        save_shortcuts();
        return;
    }
    if (rid == GTK_RESPONSE_REJECT) {                // Delete: drop all overrides
        g_sc_capturing = -1;
        g_autofree gchar *path = shortcuts_path();
        g_unlink(path);
        shortcuts_reset();
        for (int i = 0; i < SC_COUNT; i++) sc_row_refresh(i);
        return;
    }
    memset(g_sc_buttons, 0, sizeof g_sc_buttons);
    gtk_widget_destroy(dlg);
}

static void shortcuts_dialog()
{
    memset(g_sc_buttons, 0, sizeof g_sc_buttons);
    g_sc_capturing = -1;
    GtkWidget *dlg = gtk_dialog_new_with_buttons(
        "Keyboard Shortcuts", GTK_WINDOW(app.window),
        static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
        "_Save",    GTK_RESPONSE_ACCEPT,
        "_Delete",  GTK_RESPONSE_REJECT,
        "_Close",   GTK_RESPONSE_CLOSE, nullptr);

    static const char *fixed[][2] = {
        {"Esc",          "Clear selection or cancel a Terminal9 password prompt"},
        {"Middle-click", "Paste the primary selection"},
        {"Shift+Insert", "Paste the clipboard"},
        {"Up / Down Arrow", "Browse command history"},
        {"Right Arrow",  "Accept one suggested history character in Bash"},
        {"exit",         "Close pane / tab / window"},
    };

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 24);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 16);
    int row = 0;
    for (int i = 0; i < SC_COUNT; i++, row++) {
        GtkWidget *b = gtk_button_new();
        gtk_widget_set_halign(b, GTK_ALIGN_START);
        gtk_widget_set_can_focus(b, TRUE);
        g_sc_buttons[i] = b;
        sc_row_refresh(i);
        g_signal_connect(b, "clicked", G_CALLBACK(sc_capture_start),
                         GINT_TO_POINTER(i));
        g_signal_connect(b, "key-press-event", G_CALLBACK(sc_capture_key),
                         GINT_TO_POINTER(i));
        gtk_grid_attach(GTK_GRID(grid), b, 0, row, 1, 1);

        GtkWidget *d = gtk_label_new(g_sc[i].label);
        gtk_widget_set_halign(d, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), d, 1, row, 1, 1);
    }
    for (int i = 0; i < (int)G_N_ELEMENTS(fixed); i++, row++) {
        GtkWidget *k = gtk_label_new(nullptr);
        gchar *mk = g_markup_printf_escaped("<b><tt>%s</tt></b>", fixed[i][0]);
        gtk_label_set_markup(GTK_LABEL(k), mk);
        g_free(mk);
        gtk_widget_set_halign(k, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), k, 0, row, 1, 1);

        GtkWidget *d = gtk_label_new(fixed[i][1]);
        gtk_widget_set_halign(d, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), d, 1, row, 1, 1);
    }

    g_autofree gchar *conf = shortcuts_path();
    g_autofree gchar *hint = g_markup_printf_escaped(
        "<small>Click a shortcut to rebind it. Save stores your keys in\n"
        "<tt>%s</tt>; Delete removes them and restores the defaults.</small>",
        conf);
    GtkWidget *hl = gtk_label_new(nullptr);
    gtk_label_set_markup(GTK_LABEL(hl), hint);
    gtk_label_set_xalign(GTK_LABEL(hl), 0);
    gtk_widget_set_margin_start(hl, 16);
    gtk_widget_set_margin_end(hl, 16);
    gtk_widget_set_margin_bottom(hl, 8);

    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gtk_box_pack_start(GTK_BOX(area), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(area), hl, FALSE, FALSE, 0);
    gtk_widget_show_all(dlg);
    g_signal_connect(dlg, "response", G_CALLBACK(sc_dialog_response), nullptr);
}

// ---------------------------------------------------------------- menus

static GtkWidget *menu_item(const char *label, GCallback cb)
{
    GtkWidget *i = gtk_menu_item_new_with_mnemonic(label);
    g_signal_connect_swapped(i, "activate", cb, nullptr);
    return i;
}

static GtkWidget *submenu(GtkWidget *bar, const char *label)
{
    GtkWidget *top = gtk_menu_item_new_with_mnemonic(label);
    GtkWidget *menu = gtk_menu_new();
    std::string id;
    for (const gchar *ch = label; ch && *ch; ++ch) {
        if (*ch != '_')
            id.push_back(static_cast<char>(g_ascii_tolower(*ch)));
    }
    g_object_set_data_full(G_OBJECT(top), "terminal9-menu-id",
                           g_strdup(id.c_str()), g_free);
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(top), menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(bar), top);
    return menu;
}

static GtkWidget *build_menubar()
{
    GtkWidget *bar = gtk_menu_bar_new();
    if (app.window)
        g_object_set_data(G_OBJECT(app.window), "terminal9-menubar", bar);
    GtkWidget *m;

    if (g_getenv("TERMINAL9_WINDOW_PLUGIN")) {
        m = submenu(bar, "_File");
        gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("New _Terminal Window",
            G_CALLBACK(new_window)));
        gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
        gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Quit",
            G_CALLBACK(+[] {
                if (app.window)
                    native_close_window(app.window);
            })));
        submenu(bar, "_Edit");
        m = submenu(bar, "_View");
        gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Fullscreen",
            G_CALLBACK(toggle_fullscreen)));
        submenu(bar, "_Terminal");
        m = submenu(bar, "_Help");
        gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Shortcuts",
            G_CALLBACK(shortcuts_dialog)));
        gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_About",
            G_CALLBACK(about_dialog)));
        return bar;
    }

    m = submenu(bar, "_File");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_New Tab",     G_CALLBACK(new_tab)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("New _Window",  G_CALLBACK(new_window)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Split _Horizontally", G_CALLBACK(split_h)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Split _Vertically",   G_CALLBACK(split_v)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Close Pane",  G_CALLBACK(close_current_pane)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Quit",        G_CALLBACK(gtk_main_quit)));

    m = submenu(bar, "_Edit");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Copy",       G_CALLBACK(do_copy)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Paste",      G_CALLBACK(do_paste)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Select _All", G_CALLBACK(do_select_all)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Pre_ferences", G_CALLBACK(show_prefs)));

    m = submenu(bar, "_View");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Zoom _In",        G_CALLBACK(zoom_in)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Zoom _Out",       G_CALLBACK(zoom_out)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Normal Size",    G_CALLBACK(zoom_reset)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Fullscreen",     G_CALLBACK(toggle_fullscreen)));

    m = submenu(bar, "_Terminal");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Reset",          G_CALLBACK(+[] { do_reset(FALSE); })));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Reset and _Clear", G_CALLBACK(+[] { do_reset(TRUE); })));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Move to _Network Namespace", G_CALLBACK(+[] {
        if (auto *leaf=focused_leaf()) pane_action(leaf,'N');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Return to _Host Network", G_CALLBACK(+[] {
        if (auto *leaf=focused_leaf()) pane_action(leaf,'n');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("Replace with _Sandbox", G_CALLBACK(+[] {
        if (auto *leaf=focused_leaf()) pane_action(leaf,'S');
    })));

    m = submenu(bar, "_Help");
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_Shortcuts", G_CALLBACK(shortcuts_dialog)));
    gtk_menu_shell_append(GTK_MENU_SHELL(m), menu_item("_About", G_CALLBACK(about_dialog)));

    return bar;
}

// ---------------------------------------------------------------- context menu

static gboolean on_button_press(GtkWidget *w, GdkEventButton *ev, gpointer /*d*/)
{
    if (ev->type != GDK_BUTTON_PRESS || ev->button != GDK_BUTTON_SECONDARY)
        return FALSE;
    if (g_getenv("TERMINAL9_WINDOW_PLUGIN")) {
        // Plugin window: the module may register a context-menu populator
        // via the host API. Offer it a fresh menu; a TRUE return pops it up,
        // FALSE declines so the event can reach the module's own handlers.
        auto populate = reinterpret_cast<Terminal9NativeContextMenuPopulateV1>(
            g_object_get_data(G_OBJECT(w), "terminal9-plugin-context-cb"));
        if (!populate)
            return FALSE;
        gpointer udata = g_object_get_data(
            G_OBJECT(w), "terminal9-plugin-context-data");
        GtkWidget *menu = gtk_menu_new();
        if (!populate(GTK_WIDGET(w), menu, ev->x, ev->y, udata)) {
            gtk_widget_destroy(menu);
            return FALSE;   // declined — let the event propagate
        }
        GList *kids = gtk_container_get_children(GTK_CONTAINER(menu));
        const gboolean has_items = kids != nullptr;
        g_list_free(kids);
        if (!has_items) {
            gtk_widget_destroy(menu);
            return TRUE;    // consumed, intentionally empty
        }
        gtk_widget_show_all(menu);
        g_signal_connect(menu, "deactivate",
                         G_CALLBACK(gtk_widget_destroy), nullptr);
        gtk_menu_popup_at_pointer(GTK_MENU(menu),
                                  reinterpret_cast<GdkEvent *>(ev));
        return TRUE;
    }
    if (!active_term())
        return FALSE;

    GtkWidget *menu = gtk_menu_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Copy",              G_CALLBACK(do_copy)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Paste",             G_CALLBACK(do_paste)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Toggle Private Output", G_CALLBACK(+[](){
        if (auto *leaf=focused_leaf()) pane_action(leaf,g_object_get_data(G_OBJECT(leaf),"private")?'p':'P');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Clear Screen and Scrollback", G_CALLBACK(+[](){
        if (auto *leaf=focused_leaf()) pane_action(leaf,'C');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Move to Network Namespace", G_CALLBACK(+[](){
        if (auto *leaf=focused_leaf()) pane_action(leaf,'N');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Return to Host Network", G_CALLBACK(+[]{
        if (auto *leaf=focused_leaf()) pane_action(leaf,'n');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Replace with Sandbox", G_CALLBACK(+[](){
        if (auto *leaf=focused_leaf()) pane_action(leaf,'S');
    })));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Split Horizontally", G_CALLBACK(split_h)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Split Vertically",   G_CALLBACK(split_v)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("New Tab",   G_CALLBACK(new_tab)));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), menu_item("Quit",      G_CALLBACK(gtk_main_quit)));

    gtk_widget_show_all(menu);
    g_signal_connect(menu, "deactivate",
                     G_CALLBACK(gtk_widget_destroy), nullptr);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), reinterpret_cast<GdkEvent *>(ev));
    return TRUE;
}

// ---------------------------------------------------------------- keys

static gboolean on_key_press(GtkWidget * /*w*/, GdkEventKey *ev, gpointer /*d*/)
{
    if (g_getenv("TERMINAL9_WINDOW_PLUGIN"))
        return FALSE;
    switch (shortcut_for_event(ev)) {
    case SC_NEW_TAB:      new_tab();            return TRUE;
    case SC_NEW_WINDOW:   new_window();         return TRUE;
    case SC_CLOSE_PANE:   close_current_pane(); return TRUE;
    case SC_QUIT_WINDOW:  gtk_main_quit();      return TRUE;
    case SC_SPLIT_H:      split_h();            return TRUE;
    case SC_SPLIT_V:      split_v();            return TRUE;
    case SC_FOCUS_PANES:
        focus_pane(ev->keyval == GDK_KEY_Right || ev->keyval == GDK_KEY_Down ? +1 : -1);
        return TRUE;
    case SC_COPY:         do_copy();            return TRUE;
    case SC_PASTE:        do_paste();           return TRUE;
    case SC_CLOSE_CHILD:  close_child_windows(); return TRUE;
    case SC_CLOSE_OTHER:  close_other_windows(); return TRUE;
    case SC_ZOOM_IN:      zoom_in();            return TRUE;
    case SC_ZOOM_OUT:     zoom_out();           return TRUE;
    case SC_ZOOM_RESET:   zoom_reset();         return TRUE;
    case SC_PREFS:        show_prefs();         return TRUE;
    case SC_FULLSCREEN:   toggle_fullscreen();  return TRUE;
    case SC_ROLLUP:       toggle_rollup();      return TRUE;
    }
    // (arrow-key selection is handled per-terminal in on_term_key_press,
    //  before VTE can consume the keys)
    return FALSE;
}

static gboolean close_for_ram_restart(gpointer)
{
    g_app_shutdown_requested = true;
    if (app.window)
        gtk_widget_destroy(app.window);
    else
        gtk_main_quit();
    return G_SOURCE_REMOVE;
}

// ---------------------------------------------------------------- main

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--history-session"))
        return history_store::session();
    if (argc == 2 && !strcmp(argv[1], "--history-edit-session"))
        return history_store::session(true);
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        g_print("terminal9 %s\n", TERMINAL9_VERSION);
        return 0;
    }
    clientweb_embed_mode =
        g_strcmp0(g_getenv("TERMINAL9_CLIENTWEB_EMBED"), "1") == 0;
    if (clientweb_embed_mode) {
        clientweb_app_path = g_strdup(g_getenv("TERMINAL9_CLIENTWEB_APP"));
        clientweb_url = g_strdup(g_getenv("TERMINAL9_CLIENTWEB_URL"));
        clientweb_private =
            g_strcmp0(g_getenv("TERMINAL9_CLIENTWEB_PRIVATE"), "1") == 0;
    }
    bool ram_instance = argc == 2 && !strcmp(argv[1], "--ram-instance");
    // detach into the background: running `terminal9` opens a window and
    // immediately returns the caller's prompt. The detached child lives in
    // its own session, so the controlling terminal's signals (SIGHUP when
    // the window closes, SIGINT from Ctrl+C) can never reach it.
    if (ram_instance) {
        argc = 1;
        argv[1] = nullptr;
    } else {
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (pid > 0) _exit(0);
        setsid();
    }

    signal(SIGHUP, SIG_IGN);
    snprintf(g_self_id, sizeof g_self_id, "%ld", (long)getpid());

    gtk_init(&argc, &argv);
#if defined(GDK_WINDOWING_X11)
    clientweb_embed_supported =
        GDK_IS_X11_DISPLAY(gdk_display_get_default());
    if (clientweb_embed_mode &&
        !clientweb_embed_supported) {
        g_printerr("Terminal9 ClientWeb embedding requires an X11 display.\n");
        return 2;
    }
#else
    if (clientweb_embed_mode) {
        g_printerr("Terminal9 ClientWeb embedding is unavailable in this build.\n");
        return 2;
    }
#endif
    g_unix_signal_add(SIGUSR1, close_for_ram_restart, nullptr);
    load_appearance();
    load_shortcuts();
    load_native_plugins();
    register_editor_property();

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window),
                         clientweb_embed_mode ? "Terminal9 - ClientWeb"
                                              : "terminal9");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 900, 550);
    g_signal_connect(app.window, "size-allocate", G_CALLBACK(+[](GtkWidget *w, GtkAllocation *, gpointer) {
        if (!gtk_widget_get_realized(w)) return;
        auto state = gdk_window_get_state(gtk_widget_get_window(w));
        if (!(state & (GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN))
            && gtk_widget_get_visible(gtk_bin_get_child(GTK_BIN(w))))
            gtk_window_get_size(GTK_WINDOW(w), &normal_width, &normal_height);
    }), nullptr);
    g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);
    g_signal_connect(app.window, "key-press-event", G_CALLBACK(on_key_press), nullptr);
    g_signal_connect(app.window, "button-press-event", G_CALLBACK(on_button_press), nullptr);

    const gchar *window_plugin_id = g_getenv("TERMINAL9_WINDOW_PLUGIN");
    if (window_plugin_id && *window_plugin_id) {
        gtk_window_set_default_size(GTK_WINDOW(app.window), 1200, 800);
        GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_container_add(GTK_CONTAINER(app.window), vbox);
        GtkWidget *menubar = build_menubar();
        gtk_box_pack_start(GTK_BOX(vbox), menubar, FALSE, FALSE, 0);
        GtkAccelGroup *plugin_accels = gtk_accel_group_new();
        gtk_window_add_accel_group(GTK_WINDOW(app.window), plugin_accels);
        g_object_set_data_full(G_OBJECT(app.window),
            "terminal9-plugin-accel-group", plugin_accels, g_object_unref);
        GtkWidget *header = gtk_header_bar_new();
        gtk_header_bar_set_title(GTK_HEADER_BAR(header), "Terminal9");
        gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
        gtk_window_set_titlebar(GTK_WINDOW(app.window), header);
        g_object_set_data(G_OBJECT(app.window), "terminal9-headerbar", header);
        g_signal_connect(app.window, "notify::title", G_CALLBACK(+[](
            GObject *object, GParamSpec *, gpointer) {
            GtkWidget *bar = GTK_WIDGET(g_object_get_data(
                object, "terminal9-headerbar"));
            const gchar *title = gtk_window_get_title(GTK_WINDOW(object));
            if (bar && g_strcmp0(
                    gtk_header_bar_get_title(GTK_HEADER_BAR(bar)), title) != 0)
                gtk_header_bar_set_title(GTK_HEADER_BAR(bar), title);
        }), nullptr);
        const LoadedNativePlugin *loaded = find_native_plugin(window_plugin_id);
        GtkWidget *plugin_widget = nullptr;
        if (loaded) {
            gpointer instance_data = nullptr;
            GError *error = nullptr;
            /* TERMINAL9_WINDOW_TARGET / TERMINAL9_WINDOW_PRIVATE are the
             * generic names; the CLIENTWEB_* names stay supported for
             * launchers built against older releases. */
            const char *initial_target = g_getenv("TERMINAL9_WINDOW_TARGET");
            if (!initial_target || !*initial_target)
                initial_target = g_getenv("CLIENTWEB_INITIAL_URL");
            const char *initial_private = g_getenv("TERMINAL9_WINDOW_PRIVATE");
            if (!initial_private)
                initial_private = g_getenv("CLIENTWEB_INITIAL_PRIVATE");
            const gboolean private_mode =
                g_strcmp0(initial_private, "1") == 0;
            plugin_widget = loaded->plugin->create_window_widget(
                &g_native_host, app.window,
                initial_target, private_mode,
                &instance_data, &error);
            if (plugin_widget && GTK_IS_WIDGET(plugin_widget)) {
                auto *owner = new NativeWindowPluginOwner {
                    loaded->plugin, instance_data
                };
                g_signal_connect(plugin_widget, "destroy", G_CALLBACK(+[](
                    GtkWidget *widget, gpointer data) {
                    auto *owner = static_cast<NativeWindowPluginOwner *>(data);
                    if (owner->plugin->destroy_window_widget)
                        owner->plugin->destroy_window_widget(
                            widget, owner->instance_data);
                    delete owner;
                }), owner);
                gtk_window_set_title(GTK_WINDOW(app.window), loaded->plugin->name);
                gtk_box_pack_start(GTK_BOX(vbox), plugin_widget, TRUE, TRUE, 0);
                g_object_set_data(G_OBJECT(app.window),
                    "terminal9-native-plugin-widget", plugin_widget);
                g_signal_connect_data(app.window, "delete-event",
                    G_CALLBACK(+[](GtkWidget *, GdkEvent *, gpointer data) {
                        auto *plugin = GTK_WIDGET(data);
                        if (plugin && GTK_IS_WIDGET(plugin) &&
                            !gtk_widget_in_destruction(plugin))
                            gtk_widget_destroy(plugin);
                        return FALSE;
                    }), g_object_ref(plugin_widget),
                    +[](gpointer data, GClosure *) {
                        g_object_unref(data);
                    }, G_CONNECT_DEFAULT);
                gui_log("native plugin took over window id=%s name=%s",
                        loaded->plugin->id, loaded->plugin->name);
            } else {
                gui_log("native plugin takeover failed id=%s error=%s",
                        window_plugin_id, error ? error->message : "no widget");
                GtkWidget *label = gtk_label_new(error ? error->message :
                    "The selected native plugin could not create its window.");
                gtk_box_pack_start(GTK_BOX(vbox), label, TRUE, TRUE, 0);
            }
            g_clear_error(&error);
        } else {
            g_autofree gchar *message = g_strdup_printf(
                "Native plugin '%s' was not found. Install its .so and restart.",
                window_plugin_id);
            gtk_box_pack_start(GTK_BOX(vbox), gtk_label_new(message),
                               TRUE, TRUE, 0);
            gui_log("native plugin not found for window takeover id=%s",
                    window_plugin_id);
        }
        gtk_widget_show_all(app.window);
        const char *ready_file = g_getenv("TERMINAL9_RAM_READY_FILE");
        if (ready_file && *ready_file)
            g_file_set_contents(ready_file, "ready\n", -1, nullptr);
        gtk_main();
        return 0;
    }

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app.window), vbox);

    GtkWidget *menubar = build_menubar();
    gtk_box_pack_start(GTK_BOX(vbox), menubar, FALSE, FALSE, 0);

    app.notebook = gtk_notebook_new();
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(app.notebook), TRUE);
    gtk_notebook_set_show_border(GTK_NOTEBOOK(app.notebook), FALSE);
    gtk_box_pack_start(GTK_BOX(vbox), app.notebook, TRUE, TRUE, 0);

    // client-side title bar so we can style it (the WM bar follows the theme)
    GtkWidget *hb = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(hb),
                             clientweb_embed_mode ? "Terminal9 · ClientWeb"
                                                  : "terminal9");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(hb), TRUE);
    gtk_widget_set_name(hb, "t9title");
    gtk_window_set_titlebar(GTK_WINDOW(app.window), hb);
    g_object_set_data(G_OBJECT(app.window), "terminal9-headerbar", hb);
    g_signal_connect(app.window, "notify::title", G_CALLBACK(+[](
        GObject *object, GParamSpec *, gpointer) {
        GtkWidget *bar = GTK_WIDGET(g_object_get_data(
            object, "terminal9-headerbar"));
        const gchar *title = gtk_window_get_title(GTK_WINDOW(object));
        if (bar && g_strcmp0(
                gtk_header_bar_get_title(GTK_HEADER_BAR(bar)), title) != 0)
            gtk_header_bar_set_title(GTK_HEADER_BAR(bar), title);
    }), nullptr);
    g_signal_connect(app.notebook, "switch-page", G_CALLBACK(+[](
        GtkNotebook *, GtkWidget *, guint, gpointer) {
        // focus settles after the switch — refresh on idle
        g_idle_add(+[](gpointer) -> gboolean {
            refresh_window_title();
            return G_SOURCE_REMOVE;
        }, nullptr);
    }), nullptr);

    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css,
        ".panehdr { min-height: 0; padding: 0; background: #2e3a4a; color: #ffffff; "
        "           border-bottom: 1px solid #232b38; }\n"
        ".panehdr label { padding: 0 2px; color: #ffffff; }\n"
        ".panehdr button { min-height: 0; min-width: 0; padding: 0 4px; margin: 0; "
        "                  color: #ffffff; background: transparent; }\n"
        ".panehdr button:hover { background: rgba(255,255,255,0.12); }\n"
        "headerbar#t9title { background: #2e3a4a; color: #ffffff; }\n"
        "headerbar#t9title button { color: #ffffff; background: transparent; }\n"
        "headerbar#t9title button:hover { background: rgba(255,255,255,0.12); }\n"
        "decoration { border: 2px solid #2e3a4a; }\n",
        -1, nullptr);
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    if (clientweb_embed_mode) {
#ifdef GDK_WINDOWING_X11
        gtk_window_set_default_size(GTK_WINDOW(app.window), 1200, 800);
        gtk_widget_hide(menubar);
        gtk_widget_set_no_show_all(hb, TRUE);
        gtk_widget_hide(hb);
        GtkWidget *page = gtk_overlay_new();
        GtkWidget *socket = gtk_socket_new();
        GtkWidget *waiting = gtk_label_new("Opening ClientWeb…");
        gtk_widget_set_halign(waiting, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(waiting, GTK_ALIGN_CENTER);
        gtk_container_add(GTK_CONTAINER(page), socket);
        gtk_overlay_add_overlay(GTK_OVERLAY(page), waiting);
        gtk_widget_set_no_show_all(waiting, TRUE);
        gtk_widget_hide(waiting);
        gtk_notebook_append_page(GTK_NOTEBOOK(app.notebook), page, nullptr);
        g_object_set_data(G_OBJECT(socket), "clientweb-error-label", waiting);
        g_signal_connect(socket, "plug-added", G_CALLBACK(+[](GtkSocket *, gpointer) {
            gui_log("embedded ClientWeb GtkPlug connected");
        }), nullptr);
        g_signal_connect(app.window, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer) {
            terminate_clientweb_plug();
            app.window = nullptr;
        }), nullptr);
        gtk_widget_show_all(app.window);
        gtk_widget_hide(waiting);
        g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, spawn_clientweb_plug,
                        g_object_ref(socket), g_object_unref);
#endif
    } else {
        new_tab();
    }
    gtk_notebook_set_show_tabs(GTK_NOTEBOOK(app.notebook), FALSE);
    auto update_tabs = +[](GtkNotebook *nb, GtkWidget*, guint, gpointer) {
        gtk_notebook_set_show_tabs(nb, gtk_notebook_get_n_pages(nb) > 1);
    };
    g_signal_connect(app.notebook, "page-added", G_CALLBACK(update_tabs), nullptr);
    g_signal_connect(app.notebook, "page-removed", G_CALLBACK(update_tabs), nullptr);

    if (!clientweb_embed_mode)
        gtk_widget_show_all(app.window);
    while (gtk_events_pending())
        gtk_main_iteration();
    gdk_display_sync(gdk_display_get_default());
    const char *ready_file = g_getenv("TERMINAL9_RAM_READY_FILE");
    if (ready_file && *ready_file)
        g_file_set_contents(ready_file, "ready\n", -1, nullptr);
    if (!clientweb_embed_mode)
        start_vm_image_prefetch();
    gtk_main();
    return 0;
}
