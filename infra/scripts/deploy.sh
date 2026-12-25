#!/bin/bash
# Install or upgrade TickVault on the VM from the CI-built image in GHCR. No compiling on the VM.
#   infra/scripts/deploy.sh ubuntu@<public_ip> [image tag]
# The tag defaults to sha-<local HEAD>, which CI publishes after HEAD is pushed to main and
# its tests pass. Safe to re-run: data and the Grafana password are kept.
#
# The package is public, so pulls need no token. Only for a private fork: set GHCR_TOKEN to a
# classic PAT with only read:packages and it is stored in the VM's docker login.
set -euo pipefail
host=${1:?usage: deploy.sh ubuntu@<public_ip> [tag]}
repo=$(cd "$(dirname "$0")/../.." && pwd)
owner_repo=$(git -C "$repo" remote get-url origin | sed -E 's#(\.git)?$##; s#.*github\.com[:/]##' | tr '[:upper:]' '[:lower:]')
tag=${2:-sha-$(git -C "$repo" rev-parse HEAD)}
image="ghcr.io/$owner_repo:$tag"

if [[ -z ${2:-} ]] && ! git -C "$repo" branch -r --contains HEAD 2>/dev/null | grep -q 'origin/main'; then
  echo "HEAD is not on origin/main yet, so CI has not built $tag. Push first or pass a tag." >&2
  exit 1
fi

echo "==> waiting for cloud-init on $host"
ssh "$host" 'cloud-init status --wait >/dev/null; cloud-init status'

if [[ -n ${GHCR_TOKEN:-} ]]; then
  echo "==> GHCR_TOKEN set: docker login ghcr.io on the VM (private fork)"
  printf '%s' "$GHCR_TOKEN" | ssh "$host" "docker login ghcr.io -u ${owner_repo%%/*} --password-stdin"
fi

echo "==> copying VM files"
ssh "$host" 'mkdir -p tickvault-deploy/vm'
rsync -az --delete "$repo/infra/vm/" "$host:tickvault-deploy/vm/"
rsync -az "$repo/infra/scripts/remote-install.sh" "$host:tickvault-deploy/"

echo "==> installing $image"
ssh "$host" "bash tickvault-deploy/remote-install.sh '$image'"
