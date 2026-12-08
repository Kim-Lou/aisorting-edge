#!/usr/bin/env bash
set -euo pipefail
mode=${1:?Usage: package-release.sh full|update ARCHIVE [--ini PATH] [--model PATH] [--revision COMMIT]}
archive=${2:?Specify an output archive}
shift 2
case "$mode" in full|update) ;; *) echo "Expected full or update" >&2; exit 2 ;; esac
here=$(cd "$(dirname "$0")" && pwd)
python3 "$here/bundle.py" "$archive" --mode "$mode" "$@"
if command -v sha256sum >/dev/null; then
  sha256sum < "$archive"
else
  shasum -a 256 < "$archive"
fi | cut -d ' ' -f1 > "$archive.sha256"
