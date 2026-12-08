#!/usr/bin/env bash
set -euo pipefail
target=${1:?Usage: update-from-github.sh SSH_HOST|local [BRANCH_OR_TAG]}
ref=${2:-main}
[[ $# -le 2 ]] || exit 2
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
git clone --depth 1 --single-branch --branch "$ref" -- \
  https://github.com/Kim-Lou/aisorting-edge.git "$work/source"
revision=$(git -C "$work/source" rev-parse HEAD)
printf 'GitHub commit: %s\n' "$revision"
deploy="$work/source/deploy/k8c"
bash "$deploy/package-release.sh" update "$work/update.tar.gz" --revision "$revision"
bash "$deploy/rollout-release.sh" "$target" "$work/update.tar.gz"
