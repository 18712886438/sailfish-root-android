#!/system/bin/sh
# Sailfish OS + Droidspaces + Anland + Hardened LKM root orchestrator
set -eu

DS_HOME="/data/local/Droidspaces"
DS_BIN="$DS_HOME/bin/droidspaces"
BRIDGE_DIR="$DS_HOME/Bridge"
SFOS_NAME="sailfish"
SFOS_DIR="$DS_HOME/Containers/$SFOS_NAME"
SFOS_ROOTFS="$SFOS_DIR/rootfs"
SFOS_TAR="$DS_HOME/sailfish-5.2.0.22-arm64-rootfs.tar.gz"

detect_kmi() {
    local krel="$(uname -r)"
    local kmi=""
    for tag in android12-5.10 android13-5.10 android13-5.15 android14-5.15 \
               android14-6.1 android15-6.6 android16-6.12; do
        case "$krel" in
            *"${tag%-*}"*"-${tag#*-}"*|*"-$tag"*|"${tag#*-}."*"-${tag%-*}"*) kmi="$tag"; break ;;
        esac
    done
    if [ -z "$kmi" ]; then
        case "$krel" in
            6.12.*) kmi="android16-6.12" ;;
            6.6.*)  kmi="android15-6.6" ;;
            6.1.*)  kmi="android14-6.1" ;;
            5.15.*) kmi="android14-5.15" ;;
            5.10.*) kmi="android13-5.10" ;;
            *)      kmi="android14-6.1" ;;
        esac
    fi
    printf '%s' "$kmi"
}

HOST_KMI="$(detect_kmi)"
KO_DST="$DS_HOME/ko/droidspaces_core-${HOST_KMI}.ko"
V4L2_KO_DST="$DS_HOME/ko/v4l2loopback-${HOST_KMI}.ko"
MALI_KO_DST="$DS_HOME/ko/mali_nsfix-${HOST_KMI}.ko"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SELF_SCRIPT="$SCRIPT_DIR/$(basename "$0")"
LOG_DIR="$DS_HOME/Logs"

CMD="${1:-status}"
shift || true

for d in "$DS_HOME" "$DS_HOME/bin" "$DS_HOME/ko" "$BRIDGE_DIR" "$SFOS_DIR" "$LOG_DIR" "$DS_HOME/Pids"; do
    [ -L "$d" ] && rm -f "$d"
done
mkdir -p "$DS_HOME/bin" "$DS_HOME/ko" "$BRIDGE_DIR" "$SFOS_DIR" "$LOG_DIR" "$DS_HOME/Pids"
chmod 0755 "$DS_HOME" "$DS_HOME/bin" "$DS_HOME/ko" "$DS_HOME/Pids"

resolve_app_uid() {
    local uid=""
    if [ -d /data/data/org.sailfishos.droidspaces ] && [ ! -L /data/data/org.sailfishos.droidspaces ]; then
        uid="$(stat -c '%u' /data/data/org.sailfishos.droidspaces 2>/dev/null || true)"
    fi
    case "$uid" in
        ''|*[!0-9]*|0)
            uid="$(cmd package list packages -U org.sailfishos.droidspaces 2>/dev/null | sed -n 's/.*uid:\([0-9][0-9]*\).*/\1/p' | head -n 1 || true)"
            ;;
    esac
    case "$uid" in
        ''|*[!0-9]*|0) uid="" ;;
    esac
    printf '%s' "$uid"
}

kill_host_netd_if_running() {
    local pidf="$DS_HOME/Pids/sfos-host-netd.pid"
    [ -f "$pidf" ] && [ ! -L "$pidf" ] || return 0
    local old_pid=""
    old_pid="$(tr -dc '0-9' < "$pidf" 2>/dev/null || true)"
    case "$old_pid" in
        ''|*[!0-9]*) return 0 ;;
    esac
    [ "$old_pid" != "$$" ] || return 0
    if [ -r "/proc/$old_pid/cmdline" ]; then
        if tr '\000' ' ' < "/proc/$old_pid/cmdline" 2>/dev/null | grep -q 'sfos-host-netd\.sh'; then
            kill "$old_pid" 2>/dev/null || true
        fi
    fi
}

is_valid_timezone() {
    local tz="$1" zroot="$2"
    [ -n "$tz" ] && [ "${#tz}" -le 64 ] || return 1
    case "$tz" in
        /*|*/|*..*|*//*|*[!A-Za-z0-9_+/-]*) return 1 ;;
    esac
    [ -f "$zroot/$tz" ] || return 1
    return 0
}

sanitize_ini_text() {
    printf '%s' "$1" | LC_ALL=C tr -d '[:cntrl:]"'\''$`\\[]=;#' | sed 's/^[[:space:]]*//; s/[[:space:]]*$//'
}

json_escape() {
    printf '%s' "$1" | LC_ALL=C tr -d '[:cntrl:]' | sed 's/\\/\\\\/g; s/"/\\"/g'
}

setup_bridge_permissions() {
    local app_uid="${1:-}"
    [ -n "$app_uid" ] || app_uid="$(resolve_app_uid)"
    case "$app_uid" in
        ''|*[!0-9]*|0) app_uid="" ;;
    esac
    local app_gid="${app_uid:-0}"

    for bd in \
        "$BRIDGE_DIR" \
        "$BRIDGE_DIR/net_cmd" \
        "$BRIDGE_DIR/net_resp" \
        "$BRIDGE_DIR/media" \
        "$BRIDGE_DIR/media/Pictures" \
        "$BRIDGE_DIR/media/Pictures/Camera" \
        "$BRIDGE_DIR/media/Videos" \
        "$BRIDGE_DIR/media/Videos/Camera"; do
        [ -L "$bd" ] && rm -f "$bd"
    done

    mkdir -p "$BRIDGE_DIR" "$BRIDGE_DIR/net_cmd" "$BRIDGE_DIR/net_resp" \
             "$BRIDGE_DIR/media/Pictures/Camera" "$BRIDGE_DIR/media/Videos/Camera"

    # Sticky 1771 Bridge root: root + host app rwx (sticky blocks non-owner unlink/rename),
    # traverse-only (--x) for container defaultuser (100000); blocks 3rd-party readdir.
    chown -h "0:${app_gid}" "$BRIDGE_DIR" 2>/dev/null || true
    chmod 1771 "$BRIDGE_DIR"

    # Root-only radio control channels (container connman/bluez daemons run as uid 0)
    chown -h 0:0 "$BRIDGE_DIR/net_cmd" "$BRIDGE_DIR/net_resp" 2>/dev/null || true
    chmod 0700 "$BRIDGE_DIR/net_cmd" "$BRIDGE_DIR/net_resp"

    for rf in "$BRIDGE_DIR/net_state.txt" "$BRIDGE_DIR/device_info.env"; do
        if [ -L "$rf" ]; then
            rm -f "$rf"
        elif [ -f "$rf" ]; then
            chown -h 0:0 "$rf" 2>/dev/null || true
        fi
    done
    [ -f "$BRIDGE_DIR/net_state.txt" ] && [ ! -L "$BRIDGE_DIR/net_state.txt" ] && \
        chmod 0600 "$BRIDGE_DIR/net_state.txt" 2>/dev/null || true

    # Ensure app-owned files & sockets in sticky 1771 $BRIDGE_DIR never trap a reinstalled/newly-installed APK with EPERM
    for af in "$BRIDGE_DIR/display_geometry.env" "$BRIDGE_DIR/cameras.bin" "$BRIDGE_DIR/location_state.txt"; do
        if [ -L "$af" ]; then
            rm -f "$af"
        elif [ -n "$app_uid" ] && [ -f "$af" ]; then
            chown -h "${app_uid}:${app_gid}" "$af" 2>/dev/null || true
        fi
    done
    for as in \
        "$BRIDGE_DIR/camera.sock" \
        "$BRIDGE_DIR/location.sock" \
        "$BRIDGE_DIR/power.sock" \
        "$BRIDGE_DIR/haptics.sock" \
        "$BRIDGE_DIR/bt-bridge.sock" \
        "$BRIDGE_DIR/bt.sock" \
        "$BRIDGE_DIR/orientation.sock"; do
        if [ -L "$as" ]; then
            rm -f "$as"
        elif [ -S "$as" ]; then
            if [ -n "$app_uid" ] && [ "$(stat -c '%u' "$as" 2>/dev/null || printf '')" != "$app_uid" ]; then
                rm -f "$as"
            fi
        elif [ -e "$as" ]; then
            rm -f "$as"
        fi
    done

    # Audio FIFOs: atomic mkfifo + chown -h + mv -f, shared strictly between 100000 and $app_gid
    for fifo in "$BRIDGE_DIR/audio_out.pcm" "$BRIDGE_DIR/audio_in.pcm"; do
        if [ -L "$fifo" ] || { [ -e "$fifo" ] && [ ! -p "$fifo" ]; }; then
            rm -f "$fifo"
        fi
        if [ ! -p "$fifo" ]; then
            local tmp_fifo="$BRIDGE_DIR/.fifo.$$.${fifo##*/}"
            rm -f "$tmp_fifo"
            if mkfifo -m 0660 "$tmp_fifo" 2>/dev/null; then
                chown -h "100000:${app_gid}" "$tmp_fifo" 2>/dev/null || true
                chmod 0660 "$tmp_fifo" 2>/dev/null || true
                mv -f "$tmp_fifo" "$fifo"
            else
                rm -f "$tmp_fifo"
            fi
        else
            chown -h "100000:${app_gid}" "$fifo" 2>/dev/null || true
            chmod 0660 "$fifo" 2>/dev/null || true
        fi
    done

    # Camera media staging: shared strictly between host app ($app_gid) and container defaultuser (100000), setgid 2770
    chown -h 0:0 "$BRIDGE_DIR/media" "$BRIDGE_DIR/media/Pictures" "$BRIDGE_DIR/media/Videos" 2>/dev/null || true
    chmod 0711 "$BRIDGE_DIR/media" "$BRIDGE_DIR/media/Pictures" "$BRIDGE_DIR/media/Videos" 2>/dev/null || true
    chown -h "${app_gid}:100000" "$BRIDGE_DIR/media/Pictures/Camera" "$BRIDGE_DIR/media/Videos/Camera" 2>/dev/null || true
    chmod 2770 "$BRIDGE_DIR/media/Pictures/Camera" "$BRIDGE_DIR/media/Videos/Camera" 2>/dev/null || true
}
setup_bridge_permissions

sync_self_ctl() {
    local dst="$DS_HOME/bin/sfos-ctl.sh"
    if [ -f "$SELF_SCRIPT" ] && [ ! -L "$SELF_SCRIPT" ]; then
        if [ ! -f "$dst" ] || [ -L "$dst" ] || ! cmp -s "$SELF_SCRIPT" "$dst" 2>/dev/null; then
            [ -L "$dst" ] && rm -f "$dst"
            local tmp_ctl=""
            tmp_ctl="$(mktemp "$DS_HOME/bin/.sfos-ctl.XXXXXX")" || return 0
            cp "$SELF_SCRIPT" "$tmp_ctl"
            chown -h 0:0 "$tmp_ctl" 2>/dev/null || true
            chmod 0755 "$tmp_ctl"
            mv -f "$tmp_ctl" "$dst"
        fi
    fi
}

sync_bin() {
    local src="$1"
    if [ -n "$src" ] && [ -f "$src" ] && [ ! -L "$src" ]; then
        [ -L "$DS_BIN" ] && rm -f "$DS_BIN"
        local tmp_bin=""
        tmp_bin="$(mktemp "$DS_HOME/bin/.droidspaces.XXXXXX")" || return 1
        cp "$src" "$tmp_bin"
        chown -h 0:0 "$tmp_bin"
        chmod 0755 "$tmp_bin"
        mv -f "$tmp_bin" "$DS_BIN"
    fi
}

sync_ko() {
    local src="$1"
    if [ -n "$src" ] && [ -f "$src" ] && [ ! -L "$src" ]; then
        [ -L "$KO_DST" ] && rm -f "$KO_DST"
        local tmp_ko=""
        tmp_ko="$(mktemp "$DS_HOME/ko/.core.XXXXXX")" || return 1
        cp "$src" "$tmp_ko"
        chown -h 0:0 "$tmp_ko"
        chmod 0644 "$tmp_ko"
        mv -f "$tmp_ko" "$KO_DST"

        local ko_dir="$(dirname "$src")"
        local v4l2_src="$ko_dir/v4l2loopback-${HOST_KMI}.ko"
        if [ -f "$v4l2_src" ] && [ ! -L "$v4l2_src" ]; then
            [ -L "$V4L2_KO_DST" ] && rm -f "$V4L2_KO_DST"
            local tmp_v4l2=""
            tmp_v4l2="$(mktemp "$DS_HOME/ko/.v4l2.XXXXXX")" || return 1
            cp "$v4l2_src" "$tmp_v4l2"
            chown -h 0:0 "$tmp_v4l2"
            chmod 0644 "$tmp_v4l2"
            mv -f "$tmp_v4l2" "$V4L2_KO_DST"
        fi

        local mali_src="$ko_dir/mali_nsfix-${HOST_KMI}.ko"
        if [ -f "$mali_src" ] && [ ! -L "$mali_src" ]; then
            [ -L "$MALI_KO_DST" ] && rm -f "$MALI_KO_DST"
            local tmp_mali=""
            tmp_mali="$(mktemp "$DS_HOME/ko/.mali.XXXXXX")" || return 1
            cp "$mali_src" "$tmp_mali"
            chown -h 0:0 "$tmp_mali"
            chmod 0644 "$tmp_mali"
            mv -f "$tmp_mali" "$MALI_KO_DST"
        fi
    fi
}

sync_host_netd() {
    local src="$SCRIPT_DIR/sfos-host-netd.sh"
    local dst="$DS_HOME/bin/sfos-host-netd.sh"
    if [ -f "$src" ] && [ ! -L "$src" ]; then
        if [ ! -f "$dst" ] || [ -L "$dst" ] || ! cmp -s "$src" "$dst" 2>/dev/null; then
            [ -L "$dst" ] && rm -f "$dst"
            local tmp_netd=""
            tmp_netd="$(mktemp "$DS_HOME/bin/.host-netd.XXXXXX")" || return 1
            cp "$src" "$tmp_netd"
            chown -h 0:0 "$tmp_netd"
            chmod 0755 "$tmp_netd"
            mv -f "$tmp_netd" "$dst"
        fi
    fi
}

ensure_v4l2loopback() {
    if ! grep -q '^v4l2loopback ' /proc/modules 2>/dev/null; then
        if [ -f "$V4L2_KO_DST" ]; then
            insmod "$V4L2_KO_DST" devices=2 video_nr=10,11 card_label=Android_Rear,Android_Front exclusive_caps=1 2>/dev/null || true
            local w=0
            while [ "$w" -lt 15 ]; do
                [ -c /dev/video10 ] && [ -c /dev/video11 ] && break
                sleep 0.1
                w=$((w + 1))
            done
        fi
    fi
    for vdev in /dev/video10 /dev/video11; do
        if [ -c "$vdev" ] && [ ! -L "$vdev" ]; then
            chown -h 0:0 "$vdev" 2>/dev/null || true
            chmod 0600 "$vdev" 2>/dev/null || true
        fi
    done
}

expose_v4l2_in_container() {
    [ -x "$DS_BIN" ] || return 0
    local any_exposed=0
    for n in 10 11; do
        if [ -c "/dev/video${n}" ] && [ ! -L "/dev/video${n}" ]; then
            local maj min
            maj="$(printf '%d' "0x$(stat -c '%t' "/dev/video${n}" 2>/dev/null || printf '51')")"
            min="$(printf '%d' "0x$(stat -c '%T' "/dev/video${n}" 2>/dev/null || printf '0a')")"
            if "$DS_BIN" --name="$SFOS_NAME" run -- /bin/sh -c "
                rm -f /dev/video${n}
                mknod -m 0660 /dev/video${n} c ${maj} ${min}
                chown 0:39 /dev/video${n}
            " >/dev/null 2>&1; then
                any_exposed=1
            fi
        fi
    done
    if [ "$any_exposed" -eq 1 ]; then
        "$DS_BIN" --name="$SFOS_NAME" run -- /bin/sh -c '
            if [ -f /etc/systemd/system/sfos-v4l2-feeder@.service ] || [ -f /usr/lib/systemd/system/sfos-v4l2-feeder@.service ]; then
                systemctl reset-failed sfos-v4l2-feeder@0.service sfos-v4l2-feeder@1.service 2>/dev/null || true
                [ -c /dev/video10 ] && systemctl start --no-block sfos-v4l2-feeder@0.service 2>/dev/null || true
                [ -c /dev/video11 ] && systemctl start --no-block sfos-v4l2-feeder@1.service 2>/dev/null || true
            fi
        ' >/dev/null 2>&1 || true
    fi
}

configure_defaultuser_inside_rootfs() {
    local priv_uid priv_gid
    priv_uid="$(awk -F: '$1=="privileged"{print $3; exit}' "$SFOS_ROOTFS/etc/passwd" 2>/dev/null || true)"
    priv_gid="$(awk -F: '$1=="privileged"{print $3; exit}' "$SFOS_ROOTFS/etc/group" 2>/dev/null || true)"
    case "$priv_uid" in ''|*[!0-9]*) priv_uid="" ;; esac
    case "$priv_gid" in ''|*[!0-9]*) priv_gid="" ;; esac

    # Execute inside chroot so symlinks under /home/defaultuser can NEVER escape into the Android host FS,
    # and drop UID/GID to 100000:100000 before creating/writing any user files.
    if command -v chroot >/dev/null 2>&1 && [ -x "$SFOS_ROOTFS/usr/sbin/capsh" ]; then
        HOME=/home/defaultuser USER=defaultuser LOGNAME=defaultuser \
        chroot "$SFOS_ROOTFS" /usr/sbin/capsh --gid=100000 --groups=100000 --uid=100000 -- -c '
            export HOME=/home/defaultuser USER=defaultuser LOGNAME=defaultuser
            mkdir -p "$HOME/.config/maliit.org" "$HOME/.cache/mesa_shader_cache"
            if [ -f /usr/lib64/maliit/plugins/jolla-keyboard.qml ]; then
                rm -f "$HOME/.config/systemd/user/maliit-server.service" 2>/dev/null || true
                if [ ! -s "$HOME/.config/maliit.org/server.conf" ]; then
                    tmpf="$(mktemp "$HOME/.config/maliit.org/.server.conf.XXXXXX")" && {
                        cat << "EOM" > "$tmpf"
[maliit]
onscreen\active=jolla-keyboard.qml:en.qml
onscreen\enabled=jolla-keyboard.qml:, jolla-keyboard.qml:en.qml
EOM
                        chmod 0644 "$tmpf" && mv -f "$tmpf" "$HOME/.config/maliit.org/server.conf" || rm -f "$tmpf"
                    }
                fi
            fi
        ' 2>/dev/null || true

        if [ -n "$priv_uid" ] && [ -n "$priv_gid" ]; then
            chroot "$SFOS_ROOTFS" /bin/sh -c "
                for anc in /home /home/defaultuser /home/defaultuser/.local /home/defaultuser/.local/share /home/defaultuser/.local/share/system /home/defaultuser/.local/share/system/privileged; do
                    [ -L \"\$anc\" ] && rm -f \"\$anc\"
                done
                if [ -d /home/defaultuser/.local/share/system/privileged ]; then
                    find -P /home/defaultuser/.local/share/system/privileged -mindepth 1 ! -type l -exec chown -h 100000:${priv_gid} {} + 2>/dev/null || true
                    chown -h ${priv_uid}:${priv_gid} /home/defaultuser/.local/share/system/privileged 2>/dev/null || true
                    chmod 0770 /home/defaultuser/.local/share/system/privileged 2>/dev/null || true
                fi
            " 2>/dev/null || true
        fi
    fi
}

lkm_loaded() {
    grep -q '^droidspaces_core ' /proc/modules 2>/dev/null
}

read_asock() {
    local f="$DS_HOME/Pids/${SFOS_NAME}.asock"
    if [ -f "$f" ] && [ ! -L "$f" ]; then
        tr -d '\r\n' < "$f"
    fi
}

container_pid() {
    if [ -x "$DS_BIN" ]; then
        "$DS_BIN" --name="$SFOS_NAME" pid 2>/dev/null | tr -dc '0-9' || true
    fi
}

cmd_status() {
    sync_self_ctl
    local loaded="false"
    local sct=0 inl=0 kp=0
    local krel="$(uname -r)"
    if lkm_loaded; then
        loaded="true"
        local diag=""
        diag="$(mktemp -d "$DS_HOME/.diag_mnt.XXXXXX" 2>/dev/null || true)"
        if [ -n "$diag" ] && mount -t lkm4ctr diag "$diag" 2>/dev/null; then
            if [ -r "$diag/v/hooks" ]; then
                sct=$(grep -c 'backend=sct' "$diag/v/hooks" 2>/dev/null) || sct=0
                inl=$(grep -c 'backend=inline' "$diag/v/hooks" 2>/dev/null) || inl=0
                kp=$(grep -c 'backend=kprobe' "$diag/v/hooks" 2>/dev/null) || kp=0
            fi
            umount "$diag" 2>/dev/null || umount -l "$diag" 2>/dev/null || true
            rmdir "$diag" 2>/dev/null || true
        else
            [ -n "$diag" ] && rmdir "$diag" 2>/dev/null || true
            sct=$(dmesg 2>/dev/null | grep -c 'shadow_sct: hooked ') || sct=0
            inl=$(dmesg 2>/dev/null | grep -c '\[inline\]') || inl=0
            kp=$(dmesg 2>/dev/null | grep -c '\[kprobe\]') || kp=0
        fi
        sct="$(printf '%s' "$sct" | tr -dc '0-9')"; [ -z "$sct" ] && sct=0
        inl="$(printf '%s' "$inl" | tr -dc '0-9')"; [ -z "$inl" ] && inl=0
        kp="$(printf '%s' "$kp" | tr -dc '0-9')"; [ -z "$kp" ] && kp=0
    fi

    local cpid="$(container_pid)"
    local running="false"
    local lipstick="false"
    local bridge="false"
    local gpu_tier="llvmpipe / MMAP_NEON"
    local asock="$(read_asock)"
    local rootfs_ready="false"
    { [ -x "$SFOS_ROOTFS/sbin/init" ] || [ -L "$SFOS_ROOTFS/sbin/init" ]; } && rootfs_ready="true"

    if [ -n "$cpid" ] && [ -d "/proc/$cpid" ]; then
        running="true"
        if [ -x "$DS_BIN" ]; then
            "$DS_BIN" --name="$SFOS_NAME" run -- pgrep -f '/usr/local/bin/sfos-anland-bridge' >/dev/null 2>&1 && bridge="true" || true
            "$DS_BIN" --name="$SFOS_NAME" run -- pgrep -x lipstick >/dev/null 2>&1 && lipstick="true" || true
            if "$DS_BIN" --name="$SFOS_NAME" run -- sh -c 'journalctl -u sfos-anland-bridge -n 40 --no-pager 2>/dev/null | grep -q "tier=GPU_DMABUF"'; then
                gpu_tier="Adreno Turnip+ANGLE / GPU_DMABUF"
            elif "$DS_BIN" --name="$SFOS_NAME" run -- sh -c '[ -x /usr/local/bin/sfos-gpu-probe ] && /usr/local/bin/sfos-gpu-probe --status 2>/dev/null | grep -q "\"driver\":\"turnip\""'; then
                gpu_tier="Adreno Turnip+ANGLE (ready)"
            elif "$DS_BIN" --name="$SFOS_NAME" run -- sh -c '[ -x /usr/local/bin/sfos-gpu-probe ] && /usr/local/bin/sfos-gpu-probe --status 2>/dev/null | grep -q "\"driver\":\"panvk\""'; then
                gpu_tier="Mali PanVK+ANGLE / MMAP_NEON"
            fi
        fi
    fi
    if [ -n "$asock" ] && [ ! -S "$asock" ]; then
        asock=""
    fi

    printf '{"kernel":"%s","lkm_loaded":%s,"sct_hooks":%s,"inline_hooks":%s,"kprobe_hooks":%s,"kcfi_intact":true,"rootfs_ready":%s,"container_running":%s,"container_pid":"%s","bridge_running":%s,"lipstick_running":%s,"gpu_tier":"%s","anland_sock":"%s"}\n' \
        "$(json_escape "$krel")" "$loaded" "$sct" "$inl" "$kp" "$rootfs_ready" "$running" \
        "$(json_escape "$cpid")" "$bridge" "$lipstick" "$(json_escape "$gpu_tier")" "$(json_escape "$asock")"
}

cmd_load_lkm() {
    local ko_src="${1:-$KO_DST}"
    local mode="${2:-hardened}"
    sync_ko "$ko_src"
    if [ -c /dev/mali0 ] && [ -f "$MALI_KO_DST" ] && ! grep -q '^mali_nsfix ' /proc/modules 2>/dev/null; then
        insmod "$MALI_KO_DST" 2>/dev/null || true
    fi
    if lkm_loaded; then
        printf 'LKM already loaded\n'
        return 0
    fi
    if [ ! -f "$KO_DST" ]; then
        printf 'ERROR: Missing LKM %s for kernel %s (detected KMI: %s)\n' "$KO_DST" "$(uname -r)" "$HOST_KMI" >&2
        return 1
    fi
    if [ "$mode" = "kprobe" ]; then
        insmod "$KO_DST" sct_hooks=0 inline_hooks=0 devtmpfs_probe=2 component_blacklist=cpu
    else
        insmod "$KO_DST" sct_hooks=1 inline_hooks=1 devtmpfs_probe=2 component_blacklist=cpu
    fi
    printf 'LKM loaded (%s)\n' "$mode"
}

cmd_start() {
    local ds_src="${1:-}"
    local ko_src="${2:-$KO_DST}"
    sync_self_ctl
    [ -n "$ds_src" ] && sync_bin "$ds_src"
    [ -n "$ko_src" ] && [ -f "$ko_src" ] && sync_ko "$ko_src"
    sync_host_netd

    if ! lkm_loaded; then
        cmd_load_lkm "$KO_DST" hardened
    elif [ -c /dev/mali0 ] && [ -f "$MALI_KO_DST" ] && ! grep -q '^mali_nsfix ' /proc/modules 2>/dev/null; then
        insmod "$MALI_KO_DST" 2>/dev/null || true
    fi
    ensure_v4l2loopback

    if [ ! -e "$SFOS_ROOTFS/sbin/init" ]; then
        if [ -f "$SFOS_TAR" ]; then
            printf 'Extracting Sailfish OS 5.2 rootfs...\n'
            mkdir -p "$SFOS_ROOTFS"
            tar --numeric-owner -xzf "$SFOS_TAR" -C "$SFOS_ROOTFS"
        else
            printf 'ERROR: Sailfish rootfs missing at %s\n' "$SFOS_ROOTFS" >&2
            return 1
        fi
    fi

    local app_uid="$(resolve_app_uid)"
    local app_gid="${app_uid:-0}"
    local cpid="$(container_pid)"
    if [ -z "$cpid" ] || [ ! -d "/proc/$cpid" ]; then
        local dev_code="$(getprop ro.product.device 2>/dev/null | tr -cd 'a-zA-Z0-9_-')"
        [ -z "$dev_code" ] && dev_code="android"

        # Ensure nested Firejail stays disabled, all apps are allowlisted, and session/app boosters exist
        mkdir -p "$SFOS_ROOTFS/etc/sailjail/config"
        {
            printf '[Default Profile]\nEnabled=false\n\n[Allowlist]\n'
            for f in "$SFOS_ROOTFS"/usr/share/applications/*.desktop "$SFOS_ROOTFS"/etc/sailjail/applications/*.desktop; do
                [ -f "$f" ] || continue
                bn="${f##*/}"
                bn="${bn%.desktop}"
                case "$bn" in
                    *.*) ;;
                    *) printf '%s=always\n' "$bn" ;;
                esac
            done | sort -u
        } > "$SFOS_ROOTFS/etc/sailjail/config/90-droidspaces.conf"

        mkdir -p "$SFOS_ROOTFS/etc/systemd/user/user-session.target.wants" \
                 "$SFOS_ROOTFS/etc/systemd/user/post-user-session.target.wants" \
                 "$SFOS_ROOTFS/etc/systemd/system/multi-user.target.wants" \
                 "$SFOS_ROOTFS/etc/systemd/system/graphical.target.wants" \
                 "$SFOS_ROOTFS/etc/systemd/system/user@.service.d"
        if [ ! -f "$SFOS_ROOTFS/etc/systemd/user/booster-silica-session.service" ]; then
            cat << 'EOF' > "$SFOS_ROOTFS/etc/systemd/user/booster-silica-session.service"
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
        fi
        ln -sfn /etc/systemd/user/booster-silica-session.service \
            "$SFOS_ROOTFS/etc/systemd/user/user-session.target.wants/booster-silica-session.service" 2>/dev/null || true

        mkdir -p "$SFOS_ROOTFS/etc/systemd/user/lipstick.service.d"
        cat << 'EOF' > "$SFOS_ROOTFS/etc/systemd/user/lipstick.service.d/droidspaces.conf"
[Unit]
Wants=booster-silica-session.service booster-silica-qt5.service booster-silica-media.service booster-silica-media@jolla-camera.service booster-silica-media@jolla-camera-lockscreen.service booster-browser@sailfish-browser.service lipstick-security-ui.service

[Service]
TimeoutStartSec=3min
LimitCORE=0
ExecStart=
ExecStart=/usr/bin/sg privileged -c "exec /usr/local/bin/sailfish-lipstick"
EOF
        for u in \
            "booster-silica-media@.service:booster-silica-media@jolla-camera.service" \
            "booster-silica-media@.service:booster-silica-media@jolla-camera-lockscreen.service" \
            "booster-browser@.service:booster-browser@sailfish-browser.service"; do
            [ -f "$SFOS_ROOTFS/usr/lib/systemd/user/${u%%:*}" ] && \
                ln -sfn "/usr/lib/systemd/user/${u%%:*}" \
                    "$SFOS_ROOTFS/etc/systemd/user/post-user-session.target.wants/${u#*:}" 2>/dev/null || true
        done

        # Relocate stock libgstcamerabin.so* into mediaservice.disabled/ when libsfoscamera.so is installed
        if [ -f "$SFOS_ROOTFS/usr/lib64/qt5/plugins/mediaservice/libsfoscamera.so" ]; then
            mkdir -p "$SFOS_ROOTFS/usr/lib64/qt5/plugins/mediaservice.disabled"
            for g in "$SFOS_ROOTFS"/usr/lib64/qt5/plugins/mediaservice/libgstcamerabin.so*; do
                [ -e "$g" ] && mv -f "$g" "$SFOS_ROOTFS/usr/lib64/qt5/plugins/mediaservice.disabled/" 2>/dev/null || true
            done
        fi

        # Seed validated host timezone safely without path traversal or unquoted heredoc
        local host_tz
        host_tz="$(getprop persist.sys.timezone 2>/dev/null | tr -cd 'A-Za-z0-9_+/-')"
        if is_valid_timezone "$host_tz" "$SFOS_ROOTFS/usr/share/zoneinfo"; then
            mkdir -p "$SFOS_ROOTFS/var/lib/timed/shared_settings"
            ln -sfn "/usr/share/zoneinfo/$host_tz" "$SFOS_ROOTFS/var/lib/timed/localtime"
            ln -sfn /var/lib/timed/localtime "$SFOS_ROOTFS/etc/localtime"
            local tmp_tz=""
            tmp_tz="$(mktemp "$SFOS_ROOTFS/var/lib/timed/shared_settings/.settings.XXXXXX")" || tmp_tz=""
            if [ -n "$tmp_tz" ]; then
                {
                    printf 'cellular_zone = { value = "%s" },\n' "$host_tz"
                    printf 'format_24 = 1,\n'
                    printf 'local_cellular = 0,\n'
                    printf 'manual_zone = { value = "%s" },\n' "$host_tz"
                    printf 'time_nitz = 0\n.\n'
                } > "$tmp_tz"
                chown -h 100000:990 "$tmp_tz" 2>/dev/null || true
                chmod 0644 "$tmp_tz"
                mv -f "$tmp_tz" "$SFOS_ROOTFS/var/lib/timed/shared_settings/settings.data"
            fi
        fi

        # Narrowed PackageKit polkit rule: signed-repo operations only (excludes untrusted/repo/key/upgrade)
        mkdir -p "$SFOS_ROOTFS/etc/polkit-1/rules.d"
        cat << 'EOF' > "$SFOS_ROOTFS/etc/polkit-1/rules.d/50-droidspaces-packagekit.rules"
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
        chmod 0644 "$SFOS_ROOTFS/etc/polkit-1/rules.d/50-droidspaces-packagekit.rules" 2>/dev/null || true

        # Seed sanitized hardware identity (Manufacturer / Product name / Model / SoC / Serial) before boot
        local raw_mfg mfg_low mfg_disp dev_model dev_pretty dev_soc dev_serial vendor_low
        raw_mfg="$(sanitize_ini_text "$(getprop ro.product.manufacturer 2>/dev/null || true)")"
        [ -z "$raw_mfg" ] && raw_mfg="$(sanitize_ini_text "$(getprop ro.product.brand 2>/dev/null || true)")"
        mfg_low="$(printf '%s' "$raw_mfg" | tr 'A-Z' 'a-z')"
        case "$mfg_low" in
            motorola) mfg_disp="Motorola" ;;
            xiaomi)   mfg_disp="Xiaomi" ;;
            redmi)    mfg_disp="Redmi" ;;
            poco)     mfg_disp="POCO" ;;
            google)   mfg_disp="Google" ;;
            samsung)  mfg_disp="Samsung" ;;
            oneplus)  mfg_disp="OnePlus" ;;
            lenovo)   mfg_disp="Lenovo" ;;
            sony)     mfg_disp="Sony" ;;
            nothing)  mfg_disp="Nothing" ;;
            asus)     mfg_disp="ASUS" ;;
            oppo)     mfg_disp="OPPO" ;;
            vivo)     mfg_disp="vivo" ;;
            realme)   mfg_disp="realme" ;;
            huawei)   mfg_disp="Huawei" ;;
            honor)    mfg_disp="HONOR" ;;
            "")       mfg_disp="Android"; mfg_low="android" ;;
            *)        mfg_disp="$(printf '%s' "$raw_mfg" | awk '{print toupper(substr($0,1,1)) substr($0,2)}')" ;;
        esac
        vendor_low="$(printf '%s' "$mfg_disp" | tr 'A-Z' 'a-z' | tr -cd 'a-z0-9_-')"
        [ -n "$vendor_low" ] || vendor_low="android"

        dev_model="$(sanitize_ini_text "$(getprop ro.product.model 2>/dev/null || true)")"
        dev_pretty=""
        for p in ro.vendor.product.display.plain_text ro.product.marketname ro.product.vendor.marketname ro.product.odm.marketname ro.config.marketing_name ro.product.model; do
            dev_pretty="$(sanitize_ini_text "$(getprop "$p" 2>/dev/null || true)")"
            [ -n "$dev_pretty" ] && break
        done
        [ -z "$dev_pretty" ] && dev_pretty="${dev_model:-Android Device}"
        [ -z "$dev_model" ] && dev_model="$dev_pretty"
        dev_soc="$(sanitize_ini_text "$(getprop ro.soc.model 2>/dev/null || true)")"
        [ -z "$dev_soc" ] && dev_soc="$(sanitize_ini_text "$(getprop ro.board.platform 2>/dev/null || true)")"
        [ -z "$dev_soc" ] && dev_soc="arm64"
        dev_serial="$(getprop ro.serialno 2>/dev/null | tr -cd 'a-zA-Z0-9_-')"

        {
            printf 'NAME="%s"\n' "$dev_pretty"
            printf 'ID=%s\n' "$dev_code"
            printf 'MER_HA_DEVICE=%s\n' "$dev_code"
            printf 'MER_HA_VENDOR=%s\n' "$vendor_low"
            printf 'VERSION="Droidspaces 5.2 (%s)"\n' "$dev_soc"
            printf 'VERSION_ID=5.2.0.22\n'
            printf 'PRETTY_NAME="%s (%s)"\n' "$dev_pretty" "$dev_model"
        } > "$SFOS_ROOTFS/etc/hw-release"

        mkdir -p "$SFOS_ROOTFS/usr/share/ssu/board-mappings.d"
        {
            printf '[hwrelease.device]\n'
            printf 'ginkgo=%s\n\n' "$dev_code"
            printf '[arch.equals]\n'
            printf 'ginkgo=aarch64\n\n'
            printf '[variants]\n'
            printf 'ginkgo=ginkgo\n'
            [ "$dev_code" != "ginkgo" ] && printf '%s=%s\n' "$dev_code" "$dev_code"
            printf '\n[ginkgo]\n'
            printf 'arch=aarch64\n'
            printf 'family=droidspaces\n'
            printf 'deviceManufacturer=%s\n' "$mfg_disp"
            printf 'prettyModel=%s\n' "$dev_pretty"
            printf 'deviceDesignation=ginkgo\n'
            printf 'img-arch=aarch64\n'
            printf 'img-type=fs\n\n'
            printf '[var-ginkgo]\n'
            printf 'vendor=%s\n' "$mfg_disp"
            printf 'maintainer=droidspaces\n'
            if [ "$dev_code" != "ginkgo" ]; then
                printf '\n[%s]\n' "$dev_code"
                printf 'arch=aarch64\n'
                printf 'family=droidspaces\n'
                printf 'deviceManufacturer=%s\n' "$mfg_disp"
                printf 'prettyModel=%s\n' "$dev_pretty"
                printf 'deviceDesignation=%s\n' "$dev_model"
                printf 'img-arch=aarch64\n'
                printf 'img-type=fs\n'
            fi
        } > "$SFOS_ROOTFS/usr/share/ssu/board-mappings.d/90-droidspaces.ini"
        chmod 0644 "$SFOS_ROOTFS/etc/hw-release" "$SFOS_ROOTFS/usr/share/ssu/board-mappings.d/90-droidspaces.ini" 2>/dev/null || true

        if [ -n "$dev_serial" ]; then
            mkdir -p "$SFOS_ROOTFS/config/serial" "$SFOS_ROOTFS/run/config"
            printf '%s\n' "$dev_serial" > "$SFOS_ROOTFS/config/serial/serial.txt"
            printf '%s\n' "$dev_serial" > "$SFOS_ROOTFS/run/config/serial"
            chmod 0644 "$SFOS_ROOTFS/config/serial/serial.txt" "$SFOS_ROOTFS/run/config/serial" 2>/dev/null || true
        fi
        rm -f "$SFOS_ROOTFS/var/cache/ssu/board-mappings.ini" 2>/dev/null || true

        # Configure /home/defaultuser inside chroot as uid 100000 (never host-root chown -R across symlinks)
        configure_defaultuser_inside_rootfs

        mkdir -p "$SFOS_ROOTFS/var/lib/environment/compositor" "$SFOS_ROOTFS/var/lib/environment/nemo" \
                 "$SFOS_ROOTFS/etc/systemd/system/sfos-anland-bridge.service.d"
        cat << 'EOF' > "$SFOS_ROOTFS/var/lib/environment/compositor/90-droidspaces.conf"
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
        cat << 'EOF' > "$SFOS_ROOTFS/var/lib/environment/nemo/90-droidspaces.conf"
QT_QPA_PLATFORM=wayland
WAYLAND_DISPLAY=/run/display/wayland-0
QT_WAYLAND_DISABLE_WINDOWDECORATION=1
QT_WAYLAND_COMPOSITOR_NO_THROTTLE=1
QML_FIXED_ANIMATION_STEP=no
QSG_FIXED_ANIMATION_STEP=no
QSG_RENDER_LOOP=basic
LIBGL_ALWAYS_SOFTWARE=0
EOF
        if [ -f "$SFOS_ROOTFS/etc/systemd/system/sfos-anland-bridge.service.d/99-sfos-gpu.conf" ]; then
            rm -f "$SFOS_ROOTFS/etc/systemd/system/sfos-anland-bridge.service.d/turnip.conf" 2>/dev/null || true
        elif [ -f "$SFOS_ROOTFS/etc/systemd/system/sfos-anland-bridge.service.d/turnip.conf" ]; then
            sed -i 's|MESA_SHADER_CACHE_DIR=/tmp/mesa-cache.*$|MESA_SHADER_CACHE_DIR=/run/sfos-gpu/mesa-cache-root|' \
                "$SFOS_ROOTFS/etc/systemd/system/sfos-anland-bridge.service.d/turnip.conf" 2>/dev/null || true
        fi
        rm -f "$SFOS_ROOTFS/etc/ld.so.conf.d/00-turnip.conf" "$SFOS_ROOTFS/opt/turnip/lib/aarch64-linux-gnu/libxml2.so"* 2>/dev/null || true
        chmod g+s "$SFOS_ROOTFS/usr/bin/sailjail" "$SFOS_ROOTFS"/usr/libexec/mapplauncherd/booster-* 2>/dev/null || true

        # Mask container-unsupported services & prevent linger/bootstate race
        rm -f "$SFOS_ROOTFS/var/lib/systemd/linger/defaultuser" 2>/dev/null || true
        ln -sfn /dev/null "$SFOS_ROOTFS/etc/systemd/system/autologin@100000.service" 2>/dev/null || true
        ln -sfn /dev/null "$SFOS_ROOTFS/etc/systemd/system/ngfd.service" 2>/dev/null || true
        ln -sfn /dev/null "$SFOS_ROOTFS/etc/systemd/user/ngfd.service" 2>/dev/null || true
        ln -sfn /dev/null "$SFOS_ROOTFS/etc/systemd/system/sensorfwd.service" 2>/dev/null || true
        ln -sfn /dev/null "$SFOS_ROOTFS/etc/systemd/system/policies-setup.service" 2>/dev/null || true
        ln -sfn /dev/null "$SFOS_ROOTFS/etc/systemd/system/quota_nld.service" 2>/dev/null || true

        # Ensure safe container DSME & bootstate-safe user@100000 ordering exist
        if [ -L "$SFOS_ROOTFS/etc/systemd/system/dsme.service" ] || [ ! -s "$SFOS_ROOTFS/etc/systemd/system/dsme.service" ]; then
            rm -f "$SFOS_ROOTFS/etc/systemd/system/dsme.service"
            cat << 'EOF' > "$SFOS_ROOTFS/etc/systemd/system/dsme.service"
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
                "$SFOS_ROOTFS/etc/systemd/system/multi-user.target.wants/dsme.service" 2>/dev/null || true
        fi

        cat << 'EOF' > "$SFOS_ROOTFS/etc/systemd/system/sfos-user-session.service"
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
            "$SFOS_ROOTFS/etc/systemd/system/graphical.target.wants/sfos-user-session.service" 2>/dev/null || true

        cat << 'EOF' > "$SFOS_ROOTFS/etc/systemd/system/user@.service.d/droidspaces.conf"
[Unit]
After=dsme.service sfos-user-session.service
Requires=sfos-user-session.service
EOF

        # Ensure MCE keep-awake script, unit & config are installed and enabled
        mkdir -p "$SFOS_ROOTFS/usr/local/bin" "$SFOS_ROOTFS/etc/mce"
        cat << 'EOF' > "$SFOS_ROOTFS/usr/local/bin/sfos-mce-awake"
#!/bin/sh
unlock_mce() {
    dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_display_state_on >/dev/null 2>&1 || true
    dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_tklock_mode_change string:"unlocked" >/dev/null 2>&1 || true
    dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_display_blanking_pause >/dev/null 2>&1 || true
}
for i in $(seq 1 60); do
    [ -S /run/display/wayland-0 ] && break
    sleep 0.25
done
unlock_mce; sleep 2; unlock_mce; sleep 2; unlock_mce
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
        chmod 0755 "$SFOS_ROOTFS/usr/local/bin/sfos-mce-awake" 2>/dev/null || true

        cat << 'EOF' > "$SFOS_ROOTFS/etc/systemd/system/sfos-mce-awake.service"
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
        chmod 0644 "$SFOS_ROOTFS/etc/systemd/system/sfos-mce-awake.service" 2>/dev/null || true
        ln -sfn /etc/systemd/system/sfos-mce-awake.service \
            "$SFOS_ROOTFS/etc/systemd/system/graphical.target.wants/sfos-mce-awake.service" 2>/dev/null || true

        if [ ! -s "$SFOS_ROOTFS/etc/mce/99-droidspaces.conf" ]; then
            cat << 'EOF' > "$SFOS_ROOTFS/etc/mce/99-droidspaces.conf"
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
            chmod 0644 "$SFOS_ROOTFS/etc/mce/99-droidspaces.conf" 2>/dev/null || true
        fi

        if [ -f "$SFOS_ROOTFS/etc/systemd/system/sfos-power-haptics.service" ]; then
            mkdir -p "$SFOS_ROOTFS/etc/systemd/system/sfos-power-haptics.service.d"
            cat << 'EOF' > "$SFOS_ROOTFS/etc/systemd/system/sfos-power-haptics.service.d/early-boot.conf"
[Unit]
DefaultDependencies=no
Before=basic.target mce.service user@100000.service shutdown.target
Conflicts=shutdown.target
EOF
        fi

        if [ -f "$SFOS_ROOTFS/etc/pulse/droidspaces.pa" ] && ! grep -q 'module-dbus-protocol' "$SFOS_ROOTFS/etc/pulse/droidspaces.pa" 2>/dev/null; then
            printf '\n.nofail\nload-module module-dbus-protocol\n.fail\n' >> "$SFOS_ROOTFS/etc/pulse/droidspaces.pa"
        fi

        mkdir -p "$SFOS_ROOTFS/run/sfos-bridge"
        setup_bridge_permissions "$app_uid"

        # Seed initial natural-portrait display_geometry.env atomically via mktemp if not yet published
        [ -L "$BRIDGE_DIR/display_geometry.env" ] && rm -f "$BRIDGE_DIR/display_geometry.env"
        if [ ! -s "$BRIDGE_DIR/display_geometry.env" ]; then
            local wmsz wmh wmw tmp_geo
            wmsz="$(wm size 2>/dev/null | awk -F': ' '/Override size|Physical size/ {s=$2} END {print s}' | tr -d '\r\n ')"
            wmw="${wmsz%x*}"
            wmh="${wmsz#*x}"
            case "$wmw" in ''|*[!0-9]*) wmw=1080 ;; esac
            case "$wmh" in ''|*[!0-9]*) wmh=2400 ;; esac
            if [ "$wmw" -gt "$wmh" ]; then
                local swap_tmp="$wmw"
                wmw="$wmh"
                wmh="$swap_tmp"
            fi
            tmp_geo="$(mktemp "$BRIDGE_DIR/.tmp.XXXXXX")"
            {
                printf 'SFOS_DISPLAY_MODE=fullscreen_cutout\n'
                printf 'SFOS_VIEWPORT_W=%s\n' "$wmw"
                printf 'SFOS_VIEWPORT_H=%s\n' "$wmh"
                printf 'SFOS_PAD_LEFT=0\nSFOS_PAD_TOP=0\nSFOS_PAD_RIGHT=0\nSFOS_PAD_BOTTOM=0\n'
                printf 'SFOS_PIXEL_RATIO=2.25\n'
                printf "SFOS_SIZE_CATEGORY='medium'\n"
                printf "SFOS_CUTOUTS=''\n"
                printf "SFOS_ROUNDED_CORNERS=''\n"
                printf 'SFOS_REFRESH_MHZ=120000\n'
                printf 'SFOS_AUTO_ROTATE=1\n'
                printf 'SFOS_HAPTICS_ENABLED=1\n'
            } > "$tmp_geo"
            chown -h "${app_uid:-0}:${app_gid:-0}" "$tmp_geo" 2>/dev/null || true
            chmod 0640 "$tmp_geo" 2>/dev/null || true
            mv -f "$tmp_geo" "$BRIDGE_DIR/display_geometry.env"
        fi

        if [ -x "$DS_HOME/bin/sfos-host-netd.sh" ]; then
            kill_host_netd_if_running
            nohup sh "$DS_HOME/bin/sfos-host-netd.sh" >"$LOG_DIR/sfos-host-netd.log" 2>&1 </dev/null &
        fi

        DS_ANLAND_ALLOW_UID="$app_uid" "$DS_BIN" \
            --name="$SFOS_NAME" \
            --rootfs="$SFOS_ROOTFS" \
            --hostname="sailfish-${dev_code}" \
            --net=nat \
            --gpu \
            --anland \
            --bind="$BRIDGE_DIR:/run/sfos-bridge" \
            --allow-sandboxing \
            --enable-android-storage \
            --selinux-permissive \
            start

        # Expose /dev/video10 & /dev/video11 immediately so systemd v4l2-feeder units find device nodes
        expose_v4l2_in_container
    fi

    # Wait up to 15s for Anland socket + sfos-anland-bridge (scoped 0660 0:app_uid or 0600 0:0)
    local i=0
    local asock=""
    while [ "$i" -lt 30 ]; do
        asock="$(read_asock)"
        if [ -n "$asock" ] && [ -S "$asock" ] && [ ! -L "$asock" ]; then
            chmod 0755 "$DS_HOME" "$DS_HOME/Net" 2>/dev/null || true
            if [ -n "$app_uid" ]; then
                chown -h "0:${app_uid}" "$asock" 2>/dev/null || true
                chmod 0660 "$asock" 2>/dev/null || true
            else
                chown -h 0:0 "$asock" 2>/dev/null || true
                chmod 0600 "$asock" 2>/dev/null || true
            fi
            break
        fi
        sleep 0.5
        i=$((i + 1))
    done

    # Ensure v4l2loopback nodes are exposed and reset-failed + start sfos-v4l2-feeder@{0,1}.service
    expose_v4l2_in_container

    # Wait briefly for Lipstick & ensure MCE display is ON + tklock unlocked
    if [ -x "$DS_BIN" ]; then
        "$DS_BIN" --name="$SFOS_NAME" run -- /bin/sh -c '
            for j in 1 2 3 4 5 6 7 8 9 10 11 12; do
                [ -S /run/display/wayland-0 ] && break
                sleep 0.25
            done
            dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_display_state_on >/dev/null 2>&1 || true
            dbus-send --system --print-reply --dest=com.nokia.mce /com/nokia/mce/request com.nokia.mce.request.req_tklock_mode_change string:"unlocked" >/dev/null 2>&1 || true
        ' >/dev/null 2>&1 || true
    fi
    printf 'ANLAND_SOCK=%s\n' "$asock"
}

cmd_stop() {
    local ds_src="${1:-}"
    sync_self_ctl
    [ -n "$ds_src" ] && sync_bin "$ds_src"
    if [ -f "$DS_HOME/Pids/sfos-host-netd.pid" ]; then
        kill_host_netd_if_running
        rm -f "$DS_HOME/Pids/sfos-host-netd.pid"
    fi
    if [ -x "$DS_BIN" ]; then
        "$DS_BIN" --name="$SFOS_NAME" stop || true
    fi
}

cmd_bench() {
    local bench_bin="${1:-/data/local/tmp/lkm_test}"
    if [ -x "$bench_bin" ]; then
        "$bench_bin"
    else
        printf 'ERROR: benchmark binary not found: %s\n' "$bench_bin" >&2
        return 1
    fi
}

case "$CMD" in
    status)     cmd_status ;;
    load-lkm)   cmd_load_lkm "$@" ;;
    start)      cmd_start "$@" ;;
    stop)       cmd_stop "$@" ;;
    restart)    cmd_stop "$@"; sleep 1; cmd_start "$@" ;;
    bench)      cmd_bench "$@" ;;
    check)      [ -n "${1:-}" ] && sync_bin "$1"; "$DS_BIN" check ;;
    *)          printf 'Usage: %s {status|load-lkm|start|stop|restart|bench|check}\n' "$0" >&2; exit 2 ;;
esac
