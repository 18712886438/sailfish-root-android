#!/bin/sh
# Native ARM64 build script for Sailfish OS 5.2 hardware bridge daemons.
# Pure POSIX sh (compatible with Sailfish OS busybox/ash and GNU bash).
# Runs directly inside a Sailfish OS 5.2 ARM64 rootfs/chroot (requires gcc-c++,
# qt5-qtcore-devel, qt5-qtdbus-devel, pkgconfig).
#
# Usage:
#   ./build_hw_bridges.sh              # builds all 5 C++ HW/radio bridges into ./bin-arm64
#   ./build_hw_bridges.sh --all        # accepted for backwards compatibility (same as default)
#   ./build_hw_bridges.sh --install    # installs binaries into /usr/local/bin
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/bin-arm64}"
DO_INSTALL=0

for arg in "$@"; do
    case "$arg" in
        --all)     ;;
        --install) DO_INSTALL=1 ;;
        *)         echo "Unknown option: $arg" >&2; exit 2 ;;
    esac
done

OWN_BUILD_TMP=0
if [ -z "${BUILD_TMP:-}" ]; then
    BUILD_TMP="$(mktemp -d "${TMPDIR:-/tmp}/sfos-hw-bridges.XXXXXX")"
    OWN_BUILD_TMP=1
else
    if [ -L "$BUILD_TMP" ]; then
        echo "ERROR: BUILD_TMP must not be a symlink: $BUILD_TMP" >&2
        exit 1
    fi
    mkdir -p "$BUILD_TMP"
    chmod 0700 "$BUILD_TMP"
fi

cleanup() {
    if [ "$OWN_BUILD_TMP" = "1" ] && [ -n "${BUILD_TMP:-}" ]; then
        rm -rf "$BUILD_TMP"
    fi
}
trap cleanup EXIT INT TERM

mkdir -p "$OUT_DIR"

CXX="${CXX:-g++}"
STRIP_BIN="${STRIP:-strip}"
MOC="${MOC:-}"
if [ -z "$MOC" ]; then
    for cand in /usr/lib64/qt5/bin/moc /usr/lib/qt5/bin/moc moc-qt5 moc; do
        if command -v "$cand" >/dev/null 2>&1; then
            MOC="$(command -v "$cand")"
            break
        elif [ -x "$cand" ]; then
            MOC="$cand"
            break
        fi
    done
fi
if [ -z "$MOC" ] || [ ! -x "$MOC" ]; then
    echo "ERROR: Qt5 moc not found (install qt5-qtcore-devel / qt5-tools)." >&2
    exit 1
fi

QT_CFLAGS="$(pkg-config --cflags Qt5Core Qt5DBus)"
QT_SYS_CFLAGS="$(printf '%s\n' "$QT_CFLAGS" | sed 's|-I/|-isystem /|g')"
QT_LIBS="$(pkg-config --libs Qt5Core Qt5DBus)"
COMMON_FLAGS="-O2 -std=c++17 -fPIC -Wall -Wextra -I$BUILD_TMP"

strip_and_chmod() {
    target="$1"
    if command -v "$STRIP_BIN" >/dev/null 2>&1; then
        "$STRIP_BIN" --strip-unneeded "$target"
    fi
    chmod 0755 "$target"
}

build_plain() {
    src="$1"
    bin="$2"
    echo "=== Building $bin from $(basename "$src") ==="
    # shellcheck disable=SC2086
    "$CXX" $COMMON_FLAGS $QT_SYS_CFLAGS "$src" -o "$OUT_DIR/$bin" $QT_LIBS
    strip_and_chmod "$OUT_DIR/$bin"
}

build_with_moc() {
    src="$1"
    bin="$2"
    base="$(basename "$src" .cpp)"
    echo "=== Running moc + Building $bin from $(basename "$src") ==="
    # shellcheck disable=SC2086
    "$MOC" $QT_CFLAGS "$src" -o "$BUILD_TMP/${base}.moc"
    # shellcheck disable=SC2086
    "$CXX" $COMMON_FLAGS $QT_SYS_CFLAGS "$src" -o "$OUT_DIR/$bin" $QT_LIBS
    strip_and_chmod "$OUT_DIR/$bin"
}

build_plain    "$SCRIPT_DIR/sfos_geoclue_bridge.cpp"       "sfos-geoclue-bridge"
build_with_moc "$SCRIPT_DIR/sfos_power_haptics_bridge.cpp" "sfos-power-haptics-bridge"
build_plain    "$SCRIPT_DIR/sfos_orientation_bridge.cpp"   "sfos-orientation-bridge"
build_plain    "$SCRIPT_DIR/sfos_connman_bridge.cpp"       "sfos-connman-bridge"
build_plain    "$SCRIPT_DIR/sfos_bluez_bridge.cpp"         "sfos-bluez-bridge"

if [ "$DO_INSTALL" = "1" ]; then
    install -d /usr/local/bin
    for b in sfos-geoclue-bridge sfos-power-haptics-bridge sfos-orientation-bridge sfos-connman-bridge sfos-bluez-bridge; do
        install -m 0755 "$OUT_DIR/$b" "/usr/local/bin/$b"
    done
fi

ls -lh "$OUT_DIR"/sfos-geoclue-bridge \
       "$OUT_DIR"/sfos-power-haptics-bridge \
       "$OUT_DIR"/sfos-orientation-bridge \
       "$OUT_DIR"/sfos-connman-bridge \
       "$OUT_DIR"/sfos-bluez-bridge
echo "SFOS_HW_BRIDGES_BUILD_OK"
