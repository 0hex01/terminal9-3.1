#include "../plugins/terminal9-native-plugin.h"
#include <gmodule.h>
#include <cstdio>
#include <cstring>

static void close_window(GtkWidget *) {}
static void show_message(GtkWidget *, const gchar *, const gchar *) {}
static GtkWidget *add_menu(GtkWidget *, const gchar *, const gchar *)
{
    return nullptr;
}
static void add_accelerator(GtkWidget *, GtkWidget *, const gchar *) {}

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: native_plugin_abi PLUGIN.so\n");
        return 2;
    }
    GModule *module = g_module_open(argv[1],
        static_cast<GModuleFlags>(G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL));
    if (!module) {
        std::fprintf(stderr, "module load failed: %s\n", g_module_error());
        return 1;
    }
    gpointer symbol = nullptr;
    if (!g_module_symbol(module, TERMINAL9_NATIVE_PLUGIN_ENTRY, &symbol) ||
        !symbol) {
        std::fprintf(stderr, "native plugin entry point missing\n");
        g_module_close(module);
        return 1;
    }
    auto init = reinterpret_cast<Terminal9NativePluginInitV1>(symbol);
    Terminal9NativeHostV1 host {};
    host.abi_version = TERMINAL9_NATIVE_PLUGIN_ABI_VERSION;
    host.struct_size = sizeof(host);
    host.close_window = close_window;
    host.show_message = show_message;
    host.add_menu = add_menu;
    host.add_accelerator = add_accelerator;
    const Terminal9NativePluginV1 *plugin = init(&host);
    if (!plugin || plugin->abi_version != TERMINAL9_NATIVE_PLUGIN_ABI_VERSION ||
        plugin->struct_size < sizeof(*plugin) ||
        g_strcmp0(plugin->id, "example.native") != 0 ||
        !plugin->create_window_widget || !plugin->destroy_window_widget) {
        std::fprintf(stderr, "plugin descriptor failed ABI validation\n");
        g_module_close(module);
        return 1;
    }
    host.abi_version++;
    if (init(&host) != nullptr) {
        std::fprintf(stderr, "plugin accepted an unsupported ABI version\n");
        g_module_close(module);
        return 1;
    }
    std::puts("Native plugin ABI load and version checks passed");
    g_module_close(module);
    return 0;
}
