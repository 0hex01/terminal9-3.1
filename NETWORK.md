# Network approval for Terminal9 panes

Terminal9 offers these pane network modes:

- **Regular panes** stay on the host network, so `127.0.0.1` is the real host
  loopback and host-local services keep working. Each pane's processes are
  placed in a dedicated cgroup v2 and an nftables `socket cgroupv2` match
  scopes the approve/deny gate to that pane only. Loopback traffic and
  replies to tracked flows are exempt; inbound connections to pane listeners
  are dropped, except packets arriving on loopback (`iifname "lo"`), so
  local servers started inside a pane remain reachable by other host-local
  processes. For programs that must accept non-local inbound connections
  (e.g. a media server's remote control port), run them with `9gui`, which
  places the program in a transient systemd user scope outside the pane
  cgroup.
- **`9netns` (or Terminal menu → "Move to Network Namespace")** replaces the
  pane's shell with one inside its own Linux network namespace via pasta.
  `127.0.0.1` is then the pane's own loopback, not the host's.
- **`9sandbox` (or "Replace with Sandbox")** adds a bubblewrap filesystem
  sandbox on top of the namespace, offline by default. The sandbox has a
  persistent host workspace (save it with `9save`, reopen with `9open`),
  writable install prefixes, and `9install` for rootless `.deb` extraction
  — see [SANDBOX.md](SANDBOX.md).
- **`9ram` regular panes** default to the host network with no destination
  approval prompts. Outbound packets are allowed immediately; the pane's
  cgroup still blocks non-loopback inbound connections. Filesystem writes stay
  in RAM. Explicit `9netns` and `9sandbox` panes retain their modes above.
  See [RAM.md](RAM.md).

In approval-gated panes, for a new outbound destination, Terminal9
shows the protocol, numeric IP, port (for TCP/UDP), and pane ID. Decline or
press **Esc** to block it. **Approve…** opens a masked sudo password dialog;
**Esc there also cancels**, even after you've started typing. This applies to
Terminal9's prompts, not to password prompts implemented by other programs.

The first packets wait for the decision. Only a root-confirmed approval releases
them. Cached sudo credentials and passwordless sudo are not accepted by the
approval UI. No password is sent to the network broker. An approval covers
that exact destination in that pane, not a whole hostname or the other panes.
Closing the pane revokes its permissions, even if a background process survives.
The pane ID displayed at shell startup matches the approval prompt.

## Install

**Debian/Ubuntu `.deb` (recommended).** The package is self-contained: it ships
the broker, launchers, helpers, systemd units, and shell commands, declares its
dependencies, and its maintainer scripts grant the required file capability and
enable the broker socket. Installing is a single step:

```sh
sudo apt install ./terminal9-3.1.deb
```

`apt` installs the declared dependencies. The `postinst` script runs `setcap`, reloads systemd,
and enables `terminal9-network.socket`. Verify with:

```sh
systemctl status terminal9-network.socket
/usr/sbin/getcap /usr/libexec/terminal9-network/enter
```

`getcap` should report `cap_sys_admin,cap_setcap=ep` on the **installed,
root-owned** `enter` executable only. Removing the package disables and stops
the socket via `postrm`.

**Source build (advanced).** The project does not activate the broker
automatically from a source checkout. Until the broker and its entry helper are
installed, this build refuses to start an unprotected shell. Other applications
and existing Terminal9 processes are not changed.

Install dependencies, then build as your regular user in the project directory:

```sh
sudo apt install build-essential pkg-config libgtk-3-dev libvte-2.91-dev libgnutls28-dev \
  python3-gi gir1.2-gtk-3.0 python3-netfilterqueue nftables iproute2 passt libcap2-bin sudo \
  bubblewrap python3-cryptography util-linux
make terminal9 network/enter
```

Review the broker and `network/enter.c` before the privileged install. Use a
trusted checkout and build, not an unreviewed binary. Then run:

```sh
sudo make install-network
sudo systemctl daemon-reload
sudo systemctl enable --now terminal9-network.socket
systemctl status terminal9-network.socket
/usr/sbin/getcap /usr/libexec/terminal9-network/enter
./terminal9
```

`getcap` should report `cap_sys_admin,cap_setpcap=ep` on the **installed, root-owned**
`enter` executable only. This small launcher obtains a namespace descriptor
from the root broker, enters that namespace, drops its capabilities, closes
inherited descriptors, then executes the shell as the caller. Do not grant
capabilities to a checkout, interpreter, or shell. No passwordless sudo rule
should be added. Use `sudo make install` separately if you also want the
terminal executable and shell integration installed under `/usr/local`.

From inside a pane, `terminal9-networkctl disable` immediately turns off approval
prompts for that pane and its children. `terminal9-networkctl enable` restores
approval, starting with an empty destination list. Both changes request fresh
sudo authentication; Esc cancels. `terminal9-networkctl status` requires no
password. Other panes remain protected, new panes start protected, and closing
the pane discards its override. The broker stays running. To remove the
privileged component, remove its installed file
capability (`sudo setcap -r /usr/libexec/terminal9-network/enter`) before
uninstalling the helpers and units.

## Plugin pane posture

Plugin windows (native plugins like CLIentWeb, PuTTY Terminal, SSH Terminal,
or the standalone `clientweb-app`/`putty-terminal9-app`/`ssh-terminal-app`
binaries) hold the write end of their pane's network lease. When the pane
registers, the broker reads that writer's **exec environ** for two optional
markers — a plugin chooses its pane's posture by exporting them before its
window runs:

| Marker | Effect |
|---|---|
| `TERMINAL9_PANE_GATE=on` | Pane opens with per-connection approval enabled. |
| `TERMINAL9_PANE_GATE=off` | Pane opens ungated. |
| `TERMINAL9_PANE_PRIVATE=1` | Private pane: ungated, and the broker keeps the pane out of `broker.log`/journald; the mode socket's `posture` action reports `private`. |

Plugin panes open gated like any regular pane (since 2.8.17); a regular
pane ignores these markers and always starts gated. A
`TERMINAL9_PANE_GATE` declaration wins over the default either way —
a plugin opts into an ungated pane explicitly with `gate=off`.
Because environ is the exec-time snapshot, a running process cannot
retrofit a posture, and plugin panes blank the markers in their shell env
so a lease fabricated inside a pane cannot mint a privileged one.

`terminal9-networkctl posture` prints `enabled`, `disabled`, or `private`
for the current pane (unprivileged, like `status`).

**Inheritance.** The marker is ordinary environment: a private pane's
`TERMINAL9_PANE_PRIVATE=1` reaches every window it spawns, so plugin
windows opened inside a private pane register private panes of their
own, recursively. Loaders may also propagate a host pane's `9private`
state by exporting `TERMINAL9_PANE_PRIVATE=1` when `9private status`
answers on — the bundled plugins do exactly this.

**Plugin-side honoring.** The flag is also visible to the plugin app
(`getenv("TERMINAL9_PANE_PRIVATE")`), which should apply its own private
mode — the bundled plugins drop terminal scrollback to zero; see
`putty-terminal9.c` for the reference implementation. Apps that scrub
their own environ at startup (e.g. CEF) must capture the flag at process
entry and re-inject it into the pane's spawn env for inheritance to keep
working — `clientweb-app` shows how.

## Kodachi desktop networking

`9vm-kodachi gui` starts QEMU with user-mode NAT and a separate protected
host shell. The shell requests regular pane network policy from the broker.
Both broker connections follow the same pane lifetime. Commands at the
Terminal9 prompt use host networking. Commands inside XFCE use the guest
network. See [VM networking](VM.md#networking-and-host-boundary).

## Boundaries and troubleshooting

- The policy covers **direct outbound IP traffic**, including loopback and
  direct DNS packets in namespace modes. In regular (cgroup) panes loopback
  is exempt by design so host-local services remain reachable without
  approval — treat anything listening on host `127.0.0.1` as reachable from
  every pane. It does not mediate Unix-domain sockets, requests made by
  unrelated host services on a program's behalf, or processes already running
  elsewhere. A root administrator is trusted; this is not a general-purpose
  security sandbox.
- TCP, UDP, ICMP and ICMPv6 are supported. Unrecognized protocols, unsupported
  fragments and extension headers are dropped rather than passed unfiltered.
  Kernel neighbor discovery for the private virtual link and replies to
  tracked flows are not new destination approvals. Inbound port forwarding
  is disabled in namespace modes; in regular panes inbound packets to pane
  listeners are dropped by the pane's input chain, except loopback-originated
  packets which are accepted so pane-local servers stay reachable locally.
  The nftables
  `socket cgroupv2` match only covers socket-backed packets; exotic
  non-socket traffic from a regular pane is not filtered.
- Unanswered requests expire after 45 seconds. Declined destinations are
  suppressed for five seconds to avoid repeated retry prompts. Some clients
  may time out sooner and need to retry.
- The bridge requires `/dev/net/tun`, a usable host route, and Linux network
  namespace, nftables, NFQUEUE and cgroup v2 support; namespace modes also
  need pasta. A DNS configuration that points to
  a host loopback-only stub may need a reachable resolver in namespace modes.
  Broker failures do
  not fall back to an unfiltered network. Check `journalctl -u 'terminal9-network@*'`
  for startup errors. If a regular pane's broker dies, its cgroup is killed
  fail-closed; the pane's shell exits rather than running unfiltered. On a
  clean pane exit the cgroup kill is skipped so unrelated programs launched
  from the pane are not terminated.
- A new pane waits for its default routes. Run `ip -4 route get 208.80.153.224`
  to check the IPv4 route without sending packets. A router that also serves
  DNS is reached at its real address, not redirected to host loopback. Since
  pasta is a userspace transport bridge, a traceroute from a pane is not a
  reliable map of the physical hops from the host.
- Namespace-mode firewall rules are created **inside each pane's private
  network namespace**; regular-pane rules live in per-pane nftables tables
  (`t9cg_*`) matched by cgroup. The broker does not replace the host
  firewall.

## Tests without host installation

`make test` and `python3 tests/network_askpass.py` cover the history unlock and
masked network password prompt. With the network dependencies above, run
`sh tests/network-isolated.sh` to exercise real kernel packets, approvals and
revocation using private user, network and mount namespaces. On an X11 test
desktop, `sh tests/network-isolated.sh --desktop` additionally runs the actual
VTE shell and GTK approval flow. The desktop test substitutes a synthetic sudo
provider **only inside the disposable mount namespace**. It never asks for a
real password or installs a host service.
