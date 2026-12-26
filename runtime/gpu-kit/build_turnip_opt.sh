#!/usr/bin/env bash
# Reproducible Adreno Mesa 27.0 Turnip+Zink runtime stack (/opt/turnip) builder.
#
# Runs natively on Ubuntu 24.04 ARM64 (e.g. GitHub Actions `ubuntu-24.04-arm` or
# `docker run --rm --platform linux/arm64 ubuntu:24.04`) without modifying the host
# system packages: downloads exact ARM64 runtime `.deb`s via `apt-get download`,
# extracts only required shared libraries (excluding libxml2/libc/libstdc++ etc.),
# overlays `runtime/gpu-kit/mesa-turnip.tar.gz`, fixes the Vulkan ICD path for
# `/opt/turnip`, adds `lib64 -> /opt/turnip/lib/aarch64-linux-gnu`, and packs a
# clean GNU-format root:root tarball (`turnip-opt-arm64.tar.gz`).
#
# Usage:
#   runtime/gpu-kit/build_turnip_opt.sh [--mesa-tar <path>] [--out <path>]
#
# Optional environment overrides:
#   APT_MIRROR=<url>        Replace ubuntu.sources URI (e.g. HTTPS mirror)
#   APT_INSECURE_HTTPS=1    Pass Acquire::https::Verify-Peer=false (for minimal
#                           containers lacking ca-certificates with HTTPS mirror)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MESA_TAR="$SCRIPT_DIR/mesa-turnip.tar.gz"
OUT_TAR="$SCRIPT_DIR/turnip-opt-arm64.tar.gz"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --mesa-tar)
            shift
            [ "$#" -gt 0 ] || { echo "ERROR: --mesa-tar requires a path" >&2; exit 2; }
            MESA_TAR="$1"
            ;;
        --mesa-tar=*)
            MESA_TAR="${1#*=}"
            ;;
        --out)
            shift
            [ "$#" -gt 0 ] || { echo "ERROR: --out requires a path" >&2; exit 2; }
            OUT_TAR="$1"
            ;;
        --out=*)
            OUT_TAR="${1#*=}"
            ;;
        -h|--help)
            sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "ERROR: Unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

if [ ! -f "$MESA_TAR" ]; then
    echo "ERROR: Missing Mesa Turnip archive: $MESA_TAR" >&2
    exit 1
fi

ARCH="$(dpkg --print-architecture 2>/dev/null || uname -m)"
if [ "$ARCH" != "arm64" ] && [ "$ARCH" != "aarch64" ]; then
    echo "ERROR: build_turnip_opt.sh must run on Ubuntu 24.04 arm64 (detected: $ARCH)" >&2
    exit 1
fi

APT_PKGS=(
    libllvm20
    libegl1
    libgles2
    libglvnd0
    libvulkan1
    libx11-6
    libx11-xcb1
    libxau6
    libxdmcp6
    libxcb1
    libxcb-dri3-0
    libxcb-present0
    libxcb-randr0
    libxcb-shm0
    libxcb-sync1
    libxcb-xfixes0
    libxshmfence1
    libbsd0
    libmd0
    libedit2
    libtinfo6
    libsensors5
)

SUDO=""
if [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1; then
    SUDO="sudo"
fi

APT_OPTS=()
if [ "${APT_INSECURE_HTTPS:-0}" = "1" ]; then
    APT_OPTS+=(-o "Acquire::https::Verify-Peer=false" -o "Acquire::https::Verify-Host=false")
fi

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/build-turnip-opt.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

DEB_DIR="$WORK_DIR/debs"
DEB_EXTRACT="$WORK_DIR/deb-extract"
MESA_EXTRACT="$WORK_DIR/mesa-extract"
STAGE="$WORK_DIR/stage"
mkdir -p "$DEB_DIR" "$DEB_EXTRACT" "$MESA_EXTRACT" "$STAGE/lib/aarch64-linux-gnu" "$STAGE/share"

# Optional mirror override (never mutates host config if using isolated apt Dir)
if [ -n "${APT_MIRROR:-}" ]; then
    if [ -f /etc/apt/sources.list.d/ubuntu.sources ]; then
        $SUDO sed -i "s|https\?://[^[:space:]]*/ubuntu-ports/|${APT_MIRROR%/}/|g" /etc/apt/sources.list.d/ubuntu.sources
    elif [ -f /etc/apt/sources.list ]; then
        $SUDO sed -i "s|https\?://[^[:space:]]*/ubuntu-ports/|${APT_MIRROR%/}/|g" /etc/apt/sources.list
    fi
fi

echo "=== Refreshing Ubuntu 24.04 ARM64 apt package index ==="
$SUDO apt-get "${APT_OPTS[@]}" update -qq

echo "=== Downloading ${#APT_PKGS[@]} ARM64 runtime .deb packages ==="
(
    cd "$DEB_DIR"
    apt-get "${APT_OPTS[@]}" download "${APT_PKGS[@]}"
)

echo "=== Extracting ARM64 shared libraries from .deb packages ==="
for deb in "$DEB_DIR"/*.deb; do
    dpkg-deb -x "$deb" "$DEB_EXTRACT"
done

for src_dir in "$DEB_EXTRACT/usr/lib/aarch64-linux-gnu" "$DEB_EXTRACT/lib/aarch64-linux-gnu"; do
    [ -d "$src_dir" ] || continue
    for entry in "$src_dir"/*.so*; do
        [ -e "$entry" ] || [ -L "$entry" ] || continue
        base="$(basename "$entry")"
        # Explicitly exclude core C/C++/XML runtime libraries supplied by Sailfish OS 5.2
        case "$base" in
            libxml2.so*|libc.so*|libm.so*|libpthread*|libdl*|libstdc++*|libgcc_s*|ld-linux*)
                continue
                ;;
        esac
        cp -a "$entry" "$STAGE/lib/aarch64-linux-gnu/"
    done
done

# Ensure canonical libLLVM-20.so -> libLLVM.so.20.1 symlink exists
if [ -f "$STAGE/lib/aarch64-linux-gnu/libLLVM.so.20.1" ] && [ ! -e "$STAGE/lib/aarch64-linux-gnu/libLLVM-20.so" ]; then
    ln -sfn "libLLVM.so.20.1" "$STAGE/lib/aarch64-linux-gnu/libLLVM-20.so"
fi

echo "=== Overlaying Mesa 27.0 Turnip+Zink archive ($MESA_TAR) ==="
tar -xzf "$MESA_TAR" -C "$MESA_EXTRACT"
cp -a "$MESA_EXTRACT/usr/lib/aarch64-linux-gnu/." "$STAGE/lib/aarch64-linux-gnu/"
cp -a "$MESA_EXTRACT/usr/share/." "$STAGE/share/"

# Rewrite freedreno Vulkan ICD path to /opt/turnip/lib/aarch64-linux-gnu/libvulkan_freedreno.so
ICD_JSON="$STAGE/share/vulkan/icd.d/freedreno_icd.aarch64.json"
if [ -f "$ICD_JSON" ]; then
    sed -i 's|/usr/lib/aarch64-linux-gnu/libvulkan_freedreno\.so|/opt/turnip/lib/aarch64-linux-gnu/libvulkan_freedreno.so|g' "$ICD_JSON"
fi

# Add /opt/turnip/lib64 compatibility symlink
ln -sfn "/opt/turnip/lib/aarch64-linux-gnu" "$STAGE/lib64"

# Belt-and-suspenders removal of forbidden libraries and macOS metadata
rm -f "$STAGE/lib/aarch64-linux-gnu"/libxml2.so* \
      "$STAGE/lib/aarch64-linux-gnu"/libc.so* \
      "$STAGE/lib/aarch64-linux-gnu"/libm.so* \
      "$STAGE/lib/aarch64-linux-gnu"/libpthread* \
      "$STAGE/lib/aarch64-linux-gnu"/libdl* \
      "$STAGE/lib/aarch64-linux-gnu"/libstdc++* \
      "$STAGE/lib/aarch64-linux-gnu"/libgcc_s*
find "$STAGE" \( -name '.DS_Store' -o -name '._*' \) -delete

# Normalize permissions (directories 0755, shared libs 0755, data files 0644)
find "$STAGE" -type d -exec chmod 0755 {} +
find "$STAGE" -type f -exec chmod 0644 {} +
find "$STAGE/lib" -type f -name '*.so*' -exec chmod 0755 {} +

echo "=== Verifying staged /opt/turnip contents ==="
REQUIRED_LIBS=(
    "$STAGE/lib/aarch64-linux-gnu/libvulkan_freedreno.so"
    "$STAGE/lib/aarch64-linux-gnu/libgallium-27.0.0-devel.so"
    "$STAGE/lib/aarch64-linux-gnu/libLLVM.so.20.1"
    "$STAGE/lib/aarch64-linux-gnu/libtva_drm_shim_wayland.so"
    "$STAGE/lib/aarch64-linux-gnu/libEGL_mesa.so.0"
    "$STAGE/lib/aarch64-linux-gnu/libEGL.so.1"
    "$STAGE/lib/aarch64-linux-gnu/libGLESv2.so.2"
    "$STAGE/lib/aarch64-linux-gnu/libvulkan.so.1"
)
for req in "${REQUIRED_LIBS[@]}"; do
    if [ ! -e "$req" ]; then
        echo "ERROR: Missing required staged library: $req" >&2
        exit 1
    fi
done

if find "$STAGE" -name 'libxml2.so*' | grep -q .; then
    echo "ERROR: Forbidden libxml2.so* found in stage!" >&2
    exit 1
fi

if [ -f "$ICD_JSON" ] && ! grep -q '/opt/turnip/lib/aarch64-linux-gnu/libvulkan_freedreno.so' "$ICD_JSON"; then
    echo "ERROR: freedreno_icd.aarch64.json does not reference /opt/turnip!" >&2
    exit 1
fi

mkdir -p "$(dirname "$OUT_TAR")"
TMP_OUT="${OUT_TAR}.tmp.$$"
rm -f "$TMP_OUT"
tar --format=gnu --owner=0 --group=0 --numeric-owner -C "$STAGE" -cf - . | gzip -6 > "$TMP_OUT"
mv -f "$TMP_OUT" "$OUT_TAR"

echo "=== Built $OUT_TAR ==="
ls -lh "$OUT_TAR"
