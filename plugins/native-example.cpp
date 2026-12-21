#include "terminal9-native-plugin.h"

namespace {

struct ExampleInstance {
    const Terminal9NativeHostV1 *host;
    GtkWidget *window;
    GtkWidget *entry;
};

void show_message(GtkWidget *, gpointer data)
{
    auto *instance = static_cast<ExampleInstance *>(data);
    const gchar *text = gtk_entry_get_text(GTK_ENTRY(instance->entry));
    instance->host->show_message(instance->window, "Example Plugin",
                                 text && *text ? text : "Native window plugin loaded.");
}

void close_window(GtkButton *, gpointer data)
{
    auto *instance = static_cast<ExampleInstance *>(data);
    instance->host->close_window(instance->window);
}

gboolean populate_context_menu(GtkWidget *, GtkWidget *menu, gdouble,
                               gdouble, gpointer data)
{
    auto *instance = static_cast<ExampleInstance *>(data);
    GtkWidget *show = gtk_menu_item_new_with_label("Show message");
    GtkWidget *close = gtk_menu_item_new_with_label("Close Terminal9");
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), show);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), close);
    g_signal_connect(show, "activate", G_CALLBACK(show_message),
                     instance);
    g_signal_connect(close, "activate", G_CALLBACK(close_window),
                     instance);
    gtk_widget_show_all(menu);
    return TRUE;
}

GtkWidget *create_window(const Terminal9NativeHostV1 *host, GtkWidget *window,
                         const gchar *, gboolean, gpointer *instance_data,
                         GError **)
{
    auto *instance = new ExampleInstance {host, window, nullptr};
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(root, 24);
    gtk_widget_set_margin_end(root, 24);
    gtk_widget_set_margin_top(root, 24);
    gtk_widget_set_margin_bottom(root, 24);

    GtkWidget *title = gtk_label_new("Terminal9 native window plugin");
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(root), title, FALSE, FALSE, 0);

    instance->entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(instance->entry),
                                   "This module owns the entire Terminal9 window");
    gtk_box_pack_start(GTK_BOX(root), instance->entry, FALSE, FALSE, 0);

    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *show = gtk_button_new_with_label("Show message");
    GtkWidget *close = gtk_button_new_with_label("Close Terminal9");
    gtk_box_pack_start(GTK_BOX(actions), show, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(actions), close, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), actions, FALSE, FALSE, 0);
    g_signal_connect(show, "clicked", G_CALLBACK(show_message), instance);
    g_signal_connect(close, "clicked", G_CALLBACK(close_window), instance);

    GtkWidget *menu = host->add_menu(window, "example", "_Example");
    if (menu) {
        GtkWidget *item = gtk_menu_item_new_with_label("Show message");
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
        g_signal_connect(item, "activate", G_CALLBACK(show_message), instance);
        host->add_accelerator(window, item, "<Control><Shift>e");
        gtk_widget_show(item);
    }
    if (host->struct_size >=
            offsetof(Terminal9NativeHostV1, set_context_menu_populator) +
                sizeof host->set_context_menu_populator &&
        host->set_context_menu_populator)
        host->set_context_menu_populator(window, populate_context_menu,
                                         instance);
    *instance_data = instance;
    return root;
}

void destroy_window(GtkWidget *, gpointer data)
{
    delete static_cast<ExampleInstance *>(data);
}

const Terminal9NativePluginV1 plugin {
    TERMINAL9_NATIVE_PLUGIN_ABI_VERSION,
    sizeof(Terminal9NativePluginV1),
    "example.native",
    "Example",
    create_window,
    destroy_window
};

} // namespace

extern "C" G_MODULE_EXPORT const Terminal9NativePluginV1 *
terminal9_native_plugin_init_v1(const Terminal9NativeHostV1 *host)
{
    if (!host || host->abi_version != TERMINAL9_NATIVE_PLUGIN_ABI_VERSION ||
        host->struct_size < sizeof(Terminal9NativeHostV1) ||
        !host->close_window || !host->show_message || !host->add_menu ||
        !host->add_accelerator)
        return nullptr;
    return &plugin;
}
