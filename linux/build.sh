#!/bin/bash
# linux/build.sh kernel normal|debug | rootfs | modules normal|debug
# Results go to out/. Sources must already be in dl/ (see README).
set -euo pipefail
cd "$(dirname "$0")"
docker image inspect lsb-build >/dev/null 2>&1 || docker build -t lsb-build .
docker volume create lsb-build >/dev/null
exec docker run --rm -v lsb-build:/build -v "$(cd .. && pwd)":/work lsb-build \
	/work/linux/in-container.sh "$@"
