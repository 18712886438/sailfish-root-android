#!/system/bin/sh
# Android Root Host Network & Radio Daemon for Sailfish OS
# Bridges real Android Wi-Fi (cmd wifi), Bluetooth power (cmd bluetooth_manager),
# cellular/airplane state into /data/local/Droidspaces/Bridge/net_state.txt
# and handles interactive commands from /data/local/Droidspaces/Bridge/net_cmd/.

BRIDGE="/data/local/Droidspaces/Bridge"
CMD_DIR="$BRIDGE/net_cmd"
RESP_DIR="$BRIDGE/net_resp"
STATE_FILE="$BRIDGE/net_state.txt"
DEV_INFO_FILE="$BRIDGE/device_info.env"
PID_DIR="/data/local/Droidspaces/Pids"
PID_FILE="$PID_DIR/sfos-host-netd.pid"

CR="$(printf '\r')"
NL="$(printf '\nx')"
NL="${NL%x}"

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
    local pidf="$1"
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

for d in "$BRIDGE" "$CMD_DIR" "$RESP_DIR" "$PID_DIR"; do
    [ -L "$d" ] && rm -f "$d"
done
mkdir -p "$BRIDGE" "$CMD_DIR" "$RESP_DIR" "$PID_DIR"
APP_UID="$(resolve_app_uid)"
APP_GID="${APP_UID:-0}"
chown -h "0:${APP_GID}" "$BRIDGE" 2>/dev/null || true
chmod 1771 "$BRIDGE"
chown -h 0:0 "$CMD_DIR" "$RESP_DIR" "$PID_DIR" 2>/dev/null || true
chmod 0700 "$CMD_DIR" "$RESP_DIR"
chmod 0755 "$PID_DIR" 2>/dev/null || true

# Reconcile app-owned files & sockets in sticky 1771 $BRIDGE across pre-APK seed or APK reinstall
for af in "$BRIDGE/display_geometry.env" "$BRIDGE/cameras.bin" "$BRIDGE/location_state.txt"; do
    if [ -L "$af" ]; then
        rm -f "$af"
    elif [ -n "$APP_UID" ] && [ -f "$af" ]; then
        chown -h "${APP_UID}:${APP_GID}" "$af" 2>/dev/null || true
    fi
done
for as in \
    "$BRIDGE/camera.sock" \
    "$BRIDGE/location.sock" \
    "$BRIDGE/power.sock" \
    "$BRIDGE/haptics.sock" \
    "$BRIDGE/bt-bridge.sock" \
    "$BRIDGE/bt.sock" \
    "$BRIDGE/orientation.sock"; do
    if [ -L "$as" ]; then
        rm -f "$as"
    elif [ -S "$as" ]; then
        if [ -n "$APP_UID" ] && [ "$(stat -c '%u' "$as" 2>/dev/null || printf '')" != "$APP_UID" ]; then
            rm -f "$as"
        fi
    elif [ -e "$as" ]; then
        rm -f "$as"
    fi
done

if [ "${1:-}" != "--once" ]; then
    kill_host_netd_if_running "$PID_FILE"
    [ -L "$PID_FILE" ] && rm -f "$PID_FILE"
    tmp_pid="$(mktemp "$PID_DIR/.tmp.XXXXXX")"
    printf '%s\n' "$$" > "$tmp_pid"
    chown -h 0:0 "$tmp_pid" 2>/dev/null || true
    chmod 0644 "$tmp_pid"
    mv -f "$tmp_pid" "$PID_FILE"
fi

b64dec() {
    printf '%s' "$1" | base64 -d 2>/dev/null || true
}

strip_ctl() {
    printf '%s' "$1" | LC_ALL=C tr -d '[:cntrl:]'
}

cidr_to_netmask() {
    local p="${1:-24}"
    case "$p" in
        32) printf '255.255.255.255\n' ;;
        31) printf '255.255.255.254\n' ;;
        30) printf '255.255.255.252\n' ;;
        29) printf '255.255.255.248\n' ;;
        28) printf '255.255.255.240\n' ;;
        27) printf '255.255.255.224\n' ;;
        26) printf '255.255.255.192\n' ;;
        25) printf '255.255.255.128\n' ;;
        24) printf '255.255.255.0\n' ;;
        23) printf '255.255.254.0\n' ;;
        22) printf '255.255.252.0\n' ;;
        21) printf '255.255.248.0\n' ;;
        20) printf '255.255.240.0\n' ;;
        19) printf '255.255.224.0\n' ;;
        18) printf '255.255.192.0\n' ;;
        17) printf '255.255.128.0\n' ;;
        16) printf '255.255.0.0\n' ;;
        8)  printf '255.0.0.0\n' ;;
        *)  printf '255.255.255.0\n' ;;
    esac
}

publish_state() {
    local wstatus wifi_en=0 wifi_conn=0 wifi_ssid="" wifi_bssid="" wifi_rssi="-60"
    local wifi_ip="" wifi_mask="255.255.255.0" wifi_gw="" wifi_sec="psk" wifi_auth="wpa2"
    wstatus="$(cmd wifi status 2>/dev/null || true)"
    case "$wstatus" in
        *"Wifi is enabled"*) wifi_en=1 ;;
    esac
    if printf '%s\n' "$wstatus" | grep -q 'Wifi is connected to "'; then
        wifi_conn=1
        wifi_ssid="$(printf '%s\n' "$wstatus" | sed -n 's/^Wifi is connected to "\(.*\)"$/\1/p' | head -n 1)"
        wifi_bssid="$(printf '%s\n' "$wstatus" | sed -n 's/.*BSSID: \([0-9a-fA-F:]*\).*/\1/p' | head -n 1)"
        wifi_rssi="$(printf '%s\n' "$wstatus" | sed -n 's/.*RSSI: \(-*[0-9]*\).*/\1/p' | head -n 1)"
        wifi_ip="$(printf '%s\n' "$wstatus" | sed -n 's/.*IP: \/\([0-9.]*\).*/\1/p' | head -n 1)"
        local stype
        stype="$(printf '%s\n' "$wstatus" | sed -n 's/.*Security type: \([0-9]*\).*/\1/p' | head -n 1)"
        case "$stype" in
            0) wifi_sec="none"; wifi_auth="open" ;;
            6) wifi_sec="none"; wifi_auth="owe" ;;
            1) wifi_sec="wep";  wifi_auth="wep" ;;
            4) wifi_sec="psk";  wifi_auth="wpa3" ;;
            3|5|9) wifi_sec="ieee8021x"; wifi_auth="wpa2" ;;
            *) wifi_sec="psk";  wifi_auth="wpa2" ;;
        esac

        local cidr
        cidr="$(ip -4 -o addr show dev wlan0 2>/dev/null | awk '{print $4}' | head -n 1)"
        if [ -n "$cidr" ]; then
            [ -z "$wifi_ip" ] && wifi_ip="${cidr%/*}"
            wifi_mask="$(cidr_to_netmask "${cidr#*/}")"
        fi
        wifi_gw="$(ip -4 route show table all dev wlan0 2>/dev/null | awk '/^default via / {print $3; exit}')"
        if [ -z "$wifi_gw" ] && [ -n "$wifi_ip" ]; then
            wifi_gw="${wifi_ip%.*}.1"
        fi
    fi
    [ -z "$wifi_rssi" ] && wifi_rssi="-60"

    wifi_ssid="$(strip_ctl "$wifi_ssid")"
    wifi_bssid="$(printf '%s' "$wifi_bssid" | tr -cd '0-9a-fA-F:')"
    case "$wifi_rssi" in
        ''|*[!0-9-]*|*-*)
            case "$wifi_rssi" in
                -[0-9]*)
                    local rtail="${wifi_rssi#-}"
                    case "$rtail" in *[!0-9]*) wifi_rssi="-60" ;; esac
                    ;;
                [0-9]*) ;;
                *) wifi_rssi="-60" ;;
            esac
            ;;
    esac
    wifi_ip="$(printf '%s' "$wifi_ip" | tr -cd '0-9.')"
    wifi_mask="$(printf '%s' "$wifi_mask" | tr -cd '0-9.')"
    wifi_gw="$(printf '%s' "$wifi_gw" | tr -cd '0-9.')"

    local bt_on=0 offline=0 cell_conn=0 dns="" tz=""
    [ "$(settings get global bluetooth_on 2>/dev/null || printf '0')" = "1" ] && bt_on=1
    [ "$(settings get global airplane_mode_on 2>/dev/null || printf '0')" = "1" ] && offline=1
    if ip route show table all 2>/dev/null | grep -qE 'dev rmnet|dev ccmni|dev seth_lte'; then
        cell_conn=1
    fi
    tz="$(getprop persist.sys.timezone 2>/dev/null | tr -cd 'A-Za-z0-9_+/-')"
    case "$tz" in
        ''|/*|*/|*..*|*//*) tz="Asia/Shanghai" ;;
    esac

    # Extract real IPv4 DNS servers from active Android LinkProperties (wlan0 preferred when connected)
    local target_if="wlan0"
    [ "$wifi_conn" != "1" ] && target_if="rmnet"
    dns="$(dumpsys connectivity 2>/dev/null | awk -v tif="$target_if" '
        $0 ~ ("InterfaceName: " tif) && $0 ~ /DnsAddresses:/ {
            s = $0
            sub(/.*DnsAddresses: \[[ ]*/, "", s)
            sub(/\].*/, "", s)
            n = split(s, arr, ",")
            out = ""
            for (i = 1; i <= n; i++) {
                gsub(/[ \/]/, "", arr[i])
                if (arr[i] ~ /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/) {
                    out = (out == "" ? arr[i] : out "," arr[i])
                }
            }
            if (out != "") { print out; exit }
        }
    ')"
    if [ -z "$dns" ]; then
        local d1
        d1="$(getprop net.dns1 2>/dev/null | tr -cd '0-9.')"
        case "$d1" in
            [0-9]*.[0-9]*.[0-9]*.[0-9]*) dns="$d1" ;;
        esac
    fi
    dns="$(printf '%s' "$dns" | tr -cd '0-9a-fA-F:.,')"
    if [ -n "$dns" ]; then
        dns="${dns},223.5.5.5,114.114.114.114"
    else
        dns="223.5.5.5,114.114.114.114,8.8.8.8"
    fi

    [ -L "$STATE_FILE" ] && rm -f "$STATE_FILE"
    local tmp_state=""
    tmp_state="$(mktemp "$BRIDGE/.tmp.XXXXXX")" || return 1
    {
        printf 'WIFI_ENABLED=%s\n' "$wifi_en"
        printf 'WIFI_CONNECTED=%s\n' "$wifi_conn"
        printf 'WIFI_SSID=%s\n' "$wifi_ssid"
        printf 'WIFI_BSSID=%s\n' "$wifi_bssid"
        printf 'WIFI_RSSI=%s\n' "$wifi_rssi"
        printf 'WIFI_IP=%s\n' "$wifi_ip"
        printf 'WIFI_NETMASK=%s\n' "$wifi_mask"
        printf 'WIFI_GW=%s\n' "$wifi_gw"
        printf 'WIFI_SEC=%s\n' "$wifi_sec"
        printf 'WIFI_AUTH=%s\n' "$wifi_auth"
        printf 'CELLULAR_CONNECTED=%s\n' "$cell_conn"
        printf 'OFFLINE_MODE=%s\n' "$offline"
        printf 'BT_POWERED=%s\n' "$bt_on"
        printf 'DNS=%s\n' "$dns"
        printf 'TIMEZONE=%s\n' "$tz"
        if [ "$wifi_en" = "1" ]; then
            cmd wifi list-scan-results 2>/dev/null | awk '
                NR == 1 { next }
                /^[ \t]*[0-9a-fA-F]{2}:/ {
                    bssid = $1
                    freq = $2
                    rssi = $3
                    sub(/\(.*/, "", rssi)
                    line = $0
                    sub(/\r$/, "", line)
                    idx = index(line, "[")
                    if (idx > 0) {
                        flags = substr(line, idx)
                        pre = substr(line, 1, idx - 1)
                    } else {
                        flags = "[ESS]"
                        pre = line
                    }
                    sub(/^[ \t]*[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]+[^ \t]+[ \t]*/, "", pre)
                    sub(/[ \t]+$/, "", pre)
                    gsub(/[\r\n\t]/, "", pre)
                    gsub(/[\r\n\t]/, "", flags)
                    ssid = pre
                    if (length(ssid) > 0) {
                        printf "SCAN\t%s\t%s\t%s\t%s\t%s\n", bssid, freq, rssi, flags, ssid
                    }
                }
            '
        fi
    } > "$tmp_state" && chown -h 0:0 "$tmp_state" 2>/dev/null && chmod 0600 "$tmp_state" && mv -f "$tmp_state" "$STATE_FILE" || rm -f "$tmp_state"
}

process_cmds() {
    local did=0
    for f in "$CMD_DIR"/*.cmd; do
        if [ -L "$f" ]; then
            rm -f "$f"
            continue
        fi
        [ -f "$f" ] || continue
        did=1
        local id
        id="$(basename "$f" .cmd | tr -cd 'a-zA-Z0-9_.-')"
        local line=""
        IFS= read -r line < "$f" || true
        rm -f "$f"
        [ -n "$id" ] || continue
        local op arg1 arg2 arg3
        op="$(printf '%s' "$line" | cut -d' ' -f1)"
        arg1="$(printf '%s' "$line" | cut -d' ' -f2)"
        arg2="$(printf '%s' "$line" | cut -d' ' -f3)"
        arg3="$(printf '%s' "$line" | cut -d' ' -f4)"
        local rc=0 msg="ok"
        case "$op" in
            wifi_power)
                if [ "$arg1" = "1" ]; then
                    cmd wifi set-wifi-enabled enabled >/dev/null 2>&1 || rc=$?
                else
                    cmd wifi set-wifi-enabled disabled >/dev/null 2>&1 || rc=$?
                fi
                ;;
            wifi_scan)
                cmd wifi start-scan >/dev/null 2>&1 || rc=$?
                sleep 0.6
                ;;
            wifi_connect)
                local ssid psk sec
                case "${arg1:-wpa2}" in
                    open|owe|wpa2|wpa3|wep) sec="$arg1" ;;
                    *) sec="wpa2" ;;
                esac
                ssid="$(b64dec "$arg2")"
                psk="$(b64dec "$arg3")"
                if [ -z "$ssid" ]; then
                    rc=1; msg="empty ssid"
                elif case "$ssid$psk" in *"$CR"*|*"$NL"*) true ;; *) false ;; esac; then
                    rc=1; msg="invalid control characters"
                elif case "$ssid" in -*) true ;; *) false ;; esac; then
                    rc=1; msg="invalid ssid"
                elif [ "$sec" = "open" ] || [ "$sec" = "owe" ]; then
                    cmd wifi connect-network "$ssid" "$sec" >/dev/null 2>&1 || rc=$?
                elif [ -z "$psk" ]; then
                    rc=1; msg="empty passphrase"
                elif case "$psk" in -*) true ;; *) false ;; esac; then
                    rc=1; msg="invalid passphrase"
                else
                    cmd wifi connect-network "$ssid" "$sec" "$psk" >/dev/null 2>&1 || rc=$?
                fi
                sleep 0.8
                ;;
            wifi_forget)
                local target_ssid net_id
                target_ssid="$(b64dec "$arg1")"
                if [ -z "$target_ssid" ]; then
                    rc=1; msg="empty ssid"
                else
                    net_id="$(cmd wifi list-networks 2>/dev/null | WANT_SSID="$target_ssid" awk '
                        BEGIN { want = ENVIRON["WANT_SSID"] }
                        NR > 1 && /^[ \t]*[0-9]+[ \t]+/ {
                            id = $1
                            line = $0
                            sub(/\r$/, "", line)
                            sub(/^[ \t]*[0-9]+[ \t]+/, "", line)
                            if (sub(/ (open|owe|wep|psk|sae|eap|wpa|wapi|dpp|unknown)[a-zA-Z0-9_\/^-]*[ \t]*$/, "", line)) {
                                trimmed = line
                                sub(/[ \t]+$/, "", trimmed)
                                if (trimmed == want || line == want) {
                                    print id
                                    exit
                                }
                            }
                        }
                    ')"
                    case "$net_id" in
                        ''|*[!0-9]*)
                            rc=1; msg="network not saved"
                            ;;
                        *)
                            cmd wifi forget-network "$net_id" >/dev/null 2>&1 || rc=$?
                            ;;
                    esac
                fi
                ;;
            bt_power)
                if [ "$arg1" = "1" ]; then
                    cmd bluetooth_manager enable >/dev/null 2>&1 || rc=$?
                else
                    cmd bluetooth_manager disable >/dev/null 2>&1 || rc=$?
                fi
                sleep 0.4
                ;;
            offline)
                if [ "$arg1" = "1" ]; then
                    cmd connectivity airplane-mode enable >/dev/null 2>&1 || rc=$?
                else
                    cmd connectivity airplane-mode disable >/dev/null 2>&1 || rc=$?
                fi
                sleep 0.4
                ;;
            *)
                rc=1; msg="unknown cmd"
                ;;
        esac
        local res_dst="$RESP_DIR/${id}.res"
        [ -L "$res_dst" ] && rm -f "$res_dst"
        local rtmp=""
        rtmp="$(mktemp "$RESP_DIR/.tmp.XXXXXX")" || continue
        printf '%d %s\n' "$rc" "$msg" > "$rtmp" && chown -h 0:0 "$rtmp" 2>/dev/null && chmod 0600 "$rtmp" && mv -f "$rtmp" "$res_dst" || rm -f "$rtmp"
    done
    return "$did"
}

normalize_manufacturer() {
    local raw="$1"
    local low
    low="$(printf '%s' "$raw" | tr 'A-Z' 'a-z')"
    case "$low" in
        motorola) printf 'Motorola\n' ;;
        xiaomi)   printf 'Xiaomi\n' ;;
        redmi)    printf 'Redmi\n' ;;
        poco)     printf 'POCO\n' ;;
        google)   printf 'Google\n' ;;
        samsung)  printf 'Samsung\n' ;;
        oneplus)  printf 'OnePlus\n' ;;
        lenovo)   printf 'Lenovo\n' ;;
        sony)     printf 'Sony\n' ;;
        nothing)  printf 'Nothing\n' ;;
        asus)     printf 'ASUS\n' ;;
        oppo)     printf 'OPPO\n' ;;
        vivo)     printf 'vivo\n' ;;
        realme)   printf 'realme\n' ;;
        huawei)   printf 'Huawei\n' ;;
        honor)    printf 'HONOR\n' ;;
        nubia)    printf 'nubia\n' ;;
        meizu)    printf 'Meizu\n' ;;
        "")       printf 'Android\n' ;;
        *)        printf '%s' "$raw" | awk '{print toupper(substr($0,1,1)) substr($0,2)}' ;;
    esac
}

sanitize_env_val() {
    printf '%s' "$1" | LC_ALL=C tr -d '[:cntrl:]"'\''$`\\[]=;#' | sed 's/^[[:space:]]*//; s/[[:space:]]*$//'
}

publish_device_info() {
    local raw_mfg mfg pretty model code soc serial
    raw_mfg="$(getprop ro.product.manufacturer 2>/dev/null || true)"
    [ -z "$raw_mfg" ] && raw_mfg="$(getprop ro.product.vendor.manufacturer 2>/dev/null || true)"
    [ -z "$raw_mfg" ] && raw_mfg="$(getprop ro.product.brand 2>/dev/null || true)"
    mfg="$(normalize_manufacturer "$(sanitize_env_val "$raw_mfg")")"

    model="$(sanitize_env_val "$(getprop ro.product.model 2>/dev/null || true)")"
    pretty=""
    for prop in \
        ro.vendor.product.display.plain_text \
        ro.product.marketname \
        ro.product.vendor.marketname \
        ro.product.odm.marketname \
        ro.config.marketing_name \
        ro.product.model; do
        pretty="$(sanitize_env_val "$(getprop "$prop" 2>/dev/null || true)")"
        [ -n "$pretty" ] && break
    done
    [ -z "$pretty" ] && pretty="${model:-Android Device}"
    [ -z "$model" ] && model="$pretty"

    code="$(getprop ro.product.device 2>/dev/null | tr -cd 'a-zA-Z0-9_-')"
    [ -z "$code" ] && code="android"

    soc="$(sanitize_env_val "$(getprop ro.soc.model 2>/dev/null || true)")"
    [ -z "$soc" ] && soc="$(sanitize_env_val "$(getprop ro.board.platform 2>/dev/null || true)")"
    [ -z "$soc" ] && soc="arm64"

    serial="$(getprop ro.serialno 2>/dev/null | tr -cd 'a-zA-Z0-9_-')"

    [ -L "$DEV_INFO_FILE" ] && rm -f "$DEV_INFO_FILE"
    local tmp_dev=""
    tmp_dev="$(mktemp "$BRIDGE/.tmp.XXXXXX")" || return 1
    {
        printf 'DEVICE_MANUFACTURER="%s"\n' "$mfg"
        printf 'DEVICE_PRETTY_NAME="%s"\n' "$pretty"
        printf 'DEVICE_MODEL="%s"\n' "$model"
        printf 'DEVICE_CODE="%s"\n' "$code"
        printf 'DEVICE_SOC="%s"\n' "$soc"
        printf 'DEVICE_SERIAL="%s"\n' "$serial"
    } > "$tmp_dev" && chown -h 0:0 "$tmp_dev" 2>/dev/null && chmod 0644 "$tmp_dev" && mv -f "$tmp_dev" "$DEV_INFO_FILE" || rm -f "$tmp_dev"
}

if [ "${1:-}" = "--once" ]; then
    publish_device_info
    process_cmds || true
    publish_state
    exit 0
fi

tick=0
publish_device_info
publish_state
while true; do
    if ! process_cmds; then
        publish_state
        tick=0
    fi
    tick=$((tick + 1))
    if [ "$tick" -ge 8 ]; then
        publish_state
        tick=0
    fi
    sleep 0.25
done
