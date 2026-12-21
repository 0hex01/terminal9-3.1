# Terminal input and output

For pane-scoped network approvals, sudo password cancellation, and manual
broker installation, see [NETWORK.md](NETWORK.md).

## Session entry verification

Starting or reopening `9ram`, `9vm`, or `9sandbox` requires a fresh password
check through the host's `sudo` policy. `9ram` and `9sandbox` use the masked
askpass helper for a harmless `true` command and clear the sudo timestamp
immediately. For `9vm`, the root-owned key helper requests the password as part
of unlocking the disk and clears the timestamp immediately afterward. Terminal9
does not store the password. Passwordless sudo is rejected.

The Kodachi plugin requires sudo authentication to install and launch.
The VM key helper also authenticates on disk unlock, including `9vmopen`.
Guest login details apply only inside Kodachi. In graphical mode the
Terminal9 prompt is a host shell with access to host files.

Kodachi persistence disks use LUKS and paused RAM and device state use
AES-GCM. The ISO, workspace configuration and ISO digest remain readable.
See [virtual disks](VM.md#virtual-disks) for key storage and recovery.

`9ram` regular panes have networking on without approval prompts. Their shell
has UID 0 only within a user namespace mapped to the launching host user.
Writable package files and databases live on tmpfs, while host files remain
read-only. The RAM pane namespace hides host PIDs and system service sockets,
disables APT's host integration hooks, and denies service starts through
`policy-rc.d`.
Desktop sockets remain exposed for GUI use; external effects through these
sockets or the network are not rolled back. See [RAM.md](RAM.md) for package
compatibility and swap limitations.

VM qcow2 overlays use QEMU LUKS encryption. A root-owned per-user key is
released only through sudo and held in `/dev/shm` while QEMU runs. Paused
guest RAM/device state is stored as an AES-GCM-authenticated stream encrypted
with that key. Legacy plaintext disks are retained as backups after conversion;
they must be removed separately after the encrypted copy is verified. The
root-only key lives on the same host, so use full-disk encryption to protect
against offline theft and note that root access can unlock the VM data. Losing
the key makes encrypted VM disks and pause states unrecoverable.

Terminal9 rejects the entire paste if clipboard text contains an escape character,
another C0/C1 control (except tab or newline), or a bidirectional formatting
control. It does not silently rewrite a command. Single-line pastes, including
tabs, do not prompt. Multiline pastes require confirmation by default. Run
`9paste off` to skip the prompt across instances, `9paste on` to restore it,
or `9paste status` to check. The hidden-control block always applies to the Paste
menu, paste shortcuts and middle-button primary-selection paste. Local file
drops are shell-quoted; paths containing tabs, line breaks or rejected
controls are skipped.

Shell output still goes through VTE so colors, cursor movement and full-screen
programs work. Terminal9 does not use program-supplied titles for pane or tab
labels, and disables VTE hyperlinks and SIXEL graphics.

These controls do not make ordinary shell commands safe, guarantee that screen
contents are truthful, or sandbox a running program. Review commands before
pressing Enter. Depending on the foreground program, an approved multiline
paste may execute immediately.

## Bash history

Each interactive Terminal9 Bash pane requests fresh sudo authentication before
reading saved history or recording new commands. Press Esc at the password
prompt (no Enter needed) for a memory-only
session. A passwordless sudo rule is not accepted. `HISTFILE=/dev/null` in your
`.bashrc` disables persistence and the unlock prompt.

After authentication, Up Arrow and the bundled editor's history suggestions
work in the usual way. Legacy history is loaded into authenticated panes in
the same order shown by `9history`, but is not written back to the legacy file.
After Esc cancels authentication, safe legacy entries are loaded into RAM only;
the encrypted vault stays locked and the pane saves no new commands.
`9history` can review legacy rows as `[legacy]` and, after explicit
confirmation, encrypt remaining entries into the vault before truncating the
unchanged source file. The truncation is best-effort and cannot guarantee
physical erasure from SSDs, snapshots, backups, or other copies. Until you
confirm migration, the old file remains plaintext and other Bash sessions or
applications may still read it. A custom shell or startup script that manages
its own history is outside this policy.

Terminal9 writes new commands to `$XDG_STATE_HOME/terminal9/history.enc`
(`~/.local/state/terminal9/history.enc` by default) using AES-256-GCM. Each save
uses a new nonce and an atomic replacement under a lock shared by panes. The
vault keeps up to 16 MiB of recent history. It never falls back to a plaintext
history file. The shell-side process opens the vault files as your user. Only
the installed root-owned `history-helper` performs encryption and decryption.

Sudo provisions and reads a private 32-byte key at
`/var/lib/terminal9/history-keys/<numeric UID>`. Terminal9 rotates this key
every 90 days by default, preserves the most recent retired keys for decrypting
older vaults, and re-encrypts active history with the current key on the next
save. Back up this root-only directory securely if the history must be
recoverable. The helper retains keys in memory only for the unlocked session and
accepts bounded cryptographic requests over a private socket for the unlocked
session. Both ends verify the peer user ID. No user process receives the key,
and the root worker never opens a caller-specified vault file. Existing keys
and vaults are compatible. The shell necessarily holds recalled commands after
unlocking. This is encryption at rest, not protection against a compromised
running session, command logging, unencrypted swap, or hibernation images.

To reduce accidental leaks, Terminal9 filters commands that match common secret
patterns: sensitive key/value names, common provider token formats, passwords
in URLs or user arguments, bearer/basic authorization headers, private-key
blocks, and secret-related CLI flags. The command still runs, but Terminal9
prints a warning, skips saving it, and removes it from that authenticated
pane's recall list. This is a heuristic, not data-loss prevention: arbitrary
opaque values, command output, other shells, and application logs are not
covered. Previously saved entries are not retroactively scanned or removed;
review them with `9history`. Avoid putting credentials directly on a command
line.

Signed-artifact enforcement is enabled by default. Before unlocking history, the
root helper checks its own hash against
`/usr/libexec/terminal9-network/manifest.sha256` and refuses to run on mismatch.
`9signed-on` enforces this policy; `9signed-off` disables it after explicit sudo
authentication. Disabling enforcement allows modified privileged helpers to run
and should be used only for short-lived emergency recovery.

## Private output

`9private on` disables scrollback in this pane and marks its header **private**.
VTE cannot reduce scrollback to zero while retaining its old lines. If the
pane already has scrollback, Terminal9 asks before discarding it. The visible
screen remains. `9private off` resumes normal buffering; `9private status`
reports the setting. `9clear` clears the visible screen and scrollback. Both
actions are also in the context menu. Clear before turning privacy off if
sensitive text is still visible. This does not erase Bash history, copied text,
application logs or screenshots, and is not a secure memory wipe.

## Sandboxed pane

Run `9sandbox` and confirm to replace this pane, not the entire window.
The old shell and its screen are closed; existing detached processes are not
retroactively sandboxed. The new shell has a workspace-backed `/work` home, private process and
mount namespaces, no host home, display, session bus or SSH agent, and no
inherited desktop environment. `/work`, `/work/share`, `/usr/local`,
`/opt`, and `/srv` are bind-mounted from a per-sandbox workspace
directory under `~/.local/share/terminal9/sandboxes/` (shown in the pane
header and printed inside the sandbox at startup), so writes persist on
the host; `/etc` and `/var` are writable tmpfs mounts with the host's
`resolv.conf` and CA certificates still bound read-only, and `/tmp` is
private tmpfs — all discarded when the sandbox ends. `9save` keeps the
workspace under a chosen name and `9open` reopens it later; an unsaved
workspace is deleted when the pane or window closes. Package-manager
installs that need real root (`dpkg`, `apt`) cannot run inside the
sandbox; `9install file.deb` extracts a package's files into `/work`
instead so binaries can be run from there. Run `exit` to close the pane.

Networking starts **off**, including loopback. `9sandbox-net on` requests
fresh authentication in a host-side dialog; a sandbox program cannot approve
its own request. Once enabled, destinations still need normal per-pane
approval. `9sandbox-net off` blocks traffic immediately, including existing
connections, and clears old grants. `9sandbox-net status` reports `off`,
`pending` or `on`. With no host default route at startup, the sandbox works
offline; reopen it when an uplink exists to request access.

### Privileged-helper trust notes

Two accepted properties of the root helper surface are worth knowing:

- `enter` (the file-capability binary that joins a pane's network namespace)
  is a **per-user** capability, not per-pane: any process running as your
  uid can ask the broker for the namespace FD of any of *your* panes. It
  grants network-namespace membership only — no filesystem, cgroup, or
  privilege escalation — and the broker verifies the peer uid on every
  request.
- The broker control socket
  (`/run/terminal9-network/control`) is world-connectable so panes owned by
  any local user can activate their own broker instance. Connections are
  capped (`MaxConnections=64`, `MaxConnectionsPerSource=16`) and every
  request is bound to the connecting uid via `SO_PEERCRED`, so one user
  cannot affect another's panes — but on shared multi-user systems a local
  account can still consume broker resources.

This is process and filesystem isolation, not a virtual machine or a CPU
or process-count quota. It shares the host kernel. Do not type host credentials
into the sandbox shell or paste files or secrets you intend to keep outside it.
