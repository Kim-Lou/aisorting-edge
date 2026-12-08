#!/usr/bin/env bash
set -euo pipefail
build=${1:?Usage: rollback-release.sh BUILD_ID}
[[ $# == 1 && "$build" =~ ^build\.[a-zA-Z0-9]{8}$ ]] || exit 2
base="$HOME/.local/share/aisorting-edge"
target="$base/builds/$build"
exec 9>"$base/deploy.lock"
flock -n 9 || { echo "Another deployment is active" >&2; exit 1; }
[[ -x "$target/vision" && -s "$target/archive.sha256" && -s "$target/ai-sorting-edge/revision" ]] || {
  echo "Unknown or incomplete build: $build" >&2; exit 1;
}
tmp=$(mktemp -d "$base/rollback.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
ln -s "$target" "$tmp/current"
mv -Tf "$tmp/current" "$base/current"
"$base/current/vision" version
