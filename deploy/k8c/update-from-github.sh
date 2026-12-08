#!/usr/bin/env bash
set -euo pipefail
target=${1:?Usage: update-from-github.sh SSH_HOST|local VERSION}
tag=${2:?Specify a published version, e.g. v0.1.0}
[[ $# == 2 && "$target" != -* && "$tag" =~ ^v[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9.-]+)?$ ]] || exit 2
here=$(cd "$(dirname "$0")" && pwd)
if [[ "$target" == local ]]; then
  exec bash "$here/binary/update" "$tag"
fi
ssh -o BatchMode=yes -o StrictHostKeyChecking=yes -T "$target" "bash -s -- $tag" < "$here/binary/update"
