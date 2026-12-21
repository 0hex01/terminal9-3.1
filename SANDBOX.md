# Terminal9 sandbox

`9sandbox` replaces the current pane — not the whole window — with a shell
running inside a bubblewrap sandbox: private user, PID, mount, UTS, IPC and
(cgroup-try) namespaces, a stripped environment, and no inherited desktop
state. After confirmation, Terminal9 verifies the password required by the
host's `sudo` policy before entering. Run it again from the **Terminal** menu
("Replace with Sandbox") or type `9sandbox` in a pane and confirm.

The host shell stays open in the background with its current history lock state. Processes already running
elsewhere are **not** retroactively sandboxed. Type `exit` (or press Ctrl+D)
to return to the original host prompt. The sandbox workspace is deleted
unless it was saved (see below).

## Workspaces and save/open

Every sandbox is backed by a real host directory — its **workspace** —
under `~/.local/share/terminal9/sandboxes/` (or
`$XDG_DATA_HOME/terminal9/sandboxes/`). Writable locations inside the
sandbox are bind-mounted straight into that directory, so everything the
sandbox writes lands on the host:

- `/work` → the workspace root (home directory)
- `/work/share` → `share/` inside it — the file-exchange folder
- `/usr/local` → `usr-local/`
- `/opt` → `opt/`
- `/srv` → `srv/`

A `sandbox.conf` file in the workspace records pane state (`name`,
`created`, `saved`, `net`, `private`) so a reopened sandbox restores its
configuration — including re-requesting network access if it was on.

- **`9save`** — asks for a name and moves the workspace to
  `sandboxes/<name>`; the pane keeps running on the same files.
- **`9open`** — shows a picker of saved sandboxes and swaps this pane to
  run inside the chosen workspace. If the current pane is an unsaved
  sandbox you are asked to confirm its deletion first.
- **`9delete`** — shows the same picker and permanently deletes the
  chosen workspace after a confirmation. The sandbox you are currently
  running in is never listed.
- Unsaved workspaces are deleted automatically when the pane closes —
  the same as before, just at workspace granularity now.

The package ships a bundled **example** sandbox (with a small `sysmon`
monitor in `/work`) that is seeded into each user's sandboxes folder on
install; open it with `9open` to see a saved workspace in action.

## What is isolated

- **Filesystem** — the host home directory, runtime directory, session bus,
  SSH agent, display, and rc files are not visible. `/usr`, `/bin`, `/sbin`,
  `/lib`, and `/lib64` are read-only binds of the host system.
- **Processes** — private PID namespace; sandbox programs cannot see or
  signal host processes.
- **Identity** — runs as your own uid/gid (not root), all capabilities
  dropped (`--cap-drop ALL`), empty environment except the variables
  Terminal9 sets itself.
- **Network** — off by default, including loopback. See below.

## Filesystem layout

| Path | Backing | Notes |
|---|---|---|
| `/work` | workspace bind (rw) | Home (`HOME=/work`), `PS1` shows `sandbox:\w$`. Persists if the workspace is saved. |
| `/work/share` | `share/` in workspace | File-exchange folder — see below. |
| `/usr/local`, `/opt`, `/srv` | `usr-local/`, `opt/`, `srv/` in workspace | Writable install prefixes; installs persist if saved. |
| `/tmp` | tmpfs | Private, discarded on exit. |
| `/etc`, `/var` | tmpfs | Writable, with `/etc/resolv.conf` and `/etc/ssl/certs` still bound read-only from the host. Discarded on exit. |
| `/usr`, `/bin`, `/sbin`, `/lib*` | ro-bind | Host system, read-only. |
| `/run/net`, `/run/ui` | ro-bind | This pane's two control sockets only. |

### The workspace folder

The pane header shows the workspace's host path
(`terminal9 · sandbox · ~/.local/share/terminal9/sandboxes/<name>`) and it
is printed inside the terminal at startup so it can be copied. Drop files
into `share/` from the host (file manager, `cp`, drag-and-drop) and they
appear inside at `/work/share`; files written inside land directly in the
workspace on the host.

While a sandbox is running the workspace is live — edits on the host are
visible inside immediately. Closing an **unsaved** pane deletes the whole
workspace; `9save` first if you want to keep it.

## Networking

Networking starts **off**, including loopback — the sandbox has no network
at all until you ask for it:

- `9sandbox-net on` — sends a request to a host-side dialog requiring fresh
  sudo authentication. A sandbox program cannot approve its own request.
  Once enabled, individual destinations still go through the normal
  per-pane approval gate.
- `9sandbox-net off` — blocks traffic immediately, including existing
  connections, and clears old grants.
- `9sandbox-net status` — reports `off`, `pending`, or `on`.

If the host has no default route when the sandbox starts, it simply works
offline; reopen it when an uplink exists to request access. See
[NETWORK.md](NETWORK.md) for the approval model.

## Installing software

The sandbox has no root and never will — that is the point. Consequences:

- **Source installs work**: `./configure && make && make install` lands in
  the writable `/usr/local` (or `/opt`) tmpfs. Builds also work in `/work`.
- **`dpkg -i` / `apt install` cannot run** — they require real root and a
  real package database.
- **`9apt pkg [pkg...]`** downloads packages *and their dependencies* as
  `.deb` files into `/work/share/apt` using the host's package lists
  (bound read-only). It never installs anything. Needs network — run
  `9sandbox-net on` first if the sandbox is offline. Then extract with
  `9install`:

  ```sh
  9apt sl
  9install /work/share/apt/sl_*.deb
  /work/sl/usr/games/sl
  ```

- **`9install file.deb`** extracts a package's payload into `/work` without
  root (`dpkg-deb -x`), then lists the executables it contains so you can
  run them by full path. Put the `.deb` in the share folder first, then:

  ```sh
  9install /work/share/package.deb
  /work/package/usr/bin/thebinary
  ```

  If a binary cannot find libraries shipped inside the same package:

  ```sh
  LD_LIBRARY_PATH=/work/package/usr/lib /work/package/usr/bin/thebinary
  ```

  `9install -o DIR file.deb` chooses a different extraction directory.

## Other commands inside the sandbox

- `9private on|off|status` — disable/restore scrollback (marks the pane
  **private** in the header; the setting is saved in `sandbox.conf`).
- `9clear` — clear screen and scrollback.
- `9install` — described above.
- `9apt pkg [pkg...]` — download `.deb` packages and their dependencies
  into `/work/share/apt` (needs network; see "Installing software").
- `9save` — name and keep this sandbox's workspace.
- `9open` — reopen a saved sandbox in this pane.
- `9delete` — permanently delete a saved sandbox.

## Limits

This is process and filesystem isolation, **not** a virtual machine. The
sandbox shares the host kernel; there is no CPU, memory, or process-count
quota. Do not type host credentials into the sandbox shell or paste files
or secrets you intend to keep outside it. See [SECURITY.md](SECURITY.md)
for the full security notes.
