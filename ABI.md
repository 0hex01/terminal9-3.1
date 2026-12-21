# Terminal9 Native Plugin ABI

Terminal9 can hand an entire application window to a native shared module. The
module is a `.so` loaded with `g_module_open`; it owns the window's content
area while Terminal9 keeps its chrome (header bar, menu bar, window life
cycle). The interface is a versioned C ABI defined in
`plugins/terminal9-native-plugin.h`, installed to
`/usr/include/terminal9/terminal9-native-plugin.h`.

- ABI version: `TERMINAL9_NATIVE_PLUGIN_ABI_VERSION` = **1**
- Entry point symbol: `terminal9_native_plugin_init_v1`
- Language: C-compatible (export with `extern "C"` from C++)
- Dependencies available to modules: GTK+ 3 (already loaded in the host)

## Module discovery

At startup `load_native_plugins()` scans these directories for regular files
ending in `.so`, in order:

1. `$TERMINAL9_RESOURCE_ROOT/plugins`
2. `$TERMINAL9_SOURCE_ROOT/plugins`
3. `$TERMINAL9_PLUGIN_DIR`
4. `$TERMINAL9_NATIVE_PLUGIN_DIR`
5. `${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins`

Each `.so` is opened with `G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL`, so a
module's symbols do not leak into the host or other modules. Files are sorted
before loading. Duplicate plugin IDs are ignored (the first loaded wins);
symlinks and non-regular files are skipped. Load failures are reported in the
GUI log and do not abort the session.

## Handshake and validation

Terminal9 resolves `terminal9_native_plugin_init_v1` from the module and calls
it with a pointer to the host descriptor:

```c
typedef const Terminal9NativePluginV1 *(*Terminal9NativePluginInitV1)(
    const Terminal9NativeHostV1 *host);
```

The function must return a pointer to a static
`Terminal9NativePluginV1` descriptor (it may also inspect/reject the host and
return `nullptr`). Terminal9 accepts the module only when all of these hold:

- `plugin->abi_version == TERMINAL9_NATIVE_PLUGIN_ABI_VERSION` (exact match)
- `plugin->struct_size` covers every field through `destroy_window_widget`
  (`G_STRUCT_OFFSET(..., destroy_window_widget) + sizeof(member)`)
- `plugin->id` is non-empty and contains only `[A-Za-z0-9._-]`
- `plugin->name` is non-null
- `plugin->create_window_widget` is non-null
- no already-loaded plugin uses the same `id`

Rejected modules are logged (`native plugin rejected (ABI/descriptor
invalid)`) and unloaded.

## `Terminal9NativeHostV1`

```c
typedef struct Terminal9NativeHostV1 {
    uint32_t abi_version;   /* host ABI version (= 1) */
    uint32_t struct_size;   /* sizeof the host struct actually provided */
    void (*set_window_title)(GtkWidget *window, const gchar *title);
    void (*close_window)(GtkWidget *window);
    GtkWidget *(*add_menu)(GtkWidget *window, const gchar *id,
                           const gchar *label);
    void (*add_accelerator)(GtkWidget *window, GtkWidget *menu_item,
                            const gchar *accelerator);
    gchar *(*get_plugin_data_dir)(const gchar *plugin_id);
    void (*show_message)(GtkWidget *parent, const gchar *title,
                         const gchar *message);
} Terminal9NativeHostV1;
```

Callback semantics:

| Member | Behavior |
|---|---|
| `set_window_title` | Sets the `GtkWindow` title; the header bar title follows the window title. Ignored unless `window` is a `GtkWindow`. |
| `close_window` | Destroys the plugin widget (running `destroy_window_widget`) and then the window. |
| `add_menu` | Returns the `GtkMenu` submenu for `id` on the window's menu bar, creating a top-level item labelled `label` (mnemonic) if none exists. Reuses the existing menu for a repeated `id`. `id == "edit"` inserts at position 1; other new menus are inserted before `_Help`. Returns `nullptr` when the window has no Terminal9 menu bar. |
| `add_accelerator` | Parses `accelerator` (e.g. `"<Control><Shift>e"`) and binds the menu item's `activate` signal in the window's plugin accel group. No-op for unparsable accelerators, non-menu-items, or missing accel group. |
| `get_plugin_data_dir` | Returns a newly-allocated path `~/.config/terminal9/plugin-data/<plugin_id>` created mode `0700`; caller frees. `plugin_id` must match the same `[A-Za-z0-9._-]` charset or `nullptr` is returned. |
| `show_message` | Shows a modal `GtkMessageDialog` (info, close button) transient for `parent`'s toplevel. `title` falls back to "Terminal9 Plugin". |

The host pointer is valid for the life of the process; plugins typically stash
it in their instance data.

## `Terminal9NativePluginV1`

```c
typedef struct Terminal9NativePluginV1 {
    uint32_t abi_version;
    uint32_t struct_size;
    const gchar *id;                        /* unique, [A-Za-z0-9._-] */
    const gchar *name;                      /* display name, window title */
    GtkWidget *(*create_window_widget)(const Terminal9NativeHostV1 *host,
                                       GtkWidget *window,
                                       const gchar *initial_target,
                                       gboolean private_mode,
                                       gpointer *instance_data,
                                       GError **error);
    void (*destroy_window_widget)(GtkWidget *widget, gpointer instance_data);
} Terminal9NativePluginV1;
```

| Member | Contract |
|---|---|
| `id` | Stable unique identifier; also used for `get_plugin_data_dir` and `data` cleanup-manifest entries. |
| `name` | Applied as the initial window title when the plugin takes over a window. |
| `create_window_widget` | Builds and returns the widget that fills the window's content area. `initial_target` is the plugin-defined launch argument (may be `nullptr`); `private_mode` requests non-persistent behavior; `instance_data` is an out-parameter handed back to `destroy_window_widget`; on failure return `nullptr` and optionally set `error` (its message is shown in the window). |
| `destroy_window_widget` | Called when the returned widget is destroyed (window close or `close_window`). Free `instance_data` here. May be `nullptr`. |

## Window takeover lifecycle

1. A plugin window is requested by launching Terminal9 with
   `TERMINAL9_WINDOW_PLUGIN=<plugin id>` in the environment (the bundled Bash
   launchers set this). `CLIENTWEB_INITIAL_URL` supplies `initial_target`;
   `CLIENTWEB_INITIAL_PRIVATE=1` supplies `private_mode`.
2. Terminal9 builds the chrome (header bar, minimal plugin-window menu bar)
   and calls `create_window_widget`. On success the widget is packed to fill
   the window, the title is set to `plugin->name`, and the GUI log records the
   takeover. On failure an error label (or the `GError` message) is shown
   instead.
3. While a plugin window is up, Terminal9's own terminal key/mouse handlers
   and tab logic are bypassed; the plugin window gets a reduced menu
   (File/Edit/View/Terminal/Help skeleton plus plugin menus via `add_menu`).
4. On `delete-event` or `close_window`, the plugin widget is destroyed first
   — invoking `destroy_window_widget(widget, instance_data)` — then the
   window. Modules are never `g_module_close`d at runtime; they unload with
   the process.

## ABI evolution rules

- Both structs carry `abi_version` + `struct_size`. The host requires an exact
  ABI-version match today; within a version, new fields are appended at the
  end and consumers check `struct_size` before touching them.
- Modules should copy only the host fields they need and tolerate a
  `host->struct_size` larger than their header's `sizeof`.
- A future ABI v2 will get a new entry symbol
  (`terminal9_native_plugin_init_v2`) rather than changing v1 semantics.

## Kodachi VM integration

Terminal9 `3.1` uses ABI v1 for the `9vm-kodachi` agreement
window. The host and plugin structs, callbacks and entry point match 3.1.
The launcher requests a VM through the pane socket after consent. Support
for ABI v1 alone does not establish that a host handles these requests.
See [Kodachi pane requests](ABI_PLUGIN.md#kodachi-pane-requests).

## Cleanup manifest

`delete plugins` removes a user launcher plus everything declared in its
sidecar `<launcher>.bash.manifest`. The format is line-based:

```
terminal9-plugin-cleanup-v1
file <leaf>          # file relative to the plugin dir, e.g. clientweb-2.2-native.so
dir  <leaf>          # directory relative to the plugin dir
data <plugin_id>     # removes ~/.config/terminal9/plugin-data/<plugin_id>
```

Rules enforced at deletion time: the first line must be the
`terminal9-plugin-cleanup-v1` header; each entry has exactly one kind and one
value; leaf names must be safe (no traversal); symlinked manifests and unsafe
plugin directories are refused. Unknown kinds abort the deletion.

## Reference implementation and test harness

- `plugins/native-example.cpp` — minimal plugin exercising every host
  callback (builds `native-example.so`).
- `tests/native_plugin_abi.cpp` — standalone checker:
  `native_plugin_abi PLUGIN.so` loads a module and validates the descriptor
  outside the full terminal.
- The shipping example of the full contract is ClientWeb
  (`clientweb-native.so`), which uses `create_window_widget`,
  `destroy_window_widget`, `add_menu`, `add_accelerator`,
  `get_plugin_data_dir`, `set_window_title`, and `close_window`.
