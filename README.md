# Sailfish OS 5.2 on Rooted Android (`sailfish-root-android`)

在已获取 Root 权限的 ARM64 Android 设备上，以 **Droidspaces 容器 + Anland V3 零拷贝 Wayland 显示桥 + 原生硬件/GPU 加速套件** 完整运行 **Sailfish OS 5.2.0.22 ARM64**。

Run full **Sailfish OS 5.2.0.22 ARM64** natively on rooted ARM64 Android devices via **Droidspaces container runtime**, **Anland V3 zero-copy Wayland bridge**, hardware GPU acceleration (**Adreno Turnip+Zink / ANGLE-over-Vulkan** & **ARM Mali PanVK-kbase**), and full Android hardware bridges.

---

## 架构概览 / Architecture

| 模块 / Component | 路径 / Path | 说明 / Description |
|---|---|---|
| **Android Host App** | `app/` | `org.sailfishos.droidspaces`（Android API 30–36, `arm64-v8a`），内置 Anland V3 零拷贝显示消费者、AAudio 双向音频、Camera2 NDK、蓝牙/网络/定位/传感器宿主桥接以及预编译 GKI 内核模块（`droidspaces_core` / `v4l2loopback`）。 |
| **Zero-Copy Wayland Bridge** | `display/sfos-anland-bridge/` | 容器侧 `sfos-anland-bridge` + `libwayland-parent.so`，将 Sailfish Lipstick 合成器与 Android Surface 零拷贝桥接（Adreno 支持 `GPU_DMABUF` 120Hz，通用回退 `MMAP_NEON`）。 |
| **Unified GPU Kit** | `runtime/gpu-kit/` | Adreno Mesa 27.0 Turnip+Zink（`/opt/turnip`）+ ANGLE-over-Vulkan / ARM Mali PanVK-kbase 统一自检套件（`/opt/sfos-gpu`），启动时由 `sfos-gpu-probe` 自动探测并支持自动回退至 `llvmpipe`。 |
| **Hardware & Ecosystem Bridges** | `runtime/bridges/` | 容器内原生 ARM64 硬件桥接（ConnMan、BlueZ 5、V4L2/Qt5 Camera `libsfoscamera.so`、GeoClue、Power/Haptics、Orientation）与生态配置（中文 `zh_CN.utf8`、CJK/Emoji Fontconfig、Jolla Store 双层 SSU 映射、Chum / Storeman / SailfishClub）。 |
| **Rootfs Builder & CI Cache** | `runtime/` | 可复现双阶段 Sailfish OS 5.2.0.22 ARM64 Rootfs 构建脚本（`build_sfos_rootfs.sh`、`ci_fetch_sfos_cache.sh`）及 3 个经 SHA-256 校验的社区商店 RPM（`third-party-rpms/`）。 |
| **Kernel Modules (LKM)** | `lkm/` | GKI `droidspaces_core`、`mali_nsfix` 与 `v4l2loopback` 源码与构建脚本。 |

---

## 从 GitHub Releases 安装 / Install from Releases

1. **下载 Release 产物**（[Releases](https://github.com/18712886438/sailfish-root-android/releases)）：
   - `sailfish-droidspaces-release.apk`（或 `sailfish-droidspaces-debug.apk`）
   - `sailfish-5.2.0.22-arm64-rootfs.tar.gz`
   - `SHA256SUMS.txt`

2. **校验文件完整性 / Verify checksums**：
   ```bash
   sha256sum -c SHA256SUMS.txt
   ```

3. **安装 APK 并推送 Rootfs 至设备 / Install APK & push rootfs**：
   ```bash
   adb install -r sailfish-droidspaces-release.apk
   adb push sailfish-5.2.0.22-arm64-rootfs.tar.gz /data/local/tmp/
   adb shell su -c "mkdir -p /data/local/Droidspaces && mv /data/local/tmp/sailfish-5.2.0.22-arm64-rootfs.tar.gz /data/local/Droidspaces/"
   ```

4. **启动 Sailfish OS**：
   - 打开桌面图标 **Sailfish OS**，授予 Root 权限即可自动解包并启动完整 Sailfish OS 5.2.0.22 桌面。

---

## GitHub Actions CI/CD 自动构建与发布 / CI & Release Trigger

仓库配置了完全可复现的 GitHub Actions 工作流（[`.github/workflows/build-release.yml`](.github/workflows/build-release.yml)），**无需在 Git 中提交任何大体积缓存或 Rootfs 归档**：

- **`build-apk`**（`ubuntu-24.04`）：自动安装 JDK 17、Android SDK 36、NDK `29.0.14206865` 与 CMake `3.22.1`，执行单元测试并构建 Debug/Release APK。
- **`build-rootfs`**（`ubuntu-24.04-arm` 原生 ARM64 Runner）：
  1. 原生运行 `runtime/gpu-kit/build_turnip_opt.sh` 动态组装 `turnip-opt-arm64.tar.gz`（从 Ubuntu 24.04 ARM64 官方 `.deb` 提取 `libllvm20` 等运行时依赖并与 `mesa-turnip.tar.gz` 合成）。
  2. 使用 `opensuse/tumbleweed:latest` + `runtime/ci_fetch_sfos_cache.sh` 从 Jolla 官方公开源并行拉取并逐包 SHA-256 校验全部 Sailfish OS 5.2.0.22 RPM（`solve.xml` + HD z2.0/z2.5 图标 + 商店 + 生态组件）。
  3. 运行 `runtime/build_sfos_rootfs.sh install` 生成 GNU tar 格式的 `sailfish-5.2.0.22-arm64-rootfs.tar.gz`，并自动校验 0 PAX 头、包数量、相机插件、GPU 套件与 systemd 单元完整性。
- **`release`**：自动生成 `SHA256SUMS.txt` 并发布至 GitHub Releases。

### 触发新版本发布 / Trigger a Release

```bash
git tag -a v5.2.0.22-r2 -m "Release v5.2.0.22-r2"
git push origin v5.2.0.22-r2
```

也可在 GitHub Actions 页面手动触发 `workflow_dispatch`，按需指定 `release_tag`、`publish_release` 与 `build_rootfs`。

---

## 本地构建 / Local Build

### 1. 构建 Android APK
```bash
cd app
./gradlew :app:testDebugUnitTest :app:assembleDebug :app:assembleRelease
```

### 2. 本地组装 `/opt/turnip`（ARM64 Ubuntu 24.04 或 Docker）
```bash
docker run --rm --platform linux/arm64 \
  -v "$PWD/runtime/gpu-kit:/work/gpu-kit" \
  ubuntu:24.04 \
  /work/gpu-kit/build_turnip_opt.sh \
    --mesa-tar /work/gpu-kit/mesa-turnip.tar.gz \
    --out /work/gpu-kit/turnip-opt-arm64.tar.gz
```

### 3. 本地构建完整 Sailfish OS 5.2.0.22 ARM64 Rootfs
```bash
# 步骤 A：拉取并 SHA-256 校验离线 RPM 缓存（首次需联网，后续可复用 runtime/rpm-cache）
docker run --rm --privileged --platform linux/arm64 \
  -v "$PWD:/work:ro" \
  -v "$PWD/runtime/rpm-cache:/rpm-cache" \
  opensuse/tumbleweed:latest \
  /work/runtime/ci_fetch_sfos_cache.sh --rpm-cache /rpm-cache --solve-only

runtime/ci_fetch_sfos_cache.sh \
  --rpm-cache "$PWD/runtime/rpm-cache" \
  --third-party "$PWD/runtime/third-party-rpms" \
  --fetch-only

# 步骤 B：离线安装并打包 GNU tar Rootfs
docker run --rm --privileged --platform linux/arm64 \
  -e RPM_CACHE=/rpm-cache \
  -e BRIDGE_SRC=/work/display/sfos-anland-bridge \
  -e RUNTIME_BRIDGES=/work/runtime/bridges \
  -e GPU_KIT_DIR=/work/runtime/gpu-kit \
  -e OUT=/out \
  -v "$PWD:/work:ro" \
  -v "$PWD/runtime/rpm-cache:/rpm-cache" \
  -v "$PWD/runtime/sfos-rootfs-out:/out" \
  opensuse/tumbleweed:latest \
  /work/runtime/build_sfos_rootfs.sh install
```
