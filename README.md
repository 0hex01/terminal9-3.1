# Terminal9

Terminal9 is a Linux terminal emulator written in C++ with GTK 3 and VTE. It
supports tabs, nested split panes, scrollback, Bash history suggestions, and —
new in 2.4, extended in 2.5 — per-pane network isolation with explicit
connection approval, encrypted command history, private-output mode, and an
offline sandbox mode with a host share folder and `.deb` extraction. Version
2.7 introduced `9history` for browsing, migrating, deleting, and clearing
saved and legacy history, with matching 1-based positions while scrolling.
Version 2.8 added sandbox startup and exit fixes. Version 2.8.1 adds `9ram`
to restart the current window in a volatile RAM-backed environment. Version
2.8.2 broadens secret-like command filtering and separates the original
offline bubblewrap sandbox (`9sandbox`) from a headless virtual-disk VM (`9vm`).
Version 2.8.3 adds a Bash plugin interface for interactive panes.
Version 2.8.4 added a ClientWeb-specific X11 host. Version 2.8.5 gives
ClientWeb and future graphical plugins a versioned in-process GTK plugin ABI,
alongside the existing Bash plugin interface.
A selected native plugin can take over the entire Terminal9 window on both X11
and Wayland. Version 2.8.9 improves plugin upgrades and removal: updated
launchers reload in the current pane, and `delete plugins` removes registered
native modules, helpers, and plugin-specific configuration data. Version
2.8.11 asks for confirmation before running a command line that looks like it
contains a secret, and fixes history sync so every command from a multi-line
paste is filtered and saved. Version 2.8.20 lets a plugin declare its pane's
network posture — gate on/off or a private pane that leaves no broker log —
via environment markers (see [`NETWORK.md`](NETWORK.md)).

## Install (Debian/Ubuntu amd64)

The `.deb` is fully self-contained — it ships the terminal, all shell
integration, and the privileged network broker, and declares its own
dependencies:

```sh
sudo apt install ./terminal9-3.1.deb
```

That single command installs everything and activates the network broker
socket automatically. Launch `terminal9` from the application menu or run
`terminal9` in a shell.

## Panes and tabs

- **File menu** — new tab, new window, splits, close pane.
- **Right-click** inside the terminal for copy, paste, layout, and pane-mode
  actions.
- Each pane runs your configured shell (`$SHELL`, Bash when unset) in your
  home directory and gets its own network approval scope and pane ID.

## Plugins

Interactive Bash panes load `*.bash` plugins from the build-tree `plugins/`
folder, the installed plugin folder, an optional `TERMINAL9_PLUGIN_DIR`, and
`~/.config/terminal9/plugins` (or the corresponding `XDG_CONFIG_HOME` path).
Files load alphabetically; a later directory replaces an earlier plugin with
the same filename, and user plugins load last. Run
`plugin /path/to/plugin.bash` to persistently copy and load it in the current
pane. `list plugins` shows loaded plugins, and
`delete plugins` lets you select a persistent user plugin to remove. Deletion
also removes sidecar files and plugin data declared in a cleanup manifest;
project/system copies are not removed. Definitions already loaded remain
until the current pane closes, and native modules unload when Terminal9
restarts. See
[`plugins/README.md`](plugins/README.md) and `plugins/example.bash`.

Native plugins are in-process GTK modules with the `terminal9-native-plugin.h`
ABI. Launch one with `TERMINAL9_WINDOW_PLUGIN=<id>`; it owns the whole window
content and can build a complete application UI. They run with Terminal9's
permissions and must be trusted. Existing Bash plugins remain supported. See
[`plugins/README.md`](plugins/README.md).

A plugin window chooses its pane's network posture by exporting
`TERMINAL9_PANE_GATE=on|off` and/or `TERMINAL9_PANE_PRIVATE=1` before it
runs — the broker reads the pane lease writer's exec environ at
registration. Private panes are ungated, unlogged, and propagate to windows
and panes spawned inside them. `terminal9-networkctl posture` reports the
result. See "Plugin pane posture" in [`NETWORK.md`](NETWORK.md).

Plugins are trusted shell code and run with the pane's permissions and
isolation. Do not use plugins from sources you do not trust. The separate
`9vm` guest does not load host Terminal9 plugins.

## Keyboard shortcuts

| Action | Shortcut |
|---|---|
| New tab | Ctrl+Shift+T |
| New window | Ctrl+Alt+N |
| Split side by side | Ctrl+Shift+O |
| Split top and bottom | Ctrl+Shift+E |
| Focus next/previous pane | Alt+Arrow |
| Close pane or tab | Ctrl+Shift+W |
| Quit window | Ctrl+Shift+Q |
| Close windows spawned from this window | Ctrl+Shift+B |
| Close all other Terminal9 windows | Ctrl+Shift+N |
| Preferences | Ctrl+Shift+P |
| Zoom in / out / reset | Ctrl++ / Ctrl+- / Ctrl+0 |
| Fullscreen | F11 |
| Roll up to title bar | F12 |
| Copy / paste | Ctrl+Shift+C / Ctrl+Shift+V |
| Select text | Shift+Arrow |

Every binding above can be redefined in **Help → Keyboard Shortcuts**: click
a shortcut, press the new key combo, and Save. Overrides are stored in
`~/.config/terminal9/shortcuts.conf` and take effect immediately; Delete
removes them and restores the defaults. `9help` reflects your own keys.

Run `9help` in any pane for the full in-app reference.

## Network approval (new in 2.4)

Every pane's outbound connections are gated. When a program in a pane first
connects to a destination, Terminal9 shows a dialog with the protocol, IP,
port, and pane ID:

- **Approve…** — opens a masked sudo password dialog (fresh authentication;
  cached sudo credentials are not accepted). Grants that exact destination
  for that pane only.
- **Decline** or **Esc** — blocks the destination.

Unanswered requests expire after 45 seconds. Closing the pane revokes all its
grants.

### Pane network modes

| Command | Effect |
|---|---|
| *(default)* | Regular pane: host network, host loopback reachable, per-pane cgroup-scoped approval |
| `9netns` | Move pane into its own network namespace (pasta); `127.0.0.1` becomes pane-local |
| `9netns off` | Return the pane to the host network |
| `9gui <cmd>` | Run a program outside the pane's network cgroup (systemd user scope) so GUI apps and the local servers they spawn can accept inbound connections |
| `9history` | Browse encrypted and legacy history; mark entries with `d`, save changes with `s`, clear all with `c` then `y`, or quit with `q` |
| `9sandbox` | Replace the pane with an offline bubblewrap sandbox; verify password first |
| `9vm` | Replace the pane with a headless Debian VM using qcow2 and QEMU NAT; verify password first |
| `9vm-gui` or `9vm gui` | Start a Debian desktop in QEMU and keep the serial console in the pane |
| `9vm-kodachi` | Start the optional Kodachi plugin in the pane's serial console |
| `9vm-kodachi gui` | Open Kodachi XFCE in QEMU and use a protected host shell in the pane |
| `9ram` | Restart this Terminal9 window in a volatile RAM-backed session; verify password first |
| `9save` | Open the name/overwrite dialog for the current sandbox or VM disk |
| `9open` | Reopen saved sandbox/VM state; verify password before entering |
| `9delete` | Delete saved sandbox state, or a VM disk when run inside a VM |
| `9vmopen` | Open a saved VM disk from a regular or VM pane; verify password first |
| `9vmdelete` | Permanently delete a saved VM disk |
| `9vmpause` or `9pause` | Freeze encrypted RAM/device state and return to a regular pane; `9vmopen` resumes it (paused VMs show `(paused)`) |
| `9sandbox-net on` | Request network in the sandbox via host-side sudo approval |
| `9sandbox-net off` | Block sandbox traffic immediately |
| `9sandbox-net status` | Report `off`, `pending`, or `on` |
| `terminal9-networkctl status` | Show approval mode for this pane (no password) |
| `terminal9-networkctl disable` | Stop prompts in this pane only (sudo) |
| `terminal9-networkctl enable` | Require approval again, clearing prior grants (sudo) |

Run `9history` in a Terminal9 pane to browse the combined legacy and encrypted
history. Use Up/Down or Page Up/Page Down to scroll, `d` to mark the selected
entry, `u` to undo the last mark, `s` to review and confirm changes, `c` then
`y` to clear all history, or `q` to quit without saving. The command requests
the history unlock password.
Already-open shells keep their in-memory history; deleted entries disappear
from newly opened panes. Existing legacy history is shown as `[legacy]`.
Saving confirms a migration into the encrypted vault, then clears the plaintext
history file only if it has not changed since it was read. Secret-like entries
are excluded from persistence and removed from the authenticated pane's recall
list. Authenticated panes load legacy entries in the same order shown by
`9history`. On Esc, memory-only panes load safe legacy history into RAM only;
the encrypted vault stays locked and new commands are not saved. The legacy
source remains plaintext on disk until you confirm migration. Open a new pane
after deleting or migrating entries to refresh its line numbers.
While recalling commands with Up/Down, the right side of the input line shows
a display-only `# history line N` annotation; it is not added to the command.

The same moves are available under the **Terminal** menu. See
[NETWORK.md](NETWORK.md) for the security model, boundaries, and
troubleshooting, and [SANDBOX.md](SANDBOX.md) for the sandbox filesystem,
share folder, networking, and `9install` details.

## Sandboxed panes

`9sandbox` replaces one pane with an offline bubblewrap sandbox: private
namespaces, no host home or session state, read-only system binds, and a
real host **workspace** under `~/.local/share/terminal9/sandboxes/` backing
`/work`, `/work/share`, `/usr/local`, `/opt`, and `/srv` — so files and
installs persist when you `9save` the sandbox and `9open` it later.
Unsaved workspaces are deleted when the pane closes. Inside the sandbox,
`9apt pkg` downloads `.deb` packages with dependencies into the share
folder and `9install file.deb` extracts them without root. The package also
ships a bundled **example** saved sandbox (open it with `9open`) containing
a small `sysmon` monitor at `/work/sysmon`. Typing `exit` in the sandbox
returns the pane to a regular shell; unsaved workspace contents are discarded.
See [SANDBOX.md](SANDBOX.md).

## Virtual machines

VM and sandbox sessions retain the original host shell and its history lock state. `Loading`, `Opening`, `Saving`, and `Pausing` blink at the terminal cursor while waiting.

The distributed `terminal9-3.1.deb` contains package version `3.1`.
For Kodachi, install the separate plugin and supply the official XFCE ISO.
In desktop mode, type guest commands in QEMU. Use `9save` or `9pause` at
the Terminal9 host prompt to keep the VM before leaving. See the
[Kodachi setup and storage guide](VM.md#kodachi-xfce).

### Debian 13

`9sandbox` remains the offline bubblewrap sandbox. Use `9vm` for the separate
Debian 13 virtual machine: its serial terminal occupies the pane, QEMU runs
without a graphical display (`9vm-gui` opens one in a QEMU window), and the
guest has its own kernel and qcow2 disk.
QEMU user-mode NAT provides outbound networking by default; no host directories
or inbound ports are shared. Run `sudo apt update` before the first
`sudo apt install PACKAGE`.

Regular Terminal9 startup checks for the Debian cloud image and downloads it
in the background when missing; this does not block the window. The first
`9vm` launch prepares a headless serial-login guest.
Each VM workspace has its own copy-on-write disk.
Unsaved disks are discarded when the pane closes; run `9save` inside the VM to
keep one. Run `9open` from a VM to choose another saved VM, or `9vmopen` from
a regular pane. Saved VM overlays are encrypted using a root-managed per-user key;
legacy plaintext disks are retained as backups during conversion. `9vmpause`
freezes a VM's RAM/device state and returns to a regular pane; `9vmopen`
resumes it exactly where it left off, and paused VMs are marked `(paused)`
in the open list. See [VM.md](VM.md) for lifecycle and isolation details.

`9ram` starts a new Terminal9 window with a temporary home/config/cache on
`/dev/shm` and the host filesystem mounted read-only, then closes the current
window. Type `exit` in any RAM-window shell to close that window and reopen
regular Terminal9. Networking is on by default without destination approval
prompts. It preserves custom `PATH` directories read-only. Regular RAM
panes have namespace-root privileges: `sudo apt update`, `sudo apt install`, and
`sudo dpkg -i` operate on disposable filesystem layers and a RAM copy of the
package database. Installed programs run at their usual paths inside the pane
and disappear when it exits. RAM history stays in shell memory. This is a volatile filesystem
session, not a guarantee that data never reaches swap; network requests and
desktop-service actions can persist. See [RAM.md](RAM.md).

## Encrypted command history

Each interactive Bash pane requests fresh authentication to access the
encrypted history vault (AES-256-GCM). **Esc** starts a memory-only session:
safe legacy history is loaded into RAM if available, the encrypted vault stays
locked, and new commands are not saved. Up/Down browse history, Right Arrow
accepts gray inline suggestions one character at a time, and commands that
that match common secret patterns are not saved and are removed from recall.
This heuristic cannot recognize every opaque secret; avoid placing credentials
directly in commands. It does not retroactively scrub older saved entries;
review those with `9history`.

`9signed-on` / `9signed-off` / `9signed-status` control hash-verification
enforcement for the privileged history helper (on by default). See
[SECURITY.md](SECURITY.md).

## Privacy and input safety

- `9private on` disables scrollback in the pane and marks it **private**;
  `9private off` asks before re-enabling buffering. `9private status` reports
  the setting. `9clear` clears screen and scrollback.
- Multiline pastes ask for confirmation (`9paste on|off|status`). Clipboard
  content containing control or bidirectional-formatting characters is
  rejected outright.

## Appearance

Monospace 10 by default, up to 10,000 lines of scrollback per pane, word wrap
at pane edges. **Edit → Preferences** (Ctrl+Shift+P) sets font, text color,
background color, or background picture; preferences persist across restarts.
The package also ships `wrap` (word-wraps piped output) and formatting
wrappers for interactive `apt`, `apt-cache`, and `dpkg` queries.

## Build from source

See [BUILD.md](BUILD.md) for prerequisites, targets, packaging, and tests.
Quick version:

```sh
sudo apt install build-essential pkg-config libgtk-3-dev libvte-2.91-dev \
  libgnutls28-dev python3-gi gir1.2-gtk-3.0 python3-netfilterqueue \
  nftables iproute2 passt libcap2-bin sudo bubblewrap python3-cryptography \
  qemu-system-x86 qemu-utils genisoimage ca-certificates
make
./terminal9
make package   # builds terminal9-3.1.deb
```

For source installs that need the network broker without the deb, run
`sudo make install-network` (see NETWORK.md). `make test` runs the unit and
history tests; `sh tests/network-isolated.sh` exercises the real kernel
network paths in disposable namespaces.

## License

MIT — Copyright (c) 2026 Michael McClure (0hex01). See LICENSE.
