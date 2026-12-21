# Terminal9 Flatpak

Builds `org.terminal9.Terminal9` on `org.gnome.Platform//48`. VTE is built
from source (not shipped in the runtime); GTK3/gnutls come from the platform.

## Prerequisites

```sh
sudo apt install flatpak flatpak-builder
flatpak remote-add --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install flathub org.gnome.Platform//48 org.gnome.Sdk//48
```

## Build & run

```sh
./build-flatpak.sh           # build + install for current user
./build-flatpak.sh bundle    # also write ../terminal9-3.1.flatpak
flatpak run org.terminal9.Terminal9
```

## Sandbox limitations

The Flatpak packages the terminal, shell integration, ble.sh, plugins dir, and
9* commands. Privileged features that depend on the .deb's host components do
not function inside the sandbox:

- Encrypted history vault (needs the setuid-root `history-helper` + sudo)
- RAM sessions and isolated network panes (need the setcap `enter` helper and
  the `terminal9-network` systemd broker/socket)
- 9vm QEMU VMs (host helpers absent; `--device=kvm` is granted for future use)

The terminal degrades gracefully: history falls back to memory-only mode and
privileged commands report their helpers missing. `flatpak-spawn --host` is
permitted for escaping to host tools.
