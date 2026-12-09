#!/usr/bin/env bash
# Build the Community Venus ICD with the same pinned container locally and in CI.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
output=$(realpath -m "${1:?output directory required}")
mkdir "$output"
image=archlinux@sha256:25f10772416c8021a1a6bbdc2598c76b71645cc405335b52c02d13bdf37059a3
docker run --rm --platform linux/amd64 \
  -v "$repo/integration/venus-webgpu:/recipe:ro" -v "$output:/output" "$image" \
  bash -ec 'bash /recipe/build-arch.sh
    chown -R "$1:$2" /output/venus-linux-x64' build-venus "$(id -u)" "$(id -g)"
printf '%s\n' "$image" > "$output/venus-linux-x64/build-container.txt"
