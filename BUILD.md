# Building Terminal9

## Prerequisites

### For the terminal itself

- A C++ compiler (`g++`), GNU Make, `pkg-config`, `patch`, XZ utils
- GTK 3 and VTE 2.91 development files, GnuTLS

Debian/Ubuntu:

```sh
sudo apt install build-essential pkg-config libgtk-3-dev libvte-2.91-dev \
  libgnutls28-dev xz-utils
```

### For the network stack (broker, isolated panes, encrypted history helper)

```sh
sudo apt install python3 python3-gi gir1.2-gtk-3.0 python3-netfilterqueue \
  nftables iproute2 passt libcap2-bin sudo bubblewrap python3-cryptography \
  util-linux
```

`python3-cryptography` is needed only to build the history vault tests; the
shipped `history-helper` is a compiled helper, not a Python script.
RAM package support requires bubblewrap 0.12 or newer and kernel support for
rootless overlayfs.

The `9vm` command additionally needs QEMU, `qemu-img`, `genisoimage`, and
`ca-certificates`; the Debian package installs these runtime dependencies.

## Build

From the repository root:

```sh
make            # same as: make terminal9 network/enter
```

This produces:

- `./terminal9` — the terminal emulator binary
- `./network/enter` — the setcap helper used by isolated panes

The first build also unpacks and patches the bundled ble.sh sources into
`shell/blesh/` automatically.

To build just one component:

```sh
make terminal9      # GUI binary only
make network/enter  # namespace entry helper only
```

Run it from the build tree without installing:

```sh
./terminal9
```

> Note: a source-tree `./terminal9` needs the network stack installed
> (`sudo make install-network`, below) before panes can start — the launcher
> looks for helpers under `/usr/libexec/terminal9-network/`.

## Install

### Debian package (recommended for end users)

```sh
make package
# produces ./terminal9-3.1.deb
sudo apt install ./terminal9-3.1.deb
```

The package is self-contained: it ships the full network stack, systemd units,
and shell commands, declares its dependencies, and its `postinst` grants the
`enter` capability and enables the broker socket.

`make package` stages files under `pkg/` and runs `dpkg-deb`. Keep `pkg/DEBIAN/`
for the package metadata and maintainer scripts. The distributed installer
is named `terminal9-3.1.deb`. Check its internal version with
`dpkg-deb -f ./terminal9-3.1.deb Version` before installing.

The Kodachi plugin is built separately. Install `build-essential`, `pkg-config`
and `libgtk-3-dev`, then run `make` and `make test` in its source directory.
See [Kodachi XFCE](VM.md#kodachi-xfce) for runtime dependencies and setup.

### Source install

```sh
sudo make install            # PREFIX=/usr/local by default; installs
                             # terminal9, 9* commands, shell integration,
                             # history-helper into DESTDIR/PREFIX + /usr/libexec
sudo make install-network    # privileged network stack: broker, launch,
                             # approve, askpass, policy.py, enter (+setcap),
                             # pane-command, terminal9-networkctl, systemd units
sudo systemctl daemon-reload
sudo systemctl enable --now terminal9-network.socket
```

`install-network` always targets the real `/usr` and `/etc` — it is the
privileged activation step and is not affected by `PREFIX`/`DESTDIR`.

## Test

```sh
make test                              # selection unit test + history tests
python3 tests/network_askpass.py       # masked sudo prompt test
sh tests/network-isolated.sh           # real kernel packets/approvals in
                                       # private userns+netns (no host changes)
sh tests/network-isolated.sh --desktop # adds real VTE shell + GTK approval
                                       # flow (needs an X11 session)
```

The isolated tests run the actual broker, nftables, and cgroup paths inside
disposable namespaces and never touch the host firewall or ask for a real
password.

## Clean

```sh
make clean    # removes ./terminal9, tests/selection, shell/blesh/
```

`pkg/` and `*.deb` are build artifacts and can be deleted freely.
