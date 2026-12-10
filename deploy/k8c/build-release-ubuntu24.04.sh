#!/usr/bin/env bash
set -euo pipefail
usage() { echo "Usage: bash $0 RELEASE_TAG FULL_COMMIT_SHA OUTPUT_DIRECTORY"; }
if [[ ${1:-} == --help ]]; then usage; exit 0; fi
[[ $# == 3 ]] || { usage >&2; exit 2; }
tag=$1
revision=$2
[[ "$tag" =~ ^v[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9.-]+)?$ && "$revision" =~ ^[a-f0-9]{40}$ ]] ||
  { echo "Invalid tag or commit SHA" >&2; exit 2; }
[[ "$(uname -s)/$(uname -m)" == Linux/aarch64 ]] || { echo "Expected ARM64 Linux build host" >&2; exit 1; }
. /etc/os-release
[[ "${ID:-}:${VERSION_ID:-}" == ubuntu:24.04 ]] || { echo "Expected Ubuntu 24.04 build host" >&2; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
qmake=${QMAKE:-qmake}
rcc="$("$qmake" -query QT_HOST_BINS)/rcc"
[[ -x "$rcc" ]] || { echo "Qt rcc not found: $rcc" >&2; exit 1; }
command -v python3.12 >/dev/null
mkdir -p "$3"
output="$3/aisorting-edge-ubuntu24.04-arm64.tar.gz"
[[ ! -e "$output" && ! -e "$output.sha256" ]] || { echo "Output already exists: $output" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
export AI_SORTING_STATE_DIR="$work/state" AI_SORTING_NATIVE_DIR="$work/native"
bash "$here/vision.sh" build
bash "$here/vision.sh" core-tests
python3.12 "$here/binary/pack.py" --target noble --native "$AI_SORTING_NATIVE_DIR" \
  --python python3.12 --rcc "$rcc" --tag "$tag" --revision "$revision" --output "$output"
printf 'Release assets: %s and %s.sha256\n' "$output" "$output"
