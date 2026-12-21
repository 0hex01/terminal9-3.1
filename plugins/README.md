# Terminal9 Bash Plugins

Step-by-step authoring guide for both plugin types: see `ABI_PLUGIN.md` at
the repository root.

Terminal9 sources regular `*.bash` files in these locations for interactive
Bash panes, in this order:

1. `$TERMINAL9_RESOURCE_ROOT/plugins` (bundled/system plugins)
2. `$TERMINAL9_SOURCE_ROOT/plugins` (build-tree plugins)
3. `$TERMINAL9_PLUGIN_DIR` (an optional extra plugin directory)
4. `${XDG_CONFIG_HOME:-$HOME/.config}/terminal9/plugins` (user plugins)

Files load alphabetically within each directory. If two directories contain
the same filename, the later directory's copy replaces the earlier one;
different filenames all load. A plugin is a Bash script; for example:

```bash
terminal9_hello() {
    printf 'Hello from a Terminal9 plugin.\n'
}
```

The bundled `example.bash` defines `terminal9_hello`. After installing a plugin,
open a new Terminal9 pane and run `terminal9_hello`.

From a Terminal9 Bash pane, install and load a plugin in one command:

```sh
plugin /path/to/my-plugin.bash
```

This copies the file into the user plugin directory and sources it in the
current pane; the copy loads automatically in later panes. `list plugins`
shows plugins loaded in the current pane. `delete plugins` presents
persistent user plugins for selection and confirmation. It removes the
selected launcher and any sidecar files, directories, or native-plugin data
declared in its `<launcher>.manifest`; a launcher without a manifest removes
only itself. Manifests use the `terminal9-plugin-cleanup-v1` format with safe,
relative `file`/`dir` entries and plugin IDs for `data` entries. Project or
system copies are not removed. Definitions already loaded in the current pane
remain until that pane closes; native modules unload when Terminal9 restarts.

The plugin's installer must write its cleanup manifest next to the installed
launcher; `plugin` copies only the Bash file. For example, `my-plugin.bash.manifest`:

```text
terminal9-plugin-cleanup-v1
file my-plugin.so
dir my-plugin-resources
data org.example.myplugin
```

`file` and `dir` name direct children of the user plugin directory; `data`
names a direct child of `terminal9/plugin-data`. Paths, `.` and `..` are
rejected. Declare only resources exclusively owned by this plugin.
Deletion shows the registered paths before confirmation, including saved
data. Symlinks inside a registered bundle are unlinked without following their
targets. Source checkouts, external caches, and downloads are outside this
manifest format and are retained.

Plugins are trusted shell code and run with the same permissions and isolation
as the pane. Do not install plugins you do not trust. Plugins are not loaded
inside the separate `9vm` guest.

## Native GTK Plugins

Terminal9 supports a second plugin type: an in-process GTK shared module
(`*.so`) implementing the ABI in `terminal9-native-plugin.h`. Modules are
loaded at startup from the same system, build-tree, optional, and user plugin
directories as Bash plugins. Set `TERMINAL9_WINDOW_PLUGIN=<id>` to let that
module take over the entire Terminal9 window. The ordinary terminal UI is not
created in takeover mode.

The host API provides window title/close helpers, integrated top-level menus
and menu accelerators, a safe per-plugin configuration directory, and an
information dialog. Native modules can use their own widget tree as the
window's complete application area while Terminal9 retains the native
titlebar, window controls, and host menus. The example module demonstrates
full-window takeover. Build it with
`make native-example-plugin`, then launch with
`TERMINAL9_NATIVE_PLUGIN_DIR` pointing at the directory containing the `.so`
and `TERMINAL9_WINDOW_PLUGIN=example.native`.

Native modules execute inside the Terminal9 process, with its full permissions.
They can access process memory and can crash the host. Install only code you
trust. The ABI version and descriptor size are checked before a module is used;
incompatible modules are skipped. Restart Terminal9 after adding, replacing, or
removing a native module.

## Kodachi VM

The separate `9vm-kodachi` 1.0 bundle targets Terminal9 `3.1`.
Install `9vm-kodachi.bash` with `plugin` from the complete built bundle.
Its ABI v1 module displays the agreement. The runner requests the serial
console with `9vm-kodachi` or the XFCE desktop with `9vm-kodachi gui`.
Keep the installed runner and original ISO available for `9vmopen`.

## ClientWeb

ClientWeb 2.0 is maintained in its own repository:
https://github.com/0hex01/clientweb_terminal9_plugin-2.0

Install its versioned Bash launcher from a Terminal9 pane:

```sh
plugin "/path/to/clientweb-2.0-terminal9.bash"
```

The 2.0 launcher uses the CEF native plugin ID `clientweb-2.0` and removes the
obsolete user-installed ClientWeb launcher and module as part of installation.
Terminal9 no longer bundles the old WebKit ClientWeb launcher.
