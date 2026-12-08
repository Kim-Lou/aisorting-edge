#!/usr/bin/env bash
set -euo pipefail
[ "$(uname -s)/$(uname -m)" = Linux/aarch64 ] || { echo "Expected K8C ARM64 Linux" >&2; exit 1; }
umask 077
release=${AI_SORTING_RELEASE:-0}
base="$HOME/.local/share/ai-sorting-debug"
if [[ "$release" == 1 ]]; then base="$HOME/.local/share/aisorting-edge"; fi
mkdir -p "$base/builds"
exec 9>"$base/deploy.lock"
flock -n 9 || { echo "Another deployment is active" >&2; exit 1; }
stage=$(mktemp -d "$base/builds/build.XXXXXXXX")
cleanup() {
  if [ "$(readlink "$base/current" || true)" != "$stage" ]; then rm -rf "$stage"; fi
}
trap cleanup EXIT
cat > "$stage/bundle.tar.gz"
cd "$stage"
echo "$DIGEST  bundle.tar.gz" | sha256sum -c -
tar xzf bundle.tar.gz
rm bundle.tar.gz
cd ai-sorting-edge
export AI_SORTING_STATE_DIR="$stage/state"
previous=$(readlink "$base/current" || true)
if [[ "$release" == 1 ]]; then
  mode=$(cat release-mode)
  case "$mode" in
    full) ;;
    update)
      [[ -n "$previous" && -f "$previous/ai-sorting-edge/release-mode" ]] || {
        echo "Install a full release before applying an update." >&2; exit 1;
      }
      old="$previous/ai-sorting-edge"
      mkdir -p third_party
      cp -a "$old/third_party/mvs-sdk" third_party/
      cp -a "$old/vision/config.ini" "$old/vision/models" vision/
      ;;
    *) echo "Unknown release mode: $mode" >&2; exit 1 ;;
  esac
  printf 'Installing %s revision %s\n' "$mode" "$(cat revision)"
elif [[ -e release-mode ]]; then
  echo "Use rollout-release.sh for a release archive." >&2; exit 1
fi
bash deploy/k8c/vision.sh prepare
native_hash=$(find vision/src vision/preview.cpp vision/vision.pro mvs_probe.cpp third_party -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum)
echo "$native_hash" > "$stage/native-hash"
if [ "$release" == 0 ] && [ -n "$previous" ] && cmp -s "$previous/native-hash" "$stage/native-hash" && [ -x "$previous/ai-sorting-edge/vision/sorting_vision" ] && [ -x "$previous/ai-sorting-edge/mvs_probe" ]; then
  cp "$previous/ai-sorting-edge/vision/sorting_vision" vision/
  cp "$previous/ai-sorting-edge/mvs_probe" .
else
  bash deploy/k8c/vision.sh build
fi
requirements=requirements.txt
glibc=$(getconf GNU_LIBC_VERSION)
if [[ "$(printf '%s\n' "${glibc#glibc }" 2.39 | sort -V | head -1)" != 2.39 ]]; then
  requirements=deploy/k8c/requirements-focal.txt
fi
dep_hash=$(sha256sum "$requirements" | cut -d' ' -f1)
venv="$base/venvs/$(python3 -c 'import sys; print(sys.implementation.cache_tag)')-$dep_hash"
if [ ! -f "$venv/.ready" ]; then
  mkdir -p "$venv"
  python3 -m venv "$venv"
  if [[ "$requirements" == deploy/k8c/requirements-focal.txt ]]; then
    "$venv/bin/python" -m pip install 'pip==25.0.1'
  fi
  "$venv/bin/python" -m pip install --only-binary=:all: -r "$requirements"
  "$venv/bin/python" -c 'from PySide6 import QtQuick'
  touch "$venv/.ready"
fi
ln -s "$venv" "$stage/state/venv"
for bin in vision/sorting_vision mvs_probe; do
  libs=$(LD_LIBRARY_PATH="$PWD/third_party/mvs-sdk/lib/aarch64:$PWD/third_party/mvs-sdk/lib/aarch64/ThirdParty${RKNN_LIB_DIR:+:$RKNN_LIB_DIR}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" ldd -r "$bin")
  if [[ "$libs" == *"not found"* || "$libs" == *"undefined symbol"* ]]; then echo "$libs" >&2; exit 1; fi
done
if [[ "$release" == 1 ]]; then
  bash deploy/k8c/vision.sh core-tests
  env -u AI_SORTING_VISION_INI AI_SORTING_VISION_ONLY=1 XDG_CONFIG_HOME="$stage/ui-check-config" \
    QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software \
    timeout 30 "$venv/bin/python" main.py --deployment-check
fi
printf '%s\n' "$DIGEST" > "$stage/archive.sha256"
cat > "$stage/vision" <<'RUN'
#!/usr/bin/env bash
set -eu
root=$(cd "$(dirname "$0")" && pwd -P)
export AI_SORTING_STATE_DIR="$root/state"
if [[ ${1:-} == version ]]; then
  printf 'Build: %s\n' "${root##*/}"
  if [[ -f "$root/ai-sorting-edge/revision" ]]; then cat "$root/ai-sorting-edge/revision"; fi
  cat "$root/archive.sha256"
  exit
fi
exec bash "$root/ai-sorting-edge/deploy/k8c/vision.sh" "$@"
RUN
chmod +x "$stage/vision"
ln -s "$stage" "$stage/activate"
mv -Tf "$stage/activate" "$base/current"
echo "Deployment ready: $base/current/vision"
