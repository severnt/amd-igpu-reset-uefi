#!/usr/bin/env bash
# Install igpu-iommu-autoflush with DKMS for every kernel that has headers, load it now and at boot.
#   sudo ./install.sh
# To replace an installed version, run uninstall.sh first.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"

NAME=igpu-iommu-autoflush      # these three must match dkms.conf
VERSION=1.0
MODULE=igpu_iommu_autoflush
SRC=/usr/src/$NAME-$VERSION
LOAD=/etc/modules-load.d/$NAME.conf

[ "$(id -u)" = 0 ] || { echo "run it with sudo" >&2; exit 1; }
command -v dkms >/dev/null || { echo "dkms is missing; on Arch: pacman -S dkms" >&2; exit 1; }

if [ -d "/sys/module/$MODULE" ] || [ -e "$SRC" ] || [ -n "$(dkms status "$NAME/$VERSION")" ]; then
  echo "$NAME is already installed or loaded; run sudo ./uninstall.sh first" >&2
  exit 1
fi

kernels=()
for dir in /usr/lib/modules/*/; do
  if [ -e "$dir/build/Makefile" ]; then kernels+=("$(basename "$dir")"); fi
done
case " ${kernels[*]-} " in
  *" $(uname -r) "*) ;;
  *) echo "no headers for the running kernel $(uname -r); install them, or reboot after a kernel update" >&2; exit 1 ;;
esac

install -d "$SRC"
install -m 644 igpu_iommu_autoflush.c Makefile dkms.conf "$SRC/"
dkms add "$NAME/$VERSION"
for kernel in "${kernels[@]}"; do
  dkms install "$NAME/$VERSION" -k "$kernel"
done

modprobe "$MODULE"
echo "$MODULE" > "$LOAD"   # last, so a module that fails to load is not loaded at boot
echo
dkms status "$NAME/$VERSION"
echo "installed and loaded; it also loads at boot"
