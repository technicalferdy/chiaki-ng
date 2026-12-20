#!/bin/bash
# Build chiaki-ng for New 3DS inside the chiaki-n3ds Docker image.
# Usage: scripts/n3ds/run-docker-build.sh [command...]   (default: scripts/n3ds/build.sh)
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")/../.."
IMAGE=chiaki-n3ds-build:latest
docker image inspect "$IMAGE" >/dev/null 2>&1 || docker build -t "$IMAGE" scripts/n3ds
if [ $# -eq 0 ]; then set -- scripts/n3ds/build.sh; fi
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp \
	-v "$(pwd):/build/chiaki:z" -w /build/chiaki "$IMAGE" "$@"
