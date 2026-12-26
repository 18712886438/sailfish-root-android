#!/bin/sh
# Native ARM64 build script for Sailfish OS 5.2 Qt5Multimedia camera plugin
# (libsfoscamera.so) and V4L2 loopback feeder (sfos-v4l2-feeder).
# Runs inside the Sailfish OS 5.2 ARM64 container (requires gcc-c++,
# qt5-qtcore-devel, qt5-qtgui-devel, qt5-qtnetwork-devel, qt5-qtmultimedia-devel).
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/../bin-arm64}"

OWN_BUILD_TMP=0
if [ -z "${BUILD_TMP:-}" ]; then
    BUILD_TMP="$(mktemp -d "${TMPDIR:-/tmp}/sfos-camera-plugin.XXXXXX")"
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
CC="${CC:-gcc}"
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
    echo "ERROR: Qt5 moc not found" >&2
    exit 1
fi

strip_and_chmod() {
    target="$1"
    if command -v "$STRIP_BIN" >/dev/null 2>&1; then
        "$STRIP_BIN" --strip-unneeded "$target"
    fi
    chmod 0755 "$target"
}

QT_CFLAGS="$(pkg-config --cflags Qt5Core Qt5Gui Qt5Network Qt5Multimedia)"
QT_SYS_CFLAGS="$(printf '%s\n' "$QT_CFLAGS" | sed 's|-I/|-isystem /|g')"
QT_LIBS="$(pkg-config --libs Qt5Core Qt5Gui Qt5Network Qt5Multimedia)"

echo "=== Running moc + Building libsfoscamera.so ==="
# shellcheck disable=SC2086
"$MOC" -I"$SCRIPT_DIR" $QT_CFLAGS "$SCRIPT_DIR/sfos_camera_plugin.cpp" -o "$BUILD_TMP/sfos_camera_plugin.moc"
# shellcheck disable=SC2086
"$CXX" -O2 -std=c++17 -fPIC -shared -Wall -Wextra \
    -DQT_PLUGIN -DQT_NO_DEBUG \
    -I"$BUILD_TMP" -I"$SCRIPT_DIR" $QT_SYS_CFLAGS \
    "$SCRIPT_DIR/sfos_camera_plugin.cpp" \
    -o "$OUT_DIR/libsfoscamera.so" $QT_LIBS
strip_and_chmod "$OUT_DIR/libsfoscamera.so"

if [ -f "$SCRIPT_DIR/../sfos_v4l2_feeder.c" ]; then
    echo "=== Building sfos-v4l2-feeder ==="
    "$CC" -O2 -Wall -Wextra "$SCRIPT_DIR/../sfos_v4l2_feeder.c" -o "$OUT_DIR/sfos-v4l2-feeder"
    strip_and_chmod "$OUT_DIR/sfos-v4l2-feeder"
fi

ls -lh "$OUT_DIR/libsfoscamera.so" "$OUT_DIR/sfos-v4l2-feeder"
echo "SFOS_CAMERA_PLUGIN_BUILD_OK"
