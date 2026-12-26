#!/bin/sh
# Reference /usr/local/bin/sailfish-lipstick wrapper integrating /run/sfos-gpu/lipstick.env
# (Install via build_sfos_rootfs.sh / sfos-ctl.sh — keeps zero-copy Turnip+Zink on Adreno,
#  ANGLE+PanVK on Mali, and stock llvmpipe fallback automatically.)
mkdir -p /run/display
chmod 0777 /run/display 2>/dev/null || true
for _ in $(seq 1 30); do
    [ -S /run/sfos-anland/wayland-0 ] && break
    sleep 0.5
done
export WAYLAND_PARENT_SOCKET="/run/sfos-anland/wayland-0"
export SFOS_PARENT_WAYLAND_DISPLAY="/run/sfos-anland/wayland-0"

load_lipstick_env() {
    local env_file="$1"
    [ -f "$env_file" ] && [ ! -L "$env_file" ] || return 1
    while IFS='=' read -r raw_key raw_val || [ -n "$raw_key" ]; do
        raw_key="$(printf '%s' "$raw_key" | tr -d ' \t\r')"
        case "$raw_key" in
            ""|\#*) continue ;;
        esac
        raw_val="$(printf '%s' "$raw_val" | tr -d '\r')"
        case "$raw_val" in
            \'*\') raw_val="${raw_val#\'}" ; raw_val="${raw_val%\'}" ;;
            \"*\") raw_val="${raw_val#\"}" ; raw_val="${raw_val%\"}" ;;
        esac
        case "$raw_key" in
            LD_LIBRARY_PATH|__EGL_VENDOR_LIBRARY_DIRS|VK_ICD_FILENAMES|VK_DRIVER_FILES|\
            LIBGL_DRIVERS_PATH|MESA_LOADER_DRIVER_OVERRIDE|GALLIUM_DRIVER|TU_DEBUG|\
            MESA_SHADER_CACHE_DIR|MESA_SHADER_CACHE_MAX_SIZE|QSG_RENDER_LOOP|\
            LIBGL_ALWAYS_SOFTWARE|LD_PRELOAD|SFOS_GPU|SFOS_GPU_DRIVER|\
            ANGLE_DEFAULT_PLATFORM|MESA_VK_WSI_DEBUG|MESA_VK_WSI_PRESENT_MODE|mesa_glthread)
                export "${raw_key}=${raw_val}"
                ;;
        esac
    done < "$env_file"
    return 0
}

if load_lipstick_env /run/sfos-gpu/lipstick.env; then
    :
elif [ -r /opt/turnip/lib/aarch64-linux-gnu/libvulkan_freedreno.so ] && [ -w /dev/kgsl-3d0 ]; then
    export LD_LIBRARY_PATH="/opt/turnip/lib/aarch64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export __EGL_VENDOR_LIBRARY_DIRS="/opt/turnip/share/glvnd/egl_vendor.d"
    export VK_ICD_FILENAMES="/opt/turnip/share/vulkan/icd.d/freedreno_icd.aarch64.json"
    export LIBGL_DRIVERS_PATH="/opt/turnip/lib/aarch64-linux-gnu/dri"
    export MESA_LOADER_DRIVER_OVERRIDE="zink"
    export GALLIUM_DRIVER="zink"
    export TU_DEBUG="noconform"
    export MESA_SHADER_CACHE_DIR="/home/defaultuser/.cache/mesa_shader_cache"
    export LD_PRELOAD="/opt/turnip/lib/aarch64-linux-gnu/libtva_drm_shim_wayland.so:/usr/local/lib/libwayland-parent.so"
else
    export LD_PRELOAD="/usr/local/lib/libwayland-parent.so"
fi
exec /usr/bin/lipstick --systemd "$@"
