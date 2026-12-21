#!/bin/sh
# Build, install, and/or bundle the Terminal9 flatpak.
#
# Prerequisites (host):
#   sudo apt install flatpak flatpak-builder
#   flatpak remote-add --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
#   flatpak install flathub org.gnome.Platform//48 org.gnome.Sdk//48
#
# Usage:
#   ./build-flatpak.sh            build + install locally (user)
#   ./build-flatpak.sh bundle     also produce terminal9.flatpak for distribution
set -e
cd "$(dirname "$0")"

MANIFEST=org.terminal9.Terminal9.yaml

flatpak-builder --user --install --force-clean build-dir "$MANIFEST"

if [ "$1" = bundle ]; then
    flatpak-builder --repo=repo --force-clean build-dir "$MANIFEST"
    flatpak build-bundle repo ../terminal9-3.1.flatpak org.terminal9.Terminal9
    echo "Wrote ../terminal9-3.1.flatpak"
fi
