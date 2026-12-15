#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
DEPS_DIR="${REPO_ROOT}/linux/.ubuntu-deps"
DEBS_DIR="${DEPS_DIR}/debs"
SYSROOT="${DEPS_DIR}/root"

# If system already provides all required build dependencies, nothing to fetch.
if pkg-config --exists wayland-client wayland-protocols libpipewire-0.3 2>/dev/null \
   && command -v wayland-scanner >/dev/null 2>&1; then
    echo "[ubuntu-deps] System dev packages already present."
    exit 0
fi

LOCAL_PC_ARCH="${SYSROOT}/usr/lib/x86_64-linux-gnu/pkgconfig"
LOCAL_PC_SHARE="${SYSROOT}/usr/share/pkgconfig"
LOCAL_BIN="${SYSROOT}/usr/bin"

if [ -x "${LOCAL_BIN}/wayland-scanner" ] \
   && PKG_CONFIG_PATH="${LOCAL_PC_ARCH}:${LOCAL_PC_SHARE}:${PKG_CONFIG_PATH:-}" \
      pkg-config --exists wayland-client wayland-protocols libpipewire-0.3 2>/dev/null; then
    echo "[ubuntu-deps] Local unprivileged sysroot already present at ${SYSROOT}."
    exit 0
fi

mkdir -p "${DEBS_DIR}" "${SYSROOT}"

if ! compgen -G "${DEBS_DIR}/*.deb" >/dev/null; then
    echo "[ubuntu-deps] Downloading dev packages unprivileged into ${DEBS_DIR}..."
    (
        cd "${DEBS_DIR}"
        apt-get download \
            libwayland-dev \
            libwayland-bin \
            wayland-protocols \
            libpipewire-0.3-dev \
            libspa-0.2-dev
    )
fi

echo "[ubuntu-deps] Extracting packages into ${SYSROOT}..."
for deb in "${DEBS_DIR}"/*.deb; do
    dpkg-deb -x "${deb}" "${SYSROOT}"
done

LIBDIR="${SYSROOT}/usr/lib/x86_64-linux-gnu"
mkdir -p "${LIBDIR}"
if [ -e /usr/lib/x86_64-linux-gnu/libwayland-client.so.0 ]; then
    ln -sf /usr/lib/x86_64-linux-gnu/libwayland-client.so.0 "${LIBDIR}/libwayland-client.so"
fi
if [ -e /usr/lib/x86_64-linux-gnu/libpipewire-0.3.so.0 ]; then
    ln -sf /usr/lib/x86_64-linux-gnu/libpipewire-0.3.so.0 "${LIBDIR}/libpipewire-0.3.so"
fi

# Rewrite prefix=/usr and hardcoded /usr/bin/wayland-scanner in extracted .pc files.
for pcdir in "${LOCAL_PC_ARCH}" "${LOCAL_PC_SHARE}"; do
    if [ -d "${pcdir}" ]; then
        for pc in "${pcdir}"/*.pc; do
            [ -f "${pc}" ] || continue
            sed -i \
                -e "s|^prefix=/usr$|prefix=${SYSROOT}/usr|" \
                -e "s|^wayland_scanner=/usr/bin/wayland-scanner$|wayland_scanner=${SYSROOT}/usr/bin/wayland-scanner|" \
                -e "s|^datarootdir=/usr/share$|datarootdir=${SYSROOT}/usr/share|" \
                "${pc}"
        done
    fi
done

export PKG_CONFIG_PATH="${LOCAL_PC_ARCH}:${LOCAL_PC_SHARE}:${PKG_CONFIG_PATH:-}"
export PATH="${LOCAL_BIN}:${PATH}"

echo "[ubuntu-deps] Verifying pkg-config and wayland-scanner..."
pkg-config --cflags --libs wayland-client libpipewire-0.3 >/dev/null
pkg-config --variable=pkgdatadir wayland-protocols >/dev/null
"${LOCAL_BIN}/wayland-scanner" --version
echo "[ubuntu-deps] Done."
