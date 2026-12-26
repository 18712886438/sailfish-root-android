#!/usr/bin/env bash
# Two-phase resumable Sailfish OS 5.2.0.22 ARM64 rootfs builder.
#   solve   : refresh Jolla repos & export solve.xml + full repodata to $RPM_CACHE
#   install : seed zypp cache from $RPM_CACHE, install offline RPMs, compile Anland
#             Wayland bridge, install GPU kit + all HW/camera/radio bridges + ecosystem,
#             and pack rootfs tarball
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PHASE="${1:-install}"
case "$PHASE" in
    --phase=*) PHASE="${PHASE#--phase=}" ;;
esac

ROOT="${ROOT:-/sfos-root}"
OUT="${OUT:-/out}"
RPM_CACHE="${RPM_CACHE:-}"
BRIDGE_SRC="${BRIDGE_SRC:-}"
RUNTIME_BRIDGES="${RUNTIME_BRIDGES:-}"
GPU_KIT_DIR="${GPU_KIT_DIR:-}"

if [ -z "$RPM_CACHE" ]; then
    for cand in /rpm-cache /work/runtime/rpm-cache "$SCRIPT_DIR/rpm-cache"; do
        if [ -d "$cand" ]; then
            RPM_CACHE="$cand"
            break
        fi
    done
    RPM_CACHE="${RPM_CACHE:-/rpm-cache}"
fi

if [ -z "$BRIDGE_SRC" ]; then
    for cand in /bridge-src /work/display/sfos-anland-bridge "$SCRIPT_DIR/../display/sfos-anland-bridge"; do
        if [ -d "$cand" ]; then
            BRIDGE_SRC="$cand"
            break
        fi
    done
fi

if [ -z "$RUNTIME_BRIDGES" ]; then
    for cand in \
        /runtime-bridges \
        /work/runtime/bridges \
        "$SCRIPT_DIR/bridges" \
        ${BRIDGE_SRC:+"$BRIDGE_SRC/../../runtime/bridges"}; do
        if [ -n "$cand" ] && [ -d "$cand" ]; then
            RUNTIME_BRIDGES="$cand"
            break
        fi
    done
fi

if [ -z "$GPU_KIT_DIR" ]; then
    for cand in \
        /gpu-kit \
        /work/runtime/gpu-kit \
        "$SCRIPT_DIR/gpu-kit" \
        ${RUNTIME_BRIDGES:+"$RUNTIME_BRIDGES/../gpu-kit"}; do
        if [ -n "$cand" ] && [ -d "$cand" ]; then
            GPU_KIT_DIR="$cand"
            break
        fi
    done
fi

SAILFISH_URL="https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/"
APPS_URL="https://releases.jolla.com/jolla-apps/5.2.0.22/aarch64/"

PKGS=(
    patterns-sailfish-core
    patterns-sailfish-mw
    patterns-sailfish-ui
    patterns-sailfish-applications
    jolla-sessions-qt5
    lipstick-jolla-home-qt5
    qt5-qtwayland-wayland_egl
    mce
    systemd
    dbus
    zypper
    ssu
    ssu-vendor-data-jolla
    sailfishsecretsdaemon-secretsplugins-default
    libsailfishsecrets
    libsailfishcrypto
    mesa-llvmpipe-libEGL
    mesa-llvmpipe-libGLESv2
    mesa-llvmpipe-libgbm
    mesa-llvmpipe-dri-swrast-driver
    mesa-llvmpipe-libglapi
    wayland-egl
    pulseaudio
    pulseaudio-module-keepalive
    libngf-qt5-qtfeedback
    jolla-settings
    jolla-settings-system
    jolla-clock
    jolla-calculator
    jolla-notes
    jolla-contacts
    jolla-gallery
    sailfish-browser
    fingerterm
    jolla-calendar
    jolla-mediaplayer
    jolla-keyboard
    jolla-keyboard-layout-western
    jolla-keyboard-layout-chinese
    jolla-keyboard-hunspell-corrector
    jolla-keyboard-hunspell-corrector-en
    hunspell
    hunspell-dictionaries-en
    sailfish-content-graphics-default
    iproute
    procps-ng
    shadow-utils
    util-linux
    gcc
    glibc-devel
    linux-glibc-devel
    make
    pkgconfig
    wayland-devel
    wayland-egl-devel
    mesa-llvmpipe-libEGL-devel
    mesa-llvmpipe-libGLESv2-devel
)

mkdir -p "$ROOT/etc/zypp/repos.d" "$ROOT/var/lib/rpm" "$ROOT/usr/lib/sysimage" \
         "$ROOT/var/cache/zypp/packages" "$ROOT/var/cache/zypp/raw" \
         "$ROOT/dev" "$ROOT/proc" "$ROOT/sys" "$ROOT/tmp" "$OUT" "$RPM_CACHE/meta"
# Bridge host builder /usr/lib/sysimage/rpm -> Sailfish /var/lib/rpm (both ndb)
if [ ! -e "$ROOT/usr/lib/sysimage/rpm" ]; then
    ln -s ../../../var/lib/rpm "$ROOT/usr/lib/sysimage/rpm"
fi
[ -f "$ROOT/var/lib/rpm/Packages.db" ] || rpm --root "$ROOT" --dbpath /var/lib/rpm --initdb 2>/dev/null || true
chmod 1777 "$ROOT/tmp"
[ -c "$ROOT/dev/null" ]    || { rm -f "$ROOT/dev/null";    mknod -m 0666 "$ROOT/dev/null"    c 1 3 2>/dev/null || true; }
[ -c "$ROOT/dev/zero" ]    || { rm -f "$ROOT/dev/zero";    mknod -m 0666 "$ROOT/dev/zero"    c 1 5 2>/dev/null || true; }
[ -c "$ROOT/dev/full" ]    || { rm -f "$ROOT/dev/full";    mknod -m 0666 "$ROOT/dev/full"    c 1 7 2>/dev/null || true; }
[ -c "$ROOT/dev/random" ]  || { rm -f "$ROOT/dev/random";  mknod -m 0666 "$ROOT/dev/random"  c 1 8 2>/dev/null || true; }
[ -c "$ROOT/dev/urandom" ] || { rm -f "$ROOT/dev/urandom"; mknod -m 0666 "$ROOT/dev/urandom" c 1 9 2>/dev/null || true; }

if ! zypper --root "$ROOT" lr sailfish >/dev/null 2>&1; then
    zypper --root "$ROOT" --non-interactive --no-gpg-checks ar -k "$SAILFISH_URL" sailfish
fi
if ! zypper --root "$ROOT" lr sfos-apps >/dev/null 2>&1; then
    zypper --root "$ROOT" --non-interactive --no-gpg-checks ar -k "$APPS_URL" sfos-apps
fi

if [ "$PHASE" = "solve" ]; then
    zypper --root "$ROOT" --non-interactive --gpg-auto-import-keys ref
    zypper --root "$ROOT" --non-interactive --xmlout --no-gpg-checks \
        in --no-recommends --dry-run "${PKGS[@]}" > "$RPM_CACHE/solve.xml" || true
    for r in sailfish sfos-apps; do
        mkdir -p "$RPM_CACHE/meta/$r"
        cp -af "$ROOT/var/cache/zypp/raw/$r/repodata/." "$RPM_CACHE/meta/$r/"
    done
    echo "SOLVE_OK"
    exit 0
fi

# --- PHASE: install ---
# Fail fast if any required build input directory or prebuilt artifact is missing (never skip silently!)
if [ -z "$BRIDGE_SRC" ] || [ ! -d "$BRIDGE_SRC" ] || [ ! -f "$BRIDGE_SRC/sfos_anland_bridge.c" ]; then
    echo "ERROR: BRIDGE_SRC missing or invalid (resolved: '${BRIDGE_SRC:-<unset>}')" >&2
    exit 1
fi
if [ -z "$RUNTIME_BRIDGES" ] || [ ! -d "$RUNTIME_BRIDGES" ]; then
    echo "ERROR: RUNTIME_BRIDGES directory missing (resolved: '${RUNTIME_BRIDGES:-<unset>}'). Set RUNTIME_BRIDGES=/path/to/runtime/bridges" >&2
    exit 1
fi
if [ -z "$GPU_KIT_DIR" ] || [ ! -d "$GPU_KIT_DIR" ] || [ ! -f "$GPU_KIT_DIR/sfos-gpu-opt-arm64.tar.gz" ]; then
    echo "ERROR: GPU_KIT_DIR or sfos-gpu-opt-arm64.tar.gz missing (resolved: '${GPU_KIT_DIR:-<unset>}')" >&2
    exit 1
fi
if [ ! -d "$RPM_CACHE/meta" ] || [ ! -d "$RPM_CACHE/packages" ]; then
    echo "ERROR: RPM_CACHE missing meta/ or packages/ under '$RPM_CACHE'" >&2
    exit 1
fi

REQUIRED_BRIDGE_FILES=(
    "$RUNTIME_BRIDGES/sfos-ecosystem-setup.sh"
    "$RUNTIME_BRIDGES/sfos-display-geometry"
    "$RUNTIME_BRIDGES/sfos-gpu-probe"
    "$RUNTIME_BRIDGES/bin-arm64/sfos-connman-bridge"
    "$RUNTIME_BRIDGES/bin-arm64/sfos-bluez-bridge"
    "$RUNTIME_BRIDGES/bin-arm64/sfos-v4l2-feeder"
    "$RUNTIME_BRIDGES/bin-arm64/sfos-geoclue-bridge"
    "$RUNTIME_BRIDGES/bin-arm64/sfos-power-haptics-bridge"
    "$RUNTIME_BRIDGES/bin-arm64/sfos-orientation-bridge"
    "$RUNTIME_BRIDGES/bin-arm64/libsfoscamera.so"
    "$RUNTIME_BRIDGES/sfos-geoclue.service"
    "$RUNTIME_BRIDGES/sfos-power-haptics.service"
    "$RUNTIME_BRIDGES/sfos-orientation.service"
    "$RUNTIME_BRIDGES/sfos-connman-bridge.service"
    "$RUNTIME_BRIDGES/sfos-bluez-bridge.service"
    "$RUNTIME_BRIDGES/sfos-v4l2-feeder@.service"
    "$GPU_KIT_DIR/systemd/sfos-gpu-probe.service"
    "$GPU_KIT_DIR/systemd/99-sfos-gpu.conf"
    "$GPU_KIT_DIR/systemd/sailfish-lipstick.sh"
)
for req in "${REQUIRED_BRIDGE_FILES[@]}"; do
    if [ ! -f "$req" ]; then
        echo "ERROR: Required runtime artifact missing: $req" >&2
        exit 1
    fi
done

echo "=== Seeding offline zypper repodata & RPM package cache into $ROOT/var/cache/zypp ==="
for r in sailfish sfos-apps; do
    if [ ! -f "$RPM_CACHE/meta/$r/repomd.xml" ] || [ ! -d "$RPM_CACHE/packages/$r" ]; then
        echo "ERROR: Offline zypper cache incomplete for repo '$r' in $RPM_CACHE" >&2
        exit 1
    fi
    mkdir -p "$ROOT/var/cache/zypp/raw/$r/repodata" "$ROOT/var/cache/zypp/packages/$r"
    cp -af "$RPM_CACHE/meta/$r/." "$ROOT/var/cache/zypp/raw/$r/repodata/"
    cp -al "$RPM_CACHE/packages/$r/." "$ROOT/var/cache/zypp/packages/$r/" 2>/dev/null || \
        cp -af "$RPM_CACHE/packages/$r/." "$ROOT/var/cache/zypp/packages/$r/"
done

echo "=== Installing Sailfish OS 5.2.0.22 packages from pre-fetched cache ==="
rc=0
zypper --root "$ROOT" --non-interactive --no-gpg-checks --no-refresh \
    in --no-recommends "${PKGS[@]}" || rc=$?
if [ "$rc" -ne 0 ] && [ "$rc" -ne 107 ]; then
    echo "zypper failed with exit code $rc" >&2
    exit "$rc"
fi
echo "zypper install finished cleanly (rc=$rc)"

# Install official z2.0 / z2.5 Retina graphics RPMs (--nodeps skips bare-metal LUKS/OTA splash deps)
if compgen -G "$RPM_CACHE/packages/sailfish/sailfish-content-graphics-*-z2.*.rpm" >/dev/null; then
    echo "=== Installing Sailfish OS z2.0 / z2.5 HD graphics RPMs ==="
    rpm --root "$ROOT" --dbpath /var/lib/rpm -Uvh --nodeps --replacepkgs \
        "$RPM_CACHE"/packages/sailfish/sailfish-content-graphics-*-z2.*.rpm
fi

# Install Software Stores (SailfishOS:Chum GUI, Storeman, Jolla Store) AFTER sailfishsecrets* are installed
if compgen -G "$RPM_CACHE/packages/store/*.rpm" >/dev/null; then
    echo "=== Installing Sailfish OS Software Stores & About Resolution RPMs ==="
    rpm --root "$ROOT" --dbpath /var/lib/rpm -Uvh --replacepkgs \
        "$RPM_CACHE"/packages/store/*.rpm
fi

# Install clean Mesa 27.0 Adreno Turnip+Zink stack (/opt/turnip) and unified ANGLE/Turnip/PanVK GPU kit (/opt/sfos-gpu)
if [ -f "$GPU_KIT_DIR/turnip-opt-arm64.tar.gz" ]; then
    echo "=== Extracting /opt/turnip (Adreno Turnip+Zink) ==="
    mkdir -p "$ROOT/opt/turnip"
    tar -xzf "$GPU_KIT_DIR/turnip-opt-arm64.tar.gz" -C "$ROOT/opt/turnip"
    chmod 0755 "$ROOT/opt/turnip"
    rm -f "$ROOT/opt/turnip/lib/aarch64-linux-gnu/libxml2.so"*
fi
echo "=== Extracting /opt/sfos-gpu (ANGLE-over-Vulkan + PanVK-kbase + sfos-gpucheck) ==="
mkdir -p "$ROOT/opt/sfos-gpu"
tar -xzf "$GPU_KIT_DIR/sfos-gpu-opt-arm64.tar.gz" -C "$ROOT/opt/sfos-gpu"
chmod 0755 "$ROOT/opt/sfos-gpu"

# Compile sfos-anland-bridge, libwayland-parent.so, and sfos-gl-probe natively inside Sailfish chroot
BUILD_STAGE="$(mktemp -d "$ROOT/var/cache/bridge-build.XXXXXX")"
chmod 0700 "$BUILD_STAGE"
STAGE_REL="/var/cache/$(basename "$BUILD_STAGE")"
mkdir -p "$ROOT/usr/local/bin" "$ROOT/usr/local/lib"
cp -a "$BRIDGE_SRC"/. "$BUILD_STAGE/"

cat > "$BUILD_STAGE/gl_probe.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
int main(void) {
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (d == EGL_NO_DISPLAY) { fprintf(stderr, "eglGetDisplay failed\n"); return 1; }
    EGLint maj = 0, min = 0;
    if (!eglInitialize(d, &maj, &min)) { fprintf(stderr, "eglInitialize failed: 0x%x\n", eglGetError()); return 2; }
    printf("EGL_VERSION=%d.%d\n", maj, min);
    printf("EGL_VENDOR=%s\n", eglQueryString(d, EGL_VENDOR));
    const EGLint cfg_a[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg; EGLint n = 0;
    if (!eglChooseConfig(d, cfg_a, &cfg, 1, &n) || n < 1) { fprintf(stderr, "eglChooseConfig failed\n"); return 3; }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint pb_a[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface s = eglCreatePbufferSurface(d, cfg, pb_a);
    const EGLint ctx_a[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_a);
    if (!eglMakeCurrent(d, s, s, c)) { fprintf(stderr, "eglMakeCurrent failed\n"); return 4; }
    printf("GL_VENDOR=%s\n", (const char *)glGetString(GL_VENDOR));
    printf("GL_RENDERER=%s\n", (const char *)glGetString(GL_RENDERER));
    printf("GL_VERSION=%s\n", (const char *)glGetString(GL_VERSION));
    return 0;
}
EOF

echo "=== Compiling sfos-anland-bridge + libwayland-parent.so + sfos-gl-probe ==="
chroot "$ROOT" /bin/bash -c "
set -euo pipefail
cd '$STAGE_REL'
make clean all
strip --strip-unneeded sfos-anland-bridge
install -m 0755 sfos-anland-bridge /usr/local/bin/sfos-anland-bridge
gcc -O2 -shared -fPIC -Wall -Wextra wayland_parent.c -o /usr/local/lib/libwayland-parent.so -ldl
strip --strip-unneeded /usr/local/lib/libwayland-parent.so
chmod 0755 /usr/local/lib/libwayland-parent.so
gcc -O2 -Wall gl_probe.c -o /usr/local/bin/sfos-gl-probe -lEGL -lGLESv2
strip --strip-unneeded /usr/local/bin/sfos-gl-probe
chmod 0755 /usr/local/bin/sfos-gl-probe
"

# Keep exact binary parity with prebuilt bin-arm64/sfos-anland-bridge when present
if [ -f "$RUNTIME_BRIDGES/bin-arm64/sfos-anland-bridge" ]; then
    install -m 0755 "$RUNTIME_BRIDGES/bin-arm64/sfos-anland-bridge" "$ROOT/usr/local/bin/sfos-anland-bridge"
fi
cp -af "$ROOT/usr/local/bin/sfos-anland-bridge" "$OUT/sfos-anland-bridge"
cp -af "$ROOT/usr/local/lib/libwayland-parent.so" "$OUT/libwayland-parent.so"
rm -rf "$BUILD_STAGE"

# Record package inventory & glibc version
chroot "$ROOT" rpm -qa --qf '%{NAME}\t%{VERSION}-%{RELEASE}\t%{ARCH}\n' | sort > "$OUT/packages.tsv"
echo "Installed $(wc -l < "$OUT/packages.tsv") Sailfish OS 5.2.0.22 packages"
chroot "$ROOT" ldd --version | sed -n '1p'

# Configure defaultuser (UID/GID 100000) + Droidspaces unified GPU group (GID 786)
chroot "$ROOT" /bin/bash -c '
set -euo pipefail
groupadd -f -g 786 droidspaces-gpu || true
if ! getent group 100000 >/dev/null; then
    groupadd -g 100000 defaultuser
fi
if ! getent passwd 100000 >/dev/null; then
    useradd -m -u 100000 -g 100000 -s /bin/bash defaultuser
fi
for g in users video audio input render privileged sailfish-system droidspaces-gpu; do
    getent group "$g" >/dev/null && usermod -a -G "$g" defaultuser || true
done
echo "defaultuser:sailfish" | chpasswd
echo "root:sailfish" | chpasswd
[ -x /usr/lib/startup/create-home ] && /usr/lib/startup/create-home 100000 || true
[ -x /usr/lib/startup/hw-groups ] && /usr/lib/startup/hw-groups 100000 || true
'

# Install Sailfish 5.2 Ecosystem via root-owned /var/cache staging dir (never /tmp!)
echo "=== Installing Sailfish OS Ecosystem Setup ==="
install -m 0755 "$RUNTIME_BRIDGES/sfos-ecosystem-setup.sh" \
    "$ROOT/usr/local/bin/sfos-ecosystem-setup.sh"
if [ ! -d "$RPM_CACHE/packages/ecosystem" ]; then
    echo "ERROR: Missing $RPM_CACHE/packages/ecosystem" >&2
    exit 1
fi
ECO_STAGE="$ROOT/var/cache/sfos-ecosystem-rpms"
rm -rf "$ECO_STAGE"
mkdir -p "$ECO_STAGE"
chown 0:0 "$ECO_STAGE" 2>/dev/null || true
chmod 0700 "$ECO_STAGE"
cp -a "$RPM_CACHE/packages/ecosystem/." "$ECO_STAGE/"
chroot "$ROOT" /usr/local/bin/sfos-ecosystem-setup.sh --rpm-dir /var/cache/sfos-ecosystem-rpms
rm -rf "$ECO_STAGE"

# Configure Sailfish systemd, Lipstick, DSME (safe), MCE, GPU kit, NAT, Anland bridge
mkdir -p \
    "$ROOT/etc/systemd/system/mce.service.d" \
    "$ROOT/etc/systemd/system/sfos-anland-bridge.service.d" \
    "$ROOT/etc/systemd/system/user@.service.d" \
    "$ROOT/etc/systemd/system/autologin@.service.d" \
    "$ROOT/etc/systemd/user/lipstick.service.d" \
    "$ROOT/etc/systemd/system/graphical.target.wants" \
    "$ROOT/etc/systemd/system/multi-user.target.wants" \
    "$ROOT/etc/dconf/db/vendor-variant.d" \
    "$ROOT/etc/tmpfiles.d" \
    "$ROOT/var/lib/environment/compositor" \
    "$ROOT/var/lib/environment/nemo" \
    "$ROOT/etc/mce" \
    "$ROOT/run/display" \
    "$ROOT/run/sfos-anland"

# Remove linger so systemd-logind never races dsme/bootstate before sfos-user-session.service
rm -f "$ROOT/var/lib/systemd/linger/defaultuser"

cat > "$ROOT/etc/tmpfiles.d/sailfish-droidspaces.conf" <<'EOF'
d /run/user-session 0755 defaultuser defaultuser -
d /run/systemd/boot-status 0755 root root -
EOF

# Safe container DSME (state + dbusproxy only; clean shutdown ordering)
cat > "$ROOT/etc/systemd/system/dsme.service" <<'EOF'
[Unit]
Description=DSME (Safe Container Mode - state/dbus only)
DefaultDependencies=no
Requires=dbus.service
After=local-fs.target dbus.service
Before=sfos-user-session.service user@100000.service shutdown.target
Conflicts=shutdown.target

[Service]
Type=simple
Environment=BOOTSTATE=USER
ExecStart=/usr/sbin/dsme-server -p /usr/lib64/dsme/dbusproxy.so -p /usr/lib64/dsme/dbusautoconnector.so -p /usr/lib64/dsme/state.so
Restart=on-failure
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF
ln -sfn /etc/systemd/system/dsme.service \
    "$ROOT/etc/systemd/system/multi-user.target.wants/dsme.service"

# Bring up Droidspaces NAT eth0 interface automatically
cat > "$ROOT/etc/systemd/system/sfos-net-up.service" <<'EOF'
[Unit]
Description=Bring up Droidspaces eth0 NAT network
After=network-pre.target
Before=network.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'ip link show eth0 >/dev/null 2>&1 || exit 0; ip link set eth0 up; ip addr show eth0 | grep -q "inet " || { dhclient eth0 2>/dev/null || udhcpc -q -n -i eth0 2>/dev/null || { ip addr add 172.28.155.221/16 dev eth0 2>/dev/null; ip route replace default via 172.28.0.1 dev eth0 2>/dev/null; }; }'

[Install]
WantedBy=multi-user.target
EOF
ln -sfn /etc/systemd/system/sfos-net-up.service \
    "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-net-up.service"

cat > "$ROOT/etc/systemd/system/sfos-anland-bridge.service" <<'EOF'
[Unit]
Description=Sailfish OS Zero-Copy Anland V3 Wayland Bridge
Before=user@100000.service
After=local-fs.target sfos-gpu-probe.service

[Service]
Type=simple
User=root
Environment=XDG_RUNTIME_DIR=/run/sfos-anland
RuntimeDirectory=sfos-anland
RuntimeDirectoryMode=0750
ExecStartPre=/bin/mkdir -p /run/display /run/sfos-anland
ExecStartPre=/bin/chown 0:100000 /run/sfos-anland
ExecStartPre=/bin/chmod 0750 /run/sfos-anland
ExecStartPre=/bin/chown 100000:100000 /run/display
ExecStartPre=/bin/chmod 0755 /run/display
ExecStart=/usr/local/bin/sfos-anland-bridge --anland-sock /run/display.sock --wayland-name wayland-0
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF
ln -sfn /etc/systemd/system/sfos-anland-bridge.service \
    "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-anland-bridge.service"

# Boot-time GPU hardware probe (Turnip+ANGLE / PanVK+ANGLE / llvmpipe auto-fallback)
install -m 0755 "$RUNTIME_BRIDGES/sfos-gpu-probe" "$ROOT/usr/local/bin/sfos-gpu-probe"
install -m 0644 "$GPU_KIT_DIR/systemd/sfos-gpu-probe.service" "$ROOT/etc/systemd/system/sfos-gpu-probe.service"
ln -sfn /etc/systemd/system/sfos-gpu-probe.service \
    "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-gpu-probe.service"
rm -f "$ROOT/etc/systemd/system/sfos-anland-bridge.service.d/turnip.conf"
install -m 0644 "$GPU_KIT_DIR/systemd/99-sfos-gpu.conf" \
    "$ROOT/etc/systemd/system/sfos-anland-bridge.service.d/99-sfos-gpu.conf"
install -m 0755 "$GPU_KIT_DIR/systemd/sailfish-lipstick.sh" "$ROOT/usr/local/bin/sailfish-lipstick"

# Ensure bootstate & runtime dirs exist before user@100000.service starts (no blocking systemctl start inside oneshot)
cat > "$ROOT/etc/systemd/system/sfos-user-session.service" <<'EOF'
[Unit]
Description=Prepare and pull Sailfish OS defaultuser graphical session
After=dbus.service dsme.service mce.service sfos-anland-bridge.service systemd-logind.service
Wants=dsme.service sfos-anland-bridge.service mce.service sfos-mce-awake.service user@100000.service
Before=user@100000.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'mkdir -p /run/display /run/user/100000 /run/user-session /run/systemd/boot-status && chown 100000:100000 /run/display /run/user/100000 /run/user-session && chmod 0700 /run/user/100000 && chmod 0755 /run/display && { [ -s /run/systemd/boot-status/bootstate ] || printf "SESSION_TARGET=user-session.target\n" > /run/systemd/boot-status/bootstate; } && touch /run/systemd/boot-status/init-done /run/user-session/user-init-done.flag && chown 100000:100000 /run/user-session/user-init-done.flag'

[Install]
WantedBy=graphical.target
EOF
ln -sfn /etc/systemd/system/sfos-user-session.service \
    "$ROOT/etc/systemd/system/graphical.target.wants/sfos-user-session.service"

cat > "$ROOT/etc/systemd/system/user@.service.d/droidspaces.conf" <<'EOF'
[Unit]
After=dsme.service sfos-user-session.service
Requires=sfos-user-session.service
EOF

# Event-driven MCE keep-awake & auto-unlock daemon (0% idle CPU, prevents MCE blank/tklock freeze)
cat > "$ROOT/usr/local/bin/sfos-mce-awake" <<'EOF'
#!/bin/sh
unlock_mce() {
    dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_display_state_on >/dev/null 2>&1 || true
    dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_tklock_mode_change string:"unlocked" >/dev/null 2>&1 || true
    dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_display_blanking_pause >/dev/null 2>&1 || true
}

for i in $(seq 1 60); do
    if [ -S /run/display/wayland-0 ]; then
        break
    fi
    sleep 0.25
done
unlock_mce
sleep 2
unlock_mce
sleep 2
unlock_mce

exec dbus-monitor --system "type='signal',interface='com.nokia.mce.signal',member='display_status_ind'" \
                           "type='signal',interface='com.nokia.mce.signal',member='tklock_mode_ind'" 2>/dev/null | \
while IFS= read -r line; do
    case "$line" in
        *'"off"'*|*'"dimmed"'*|*'"lpm_on"'*|*'"locked"'*)
            unlock_mce
            ;;
    esac
done
EOF
chmod 0755 "$ROOT/usr/local/bin/sfos-mce-awake"

if [ -f "$RUNTIME_BRIDGES/sfos-mce-awake.service" ]; then
    install -m 0644 "$RUNTIME_BRIDGES/sfos-mce-awake.service" "$ROOT/etc/systemd/system/sfos-mce-awake.service"
else
    cat > "$ROOT/etc/systemd/system/sfos-mce-awake.service" <<'EOF'
[Unit]
Description=Keep Sailfish MCE Display Awake and Unlocked for Android Host Power Management
After=dbus.service dsme.service mce.service sfos-user-session.service
Wants=dbus.service dsme.service mce.service

[Service]
Type=simple
ExecStart=/usr/local/bin/sfos-mce-awake
Restart=always
RestartSec=2

[Install]
WantedBy=graphical.target
EOF
fi
ln -sfn /etc/systemd/system/sfos-mce-awake.service \
    "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-mce-awake.service"
ln -sfn /etc/systemd/system/sfos-mce-awake.service \
    "$ROOT/etc/systemd/system/graphical.target.wants/sfos-mce-awake.service"

cat > "$ROOT/etc/systemd/system/mce.service.d/droidspaces.conf" <<'EOF'
[Service]
RuntimeDirectory=mce
ExecStartPre=-/bin/mkdir -p /dev/input
EOF

cat > "$ROOT/etc/mce/99-droidspaces.conf" <<'EOF'
/system/osso/dsm/display/display_never_blank=1
/system/osso/dsm/display/inhibit_blank_mode=3
/system/osso/dsm/display/display_blank_timeout=86400
/system/osso/dsm/display/display_dim_timeout=86400
/system/osso/dsm/display/display_blank_from_locksreen_timeout=86400
/system/osso/dsm/display/display_blank_from_lpm_on_timeout=86400
/system/osso/dsm/display/display_blank_from_lpm_off_timeout=86400
/system/osso/dsm/display/use_low_power_mode=false
/system/osso/dsm/locks/tklock_blank_disable=1
/system/osso/dsm/locks/touchscreen_keypad_autolock_enabled=false
/system/osso/dsm/locks/lpm_triggering=0
/system/osso/dsm/proximity/ps_enabled=false
EOF

# Ensure intermediate Silica zoom dirs resolve
for z in z1.25 z1.5 z1.75; do
    [ -e "$ROOT/usr/share/themes/sailfish-default/silica/$z" ] || \
        ln -sfn z1.0 "$ROOT/usr/share/themes/sailfish-default/silica/$z" || true
done
if [ -d "$ROOT/usr/share/themes/sailfish-default/silica/z2.0" ]; then
    ln -sfn z2.0 "$ROOT/usr/share/themes/sailfish-default/silica/z2.25" || true
fi
[ -e "$ROOT/usr/share/themes/sailfish-default/silica/z2.5" ] || \
    ln -sfn z1.0 "$ROOT/usr/share/themes/sailfish-default/silica/z2.5" || true

# Start booster-silica-session via systemd --user (replaces bare-metal /dev/tty7 autologind)
mkdir -p "$ROOT/etc/systemd/user/user-session.target.wants" \
         "$ROOT/etc/systemd/user/post-user-session.target.wants"
cat > "$ROOT/etc/systemd/user/booster-silica-session.service" <<'EOF'
[Unit]
Description=Session root process booster for Sailfish Silica & Browser/Media sandboxes
After=dbus.socket lipstick.service
Requires=dbus.socket

[Service]
Type=notify
ExecStart=/usr/libexec/mapplauncherd/booster-silica-session --systemd
Restart=always
RestartSec=1
OOMScoreAdjust=-250

[Install]
WantedBy=user-session.target
EOF
ln -sfn /etc/systemd/user/booster-silica-session.service \
    "$ROOT/etc/systemd/user/user-session.target.wants/booster-silica-session.service"
for u in \
    "booster-silica-media@.service:booster-silica-media@jolla-camera.service" \
    "booster-silica-media@.service:booster-silica-media@jolla-camera-lockscreen.service" \
    "booster-browser@.service:booster-browser@sailfish-browser.service"; do
    src="/usr/lib/systemd/user/${u%%:*}"
    dst="$ROOT/etc/systemd/user/post-user-session.target.wants/${u#*:}"
    [ -f "$ROOT$src" ] && ln -sfn "$src" "$dst" || true
done

ln -sfn /usr/lib/systemd/user/user-session.target "$ROOT/etc/systemd/user/default.target"

cat > "$ROOT/etc/systemd/user/lipstick.service.d/droidspaces.conf" <<'EOF'
[Unit]
Wants=booster-silica-session.service booster-silica-qt5.service booster-silica-media.service booster-silica-media@jolla-camera.service booster-silica-media@jolla-camera-lockscreen.service booster-browser@sailfish-browser.service lipstick-security-ui.service

[Service]
TimeoutStartSec=3min
LimitCORE=0
ExecStart=
ExecStart=/usr/bin/sg privileged -c "exec /usr/local/bin/sailfish-lipstick"
EOF

cat > "$ROOT/var/lib/environment/compositor/90-droidspaces.conf" <<'EOF'
QT_QPA_PLATFORM=wayland-egl
EGL_PLATFORM=wayland
WAYLAND_DISPLAY=/run/display/wayland-0
SFOS_PARENT_WAYLAND_DISPLAY=/run/sfos-anland/wayland-0
QT_WAYLAND_DISABLE_WINDOWDECORATION=1
QT_WAYLAND_COMPOSITOR_NO_THROTTLE=1
QML_FIXED_ANIMATION_STEP=no
QSG_FIXED_ANIMATION_STEP=no
QSG_RENDER_LOOP=threaded
LIBGL_ALWAYS_SOFTWARE=0
MESA_SHADER_CACHE_DIR=/home/defaultuser/.cache/mesa_shader_cache
LIPSTICK_OPTIONS=
EOF

cat > "$ROOT/var/lib/environment/nemo/90-droidspaces.conf" <<'EOF'
QT_QPA_PLATFORM=wayland
WAYLAND_DISPLAY=/run/display/wayland-0
QT_WAYLAND_DISABLE_WINDOWDECORATION=1
QT_WAYLAND_COMPOSITOR_NO_THROTTLE=1
QML_FIXED_ANIMATION_STEP=no
QSG_FIXED_ANIMATION_STEP=no
QSG_RENDER_LOOP=basic
LIBGL_ALWAYS_SOFTWARE=0
EOF

# Allow defaultuser to perform signed-repo PackageKit store operations only (excludes untrusted/repo/key/upgrade)
mkdir -p "$ROOT/etc/polkit-1/rules.d"
cat > "$ROOT/etc/polkit-1/rules.d/50-droidspaces-packagekit.rules" <<'EOF'
polkit.addRule(function(action, subject) {
    if (subject.user === "defaultuser" || subject.isInGroup("privileged")) {
        if (action.id === "org.freedesktop.packagekit.system-sources-refresh" ||
            action.id === "org.freedesktop.packagekit.package-install" ||
            action.id === "org.freedesktop.packagekit.package-remove" ||
            action.id === "org.freedesktop.packagekit.package-reinstall" ||
            action.id === "org.freedesktop.packagekit.system-update") {
            return polkit.Result.YES;
        }
    }
});
EOF
chmod 0644 "$ROOT/etc/polkit-1/rules.d/50-droidspaces-packagekit.rules"

cat > "$ROOT/etc/dconf/db/vendor-variant.d/90-droidspaces.txt" <<'EOF'
[lipstick]
orientationLock='dynamic'

[desktop/lipstick-jolla-home]
allow_homescreen_rotation=true

[desktop/sailfish/silica]
auto_scale_values=true
size_category='medium'
theme_icon_subdir='z2.0'
theme_pixel_ratio=2.25
EOF

# Install prebuilt ARM64 hardware bridges (ConnMan, BlueZ, Camera V4L2/Qt, GeoClue, Power/Haptics, Orientation)
mkdir -p "$ROOT/usr/local/bin" "$ROOT/usr/lib64/qt5/plugins/mediaservice" \
         "$ROOT/etc/dbus-1/system.d" "$ROOT/usr/share/dbus-1/services" \
         "$ROOT/etc/location" "$ROOT/var/lib/location" \
         "$ROOT/usr/share/csd/settings.d" "$ROOT/etc/systemd/user/pulseaudio.service.d"

for bin in sfos-connman-bridge sfos-bluez-bridge sfos-v4l2-feeder sfos-geoclue-bridge sfos-power-haptics-bridge sfos-orientation-bridge; do
    install -m 0755 "$RUNTIME_BRIDGES/bin-arm64/$bin" "$ROOT/usr/local/bin/$bin"
done

# Install libsfoscamera.so FIRST, then relocate stock libgstcamerabin.so* into mediaservice.disabled/
install -m 0755 "$RUNTIME_BRIDGES/bin-arm64/libsfoscamera.so" \
    "$ROOT/usr/lib64/qt5/plugins/mediaservice/libsfoscamera.so"
if compgen -G "$ROOT/usr/lib64/qt5/plugins/mediaservice/libgstcamerabin.so*" >/dev/null; then
    mkdir -p "$ROOT/usr/lib64/qt5/plugins/mediaservice.disabled"
    for g in "$ROOT"/usr/lib64/qt5/plugins/mediaservice/libgstcamerabin.so*; do
        [ -e "$g" ] && mv -f "$g" "$ROOT/usr/lib64/qt5/plugins/mediaservice.disabled/"
    done
fi

for conf in sfos-bluez.conf sfos-connman.conf sfos-upower.conf; do
    if [ ! -f "$RUNTIME_BRIDGES/$conf" ]; then
        echo "ERROR: Missing D-Bus policy $RUNTIME_BRIDGES/$conf" >&2
        exit 1
    fi
    install -m 0644 "$RUNTIME_BRIDGES/$conf" "$ROOT/etc/dbus-1/system.d/$conf"
done

[ -f "$RUNTIME_BRIDGES/org.freedesktop.Geoclue.Master.service" ] && \
    install -m 0644 "$RUNTIME_BRIDGES/org.freedesktop.Geoclue.Master.service" \
        "$ROOT/usr/share/dbus-1/services/org.freedesktop.Geoclue.Master.service"
if [ -f "$RUNTIME_BRIDGES/location.conf" ]; then
    install -m 0644 "$RUNTIME_BRIDGES/location.conf" "$ROOT/etc/location/location.conf"
    install -m 0644 "$RUNTIME_BRIDGES/location.conf" "$ROOT/var/lib/location/location.conf"
fi
[ -f "$RUNTIME_BRIDGES/99-droidspaces-power.ini" ] && \
    install -m 0644 "$RUNTIME_BRIDGES/99-droidspaces-power.ini" "$ROOT/etc/mce/99-droidspaces-power.ini"
[ -f "$RUNTIME_BRIDGES/90-droidspaces-hw-settings.ini" ] && \
    install -m 0644 "$RUNTIME_BRIDGES/90-droidspaces-hw-settings.ini" \
        "$ROOT/usr/share/csd/settings.d/90-droidspaces-hw-settings.ini"

# User unit: sfos-geoclue.service
install -m 0644 "$RUNTIME_BRIDGES/sfos-geoclue.service" "$ROOT/etc/systemd/user/sfos-geoclue.service"
ln -sfn /etc/systemd/user/sfos-geoclue.service "$ROOT/etc/systemd/user/user-session.target.wants/sfos-geoclue.service"

# System units: sfos-power-haptics, sfos-orientation, sfos-connman-bridge, sfos-bluez-bridge, sfos-v4l2-feeder@{0,1}
install -m 0644 "$RUNTIME_BRIDGES/sfos-power-haptics.service" "$ROOT/etc/systemd/system/sfos-power-haptics.service"
mkdir -p "$ROOT/etc/systemd/system/sfos-power-haptics.service.d"
cat > "$ROOT/etc/systemd/system/sfos-power-haptics.service.d/early-boot.conf" <<'EOF'
[Unit]
DefaultDependencies=no
Before=basic.target mce.service user@100000.service shutdown.target
Conflicts=shutdown.target
EOF
ln -sfn /etc/systemd/system/sfos-power-haptics.service "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-power-haptics.service"
ln -sfn /etc/systemd/system/sfos-power-haptics.service "$ROOT/etc/systemd/system/graphical.target.wants/sfos-power-haptics.service"

install -m 0644 "$RUNTIME_BRIDGES/sfos-orientation.service" "$ROOT/etc/systemd/system/sfos-orientation.service"
ln -sfn /etc/systemd/system/sfos-orientation.service "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-orientation.service"
ln -sfn /etc/systemd/system/sfos-orientation.service "$ROOT/etc/systemd/system/graphical.target.wants/sfos-orientation.service"

install -m 0644 "$RUNTIME_BRIDGES/sfos-connman-bridge.service" "$ROOT/etc/systemd/system/sfos-connman-bridge.service"
ln -sfn /etc/systemd/system/sfos-connman-bridge.service "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-connman-bridge.service"
ln -sfn /etc/systemd/system/sfos-connman-bridge.service "$ROOT/etc/systemd/system/graphical.target.wants/sfos-connman-bridge.service"

install -m 0644 "$RUNTIME_BRIDGES/sfos-bluez-bridge.service" "$ROOT/etc/systemd/system/sfos-bluez-bridge.service"
ln -sfn /etc/systemd/system/sfos-bluez-bridge.service "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-bluez-bridge.service"
ln -sfn /etc/systemd/system/sfos-bluez-bridge.service "$ROOT/etc/systemd/system/graphical.target.wants/sfos-bluez-bridge.service"

install -m 0644 "$RUNTIME_BRIDGES/sfos-v4l2-feeder@.service" "$ROOT/etc/systemd/system/sfos-v4l2-feeder@.service"
ln -sfn /etc/systemd/system/sfos-v4l2-feeder@.service "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-v4l2-feeder@0.service"
ln -sfn /etc/systemd/system/sfos-v4l2-feeder@.service "$ROOT/etc/systemd/system/multi-user.target.wants/sfos-v4l2-feeder@1.service"
ln -sfn /etc/systemd/system/sfos-v4l2-feeder@.service "$ROOT/etc/systemd/system/graphical.target.wants/sfos-v4l2-feeder@0.service"
ln -sfn /etc/systemd/system/sfos-v4l2-feeder@.service "$ROOT/etc/systemd/system/graphical.target.wants/sfos-v4l2-feeder@1.service"

ln -sfn /dev/null "$ROOT/etc/systemd/user/ngfd.service"
ln -sfn /dev/null "$ROOT/etc/systemd/system/sensorfwd.service"

# Configure PulseAudio FIFO audio sink/source + D-Bus protocol
mkdir -p "$ROOT/etc/pulse"
cat > "$ROOT/etc/pulse/droidspaces.pa" <<'EOF'
.fail
load-module module-native-protocol-unix
load-module module-pipe-sink sink_name=android_out file=/run/sfos-bridge/audio_out.pcm format=s16le rate=48000 channels=2 sink_properties=device.description=Android_Audio
load-module module-pipe-source source_name=android_in file=/run/sfos-bridge/audio_in.pcm format=s16le rate=48000 channels=1 source_properties=device.description=Android_Mic
set-default-sink android_out
set-default-source android_in
load-module module-stream-restore
load-module module-always-sink
load-module module-suspend-on-idle
.nofail
load-module module-dbus-protocol
.fail
EOF
cat > "$ROOT/etc/systemd/user/pulseaudio.service.d/droidspaces.conf" <<'EOF'
[Service]
ExecStart=
ExecStart=/usr/bin/pulseaudio --daemonize=no -n -F /etc/pulse/droidspaces.pa
EOF

install -m 0755 "$RUNTIME_BRIDGES/sfos-display-geometry" \
    "$ROOT/usr/local/bin/sfos-display-geometry"
cat > "$ROOT/etc/systemd/system/sfos-display-geometry.service" <<'EOF'
[Unit]
Description=Sailfish Silica Display Geometry & Seat0 Session Guardian
After=dbus.service systemd-logind.service sfos-anland-bridge.service
Wants=sfos-anland-bridge.service

[Service]
Type=simple
ExecStart=/usr/local/bin/sfos-display-geometry
Restart=always
RestartSec=2

[Install]
WantedBy=graphical.target
EOF
ln -sfn /etc/systemd/system/sfos-display-geometry.service \
    "$ROOT/etc/systemd/system/graphical.target.wants/sfos-display-geometry.service"

# Configure defaultuser home files as uid/gid 100000 inside chroot (never host-root chown -R across symlinks),
# refresh Sailjail allowlist & SSU repos, mask unsupported bare-metal units, and clean build caches.
chroot "$ROOT" /bin/bash -c '
set -euo pipefail
HOME=/home/defaultuser USER=defaultuser LOGNAME=defaultuser \
/usr/sbin/capsh --gid=100000 --groups=100000 --uid=100000 -- -c '\''
    set -eu
    export HOME=/home/defaultuser USER=defaultuser LOGNAME=defaultuser
    mkdir -p "$HOME/.config/systemd/user" "$HOME/.config/maliit.org" "$HOME/.cache/mesa_shader_cache"
    if [ -f /usr/lib64/maliit/plugins/jolla-keyboard.qml ]; then
        rm -f "$HOME/.config/systemd/user/maliit-server.service"
        cat > "$HOME/.config/maliit.org/server.conf" << "EOM"
[maliit]
onscreen\active=jolla-keyboard.qml:en.qml
onscreen\enabled=jolla-keyboard.qml:, jolla-keyboard.qml:en.qml
EOM
    elif [ ! -f /usr/lib64/maliit/plugins/libmaliit-keyboard-plugin.so ]; then
        ln -sfn /dev/null "$HOME/.config/systemd/user/maliit-server.service"
    fi
    touch "$HOME/.jolla-startupwizard-done" \
          "$HOME/.jolla-startupwizard-usersession-done" \
          "$HOME/.config/jolla-startupwizard-done" \
          "$HOME/.config/jolla-startupwizard-usersession-done"
'\''

# Re-run ecosystem setup (--skip-rpms) to finalize privileged dir ownership, Sailjail allowlist & SSU repos
rm -f /etc/zypp/repos.d/sailfish.repo /etc/zypp/repos.d/sfos-apps.repo
/usr/local/bin/sfos-ecosystem-setup.sh --skip-rpms

dconf update || true
systemctl set-default graphical.target || true
for u in \
    systemd-udevd.service systemd-udevd-kernel.socket systemd-udevd-control.socket \
    systemd-remount-fs.service systemd-sysctl.service systemd-modules-load.service \
    systemd-random-seed.service systemd-update-utmp.service \
    policies-setup.service quota_nld.service \
    getty@tty1.service console-getty.service autologin@100000.service \
    ofono.service ohmd.service ngfd.service usb-moded.service \
    bluetooth.service connman.service connman-wait-online.service sensorfwd.service; do
    systemctl mask "$u" 2>/dev/null || true
done
ln -sfn /etc/systemd/system/sfos-bluez-bridge.service /etc/systemd/system/dbus-org.bluez.service
rm -f /etc/machine-id /var/lib/dbus/machine-id
touch /etc/machine-id
'

# Record final full package inventory (base + HD graphics + stores + ecosystem)
chroot "$ROOT" rpm -qa --qf '%{NAME}\t%{VERSION}-%{RELEASE}\t%{ARCH}\n' | sort > "$OUT/packages.tsv"
echo "Final package inventory: $(wc -l < "$OUT/packages.tsv") Sailfish OS 5.2.0.22 packages"

# Clean temporary zypp raw/package build caches, /tmp, and temporary /dev nodes before packing rootfs archive
rm -rf "$ROOT/var/cache/zypp/packages"/* "$ROOT/var/cache/zypp/raw"/* "$ROOT/var/cache/zypp/solv"/* \
       "$ROOT/tmp"/* "$ROOT/tmp"/.[!.]* "$ROOT/dev"/* 2>/dev/null || true

echo "=== Packing Sailfish OS 5.2.0.22 rootfs tarball (GNU format for Android Toybox tar compatibility) ==="
TMP_TAR="$OUT/.sailfish-5.2.0.22-arm64-rootfs.tar.gz.tmp.$$"
rm -f "$TMP_TAR"
tar --format=gnu --numeric-owner --exclude='./var/cache/zypp/packages/*' -C "$ROOT" -cf - . | gzip -1 > "$TMP_TAR"
mv -f "$TMP_TAR" "$OUT/sailfish-5.2.0.22-arm64-rootfs.tar.gz"
ls -lh "$OUT/sailfish-5.2.0.22-arm64-rootfs.tar.gz"
echo "SAILFISH_ROOTFS_BUILD_OK"
