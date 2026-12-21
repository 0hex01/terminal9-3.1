#ifndef TERMINAL9_NATIVE_PLUGIN_H
#define TERMINAL9_NATIVE_PLUGIN_H

#include <gtk/gtk.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TERMINAL9_NATIVE_PLUGIN_ABI_VERSION 1u
#define TERMINAL9_NATIVE_PLUGIN_ENTRY "terminal9_native_plugin_init_v1"

/* ---- Pane security posture (declared via the window's exec environ) ----
 *
 * A plugin window holds the write end of its pane's network lease, and
 * Terminal9's broker reads that writer's exec environ when the pane
 * registers. A plugin therefore chooses its pane's network posture by
 * exporting markers before its window runs (launcher export or setenv):
 *
 *   TERMINAL9_PANE_GATE=on    open the pane with per-connection network
 *                             approval enabled
 *   TERMINAL9_PANE_GATE=off   open ungated (plugin panes are gated like
 *                             regular panes unless declared otherwise)
 *   TERMINAL9_PANE_PRIVATE=1  private pane: ungated, absent from the
 *                             broker log, `posture` reports "private"
 *
 * Inheritance: the marker flows window env -> pane env -> windows spawned
 * inside, so panes and windows opened in a private pane stay private.
 * Loaders may also propagate a host pane's `9private` state by exporting
 * TERMINAL9_PANE_PRIVATE=1 when `9private status` answers on.
 * `terminal9-networkctl posture` reports enabled|disabled|private.
 * The embedded pane should honor the flag app-side too (no scrollback,
 * private label) — putty-terminal9.c has a reference implementation.
 */

/* Populate a context menu on secondary click in a takeover window. The
 * host passes a fresh empty GtkMenu and the pointer position in window
 * coordinates; append GtkMenuItems and return TRUE for the host to pop the
 * menu up at the pointer. Return FALSE to decline (the event then
 * propagates to the module's own handlers). */
typedef gboolean (*Terminal9NativeContextMenuPopulateV1)(
    GtkWidget *window, GtkWidget *menu, gdouble x, gdouble y,
    gpointer user_data);

/* The selected module owns the application area; Terminal9 retains its chrome.
 * struct_size allows append-only extension: fields below the original
 * layout are present only when struct_size covers them. */
typedef struct Terminal9NativeHostV1 {
    uint32_t abi_version;
    uint32_t struct_size;
    void (*set_window_title)(GtkWidget *window, const gchar *title);
    void (*close_window)(GtkWidget *window);
    /* Reuses a host menu with the same id, or adds a plugin menu if absent. */
    GtkWidget *(*add_menu)(GtkWidget *window, const gchar *id,
                           const gchar *label);
    void (*add_accelerator)(GtkWidget *window, GtkWidget *menu_item,
                            const gchar *accelerator);
    gchar *(*get_plugin_data_dir)(const gchar *plugin_id);
    void (*show_message)(GtkWidget *parent, const gchar *title,
                         const gchar *message);
    /* Since 2.8.15: register the takeover window's context-menu populator.
     * NULL clears it. Older hosts leave this field absent (struct_size
     * smaller than the full struct) — check before calling. */
    void (*set_context_menu_populator)(
        GtkWidget *window, Terminal9NativeContextMenuPopulateV1 populate,
        gpointer user_data);
} Terminal9NativeHostV1;

typedef struct Terminal9NativePluginV1 {
    uint32_t abi_version;
    uint32_t struct_size;
    const gchar *id;
    const gchar *name;
    /* Returned widget fills the window's content area until destroyed. */
    GtkWidget *(*create_window_widget)(const Terminal9NativeHostV1 *host,
                                       GtkWidget *window,
                                       const gchar *initial_target,
                                       gboolean private_mode,
                                       gpointer *instance_data,
                                       GError **error);
    void (*destroy_window_widget)(GtkWidget *widget, gpointer instance_data);
} Terminal9NativePluginV1;

typedef const Terminal9NativePluginV1 *(*Terminal9NativePluginInitV1)(
    const Terminal9NativeHostV1 *host);

#ifdef __cplusplus
}
#endif

#endif
