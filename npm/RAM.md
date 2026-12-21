# RAM sessions

Run `9ram` from a Terminal9 pane to restart the current window in a volatile
session. After confirmation, Terminal9 verifies the password required by the
host's `sudo` policy. It opens the new window first, then closes the old one. The
new window runs with the host filesystem read-only and a temporary home,
configuration, cache, state, and working directory backed by `/dev/shm`.
When `exit` is entered in any shell in that window, the RAM window closes and
the supervisor opens a regular Terminal9 window again.

The session is intentionally disposable: files written under the temporary
home are removed when the RAM window exits. Existing files on the host can be
read, but writes to host files are blocked. Each regular RAM pane gets private
writable layers for `/usr`, `/etc`, `/var`, `/opt`, `/srv`, and the system
binary/library directories. Writes go to tmpfs, leaving the host copies intact.
The current Terminal9 window is replaced; other independent Terminal9 windows
are not restarted.

The RAM session preserves the launching user's `PATH`. System directories stay
read-only; custom executable directories under the host home are bound
read-only in their original order. Unsafe symlinks, the home directory itself,
and directories without executable files or suitable ownership/permissions are
skipped. No system binary directory is copied wholesale. Tools that rely on
other files in the original home (for example language toolchains or absolute
symlink targets outside their bin directory) may need additional setup in RAM.

Bash starts in memory-only history mode without prompting for sudo to unlock
the encrypted history. Commands can be recalled in that shell, but are not
saved; `9history` is unavailable.

Networking is **on by default** in regular RAM panes, using the host network
without Terminal9's destination approval prompts. APT downloads therefore
need no separate network-enable command. Explicit `9sandbox` and `9netns`
panes retain their existing network modes. Filesystem isolation still applies;
non-loopback inbound connections remain blocked by the pane's network
isolation. Remote network effects are not undone on exit.

`9vm` cannot be started from a RAM session. Start it from regular Terminal9 so
the guest's base image and saved qcow2 disks use the normal VM data directory.

## RAM-only package installs

Regular RAM panes run as UID 0 inside a nested user namespace, mapped to your
ordinary host user. The GUI keeps its original user identity.
`sudo` in a RAM pane is a compatibility wrapper that runs the
command with the pane's namespace privileges; no host password or host-root
access is involved:

- `sudo apt update` refreshes the pane's disposable package lists.
- `sudo apt install PACKAGE` and `sudo apt install ./FILE.deb` use normal APT
  dependency resolution and dpkg installation, including maintainer scripts.
- Installed binaries and libraries appear at normal paths such as `/usr/bin`
  and `/usr/lib` inside that pane. `sudo apt remove PACKAGE` removes the RAM copy.

The host package database is copied to RAM so installed host dependencies remain
visible, while package binaries are read from the host until replaced. Directory
metadata and the package database consume RAM at pane startup; downloaded
archives and installed files consume additional RAM. Each pane's installs are
independent and are discarded when its shell exits. Exiting any RAM shell also
closes the RAM window and reopens regular Terminal9, as before.

This requires bubblewrap 0.12 or newer and kernel support for rootless overlayfs.
Startup fails rather than falling back to host installation if setup fails.
Only one UID/GID is mapped: packages needing other owners, extra capabilities,
kernel modules, or a running system service manager may fail. System service
starts are denied through `policy-rc.d`; system service sockets and host PIDs
are hidden. Host APT integration hooks (such as service-restart scans) are
disabled in the RAM copy. Desktop sockets remain available for GUI applications,
so this is not a boundary against effects through the desktop session.
The RAM copy maps the `adm` log group to namespace GID 0 so APT can set log
ownership despite unmapped host groups; the host's `/etc/group` is unchanged.

This is a volatile-filesystem mode, not a promise that every byte stays in
physical RAM. Linux may swap tmpfs pages to disk. Network requests and actions
through the desktop session bus or other host services can also have persistent
effects outside the RAM filesystem. Close the RAM window if it cannot start;
the original window is left open unless the new window reports ready.
