#!/usr/bin/env bash
set -euo pipefail

usage() { echo "Usage: bash $0 RELEASE_TAG [TRUSTED_PRIVATE_DIR [LOCAL_ARCHIVE]]"; }
if [[ ${1:-} == --help ]]; then usage; exit 0; fi
[[ $# -ge 1 && $# -le 3 ]] || { usage >&2; exit 2; }
tag=$1
die() { echo "$*" >&2; exit 1; }
[[ "$tag" =~ ^v[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9.-]+)?$ ]] || die "Invalid Release tag"
[[ $EUID != 0 ]] || die "Run as the desktop user. The script invokes sudo for apt."
[[ "$(uname -s)/$(uname -m)" == Linux/aarch64 ]] || die "Expected ARM64 Linux"
. /etc/os-release
[[ "${ID:-}:${VERSION_ID:-}" == ubuntu:24.04 ]] || die "Expected Ubuntu 24.04"
model=$(tr -d '\000' </proc/device-tree/model)
[[ "$(printf %s "$model" | tr "[:upper:]" "[:lower:]")" == *kickpi*k8c* ]] || die "Expected a KICKPI K8C board: $model"
compgen -G '/usr/share/xsessions/*.desktop' >/dev/null ||
  compgen -G '/usr/share/wayland-sessions/*.desktop' >/dev/null ||
  die "Install a desktop session before running this script."
if ! ldconfig -p | awk '$1 == "librknnrt.so" { found=1 } END { exit !found }'; then
  die "Install and register the RKNN runtime matched to the image before using this installer."
fi

here=$(cd "$(dirname "$0")" && pwd)
[[ -f "$here/binary/update" ]] || die "Missing binary/update beside this installer"
base="$HOME/.local/share/aisorting-edge"
private="$base/private"
source=${2:-"$private"}
assets=(
  config.ini model.key mvs/libMvCameraControl.so
  models/robotic-labels.ini models/model-n-1024-robotic.enc
  models/model-n-1024-robotic-final.enc
)
for file in "${assets[@]}"; do
  [[ -f "$source/$file" && -s "$source/$file" ]] || die "Missing private asset: $file"
done
[[ $(wc -c < "$source/model.key") -eq 32 ]] || die "Expected a 32-byte model.key"

umask 077
mkdir -p "$base"
exec 8>"$base/bootstrap.lock"
flock -n 8 || die "Another first installation is active"
if [[ -e "$private" || -L "$private" ]]; then
  [[ -d "$private" && ! -L "$private" && -f "$private/model.key" && ! -L "$private/model.key" ]] ||
    die "Invalid existing private directory or model.key"
  if [[ ! "$source" -ef "$private" ]] && ! diff -qr --no-dereference "$source" "$private" >/dev/null; then
    die "Existing private assets differ from backup. Select the installed assets or reconcile them first."
  fi
fi

packages=(
  ca-certificates curl iproute2 python3.12-venv python3-cryptography \
  libqt5core5t64 libqt5gui5t64 libopencv-core406t64 libopencv-imgproc406t64 libopencv-imgcodecs406t64 \
  libgl1 libegl1 libxcb-cursor0 libxcb-icccm4 libxcb-keysyms1 libxcb-render-util0 \
  libxcb-xinerama0 libxcb-xkb1 libxkbcommon-x11-0 fonts-noto-cjk
)
missing=()
for package in "${packages[@]}"; do
  if [[ "$(dpkg-query -W -f='${db:Status-Status}' "$package" 2>/dev/null || true)" != installed ]]; then
    missing+=("$package")
  fi
done
if [[ ${#missing[@]} -gt 0 ]]; then
  sudo apt-get update
  sudo apt-get install -y --no-install-recommends "${missing[@]}"
fi

stage=$(mktemp -d "$base/.bootstrap.XXXXXXXX")
desktop_tmp=
cleanup() {
  rm -rf -- "$stage"
  if [[ -n "$desktop_tmp" ]]; then rm -f -- "$desktop_tmp"; fi
}
trap cleanup EXIT
if [[ ! -e "$private" ]]; then
  mkdir "$stage/private"
  cp -a -- "$source/." "$stage/private/"
  [[ ! -L "$stage/private/model.key" ]] || die "model.key must be a regular file"
  chmod 700 "$stage/private"
  chmod 600 "$stage/private/model.key"
  mv -T "$stage/private" "$private"
fi
chmod 700 "$private"
chmod 600 "$private/model.key"

runtime="$base/runtime-noble-qt68"
python="$runtime/bin/python"
runtime_ok() {
  "$python" -c 'import sys, PySide6, shiboken6; from PySide6 import QtQuick; from cryptography.hazmat.primitives.ciphers.aead import AESGCM; assert sys.version_info[:2] == (3, 12) and PySide6.__version__ == shiboken6.__version__ == "6.8.3"'
}
if [[ ! -x "$python" ]] || ! runtime_ok; then
  python3.12 -m venv --system-site-packages "$runtime"
  "$python" -m pip install --only-binary=:all: --ignore-installed \
    PySide6-Essentials==6.8.3 shiboken6==6.8.3
  runtime_ok
fi

bash "$here/binary/update" "$tag" "${3:-}"

autostart="${XDG_CONFIG_HOME:-$HOME/.config}/autostart"
mkdir -p "$autostart"
desktop_tmp=$(mktemp "$autostart/.aisorting-edge.XXXXXXXX")
cat >"$desktop_tmp" <<ENTRY
[Desktop Entry]
Type=Application
Name=AI-Sorting Edge
Exec=/usr/bin/env QT_QUICK_BACKEND=software "$base/current/launch" run
Terminal=false
ENTRY
mv -Tf "$desktop_tmp" "$autostart/aisorting-edge.desktop"
desktop_tmp=
if [[ ! -e "$autostart/onboard-autostart.desktop" ]]; then
  printf '%s\n' '[Desktop Entry]' 'Type=Application' 'Name=Onboard' 'Hidden=true' > "$autostart/onboard-autostart.desktop"
fi
echo "Edge $tag is ready. Log in to the desktop to start it."
