#!/usr/bin/env bash
# Builds Pan-DL.elf in Docker. Run on a host with Docker, or let
# .github/workflows/build-elf.yml do it on a runner.
set -euo pipefail
cd "$(dirname "$0")/.."

if [[ "${1:-}" != --inside ]]; then
  # The context is the repo root: the Dockerfile copies install-libmicrohttpd.sh from it.
  docker build -t pan-dl -f ps5/Dockerfile .
  exec docker run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -e BUILD_ID="${BUILD_ID:-local}" \
    -v "$PWD:/work" pan-dl bash ps5/build.sh --inside
fi

export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
export BUILD_ID="${BUILD_ID:-local}"

make BUILD_ID="$BUILD_ID"
