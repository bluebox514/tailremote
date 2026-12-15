#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SYSROOT="${REPO_ROOT}/linux/.ubuntu-deps/root"

"${SCRIPT_DIR}/ubuntu-deps.sh"

if [ -d "${SYSROOT}" ]; then
    export PKG_CONFIG_PATH="${SYSROOT}/usr/lib/x86_64-linux-gnu/pkgconfig:${SYSROOT}/usr/share/pkgconfig:${PKG_CONFIG_PATH:-}"
    export PATH="${SYSROOT}/usr/bin:${PATH}"
fi

cmake -S "${REPO_ROOT}/linux" -B "${REPO_ROOT}/linux/build" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "${REPO_ROOT}/linux/build"
ctest --test-dir "${REPO_ROOT}/linux/build" --output-on-failure
