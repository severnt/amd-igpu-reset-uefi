#!/usr/bin/env bash
# Unload igpu-iommu-autoflush and remove it from DKMS, /usr/src and the modules loaded at boot.
#   sudo ./uninstall.sh
set -euo pipefail

NAME=igpu-iommu-autoflush      # these three must match dkms.conf
VERSION=1.0
MODULE=igpu_iommu_autoflush
SRC=/usr/src/$NAME-$VERSION
LOAD=/etc/modules-load.d/$NAME.conf

[ "$(id -u)" = 0 ] || { echo "run it with sudo" >&2; exit 1; }
command -v dkms >/dev/null || { echo "dkms is missing; on Arch: pacman -S dkms" >&2; exit 1; }

if [ -d "/sys/module/$MODULE" ]; then rmmod "$MODULE"; fi
rm -f "$LOAD"
if [ -n "$(dkms status "$NAME/$VERSION")" ]; then dkms remove "$NAME/$VERSION" --all; fi
rm -rf "$SRC"
echo "uninstalled"
