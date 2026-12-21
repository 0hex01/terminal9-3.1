# Terminal9 virtual machine

`9vm` replaces the current pane with a headless Debian 13 virtual machine.
The guest's serial console runs in the pane. `9vm-gui` or `9vm gui` provisions a desktop
variant instead: the same guest plus XFCE, LightDM auto-login to the
`terminal9` desktop, and Terminal9 itself installed from a payload tarball
on the cloud-init seed CD. The payload matches the host package, with the
maintainer APT repository as a fallback. The guest's
own Terminal9 has the full `9help` command set. QEMU's GTK display window
shows the desktop, and the serial console still runs in the pane. Each variant has its own prepared
base, so headless VMs stay small and provision quickly.

`9vm-gui` also passes a firmware flag the guest can read; a baked-in
`terminal9-desktop-setup` service checks it at every boot and installs the
desktop stack automatically if the guest has none — so even a guest
provisioned as headless self-converts the first time it is opened with
`9vm-gui` (first boot runs a long apt install before LightDM appears). This is separate
from `9sandbox`, which remains the offline bubblewrap sandbox described in
[SANDBOX.md](SANDBOX.md).

## First Debian launch

On each regular Terminal9 startup, a background check looks for the Debian
cloud image. If it is missing, Terminal9 downloads and SHA-512-verifies it
without blocking the window. This contacts `cloud.debian.org` over HTTPS; if
the download fails, Terminal9 still opens and retries on a later startup.
RAM sessions skip the check. Guest provisioning happens the first time `9vm`
is started.

Terminal9 downloads Debian's generic-cloud qcow2 image and verifies it against
Debian's published SHA-512 manifest. Cloud-init prepares a guest with a
`terminal9` account, passwordless `sudo`, console auto-login, and Terminal9's
host-control commands (`9save`, `9open`, `9delete`, `9vmopen`, `9vmdelete`,
`9vmpause`, `9vm`, `9vm-gui`, `9clear`, `9private`, `9help`) — run in the
serial console they drive the host pane over the virtio control port, and
inside the guest's own Terminal9 the pane-local commands act on the guest
pane instead. The `root` account password is `toor`. The image download is about 330 MiB and may
take several minutes.

The prepared guest configures DHCP on its QEMU network interface and installs
Debian 13's standard deb822 sources in
`/etc/apt/sources.list.d/debian.sources`. Cloud-init refreshes package indexes
during provisioning. The `terminal9` home is `/home/terminal9`, with
`Documents`, `Downloads`, `Projects`, and `Workspace` directories; a welcome
note is in `~/README.txt`, and the shell prompt shows the full current path.
If the VM was provisioned offline or package indexes are stale, run
`sudo apt update` before `sudo apt install PACKAGE`.

Before QEMU starts, the root-owned disk-key helper requests a fresh password
through the host's `sudo` policy using the masked askpass dialog. The password
is sent only to `sudo` and is not stored by Terminal9. The sudo timestamp is
cleared immediately after unlocking. Passwordless sudo is rejected.

The VM uses 4 GiB of guest RAM and a 24 GiB virtual disk. It uses KVM when
available and falls back to slower QEMU software emulation. Install the
`qemu-system-x86`, `qemu-utils`, `genisoimage`, and `ca-certificates` packages
on the host; the Terminal9 Debian package declares these dependencies.

## Kodachi XFCE

Install the `3.1` build from `terminal9-3.1.deb` and restart
Terminal9. The optional `9vm-kodachi` 1.0 plugin requires `7zip`, `fakeroot`,
`e2fsprogs`, `qemu-utils` and `qemu-system-x86`. Install `qemu-system-gui`
for the desktop. From a regular Terminal9 pane, run the following command
with the path to the built plugin bundle.

```bash
plugin ~/CascadeProjects/kodachi-1.0_plugin/9vm-kodachi.bash
```

Authenticate with sudo for installation and each launch. The installer and
launcher print the download links and destination folder when media is missing.
Visit the [official downloads page](https://kodachi.cloud/downloads/) and copy
one [Kodachi XFCE ISO](https://kodachi.cloud/downloads/download.php?f=xfce-iso)
into `~/.local/share/terminal9/9vm-kodachi/iso/`. If `XDG_DATA_HOME` is set,
use the folder printed by the plugin. Keep the original ISO for saved VMs.

On first launch, scroll to the end of the agreement to enable **Agree**.
Choose **Disagree** or close the window to cancel. Both modes share the
acceptance record until the agreement changes. Confirm pane replacement
and unlock the disk with your host password when prompted.

- `9vm-kodachi` opens the serial console. Guest login details appear above the first login prompt.
- `9vm-kodachi gui` opens XFCE in a separate QEMU window. The Terminal9 prompt runs commands on the **host**. Use the XFCE terminal for guest commands.

New VMs blink `Loading` at the terminal cursor during gaps in output. `9open` and `9vmopen` blink `Opening` at the cursor during selection and quiet stretches of startup or resume. It disappears at the login or shell prompt and stays off while the prompt is idle.

On X11, Terminal9 arranges the host prompt and QEMU side by side on launch and resume.
The terminal cursor shows a blinking `Saving` during a save and `Pausing` while QEMU writes the memory snapshot. Canceling either operation clears the indicator.

Run `9save` to keep disk changes or `9pause` to keep the running session.
Both commands work from the guest and the graphical VM's host prompt.
`exit` or `logout` requests shutdown and returns to a regular pane. Unsaved
workspaces are discarded. `9vmopen` restores the saved display mode and
checks the ISO against its recorded SHA-256 digest.

New Kodachi workspaces use a sparse 24 GiB LUKS-encrypted QCOW2 persistence
disk. The plugin creates the initial filesystem in memory. Terminal9 checks
the encryption format and disk with `qemu-img` before starting QEMU, including
on resume. Existing disks retain their capacity. The ISO, workspace name,
configuration and ISO digest remain readable.

## Virtual disks

The verified Debian image and prepared headless base are stored under
`~/.local/share/terminal9/vm/debian-13/` (or
`$XDG_DATA_HOME/terminal9/vm/debian-13/`). Each VM gets a separate qcow2
copy-on-write disk in `~/.local/share/terminal9/vms/`.

- Unsaved VM workspaces are discarded when the pane closes.
- Run `9save` in the guest to open the name/overwrite dialog and keep its disk.
- Run `9open` in a VM pane to select a different saved VM.
- Run `9vmopen` from a regular or VM pane to start a saved VM directly.
- Run `9vmpause`, `9pause`, `vmpause`, or `9vm-pause` inside a VM (or from the pane's host shell) to save
  RAM/device state, stop QEMU, and return to a regular pane. An unsaved VM
  prompts for a name first (the same dialog `9save` opens); `9vmopen`
  resumes directly to the frozen state — no boot. Paused VMs show
  `(paused)` in the open list.
- Run `9delete` in a VM or `9vmdelete` from a regular or VM pane to delete a saved disk,
  after confirmation.

VM overlays use QEMU's LUKS encryption. A root-owned per-user key is released
through sudo before QEMU starts; the key is held in `/dev/shm` only while the
VM runs. Legacy plaintext Debian disks are copied to an encrypted disk on first open.
The original remains as an unencrypted backup; remove it only after verifying
the encrypted copy. The per-user key is stored under `/var/lib/terminal9`;
back it up securely because losing it makes encrypted VM disks and pause
states unrecoverable.

`9vmpause` stores RAM/device state as an authenticated AES-GCM migration stream
in the VM workspace. It uses the same per-user key, so secrets that existed
only in guest memory are encrypted at rest too. The key is on the host, so this
does not protect against root access or offline theft of an unencrypted host
filesystem. Use full-disk encryption for that threat. After resuming, network
connections may need to be re-established because host-side NAT connections
are not preserved. Older saved VM guests do not gain the `9vmpause` command
automatically.
The prepared cloud-init base is versioned; new VMs get the current guest
commands, while existing saved VM disks are not modified automatically.

Typing `exit` at the guest's serial login shuts down the VM and returns to the
original host shell. Its history stays locked or unlocked as before. Closing the pane/window requests a guest
powerdown over a private local QMP socket; QEMU is isolated from the terminal's
process group so pane hangup cannot immediately kill it. If the guest does not
respond within 45 seconds, Terminal9 uses a termination fallback. Only saved
VM workspaces remain.
`Ctrl+C` is passed through the serial console to interrupt the foreground guest
program; it does not quit QEMU. At an idle shell prompt it clears the current
input line and leaves the VM running.

## Networking and host boundary

The guest uses QEMU user-mode NAT with outbound networking enabled by default.
There are no inbound port forwards. The host QEMU process remains in Terminal9's
per-pane network cgroup, which blocks non-loopback inbound connections. Network
requests and their remote effects are not rolled back when the VM exits. As
with any networked guest, it can contact reachable services through its
user-mode NAT gateway.

The VM does not mount host directories, the user's home, display sockets, or
desktop session sockets. Files written to a saved VM disk persist in that VM;
they do not modify host files. This is a VM boundary, not protection against
host compromise through a QEMU or kernel vulnerability.

The Debian desktop launched with `9vm-gui` runs an
XFCE desktop with LightDM auto-login. The display's virtual console
(`tty1`) also auto-logs in as `terminal9`, the same as the serial console
in the pane; there is no
password — the account is password-locked, and `sudo` is passwordless.
Exiting the shell on either console powers the VM off. A GUI VM keeps its
display preference when saved or paused: `9vmpause` closes the display
window along with QEMU, and `9vmopen` reopens it.
