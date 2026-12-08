#!/usr/bin/env bash
# Mac -> K8C, internal plaintext vision builds only.
set -euo pipefail
usage() {
  echo "Usage: $0 SSH_HOST [--ini PATH] [--model PATH]"
  echo "SSH_HOST can be an SSH config alias or user@host."
}
if [[ ${1:-} == --help ]]; then usage; exit 0; fi
if [[ $# -lt 1 || $1 == -* ]]; then usage >&2; exit 2; fi
host=$1
shift
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
archive="$tmp/debug.tar.gz"
python3 "$here/bundle.py" "$archive" "$@"
digest=$(shasum -a 256 "$archive" | awk '{print $1}')
# The remote program is fixed; only the hexadecimal digest is interpolated.
remote=$(cat "$here/install-debug.sh")
# Quote the script for the remote login shell; stdin carries only the archive.
quoted=$(printf '%s' "$remote" | sed "s/'/'\\\\''/g")
ssh -T "$host" "DIGEST=$digest bash -c '$quoted'" < "$archive"
