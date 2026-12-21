# Writing a Terminal9 Plugin

Terminal9 has two plugin types, and they compose:

- **Bash plugins** — `*.bash` files sourced into every interactive Bash pane.
  They define shell functions, aliases, and (for graphical plugins) the
  launcher that starts a plugin window.
- **Native plugins** — `*.so` shared modules implementing the ABI in
  `plugins/terminal9-native-plugin.h`. A selected native module takes over the
  entire Terminal9 window; the ordinary terminal UI is not created.

A minimal plugin is a single `.bash` file. A graphical plugin like ClientWeb
is a `.bash` *launcher* plus a `.so` *module* plus a cleanup manifest. This
document walks through both, then the combined launcher+module pattern.

## Part 1 — A Bash-only plugin

### Step 1: write the file

A Bash plugin is any `.bash` file. Everything it defines lands in the pane's
shell environment. Convention: prefix symbols with `terminal9_` or the plugin
name to avoid collisions.

```bash
# my-plugin.bash
terminal9_hello() {
    printf 'Hello from a Terminal9 plugin.\n'
}
```

The bundled `plugins/example.bash` is exactly this.

### Step 2: install it

Either drop the file into the user plugin directory:

```sh
install -m755 my-plugin.bash ~/.config/terminal9/plugins/
```

or, from inside a Terminal9 Bash pane:

```sh
plugin /path/to/my-plugin.bash
```

`plugin` copies the file into `~/.config/terminal9/plugins` and sources it in
the current pane; the copy loads automatically in later panes.

### Step 3: verify

```sh
list plugins        # shows plugins loaded in this pane
terminal9_hello     # run it
```

### Loading rules worth knowing

Plugins are sourced in interactive panes from four directories, in order:

1. `$TERMINAL9_RESOURCE_ROOT/plugins` (bundled/system)
2. `$TERMINAL9_SOURCE_ROOT/plugins` (build tree)
3. `$TERMINAL9_PLUGIN_DIR` (optional extra directory)
4. `~/.config/terminal9/plugins` (user plugins)

Files load alphabetically. If two directories contain the same filename, the
later directory's copy wins; different filenames all load. Plugins are not
loaded inside the separate `9vm` guest.

### Reinstalling a bundle in an active pane

Starting with `3.1`, put `# terminal9-reload-on-install` on the
first line of a Bash launcher to rerun its installer on every authenticated
`plugin` install. This lets a bundle restore missing sidecars even when the
launcher matches the installed copy. Make the installer safe to repeat.
Recreating a deleted launcher also reloads it in the current pane.

### Step 4 (optional): cleanup manifest

If your plugin installs sidecars — a `.so`, resource directories, saved data —
ship a manifest next to the launcher so `delete plugins` removes them. The
installer writes `my-plugin.bash.manifest` into the plugin directory:

```text
terminal9-plugin-cleanup-v1
file my-plugin.so
dir my-plugin-resources
data org.example.myplugin
```

- `file`/`dir` name direct children of the plugin directory
- `data` names a direct child of `terminal9/plugin-data`
- Paths, `.`, `..` are rejected; declare only resources the plugin owns

`delete plugins` shows registered paths (including saved data) before
confirming. A launcher without a manifest removes only itself.

### Step 5 (optional): spawn windows and declare pane posture

A launcher plugin can open a Terminal9 window and choose the pane's network
posture by exporting markers into the window's exec environ — the window is
the pane's network lease writer, and the broker reads its environ:

```bash
TERMINAL9_WINDOW_PLUGIN=my-plugin \
TERMINAL9_PANE_PRIVATE=1 \
    "$terminal9_bin" &
```

`$terminal9_bin` is the host executable — `TERMINAL9_BIN` when set, else the
resolved binary (`/usr/bin/terminal9` or the build tree). `TERMINAL9_WINDOW_TARGET`
carries the window's initial target to `create_window_widget`.

| Marker | Effect |
|---|---|
| `TERMINAL9_PANE_GATE=on` | pane opens with per-connection network approval |
| `TERMINAL9_PANE_GATE=off` | pane opens ungated (explicit opt-out of the default gate) |
| `TERMINAL9_PANE_PRIVATE=1` | private pane: ungated, no broker log lines, `posture` reports `private` |

The marker flows window env → pane env → windows spawned inside, so child
panes inherit it. To propagate a *host* pane's live privacy state, query the
pane socket before exec:

```bash
if [[ $(9private status 2>/dev/null) == *": on" ]]; then
    export TERMINAL9_PANE_PRIVATE=1
fi
```

`terminal9-networkctl posture` reports `enabled|disabled|private` for a pane.

## Part 2 — A native `.so` plugin

The ABI is the single header `plugins/terminal9-native-plugin.h`. It is C++
source with an `extern "C"` entry point; a plain C module works equally.

### Step 1: implement the descriptor and entry point

Every module exports one symbol — `terminal9_native_plugin_init_v1` — that
returns a static descriptor:

```cpp
#include "terminal9-native-plugin.h"

static GtkWidget *create_window(const Terminal9NativeHostV1 *host,
                                GtkWidget *window,
                                const gchar *initial_target,
                                gboolean private_mode,
                                gpointer *instance_data,
                                GError **error)
{
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    /* ...build the widget tree that fills the window... */
    *instance_data = nullptr;   /* your per-window state */
    return root;
}

static void destroy_window(GtkWidget *widget, gpointer instance_data)
{
    /* free whatever instance_data points at */
}

static const Terminal9NativePluginV1 plugin = {
    TERMINAL9_NATIVE_PLUGIN_ABI_VERSION,  /* abi_version */
    sizeof(Terminal9NativePluginV1),      /* struct_size */
    "org.example.myplugin",               /* id — the TERMINAL9_WINDOW_PLUGIN key */
    "My Plugin",                          /* name */
    create_window,
    destroy_window,
};

extern "C" G_MODULE_EXPORT const Terminal9NativePluginV1 *
terminal9_native_plugin_init_v1(const Terminal9NativeHostV1 *host)
{
    /* Validate the host before handing back the descriptor. */
    if (!host || host->abi_version != TERMINAL9_NATIVE_PLUGIN_ABI_VERSION ||
        host->struct_size < sizeof(Terminal9NativeHostV1) ||
        !host->close_window || !host->show_message || !host->add_menu ||
        !host->add_accelerator)
        return nullptr;                   /* refuse: incompatible host */
    return &plugin;
}
```

`create_window_widget` is called once per takeover window. Its returned
widget fills the window's entire application area until destroyed;
`destroy_window_widget` cleans up `instance_data`. `private_mode` mirrors the
pane privacy flag — honor it (e.g. no history writes).

### Step 2: use the host API

`Terminal9NativeHostV1` is the only surface into the host:

```c
void      (*set_window_title)(GtkWidget *window, const gchar *title);
void      (*close_window)(GtkWidget *window);
GtkWidget *(*add_menu)(GtkWidget *window, const gchar *id,
                       const gchar *label);
void      (*add_accelerator)(GtkWidget *window, GtkWidget *menu_item,
                             const gchar *accelerator);
gchar    *(*get_plugin_data_dir)(const gchar *plugin_id);
void      (*show_message)(GtkWidget *parent, const gchar *title,
                          const gchar *message);
```

- `add_menu` reuses a host menu with the same `id`, or adds a plugin menu —
  integration without forking the chrome
- `get_plugin_data_dir` returns a safe per-plugin config directory (same base
  the `data` manifest entries reference)
- Everything else is ordinary GTK: signals, widgets, your own event loop work

#### Menus: title bar and right-click

**Title-bar (menubar) menus.** `add_menu(window, id, label)` returns the
`GtkMenu*` shell for a top-level menu — append `GtkMenuItem`s to it directly:

```cpp
GtkWidget *menu = host->add_menu(window, "myplugin", "_MyPlugin");
if (menu) {
    GtkWidget *item = gtk_menu_item_new_with_mnemonic("_Do Thing");
    g_signal_connect(item, "activate", G_CALLBACK(do_thing), instance);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    host->add_accelerator(window, item, "<Control><Shift>d");
    gtk_widget_show(item);   /* append does not show */
}
```

- Host menus are keyed by a `terminal9-menu-id` derived from their label:
  `_File`→`file`, `_Edit`→`edit`, `_Help`→`help`. Calling
  `add_menu(window, "edit", "_Edit")` returns the **existing** Edit submenu —
  your items merge into the host menu instead of adding another top-level
  entry.
- A new `id` creates a plugin top-level menu, inserted before Help (`"edit"`
  is special-cased to position ≤ 1).
- `label` accepts mnemonics (`_MyPlugin`). `add_accelerator` binds
  `"activate"` through the window's accel group with `GTK_ACCEL_VISIBLE`, so
  the shortcut renders in the menu.
- `add_menu` returns `nullptr` on windows without a menubar — guard it.

**Right-click menus.** Since 2.8.16 the host API has a context-menu hook:
`set_context_menu_populator` registers a callback the host invokes on
secondary click anywhere in the takeover window. The host hands you a fresh
empty `GtkMenu` and the pointer coordinates; append items, return `TRUE`,
and the host pops it up:

```cpp
static gboolean populate_menu(GtkWidget *, GtkWidget *menu, gdouble,
                              gdouble, gpointer data)
{
    GtkWidget *item = gtk_menu_item_new_with_mnemonic("_Refresh");
    g_signal_connect(item, "activate", G_CALLBACK(do_refresh), data);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    gtk_widget_show_all(menu);
    return TRUE;
}
/* in create_window_widget: */
if (host->struct_size >=
        offsetof(Terminal9NativeHostV1, set_context_menu_populator) +
            sizeof host->set_context_menu_populator &&
    host->set_context_menu_populator)
    host->set_context_menu_populator(window, populate_menu, instance);
```

Semantics:

- The callback fires on secondary click (`GDK_BUTTON_SECONDARY` press) —
  the host context menu never appears in takeover windows either way.
- Return `TRUE` with items appended → menu pops at the pointer. Return
  `TRUE` with an empty menu → the click is consumed, nothing shown.
- Return `FALSE` → the event propagates, so the module's own
  `button-press-event` handlers still work as a fallback or for
  widget-scoped menus.
- **Never read the field without the `struct_size` check.** On a host older
  than 2.8.16 the struct ends before it — a bare NULL check reads out of
  bounds. `offsetof(...)+sizeof(field)` is the append-only guard idiom.
- Passing `NULL` as the populator clears a registration.

On hosts older than 2.8.16 (no `set_context_menu_populator`), the DIY route
is connecting `button-press-event` on your root widget, testing
`ev->button == GDK_BUTTON_SECONDARY`, and calling
`gtk_menu_popup_at_pointer` yourself.

### Step 3: build the module

```sh
c++ -fPIC -shared -o my-plugin.so my-plugin.cpp \
    $(pkg-config --cflags --libs gtk+-3.0)
```

The bundled `plugins/native-example.cpp` is a complete reference (menus,
accelerators, host calls, cleanup); `make native-example-plugin` builds it.

### Step 4: validate the ABI

```sh
./tests/native-plugin-abi ./my-plugin.so
```

This dlopens the module, calls the entry point with a test host, and checks
the descriptor — same checks the host does at load. `make test` runs it
against the bundled example.

### Step 5: load it

Modules are discovered in the same four plugin directories as Bash plugins.
Point the host at your build tree and select the module by `id`:

```sh
TERMINAL9_NATIVE_PLUGIN_DIR=/path/to/dir \
TERMINAL9_WINDOW_PLUGIN=org.example.myplugin \
    ./terminal9
```

The window opens in takeover mode — no terminal widget, no panes; the module
owns the content area while Terminal9 keeps the titlebar and host menus.
Restart Terminal9 after adding, replacing, or removing a `.so`: modules are
dlopened once at startup.

### Step 6: declare posture (same as Bash)

Because the plugin window is the lease writer, the same markers apply —
export them before the window runs (launcher `export`, or `setenv` in the
module before the first lease write):

```sh
TERMINAL9_WINDOW_PLUGIN=org.example.myplugin \
TERMINAL9_PANE_PRIVATE=1 \
TERMINAL9_PANE_GATE=off \
    ./terminal9
```

If the module embeds a terminal pane, honor the flag app-side too:
scrollback `0`, a `· private` title marker, no history writes.
`putty-terminal9.c` is the reference implementation.

## The terminal9 section is required

Every plugin window must embed a terminal9 section — a terminal pane
running the host's interactive shell under the network launcher. It is the
plugin window's control point:

- **The pane's gate owns the window's network.** The pane registers with
  the broker; the join script in the pane rc moves the whole window tree
  into the pane's cgroup, so the plugin section's connections go through
  the terminal section's gate — not the spawning pane's.
- **The pane hosts approvals.** The `launch` monitor living in the pane is
  what pops the GTK approve dialog + sudo prompt for queued connections.
  A gated plugin window without a terminal section can never approve — its
  connections stall forever.
- **Embedded shells get vault semantics.** If the plugin runs its own
  interactive Bash shell (a `VteTerminal` with a custom rcfile, not the
  host's pane rc), source
  `${TERMINAL9_RESOURCE_ROOT:-/usr/share/terminal9}/terminal9-plugin-shell.bash`
  from that rcfile so it behaves like a Terminal9 pane: the history vault
  prompt appears at shell start, authenticating unlocks encrypted recall
  and saving, and **Esc** gives a memory-only session. `HISTFILE` is
  pinned to `/dev/null` either way — nothing reaches plaintext history —
  and `TERMINAL9_PLUGIN_VAULT=1` marks the pinning for later rc logic.
  The fragment is a no-op outside Terminal9, so a plugin shell launched
  standalone keeps normal history behavior.
- **The window is self-owned.** Launch it with `TERM9_OWNER` removed from
  the environment (`env -u TERM9_OWNER`) — `/proc/pid/environ` is exec-time,
  so no in-process `setenv` can un-stamp it — and stamp
  `TERM9_OWNER=<window pid>` into the embedded pane's spawn env. Then an
  ancestor window's close-child-windows (`Ctrl+Shift+B`) cannot reach the
  plugin window, while windows spawned from its terminal section chain
  under the plugin window.
- **The window's whole tree joins the pane cgroup.** The pane rc's join
  script needs to know which pane the window starts in — export the
  window's current `/proc/self/cgroup` leaf as `TERMINAL9_PANE_HANDOFF`
  when spawning the terminal section. Do not discover it by walking PPIDs:
  the window daemonizes (ppid 1) and the walk finds nothing, leaving
  subprocesses stranded in the spawning pane's gate.
- **The pane carries posture.** `TERMINAL9_PANE_PRIVATE`/`GATE` reach the
  pane env through it and propagate to windows spawned inside.

putty-terminal9.c, ssh-terminal-plugin.cpp, and clientweb-app.cpp are the
reference implementations (`spawn_control_shell` + self-owner stamping).

## Part 3 — The launcher + module pattern (what real plugins do)

ClientWeb, putty-terminal9, and ssh-terminal9 all ship the same shape:

1. `name-<ver>-terminal9.bash` — the launcher users `plugin`-install. It
   writes its own `.manifest`, registers the `.so` sidecar, cleans up
   strictly-older versions of itself, then spawns the window with
   `TERMINAL9_WINDOW_PLUGIN=<id>` and posture markers.
2. `name-<ver>.so` / `name-<ver>-native.so` — the ABI module, installed next
   to the launcher so `delete plugins` removes both.
3. `<launcher>.manifest` — lists `file <module>.so` and `data <plugin-id>`
   so removal is complete.

Key launcher details to copy:

- **Version the plugin ID** (`clientweb-2.5`, not `clientweb`) so old and new
  loaders can coexist during upgrade.
- **Forget only strictly-older versions** — compare with `sort -V`; an older
  copy loaded later must never delete a newer install (a 2.3 loader once
  deleted the 2.4 launcher this way).
- **Propagate privacy** by querying `9private status` before exec and
  exporting `TERMINAL9_PANE_PRIVATE=1` when it answers `on`.
- **Persist posture in the manifest era** — the markers ride the exec
  environ, so `export` them from the launcher, not the child.

### Kodachi pane requests

The `9vm-kodachi` Bash launcher installs the Python runner, native agreement
module and agreement text together. The runner opens the ABI v1 module with
`TERMINAL9_WINDOW_PLUGIN=9vm-kodachi` and passes the agreement path in
`TERMINAL9_WINDOW_TARGET`. The module writes `9vm-kodachi:ready` and, on
acceptance, `9vm-kodachi:agree` to stdout. These lines are specific to this
plugin. Disagree or closing the window cancels launch.

After authentication, consent and ISO selection, the runner connects to
`TERMINAL9_PANE_SOCKET` using a Unix stream socket. It sends one ASCII byte
and reads the host's text reply. The pane protocol is separate from the
[native ABI](ABI.md).

| Command | Byte | Terminal9 pane while QEMU runs |
| --- | --- | --- |
| `9vm` | `M` | Debian serial console |
| `9vm-gui` or `9vm gui` | `G` | Debian serial console with separate desktop |
| `9vm-kodachi` | `K` | Kodachi serial console |
| `9vm-kodachi gui` | `J` | Protected host shell with separate Kodachi desktop |

Terminal9 checks the pane mode and asks before replacing the shell. A startup
reply precedes disk unlock and guest boot. An empty reply, `No change` or
an unknown request triggers an upgrade message in the runner. For Kodachi,
the host records `guest=kodachi` in `sandbox.conf`. On reopen, the VM helper
loads the installed runner again. Keep the bundle and original ISO available.
See [Kodachi setup](VM.md#kodachi-xfce).

## Safety model

- Bash plugins are trusted shell code with the pane's permissions.
- Native modules run **in-process** with full host permissions — they can
  read process memory and crash Terminal9.
- `abi_version` and `struct_size` are validated before use; incompatible
  modules are skipped. Returning `nullptr` from the entry point is the
  sanctioned way to refuse an unexpected host.
