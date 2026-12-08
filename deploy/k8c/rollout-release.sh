#!/usr/bin/env bash
set -euo pipefail
target=${1:?Usage: rollout-release.sh SSH_HOST|local ARCHIVE}
archive=${2:?Specify an archive}
[[ $# == 2 && "$target" != -* ]] || exit 2
here=$(cd "$(dirname "$0")" && pwd)
digest=$(cat "$archive.sha256")
[[ "$digest" =~ ^[0-9a-f]{64}$ ]] || { echo "Invalid SHA256 sidecar" >&2; exit 1; }
if [[ "$target" == local ]]; then
  DIGEST=$digest AI_SORTING_RELEASE=1 bash "$here/install-debug.sh" < "$archive"
else
  script=$(python3 -c 'import shlex, sys; print(shlex.quote(sys.stdin.read()))' < "$here/install-debug.sh")
  ssh -o BatchMode=yes -o StrictHostKeyChecking=yes -T "$target" \
    "DIGEST=$digest AI_SORTING_RELEASE=1 bash -c $script" < "$archive"
fi
