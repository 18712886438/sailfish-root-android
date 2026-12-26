# Sailfish OS 5.2 ARM64 GPU Acceleration Kit (`runtime/gpu-kit/`)

Unified, self-testing hardware GPU acceleration kit for **Sailfish OS 5.2.0.22 ARM64**
running inside a Droidspaces Root container with Anland V3 on Android.

## Architecture Overview

| Target Hardware | `sfos-anland-bridge` | `lipstick` Compositor | Silica Apps, `maliit-server`, Gecko 115 `sailfish-browser` |
|---|---|---|---|
| **Adreno** (`/dev/kgsl-3d0`, `gpucheck` PASS) | Mesa 27.0 Turnip+Zink (`/opt/turnip`) -> zero-copy `GPU_DMABUF` (120Hz) | Mesa 27.0 Turnip+Zink + `libtva_drm_shim_wayland.so` + `liblipstick-shm-alpha.so` -> `zwp_linux_dmabuf_v1` | **ANGLE-over-Vulkan + Turnip** (`/opt/sfos-gpu/angle/lib`, `MESA_VK_WSI_DEBUG=sw`, `mailbox`) + Gecko WebRender |
| **Adreno (`--turnip-only`)** | Mesa 27.0 Turnip+Zink (`GPU_DMABUF`) | Mesa 27.0 Turnip+Zink (`zwp_linux_dmabuf_v1`) | Stock Sailfish Mesa 24.1 `llvmpipe` (known-safe fallback) |
| **ARM Mali** (`/dev/mali0`, `gpucheck` PASS) | Stock `/usr/lib64` -> `MMAP_NEON` | **ANGLE-over-Vulkan + PanVK-kbase** + `libsfoskbase.so` + `liblipstick-shm-alpha.so` (`MESA_VK_WSI_DEBUG=sw,linear`) | **ANGLE-over-Vulkan + PanVK-kbase** + `libsfoskbase.so` (`MESA_VK_WSI_DEBUG=sw,linear`, `mailbox`) + Gecko WebRender |
| **Fallback / Failed `gpucheck`** | Stock `/usr/lib64` -> `MMAP_NEON` | Stock Sailfish Mesa 24.1 `llvmpipe` (`QSG_RENDER_LOOP=basic`) | Stock Sailfish Mesa 24.1 `llvmpipe` |

### Why ANGLE-over-Vulkan Works Across `setgid` Boosters & Gecko 115 WebRender

1. **Preserves `chmod g+s` on `/usr/bin/sailjail` & `/usr/libexec/mapplauncherd/booster-*` (`AT_SECURE=1`)**:
   - Linux `ld.so` strips `LD_LIBRARY_PATH`/`LD_PRELOAD` for `setgid` binaries.
   - `sfos-gpu-probe` registers `/opt/sfos-gpu/angle/lib` (`10-sfos-gpu-angle.conf`) and `/opt/sfos-gpu/deps/lib` (`11-sfos-gpu-deps.conf`) in `/etc/ld.so.conf.d/` ONLY after `sfos-gpucheck` + `--angle-check` pass, and removes them cleanly on fallback.
   - Thin ELF `DT_NEEDED` aliases (`libangle-egl-alias.so` with `SONAME=libEGL.so -> libEGL.so.1`, and `libangle-gles-alias.so` with `SONAME=libGLESv2.so.2 -> libGLESv2.so`) ensure both Qt5 (`DT_NEEDED: libEGL.so.1`, `libGLESv2.so.2`) and Gecko (`dlopen("libEGL.so")`, `dlopen("libGLESv2.so")`) resolve via `/etc/ld.so.cache` to the **exact same** `libangle-wayland.so` and `libangle-gles.so` instances even under `AT_SECURE=1`.
   - `libangle-wayland.so` loads `/opt/sfos-gpu/angle/lib/libangle-egl.so` (SONAME patched to `libAEG.so`) by absolute path so `AT_SECURE=1` never breaks internal `dlopen`.
   - Active Vulkan ICD is written to `/usr/share/vulkan/icd.d/sfos-active-icd.json`, which Vulkan Loader 1.4.309 reads even when `secure_getenv("VK_DRIVER_FILES")` returns `NULL` under `AT_SECURE=1`.
   - `os_get_option()` in Turnip & PanVK uses plain `getenv()`, so `MESA_VK_WSI_DEBUG` and `MESA_VK_WSI_PRESENT_MODE` from `/var/lib/environment/nemo/91-sfos-gpu.conf` (and `angle_wayland.c`'s constructor defaults) remain active under `AT_SECURE=1`.
   - `sfos-anland-bridge` (root) and `sailfish-lipstick` (`sg privileged`) run with `AT_SECURE=0` and explicit `LD_LIBRARY_PATH=/opt/turnip/lib/aarch64-linux-gnu`, which always beats `/etc/ld.so.cache`, preserving zero-copy `GPU_DMABUF` @ 120Hz on Adreno.

2. **Gecko 115 WebRender & `maliit-server` Fixes**:
   - `angle_wayland.c` pairs thread-local GLES 3.0 contexts (Gecko RenderThread `SingletonGL` + offscreen WebRender `GLContext` with `share=NULL`) into one EGL share group so `WrShaders` link cleanly, upgrades GLES 2.0 requests to 3.0 with fallback, and strips `EGL_ANGLE_*` client extensions so Gecko takes the Linux Wayland GLES 3 path.
   - `liblipstick-shm-alpha.so` maps Turnip/PanVK WSI's `WL_SHM_FORMAT_XRGB8888 (1)` to `WL_SHM_FORMAT_ARGB8888 (0)` in Lipstick so `maliit-server` transparent overlay, `sailfish-browser` transparent Qt chrome over Gecko WebView, and Silica ambience translucency composite cleanly (disable with `SFOS_SHM_ALPHA_FIX=0`).
   - Child apps retain `QSG_RENDER_LOOP=basic` (safe for Gecko EmbedLite / `libmpv`); `angle_wayland.c` disables GUI-thread swap sleeps on `basic` loop.

3. **ARM Mali (`/dev/mali0`) PanVK-kbase Support**:
   - Bundles `JimVulkan/mali-panvk` v1.7.0 glibc r11 (`libvulkan_panfrost.so`, SHA-256 `43870eb5c6ec0ec22627ccb41f77fdce77c1f0ab3d19b0dd2fb87ecf6906ff40`, max `GLIBC_2.29`, Wayland WSI + kbase built in).
   - Bundles `libsfoskbase.so` (`src/kbase_compat.c`): `MEM_EXEC_INIT` ordering on 5.10 kbase, 16-byte `CS_TILER_HEAP_INIT` fallback, Valhall v10 8-scoreboard CSF wait-mask clamping, and kbase-gated 6-thread parallel WSI readback `memcpy` (zero overhead in non-GPU processes when loaded via `/etc/ld.so.preload`).
   - **Kernel note for Mali containers**: On vendor `mali_kbase` modules that call `find_get_pid(kctx->tgid)` in a PID namespace (`dmesg: Failed to get pid pointer`), load `lkm/src/mali_nsfix` (`mali_nsfix.ko`) on the Android host first; otherwise `sfos-gpucheck` detects the failure and safely falls back to `llvmpipe`.

## Files & Tarballs

- `turnip-opt-arm64.tar.gz` — Clean Mesa 27.0.0-devel Adreno Turnip+Zink stack extracted to `/opt/turnip` (`0755 root:root`, zero `libxml2.so*`, zero macOS `._*`).
- `sfos-gpu-opt-arm64.tar.gz` — Clean 8.4 MiB ARM64 kit extracted to `/opt/sfos-gpu` (natively compiled on Sailfish 5.2 GCC 13.4 + GLIBC 2.41):
  - `bin/sfos-gpucheck` — 5s-watchdog Vulkan 2-pass pixel-readback self-test (`--probe`, `--angle-check`)
  - `angle/lib/{libangle-wayland.so,libangle-egl.so,libangle-gles.so,libangle-egl-alias.so,libangle-gles-alias.so}` + symlinks
  - `deps/lib/{libvulkan.so.1.4.309,libXext.so.6.4.0,libX11*.so*,libxcb*.so*,libXau*,libXdmcp*,libxshmfence*,libbsd*,libmd*}`
  - `icd/{libvulkan_panfrost.so,freedreno_icd.aarch64.json,panfrost_kbase_icd.aarch64.json}`
  - `lib/{libsfoskbase.so,liblipstick-shm-alpha.so}`
  - `systemd/{sfos-gpu-probe.service,99-sfos-gpu.conf,sailfish-lipstick.sh}`
- `src/` — Reproducible C sources (`angle_wayland.c`, `gpucheck.c`, `kbase_compat.c`, `lipstick_shm_alpha.c`, `alias_stub.c`, `Makefile`).
- `fetch_and_pack_gpu_kit.py` — Clean tarball packager with forbidden-file assertions.
- `../bridges/sfos-gpu-probe` — Boot-time probe & configurator (install to `/usr/local/bin/sfos-gpu-probe`).

## Build & Deploy Integration (`@integrator`)

### 1. Rootfs Build (`build_sfos_rootfs.sh`) & Live Container Deploy
```sh
# Extract GPU kits cleanly
mkdir -p "$ROOT/opt/turnip" "$ROOT/opt/sfos-gpu"
tar -xzf runtime/gpu-kit/turnip-opt-arm64.tar.gz -C "$ROOT/opt/turnip"
tar -xzf runtime/gpu-kit/sfos-gpu-opt-arm64.tar.gz -C "$ROOT/opt/sfos-gpu"
rm -f "$ROOT/opt/turnip/lib/aarch64-linux-gnu/libxml2.so"*

# Install sfos-gpu-probe + systemd unit + bridge drop-in + lipstick wrapper
install -m 0755 runtime/bridges/sfos-gpu-probe "$ROOT/usr/local/bin/sfos-gpu-probe"
install -m 0644 runtime/gpu-kit/systemd/sfos-gpu-probe.service "$ROOT/etc/systemd/system/sfos-gpu-probe.service"
ln -sf /etc/systemd/system/sfos-gpu-probe.service "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-gpu-probe.service"

mkdir -p "$ROOT/etc/systemd/system/sfos-anland-bridge.service.d"
rm -f "$ROOT/etc/systemd/system/sfos-anland-bridge.service.d/turnip.conf"
install -m 0644 runtime/gpu-kit/systemd/99-sfos-gpu.conf "$ROOT/etc/systemd/system/sfos-anland-bridge.service.d/99-sfos-gpu.conf"
install -m 0755 runtime/gpu-kit/systemd/sailfish-lipstick.sh "$ROOT/usr/local/bin/sailfish-lipstick"
```

### 2. Rebuilding Native Binaries Inside Sailfish 5.2 (Optional)
Prebuilt Sailfish 5.2 ARM64 binaries are already inside `sfos-gpu-opt-arm64.tar.gz`. To rebuild natively inside Sailfish 5.2:
```sh
make -C /path/to/src VK_INC=/path/to/vulkan-headers VK_LIB=/opt/sfos-gpu/deps/lib ANGLE_LIB=/opt/sfos-gpu/angle/lib
```

### 3. Runtime Diagnostics & Override Controls
```sh
# Inspect active GPU status JSON
sfos-gpu-probe --status

# Force fresh Vulkan pixel-readback probe (ignores /var/cache/sfos-gpucheck/probe.cache)
sfos-gpu-probe --reprobe

# Instant fallback to Turnip+Zink on bridge+Lipstick ONLY (llvmpipe child apps)
sfos-gpu-probe --turnip-only

# Instant full software llvmpipe fallback (restores /usr/lib64 Mesa 24.1)
sfos-gpu-probe --software

# Persistent/runtime override file (optional): /etc/sfos-gpu.conf or /run/sfos-gpu/gpu_mode.env
#   SFOS_GPU_MODE=auto|angle|turnip-only|panvk|software
#   SFOS_GPU_CHILD_ANGLE=1|0
#   SFOS_GPU_GECKO_WEBRENDER=1|0
```
