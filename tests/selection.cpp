#define main terminal9_application_main
#include "../terminal9.cpp"
#undef main

#include <cstring>

struct Fixture {
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *leaf = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *term = vte_terminal_new();
    VteTerminal *vte = VTE_TERMINAL(term);

    explicit Fixture(bool overlay = false)
    {
        gtk_container_add(GTK_CONTAINER(window), leaf);
        if (overlay) {
            GtkWidget *stack = gtk_overlay_new();
            gtk_box_pack_start(GTK_BOX(leaf), stack, TRUE, TRUE, 0);
            gtk_container_add(GTK_CONTAINER(stack), term);
        } else {
            gtk_box_pack_start(GTK_BOX(leaf), term, TRUE, TRUE, 0);
        }
        vte_terminal_set_size(vte, 20, 8);
        gtk_widget_show_all(window);
        pump();
    }

    ~Fixture()
    {
        gtk_widget_destroy(window);
        pump();
    }

    static void pump()
    {
        gint64 until = g_get_monotonic_time() + 80000;
        do {
            while (gtk_events_pending())
                gtk_main_iteration();
            g_usleep(1000);
        } while (g_get_monotonic_time() < until);
    }

    void feed(const char *text)
    {
        vte_terminal_feed(vte, text, -1);
        pump();
    }

    void key(guint key, guint state = GDK_SHIFT_MASK)
    {
        GdkEventKey event{};
        event.keyval = key;
        event.state = state;
        on_term_key_press(term, &event, leaf);
        pump();
    }

    void click(long col, long row, guint button = 1)
    {
        GtkBorder padding = terminal_padding(term);
        GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(term));
        GdkEventButton event{};
        event.type = GDK_BUTTON_PRESS;
        event.button = button;
        event.x = padding.left + (col + 0.2) * vte_terminal_get_char_width(vte);
        event.y = padding.top + (row - gtk_adjustment_get_value(scroll) + 0.2) *
            vte_terminal_get_char_height(vte);
        on_term_click(term, &event, leaf);
        event.type = GDK_BUTTON_RELEASE;
        on_term_release(term, &event, leaf);
    }

    void selected(const char *expected)
    {
        Sel *s = sel_for(leaf);
        if (!*expected) {
            g_assert_false(s->has_range());
            return;
        }
        g_assert_true(copy_sel_to(term, s, GDK_SELECTION_CLIPBOARD));
        g_autofree gchar *actual = gtk_clipboard_wait_for_text(
            gtk_widget_get_clipboard(term, GDK_SELECTION_CLIPBOARD));
        g_assert_cmpstr(actual, ==, expected);
    }
};

static void private_output()
{
    Fixture f;
    g_object_set_data(G_OBJECT(f.leaf),"term",f.term);
    GtkWidget *label=gtk_label_new("terminal9");
    gtk_box_pack_start(GTK_BOX(f.leaf),label,FALSE,FALSE,0);
    g_object_set_data(G_OBJECT(f.leaf),"title-label",label);
    g_assert_cmpstr(pane_action(f.leaf,'P'),==,"Private output: on");
    g_assert_nonnull(strstr(gtk_label_get_text(GTK_LABEL(label)),"private"));
    auto *adj=gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(f.term));
    std::string lines;
    for(int i=0;i<200;i++) lines+="private-test\r\n";
    f.feed(lines.c_str());
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj),<=,
                      gtk_adjustment_get_page_size(adj)+1);
    g_idle_add(+[](gpointer parent) -> gboolean {
        g_autoptr(GList) windows = gtk_window_list_toplevels();
        for (GList *it = windows; it; it = it->next) {
            if (GTK_IS_MESSAGE_DIALOG(it->data) &&
                gtk_window_get_transient_for(GTK_WINDOW(it->data)) == parent) {
                gtk_dialog_response(GTK_DIALOG(it->data), GTK_RESPONSE_OK);
                return G_SOURCE_REMOVE;
            }
        }
        g_error("Missing private output confirmation");
    }, f.window);
    g_assert_cmpstr(pane_action(f.leaf, 'p'), ==, "Private output: off");
    f.feed(lines.c_str());
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj),>,
                      gtk_adjustment_get_page_size(adj)+50);
    pane_action(f.leaf,'C'); Fixture::pump();
    g_autofree char *visible=vte_terminal_get_text(f.vte,nullptr,nullptr,nullptr);
    g_assert_null(strstr(visible,"private-test"));
    g_assert_cmpfloat(gtk_adjustment_get_upper(adj)-gtk_adjustment_get_lower(adj),<=,
                      gtk_adjustment_get_page_size(adj)+1);
}

static void workspace_pickers()
{
    Fixture f(true);
    g_object_set_data(G_OBJECT(f.leaf), "term", f.term);
    app.notebook = gtk_notebook_new();
    g_object_ref_sink(app.notebook);
    for (char op : {'O', 'D', 'Q', 'X'}) {
        const bool vm = op == 'Q' || op == 'X';
        g_assert_cmpstr(pane_action(f.leaf, op), ==, vm ? "No saved VM disks" : "No saved sandboxes");
    }
    g_autofree gchar *root = sandbox_root();
    g_autofree gchar *dir = g_build_filename(root, "example", nullptr);
    g_autofree gchar *conf = sandbox_conf_path(dir);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(conf, "saved=1\n", -1, nullptr));
    for (char op : {'O', 'D'}) {
        g_idle_add(+[](gpointer parent) -> gboolean {
            g_autoptr(GList) windows = gtk_window_list_toplevels();
            for (GList *it = windows; it; it = it->next) {
                if (GTK_IS_DIALOG(it->data) && gtk_window_get_transient_for(GTK_WINDOW(it->data)) == parent) {
                    gtk_dialog_response(GTK_DIALOG(it->data), GTK_RESPONSE_CANCEL);
                    return G_SOURCE_REMOVE;
                }
            }
            g_error("Missing workspace picker");
        }, f.window);
        g_assert_cmpstr(pane_action(f.leaf, op), ==, op == 'O' ? "Open canceled" : "Delete canceled");
    }
    g_assert_cmpint(unlink(conf), ==, 0);
    rmdir(dir);
    rmdir(root);
    g_clear_object(&app.notebook);
}

static void sandbox_exit_restores_regular()
{
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *sandbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *sandbox_term = vte_terminal_new();
    GtkWidget *regular = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *regular_term = vte_terminal_new();
    g_object_set_data(G_OBJECT(sandbox), "term", sandbox_term);
    g_object_set_data(G_OBJECT(regular), "term", regular_term);
    gtk_box_pack_start(GTK_BOX(sandbox), sandbox_term, TRUE, TRUE, 0);
    GtkWidget *header = gtk_label_new("host");
    g_object_set_data(G_OBJECT(regular), "header", header);
    gtk_box_pack_start(GTK_BOX(regular), header, FALSE, FALSE, 0);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(overlay), regular_term);
    gtk_box_pack_start(GTK_BOX(regular), overlay, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(page), regular, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(window), page);
    gtk_widget_show_all(window);
    Fixture::pump();

    g_assert_true(enter_workspace(regular, sandbox));
    g_assert_true(parked_shell(sandbox) == regular);
    g_object_set_data(G_OBJECT(sandbox), "host-visible", GINT_TO_POINTER(1));
    g_assert_true(leaf_term(sandbox) == regular_term);
    workspace_status(sandbox, "Pausing");
    g_object_ref(regular);
    detach_shell(sandbox, regular);
    g_assert_null(g_object_get_data(G_OBJECT(sandbox), "workspace-status"));
    g_assert_true(restore_sandbox_pane(sandbox, regular));
    g_object_unref(regular);
    g_assert_true(leaf_term(regular) == regular_term);
    g_assert_true(gtk_widget_get_visible(regular));
    GList *children = gtk_container_get_children(GTK_CONTAINER(page));
    g_assert_cmpuint(g_list_length(children), ==, 1);
    g_assert_true(children->data == regular);
    g_list_free(children);

    gtk_widget_destroy(window);
    Fixture::pump();
}

static void horizontal()
{
    Fixture f;
    f.feed("abcdef");
    f.key(GDK_KEY_Left);
    f.key(GDK_KEY_Left);
    f.key(GDK_KEY_Left);
    f.selected("def");
    f.key(GDK_KEY_Right);
    f.selected("ef");
    f.key(GDK_KEY_Right);
    f.key(GDK_KEY_Right);
    f.selected("");
    f.key(GDK_KEY_Left);
    f.selected("f");
    f.key(GDK_KEY_Escape, 0);
    f.selected("");
}

static void clicked_output()
{
    Fixture f;
    f.feed("abcdef\r\nshell$ ");
    f.click(2, 0);
    f.key(GDK_KEY_Right);
    f.selected("c");
    f.key(GDK_KEY_Right);
    f.selected("cd");
    f.key(GDK_KEY_Left);
    f.selected("c");
    f.key(GDK_KEY_x, 0);
    f.key(GDK_KEY_Left);
    f.selected(" ");
}

static void context_copy()
{
    Fixture f;
    f.feed("abcdef");
    f.key(GDK_KEY_Left);
    f.click(2, 0, GDK_BUTTON_SECONDARY);
    f.selected("f");
}

static void vertical_and_breaks()
{
    Fixture f;
    f.feed("abcdef\r\nxy\r\n123456\r\n\x1b[1;6H");
    f.key(GDK_KEY_Down);
    f.selected("f\nxy");
    f.key(GDK_KEY_Down);
    f.selected("f\nxy\n12345");
    f.key(GDK_KEY_Up);
    f.selected("f\nxy");
    f.key(GDK_KEY_Up);
    f.selected("");
}

static void unicode_and_wrap()
{
    Fixture f;
    f.feed("a界e\u0301");
    f.key(GDK_KEY_Left);
    f.selected("e\u0301");
    f.key(GDK_KEY_Left);
    f.selected("界e\u0301");
    f.key(GDK_KEY_Right);
    f.selected("e\u0301");
    f.key(GDK_KEY_Escape, 0);
    f.feed("\r\n");
    long cols = vte_terminal_get_column_count(f.vte);
    g_autofree gchar *line = g_strnfill(cols + 2, 'x');
    f.feed(line);
    for (long i = 0; i < 4; ++i)
        f.key(GDK_KEY_Left);
    f.selected("xxxx");
    for (long i = 0; i < 4; ++i)
        f.key(GDK_KEY_Right);
    f.selected("");
}

static void scrollback()
{
    Fixture f;
    vte_terminal_set_scrollback_lines(f.vte, 100);
    for (int i = 0; i < 20; ++i)
        f.feed("abcdefgh\r\n");
    GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(f.term));
    gtk_adjustment_set_value(scroll, gtk_adjustment_get_lower(scroll));
    f.pump();
    long top = static_cast<long>(gtk_adjustment_get_value(scroll));
    f.click(2, top);
    f.key(GDK_KEY_Right);
    f.selected("c");
}

static void drop_paths()
{
    gchar *uris[] = {
        const_cast<gchar *>("file:///tmp/a%20b.txt"),
        const_cast<gchar *>("file:///tmp/it%27s%24%28echo%20bad%29.txt"),
        const_cast<gchar *>("file://localhost/tmp/%E7%95%8C"),
        const_cast<gchar *>("https://example.com/no"),
        const_cast<gchar *>("file://remote.invalid/tmp/no"),
        const_cast<gchar *>("file:///tmp/no%0Acommand"),
        const_cast<gchar *>("file:///tmp/no%C2%9Bcontrol"),
        const_cast<gchar *>("file:///tmp/no%E2%80%AEoverride"),
        nullptr
    };
    g_autofree gchar *text = file_drop_text(uris);
    gint argc = 0;
    g_auto(GStrv) argv = nullptr;
    g_assert_true(g_shell_parse_argv(text, &argc, &argv, nullptr));
    g_assert_cmpint(argc, ==, 3);
    g_assert_cmpstr(argv[0], ==, "/tmp/a b.txt");
    g_assert_cmpstr(argv[1], ==, "/tmp/it's$(echo bad).txt");
    g_assert_cmpstr(argv[2], ==, "/tmp/界");
    g_assert_cmpint(text[strlen(text) - 1], ==, ' ');
    g_autofree gchar *empty = file_drop_text(nullptr);
    g_assert_cmpstr(empty, ==, "");
}

static void clipboard_policy()
{
    for (auto text : {"plain shell input", "tab\there", "café 界", "العربية", "👩‍💻"})
        g_assert_true(paste_policy(text) == PastePolicy::Allow);
    for (auto text : {"one\ntwo", "trailing\n", "line\u2028break", "line\u2029break"})
        g_assert_true(paste_policy(text) == PastePolicy::Confirm);
    for (auto text : {"text\033", "\ntext\033", "text\007", "text\r", "text\177",
                      "text\u009b", "text\u202e", "\xff"})
        g_assert_true(paste_policy(text) == PastePolicy::Reject);
}

static void appearance_restart()
{
    if (g_test_subprocess()) {
        const char *phase = g_getenv("T9_TEST_PHASE");
        const bool first = !strcmp(phase, "set");
        const bool clear = !strcmp(phase, "clear");
        load_appearance();
        show_prefs();
        auto *grid = GTK_GRID(gtk_bin_get_child(GTK_BIN(prefs_win)));
        auto button = [&](int row) { return gtk_grid_get_child_at(grid, 1, row); };
        for (int row = 0; row < 2; ++row) {
            GdkRGBA actual, expected;
            gdk_rgba_parse(&expected, row ? "rgba(16,32,48,0.5)" : "#12ab34");
            if (first) {
                gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(button(row)), &expected);
                g_signal_emit_by_name(button(row), "color-set");
            } else {
                gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(button(row)), &actual);
                g_assert_true(gdk_rgba_equal(&actual, &expected));
            }
        }
        const char *picture = g_getenv("T9_TEST_PICTURE");
        if (!first)
            g_assert_cmpstr(g_bgimg, ==, clear ? picture : nullptr);
        g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button(3))), ==, "No picture");
        g_assert_cmpint(gtk_widget_get_visible(button(3)), ==, clear);
        if (first) {
            gtk_button_clicked(GTK_BUTTON(button(2)));
            GList *windows = gtk_window_list_toplevels();
            GtkWidget *chooser = nullptr;
            for (GList *w = windows; w; w = w->next)
                if (GTK_IS_FILE_CHOOSER_DIALOG(w->data))
                    chooser = GTK_WIDGET(w->data);
            g_list_free(windows);
            g_assert_nonnull(chooser);
            g_assert_true(gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(chooser), picture));
            for (int i = 0; i < 25; ++i) {
                Fixture::pump();
                g_autofree gchar *selected = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
                if (g_strcmp0(selected, picture) == 0) break;
            }
            gtk_dialog_response(GTK_DIALOG(chooser), GTK_RESPONSE_ACCEPT);
            Fixture::pump();
            g_assert_cmpstr(g_bgimg, ==, picture);
            g_assert_true(gtk_widget_get_visible(button(3)));
        } else if (clear) {
            gtk_button_clicked(GTK_BUTTON(button(3)));
            g_assert_null(g_bgimg);
            g_assert_false(gtk_widget_get_visible(button(3)));
            g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(gtk_grid_get_child_at(grid, 2, 2))), ==, "None");
        }
        return;
    }
    g_autofree gchar *tmp = g_dir_make_tmp("terminal9-appearance-XXXXXX", nullptr);
    g_assert_nonnull(tmp);
    g_autofree gchar *picture = g_build_filename(tmp, "test picture.png", nullptr);
    g_autoptr(GdkPixbuf) pixel = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 1, 1);
    gdk_pixbuf_fill(pixel, 0xabcdefFF);
    g_assert_true(gdk_pixbuf_save(pixel, picture, "png", nullptr, nullptr));
    for (auto phase : {"set", "clear", "check"}) {
        g_auto(GStrv) env = g_get_environ();
        env = g_environ_setenv(env, "XDG_CONFIG_HOME", tmp, TRUE);
        env = g_environ_setenv(env, "T9_TEST_PICTURE", picture, TRUE);
        env = g_environ_setenv(env, "T9_TEST_PHASE", phase, TRUE);
        g_test_trap_subprocess_with_envp(nullptr, env, 10000000, G_TEST_SUBPROCESS_DEFAULT);
        g_test_trap_assert_passed();
    }
    for (auto name : {"text-color", "background-color", "background-picture"}) {
        g_autofree gchar *path = g_build_filename(tmp, "terminal9", name, nullptr);
        unlink(path);
    }
    unlink(picture);
    g_autofree gchar *dir = g_build_filename(tmp, "terminal9", nullptr);
    rmdir(dir);
    rmdir(tmp);
}

static void workspace_progress()
{
    Fixture f(true);
    auto *pane = G_OBJECT(f.leaf);
    auto *title = gtk_label_new("VM");
    gtk_box_pack_start(GTK_BOX(f.leaf), title, FALSE, FALSE, 0);
    g_object_set_data(pane, "term", f.term);
    g_object_set_data(pane, "title-label", title);
    g_object_set_data(pane, "pane-mode", GINT_TO_POINTER(PANE_VM_GUI));
    g_autofree gchar *root = vm_root();
    g_autofree gchar *dir = g_build_filename(root, "progress", nullptr);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_object_set_data(pane, "vm-dir", dir);
    app.notebook = gtk_notebook_new();
    g_object_ref_sink(app.notebook);
    g_autofree gchar *disk = g_build_filename(dir, "terminal9-vm-encrypted.qcow2", nullptr);
    g_assert_true(g_file_set_contents(disk, "", 0, nullptr));
    for (char op : {'V', 'U', 'O', 'Q'}) {
        bool opening = op == 'O' || op == 'Q';
        if (opening) {
            sandbox_conf_set(dir, "saved", "1");
            g_object_set_data(pane, "vm-kept", GINT_TO_POINTER(1));
        }
        g_object_set_data(pane, "expected", GINT_TO_POINTER(op));
        g_timeout_add(650, +[](gpointer pane) -> gboolean {
            auto *label = GTK_WIDGET(g_object_get_data(G_OBJECT(pane), "workspace-status"));
            char op = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(pane), "expected"));
            const char *expected = op == 'V' ? "Saving" : op == 'U' ? "Pausing" : "Opening";
            g_assert_cmpstr(static_cast<const char *>(g_object_get_data(G_OBJECT(label), "status-text")), ==, expected);
            g_assert_true(gtk_widget_get_parent(label) == gtk_widget_get_parent(leaf_term(GTK_WIDGET(pane))));
            g_assert_cmpfloat(gtk_widget_get_opacity(GTK_WIDGET(label)), ==, 0);
            g_autoptr(GList) windows = gtk_window_list_toplevels();
            for (GList *it = windows; it; it = it->next) {
                if (GTK_IS_DIALOG(it->data) && gtk_window_get_transient_for(GTK_WINDOW(it->data)) ==
                    GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(pane)))) {
                    gtk_dialog_response(GTK_DIALOG(it->data), GTK_RESPONSE_CANCEL);
                    return G_SOURCE_REMOVE;
                }
            }
            g_error("Missing workspace dialog");
        }, pane);
        g_assert_cmpstr(pane_action(f.leaf, op), ==, opening ? "Open canceled" : "Save canceled");
        g_assert_null(g_object_get_data(pane, "workspace-status"));
    }
    g_clear_object(&app.notebook);
    unlink(disk);
    g_autofree gchar *request = g_build_filename(dir, ".terminal9-vmpause-request", nullptr);
    for (int attempt = 0; attempt < 2; ++attempt) {
        g_assert_true(g_str_has_prefix(pane_action(f.leaf, 'U'), "Saving VM memory"));
        f.feed("prompt$ ");
        auto *label = GTK_WIDGET(g_object_get_data(pane, "workspace-status"));
        g_assert_cmpstr(static_cast<const char *>(g_object_get_data(G_OBJECT(label), "status-text")), ==, "Pausing");
        g_assert_cmpint(unlink(request), ==, 0);
        f.feed("\033]666;vte.ext.terminal9.pausefailed!\033\\");
        g_assert_null(g_object_get_data(pane, "workspace-status"));
    }
    g_autofree gchar *conf = sandbox_conf_path(dir);
    unlink(conf);
    rmdir(dir);
    rmdir(root);
}

static void vm_loading()
{
    for (const char *ready : {"kodachi login: ", "user@host:~$ ",
                              "\033]666;vte.ext.terminal9.editor=1\033\\",
                              "\033]666;vte.ext.terminal9.vmready=1\033\\"}) {
        Fixture f(true);
        f.feed("previous output\r\nprevious line\r\n");
        reset_terminal(f.term, FALSE, TRUE);
        GtkWidget *label = add_vm_loading(f.term);
        gtk_widget_show(label);
        g_object_add_weak_pointer(G_OBJECT(label), reinterpret_cast<gpointer *>(&label));
        f.feed("booting\r\n");
        long col, row;
        vte_terminal_get_cursor_position(f.vte, &col, &row);
        g_assert_cmpfloat(cursor_view_row(f.term, row), ==, 1);
        g_assert_cmpfloat(gtk_widget_get_opacity(label), ==, 0);
        g_usleep(550000);
        Fixture::pump();
        g_assert_cmpfloat(gtk_widget_get_opacity(label), ==, 1);
        g_usleep(550000);
        Fixture::pump();
        g_assert_cmpfloat(gtk_widget_get_opacity(label), ==, 0);
        f.feed("still booting\r\n");
        g_assert_cmpfloat(gtk_widget_get_opacity(label), ==, 0);
        f.feed(ready);
        g_assert_null(label);
        f.feed("more output\r\n");
    }
}

int main(int argc, char **argv)
{
    g_autofree gchar *data = g_dir_make_tmp("terminal9-data-XXXXXX", nullptr);
    g_assert_nonnull(data);
    g_setenv("XDG_DATA_HOME", data, TRUE);
    gtk_init(&argc, &argv);
    register_editor_property();
    shortcuts_reset();
    g_test_init(&argc, &argv, nullptr);
    g_test_add_func("/vm/loading", vm_loading);
    g_test_add_func("/workspace/progress", workspace_progress);
    g_test_add_func("/selection/horizontal", horizontal);
    g_test_add_func("/selection/clicked-output", clicked_output);
    g_test_add_func("/selection/context-copy", context_copy);
    g_test_add_func("/selection/vertical-and-breaks", vertical_and_breaks);
    g_test_add_func("/selection/unicode-and-wrap", unicode_and_wrap);
    g_test_add_func("/selection/scrollback", scrollback);
    g_test_add_func("/drop/paths", drop_paths);
    g_test_add_func("/clipboard/policy", clipboard_policy);
    g_test_add_func("/privacy/scrollback-and-clear", private_output);
    g_test_add_func("/sandbox/exit-restores-regular", sandbox_exit_restores_regular);
    g_test_add_func("/appearance/restart", appearance_restart);
    g_test_add_func("/workspace/pickers", workspace_pickers);
    int result = g_test_run();
    g_autofree gchar *dir = g_build_filename(data, "terminal9", nullptr);
    rmdir(dir);
    rmdir(data);
    return result;
}
