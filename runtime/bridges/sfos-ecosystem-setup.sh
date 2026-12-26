#!/bin/sh
# Idempotent Sailfish OS 5.2.0.22 ARM64 Ecosystem, Localization, Fontconfig,
# Python/PyOtherSide, SailfishClub & Dual-Layer SSU Jolla Store Setup.
#
# Runs cleanly both:
#   1) Inside chroot during build_sfos_rootfs.sh offline rootfs image builds
#   2) Live inside a running Droidspaces Sailfish OS 5.2 container
#
# Usage:
#   sfos-ecosystem-setup.sh [options]
#
# Options:
#   --rpm-dir <dir>   Root-owned directory with cached ecosystem *.rpm files
#                     (auto-detects /rpm-cache/packages/ecosystem or
#                      /opt/sfos-rpms/ecosystem)
#   --locale <loc>    Default locale to seed if not yet configured (default: zh_CN.utf8)
#   --force-locale    Overwrite existing /etc/locale.conf and defaultuser locale.conf
#   --force-rpms      Reinstall cached RPMs even if package name is already installed
#   --force-launcher  Re-seed defaultuser applications.menu launcher grid order
#   --skip-rpms       Skip RPM installation step
#   --skip-repos      Skip SSU community repo registration / ssu ur
#   --restart-ui      After live apply, restart ssud/sailjaild/user@100000.service
#                     so new locale, fonts, SSU mapping, and apps take effect immediately
#   -h, --help        Show this help

set -eu

RPM_DIR="${ECOSYSTEM_RPM_DIR:-}"
TARGET_LOCALE="${SFOS_DEFAULT_LOCALE:-zh_CN.utf8}"
FORCE_LOCALE=0
FORCE_RPMS=0
FORCE_LAUNCHER=0
SKIP_RPMS=0
SKIP_REPOS=0
RESTART_UI=0

SAILFISH_RELEASE="5.2.0.22"
CHUM_REPO_NAME="sailfishos-chum"
CHUM_REPO_URL="https://repo.sailfishos.org/obs/sailfishos:/chum/5.2_aarch64/"
CLUB_REPO_NAME="sailfishclub"
CLUB_REPO_URL="https://repo.sailfishos.club/repos/birdzhang/aarch64/"
STORE_COMPAT_MODEL="ginkgo"

DEV_INFO_FILE="/run/sfos-bridge/device_info.env"
BOARD_INI="/usr/share/ssu/board-mappings.d/90-droidspaces.ini"
FONT_CONF="/etc/fonts/conf.d/52-sfos-cjk-emoji-fallback.conf"
SAILJAIL_CONF="/etc/sailjail/config/90-droidspaces.conf"
USER_LOCALE_DIR="/home/.system/var/lib/environment/100000"
USER_LOCALE_FILE="$USER_LOCALE_DIR/locale.conf"
LAUNCHER_MENU="/home/defaultuser/.config/lipstick/applications.menu"

CR="$(printf '\r')"

log() {
    printf 'sfos-ecosystem-setup: %s\n' "$*"
}

warn() {
    printf 'sfos-ecosystem-setup: WARN: %s\n' "$*" >&2
}

usage() {
    sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'
}

strip_matching_quotes() {
    v="$1"
    case "$v" in
        \"*\")
            v="${v#\"}"
            v="${v%\"}"
            ;;
        \'*\')
            v="${v#\'}"
            v="${v%\'}"
            ;;
    esac
    printf '%s' "$v"
}

sanitize_ini_text() {
    printf '%s' "$1" | LC_ALL=C tr -d '[:cntrl:]"'\''$`\\[]=;#' | sed 's/^[[:space:]]*//; s/[[:space:]]*$//'
}

parse_device_info_env() {
    env_file="$1"
    DEVICE_MANUFACTURER=""
    DEVICE_PRETTY_NAME=""
    DEVICE_MODEL=""
    DEVICE_CODE=""
    DEVICE_SOC=""
    DEVICE_SERIAL=""
    [ -f "$env_file" ] && [ ! -L "$env_file" ] && [ -r "$env_file" ] || return 0

    while IFS= read -r raw || [ -n "$raw" ]; do
        line="${raw%"$CR"}"
        case "$line" in
            ''|'#'*) continue ;;
            *=*) ;;
            *) continue ;;
        esac
        key="${line%%=*}"
        val="${line#*=}"
        val="$(strip_matching_quotes "$val")"
        case "$key" in
            DEVICE_MANUFACTURER) DEVICE_MANUFACTURER="$(sanitize_ini_text "$val")" ;;
            DEVICE_PRETTY_NAME)  DEVICE_PRETTY_NAME="$(sanitize_ini_text "$val")" ;;
            DEVICE_MODEL)        DEVICE_MODEL="$(sanitize_ini_text "$val")" ;;
            DEVICE_SOC)          DEVICE_SOC="$(sanitize_ini_text "$val")" ;;
            DEVICE_CODE)         DEVICE_CODE="$(printf '%s' "$val" | tr -cd 'A-Za-z0-9_-')" ;;
            DEVICE_SERIAL)       DEVICE_SERIAL="$(printf '%s' "$val" | tr -cd 'A-Za-z0-9_-')" ;;
        esac
    done < "$env_file"
}

run_as_defaultuser() {
    if command -v setpriv >/dev/null 2>&1; then
        HOME=/home/defaultuser USER=defaultuser LOGNAME=defaultuser \
        setpriv --reuid=100000 --regid=100000 --init-groups -- "$@"
    elif [ -x /usr/sbin/capsh ]; then
        cmd="$1"
        shift
        HOME=/home/defaultuser USER=defaultuser LOGNAME=defaultuser \
        /usr/sbin/capsh --gid=100000 --groups=100000 --uid=100000 -- -c 'exec "$@"' sh "$cmd" "$@"
    elif [ -x /usr/sbin/runuser ]; then
        HOME=/home/defaultuser USER=defaultuser LOGNAME=defaultuser \
        /usr/sbin/runuser -u defaultuser -- "$@"
    else
        return 1
    fi
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --rpm-dir)
            shift
            [ "$#" -gt 0 ] || { printf 'Missing value for --rpm-dir\n' >&2; exit 2; }
            RPM_DIR="$1"
            ;;
        --rpm-dir=*)
            RPM_DIR="${1#*=}"
            ;;
        --locale)
            shift
            [ "$#" -gt 0 ] || { printf 'Missing value for --locale\n' >&2; exit 2; }
            TARGET_LOCALE="$1"
            ;;
        --locale=*)
            TARGET_LOCALE="${1#*=}"
            ;;
        --force-locale)
            FORCE_LOCALE=1
            ;;
        --force-rpms)
            FORCE_RPMS=1
            ;;
        --force-launcher)
            FORCE_LAUNCHER=1
            ;;
        --skip-rpms)
            SKIP_RPMS=1
            ;;
        --skip-repos)
            SKIP_REPOS=1
            ;;
        --restart-ui)
            RESTART_UI=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            printf 'Unknown option: %s\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

# Validate TARGET_LOCALE strictly against shell/path metacharacters
if [ -z "$TARGET_LOCALE" ] || [ "${#TARGET_LOCALE}" -gt 64 ]; then
    printf 'sfos-ecosystem-setup: ERROR: invalid locale length\n' >&2
    exit 2
fi
case "$TARGET_LOCALE" in
    *[!A-Za-z0-9_.@-]*|..*|*..*)
        printf 'sfos-ecosystem-setup: ERROR: invalid locale value: %s\n' "$TARGET_LOCALE" >&2
        exit 2
        ;;
esac

# Auto-detect trusted root-owned cached ecosystem RPM directory only (never /tmp or /run/sfos-bridge)
if [ -z "$RPM_DIR" ]; then
    for cand in \
        /rpm-cache/packages/ecosystem \
        /opt/sfos-rpms/ecosystem; do
        if [ -d "$cand" ] && [ ! -L "$cand" ]; then
            RPM_DIR="$cand"
            break
        fi
    done
fi

# ---------------------------------------------------------------------------
# 1. Install cached ecosystem RPMs cleanly via rpm (zero --nodeps, idempotent)
# ---------------------------------------------------------------------------
install_ecosystem_rpms() {
    if [ "$SKIP_RPMS" -eq 1 ]; then
        log "skipping RPM installation (--skip-rpms)"
        return 0
    fi

    if [ -z "$RPM_DIR" ] || [ ! -d "$RPM_DIR" ]; then
        log "no ecosystem RPM directory found; skipping RPM install (already baked or --rpm-dir omitted)"
        return 0
    fi

    if [ -L "$RPM_DIR" ]; then
        warn "refusing symlink RPM directory: $RPM_DIR"
        return 1
    fi
    case "$RPM_DIR" in
        /tmp/*|/tmp|/var/tmp/*|/var/tmp|/run/sfos-bridge/*|/run/sfos-bridge)
            warn "refusing untrusted world/bridge-writable RPM directory: $RPM_DIR"
            return 1
            ;;
    esac
    if command -v stat >/dev/null 2>&1; then
        dir_perm="$(stat -c '%a' "$RPM_DIR" 2>/dev/null || printf '755')"
        case "$dir_perm" in
            *[2367])
                warn "refusing world-writable RPM directory ($dir_perm): $RPM_DIR"
                return 1
                ;;
        esac
    fi

    has_rpm=0
    for f in "$RPM_DIR"/*.rpm; do
        if [ -f "$f" ] && [ ! -L "$f" ]; then
            has_rpm=1
            break
        fi
    done

    if [ "$has_rpm" -eq 0 ]; then
        log "no *.rpm files in $RPM_DIR; skipping RPM install"
        return 0
    fi

    if [ -f "$RPM_DIR/SHA256SUMS" ] && [ ! -L "$RPM_DIR/SHA256SUMS" ] && command -v sha256sum >/dev/null 2>&1; then
        log "verifying SHA256SUMS in $RPM_DIR"
        (cd "$RPM_DIR" && sha256sum -c SHA256SUMS >/dev/null) || {
            warn "SHA256SUMS check reported mismatch in $RPM_DIR"
            return 1
        }
    fi

    # Collect target RPM files in function-local positional args (zero temp files, zero word-splitting)
    set --
    for f in "$RPM_DIR"/*.rpm; do
        [ -f "$f" ] && [ ! -L "$f" ] || continue
        if [ "$FORCE_RPMS" -eq 1 ]; then
            set -- "$@" "$f"
            continue
        fi
        pkg_name="$(rpm -qp --qf '%{NAME}\n' "$f" 2>/dev/null || true)"
        [ -n "$pkg_name" ] || continue
        if ! rpm -q "$pkg_name" >/dev/null 2>&1; then
            set -- "$@" "$f"
        fi
    done

    if [ "$#" -gt 0 ]; then
        if [ "$FORCE_RPMS" -eq 1 ]; then
            log "force-installing $# cached ecosystem RPM(s) from $RPM_DIR"
            rpm -Uvh --replacepkgs -- "$@"
        else
            log "installing $# missing ecosystem RPM(s) from $RPM_DIR"
            rpm -Uvh -- "$@"
        fi
    else
        log "all cached ecosystem RPMs in $RPM_DIR are already installed"
    fi

    if [ -x /sbin/ldconfig ]; then
        /sbin/ldconfig || true
    fi
    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database /usr/share/applications >/dev/null 2>&1 || true
    fi

    # Ensure defaultuser belongs to Jolla account & system groups created by
    # jolla-settings-accounts-extensions-jolla (jolla.provider requires sailfish-system + account-jolla).
    if id defaultuser >/dev/null 2>&1; then
        for g in sailfish-system account-jolla privileged; do
            if getent group "$g" >/dev/null 2>&1; then
                usermod -a -G "$g" defaultuser >/dev/null 2>&1 || true
            fi
        done
    fi
}

# ---------------------------------------------------------------------------
# 1b. Enforce Sailfish OS privileged directory ownership (required by libaccounts-glib)
# ---------------------------------------------------------------------------
fix_privileged_dir() {
    priv_root="/home/defaultuser/.local/share/system/privileged"
    if ! id defaultuser >/dev/null 2>&1 || ! getent passwd privileged >/dev/null 2>&1 || ! getent group privileged >/dev/null 2>&1; then
        warn "defaultuser or privileged user/group missing; skipping privileged dir fix"
        return 0
    fi

    # Reject or remove symlinks at EVERY path level before touching anything as root
    for anc in \
        /home \
        /home/defaultuser \
        /home/defaultuser/.local \
        /home/defaultuser/.local/share \
        /home/defaultuser/.local/share/system \
        "$priv_root"; do
        if [ -L "$anc" ]; then
            warn "removing unexpected symlink at $anc"
            rm -f "$anc"
        fi
    done

    mkdir -p /home/defaultuser/.local/share/system "$priv_root"
    chown -h defaultuser:defaultuser \
        /home/defaultuser \
        /home/defaultuser/.local \
        /home/defaultuser/.local/share \
        /home/defaultuser/.local/share/system 2>/dev/null || true

    # Fix non-symlink children without traversing symlinks (find -P ! -type l + chown -h)
    find -P "$priv_root" -mindepth 1 ! -type l -exec chown -h defaultuser:privileged {} + 2>/dev/null || true

    if [ -d "$priv_root/Accounts" ] && [ ! -L "$priv_root/Accounts" ]; then
        chmod 0770 "$priv_root/Accounts" 2>/dev/null || true
        if [ -d "$priv_root/Accounts/libaccounts-glib" ] && [ ! -L "$priv_root/Accounts/libaccounts-glib" ]; then
            chmod 0770 "$priv_root/Accounts/libaccounts-glib" 2>/dev/null || true
            for dbf in "$priv_root/Accounts/libaccounts-glib"/accounts.db*; do
                [ -f "$dbf" ] && [ ! -L "$dbf" ] && chmod 0660 "$dbf" 2>/dev/null || true
            done
        fi
    fi

    chown -h privileged:privileged "$priv_root"
    chmod 0770 "$priv_root"
    log "enforced privileged directory ownership ($priv_root -> privileged:privileged 0770, children -> defaultuser:privileged)"
}

verify_base_ecosystem_assets() {
    for pkg in \
        all-translations-pack \
        sailfish-locale \
        sailfish-fonts \
        sailfish-content-tones-default \
        jolla-ambient-sound-theme \
        sound-theme-freedesktop; do
        if ! rpm -q "$pkg" >/dev/null 2>&1; then
            warn "base package not installed: $pkg"
        fi
    done

    if [ -f /usr/share/sounds/jolla-ringtones/stereo/jolla-ringtone.ogg ]; then
        tone_cnt="$(find /usr/share/sounds/jolla-ringtones/stereo -maxdepth 1 -name '*.ogg' 2>/dev/null | wc -l | tr -d ' ')"
        log "official jolla-ringtones verified ($tone_cnt OGG tones in /usr/share/sounds/jolla-ringtones/stereo)"
    else
        warn "official jolla-ringtones OGG files missing under /usr/share/sounds/jolla-ringtones/stereo"
    fi

    if [ -f /usr/share/fonts/wqy-zenhei/wqy-zenhei.ttc ]; then
        log "CJK/Emoji/Symbola font bundle verified (wqy-zenhei.ttc present)"
    else
        warn "wqy-zenhei.ttc missing under /usr/share/fonts/wqy-zenhei/"
    fi
}

# ---------------------------------------------------------------------------
# 2. Configure Simplified Chinese (zh_CN.utf8) locale cleanly
# ---------------------------------------------------------------------------
configure_locale() {
    if command -v locale >/dev/null 2>&1; then
        if ! locale -a 2>/dev/null | grep -qi "^${TARGET_LOCALE}$"; then
            warn "locale '$TARGET_LOCALE' not found in locale -a; falling back check"
        fi
    fi

    if [ "$FORCE_LOCALE" -eq 1 ] || [ ! -s /etc/locale.conf ]; then
        [ -L /etc/locale.conf ] && rm -f /etc/locale.conf
        tmp_loc="$(mktemp /etc/.locale.conf.XXXXXX)"
        printf 'LANG=%s\n' "$TARGET_LOCALE" > "$tmp_loc"
        chmod 0644 "$tmp_loc"
        mv -f "$tmp_loc" /etc/locale.conf
        log "wrote /etc/locale.conf (LANG=$TARGET_LOCALE)"
    else
        log "preserving existing /etc/locale.conf ($(tr '\n' ' ' < /etc/locale.conf))"
    fi

    for p in /home/.system /home/.system/var /home/.system/var/lib /home/.system/var/lib/environment "$USER_LOCALE_DIR"; do
        [ -L "$p" ] && rm -f "$p"
    done
    mkdir -p "$USER_LOCALE_DIR"
    chmod 0755 /home/.system /home/.system/var /home/.system/var/lib \
        /home/.system/var/lib/environment "$USER_LOCALE_DIR" 2>/dev/null || true

    if [ "$FORCE_LOCALE" -eq 1 ] || [ ! -s "$USER_LOCALE_FILE" ]; then
        [ -L "$USER_LOCALE_FILE" ] && rm -f "$USER_LOCALE_FILE"
        tmp_uloc="$(mktemp "$USER_LOCALE_DIR/.locale.conf.XXXXXX")"
        printf 'LANG=%s\n' "$TARGET_LOCALE" > "$tmp_uloc"
        chown -h 0:0 "$tmp_uloc" 2>/dev/null || true
        chmod 0644 "$tmp_uloc"
        mv -f "$tmp_uloc" "$USER_LOCALE_FILE"
        log "wrote $USER_LOCALE_FILE (LANG=$TARGET_LOCALE)"
    else
        log "preserving existing $USER_LOCALE_FILE ($(tr '\n' ' ' < "$USER_LOCALE_FILE"))"
    fi
}

# ---------------------------------------------------------------------------
# 3. Configure fontconfig fallback for CJK / Indic / Arabic / Thai / Emoji / Symbola
# ---------------------------------------------------------------------------
configure_fontconfig() {
    mkdir -p /etc/fonts/conf.d
    [ -L "$FONT_CONF" ] && rm -f "$FONT_CONF"
    tmp_fc="$(mktemp /etc/fonts/conf.d/.52-sfos-font.XXXXXX)"
    cat > "$tmp_fc" <<'EOF'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "fonts.dtd">
<fontconfig>
  <!-- Disable embedded bitmap strikes (e.g. wqy-zenhei) for crisp antialiased CJK scaling -->
  <match target="font">
    <edit name="embeddedbitmap" mode="assign">
      <bool>false</bool>
    </edit>
  </match>

  <!-- Complete multi-script + CJK + Symbola + Emoji fallback for Sailfish Silica UI fonts -->
  <alias>
    <family>Sail Sans Pro Light</family>
    <accept>
      <family>WenQuanYi Zen Hei</family>
      <family>DejaVu Sans</family>
      <family>FontAwesome</family>
      <family>Lohit Devanagari</family>
      <family>Lohit Bengali</family>
      <family>Lohit Punjabi</family>
      <family>Lohit Gujarati</family>
      <family>Lohit Tamil</family>
      <family>Lohit Telugu</family>
      <family>Lohit Kannada</family>
      <family>Lohit Malayalam</family>
      <family>Amiri</family>
      <family>Umpush</family>
      <family>Symbola</family>
      <family>Noto Emoji</family>
      <family>Noto Color Emoji</family>
    </accept>
    <default><family>sans-serif</family></default>
  </alias>

  <alias>
    <family>Sail Sans Pro ExtraLight</family>
    <accept>
      <family>WenQuanYi Zen Hei</family>
      <family>DejaVu Sans</family>
      <family>FontAwesome</family>
      <family>Lohit Devanagari</family>
      <family>Lohit Bengali</family>
      <family>Lohit Punjabi</family>
      <family>Lohit Gujarati</family>
      <family>Lohit Tamil</family>
      <family>Lohit Telugu</family>
      <family>Lohit Kannada</family>
      <family>Lohit Malayalam</family>
      <family>Amiri</family>
      <family>Umpush</family>
      <family>Symbola</family>
      <family>Noto Emoji</family>
      <family>Noto Color Emoji</family>
    </accept>
    <default><family>sans-serif</family></default>
  </alias>

  <alias>
    <family>Sail Sans Pro</family>
    <prefer>
      <family>Sail Sans Pro Light</family>
      <family>Sail Sans Pro ExtraLight</family>
      <family>WenQuanYi Zen Hei</family>
      <family>DejaVu Sans</family>
      <family>Symbola</family>
      <family>Noto Emoji</family>
      <family>Noto Color Emoji</family>
    </prefer>
  </alias>

  <alias>
    <family>Source Sans Pro</family>
    <accept>
      <family>WenQuanYi Zen Hei</family>
      <family>DejaVu Sans</family>
      <family>Amiri</family>
      <family>Umpush</family>
      <family>Symbola</family>
      <family>Noto Color Emoji</family>
      <family>Noto Emoji</family>
    </accept>
  </alias>

  <alias>
    <family>sans-serif</family>
    <prefer>
      <family>Sail Sans Pro Light</family>
      <family>Liberation Sans</family>
      <family>WenQuanYi Zen Hei</family>
      <family>DejaVu Sans</family>
      <family>Lohit Devanagari</family>
      <family>Lohit Bengali</family>
      <family>Lohit Punjabi</family>
      <family>Lohit Gujarati</family>
      <family>Lohit Tamil</family>
      <family>Lohit Telugu</family>
      <family>Lohit Kannada</family>
      <family>Lohit Malayalam</family>
      <family>Amiri</family>
      <family>Umpush</family>
      <family>Symbola</family>
      <family>Noto Emoji</family>
      <family>Noto Color Emoji</family>
    </prefer>
  </alias>

  <match target="pattern">
    <test name="family"><string>monospace</string></test>
    <edit name="family" mode="prepend" binding="same">
      <string>DejaVu Sans Mono</string>
    </edit>
  </match>

  <alias>
    <family>DejaVu Sans Mono</family>
    <accept>
      <family>WenQuanYi Zen Hei Mono</family>
      <family>WenQuanYi Zen Hei</family>
      <family>Symbola</family>
      <family>Noto Emoji</family>
    </accept>
  </alias>

  <alias>
    <family>emoji</family>
    <prefer>
      <family>Noto Emoji</family>
      <family>Symbola</family>
      <family>Noto Color Emoji</family>
    </prefer>
  </alias>
</fontconfig>
EOF
    chmod 0644 "$tmp_fc"
    mv -f "$tmp_fc" "$FONT_CONF"

    if command -v fc-cache >/dev/null 2>&1; then
        fc-cache -f >/dev/null 2>&1 || true
    fi
    log "configured fontconfig CJK/Emoji/Symbola fallback ($FONT_CONF)"
}

# ---------------------------------------------------------------------------
# 4. Dual-layer SSU Jolla Store aarch64 compatibility mapping
# ---------------------------------------------------------------------------
read_ini_section_val() {
    ini_file="$1"
    ini_sec="$2"
    ini_key="$3"
    [ -r "$ini_file" ] || return 0
    awk -v s="[$ini_sec]" -v k="$ini_key" '
        /^\[/ { in_sec = ($0 == s); next }
        in_sec && index($0, k "=") == 1 {
            sub(/^[^=]*=/, "")
            sub(/\r$/, "")
            print
            exit
        }
    ' "$ini_file" 2>/dev/null || true
}

read_existing_ini_val() {
    ini_file="$1"
    ini_key="$2"
    [ -r "$ini_file" ] || return 0
    awk -v k="$ini_key" '
        index($0, k "=") == 1 {
            sub(/^[^=]*=/, "")
            sub(/\r$/, "")
            print
            exit
        }
    ' "$ini_file" 2>/dev/null || true
}

configure_ssu_dual_mapping() {
    mfg=""
    pretty=""
    model=""
    code=""
    soc=""
    serial=""

    # Source 1: live Android host bridge device_info.env (parsed strictly line-by-line, never sourced)
    if [ -f "$DEV_INFO_FILE" ] && [ ! -L "$DEV_INFO_FILE" ] && [ -r "$DEV_INFO_FILE" ]; then
        parse_device_info_env "$DEV_INFO_FILE"
        mfg="${DEVICE_MANUFACTURER:-}"
        pretty="${DEVICE_PRETTY_NAME:-}"
        model="${DEVICE_MODEL:-}"
        code="${DEVICE_CODE:-}"
        soc="${DEVICE_SOC:-}"
        serial="${DEVICE_SERIAL:-}"
    fi

    # Source 2: preserve existing /etc/hw-release & board-mappings if device_info.env absent
    if [ -z "$code" ] && [ -r /etc/hw-release ]; then
        code="$(awk -F= '/^MER_HA_DEVICE=/ { print $2; exit }' /etc/hw-release 2>/dev/null | tr -cd 'A-Za-z0-9_-')"
    fi
    if [ -z "$pretty" ] && [ -r /etc/hw-release ]; then
        pretty="$(sanitize_ini_text "$(awk -F= '/^NAME=/ { sub(/^NAME=/, ""); gsub(/^["'\'']|["'\'']$|\r/, ""); print; exit }' /etc/hw-release 2>/dev/null || true)")"
    fi
    if [ -z "$mfg" ] && [ -n "$code" ]; then
        mfg="$(sanitize_ini_text "$(read_ini_section_val "$BOARD_INI" "$code" "deviceManufacturer")")"
    fi
    if [ -z "$mfg" ]; then
        mfg="$(sanitize_ini_text "$(read_existing_ini_val "$BOARD_INI" "deviceManufacturer")")"
    fi
    if [ -z "$pretty" ] && [ -n "$code" ]; then
        pretty="$(sanitize_ini_text "$(read_ini_section_val "$BOARD_INI" "$code" "prettyModel")")"
    fi
    if [ -z "$pretty" ]; then
        pretty="$(sanitize_ini_text "$(read_existing_ini_val "$BOARD_INI" "prettyModel")")"
    fi
    if [ -z "$model" ] && [ -n "$code" ]; then
        existing_desig="$(sanitize_ini_text "$(read_ini_section_val "$BOARD_INI" "$code" "deviceDesignation")")"
        if [ -n "$existing_desig" ] && [ "$existing_desig" != "$STORE_COMPAT_MODEL" ]; then
            model="$existing_desig"
        fi
    fi
    if [ -z "$model" ]; then
        existing_desig="$(sanitize_ini_text "$(read_existing_ini_val "$BOARD_INI" "deviceDesignation")")"
        if [ -n "$existing_desig" ] && [ "$existing_desig" != "$STORE_COMPAT_MODEL" ]; then
            model="$existing_desig"
        fi
    fi

    # Source 3: clean defaults for offline rootfs image build
    [ -n "$mfg" ] || mfg="Android"
    [ -n "$pretty" ] || pretty="${model:-Sailfish Droidspaces}"
    [ -n "$model" ] || model="$pretty"
    [ -n "$code" ] || code="droidspaces"
    [ -n "$soc" ] || soc="arm64"

    vendor_low="$(printf '%s' "$mfg" | tr 'A-Z' 'a-z' | tr -cd 'a-z0-9_-')"
    [ -n "$vendor_low" ] || vendor_low="android"

    if [ ! -s /etc/hw-release ] || { [ -f "$DEV_INFO_FILE" ] && [ ! -L "$DEV_INFO_FILE" ] && [ -r "$DEV_INFO_FILE" ]; }; then
        [ -L /etc/hw-release ] && rm -f /etc/hw-release
        tmp_hw="$(mktemp /etc/.hw-release.XXXXXX)"
        {
            printf 'NAME="%s"\n' "$pretty"
            printf 'ID=%s\n' "$code"
            printf 'MER_HA_DEVICE=%s\n' "$code"
            printf 'MER_HA_VENDOR=%s\n' "$vendor_low"
            printf 'VERSION="Droidspaces 5.2 (%s)"\n' "$soc"
            printf 'VERSION_ID=%s\n' "$SAILFISH_RELEASE"
            printf 'PRETTY_NAME="%s (%s)"\n' "$pretty" "$model"
        } > "$tmp_hw"
        chmod 0644 "$tmp_hw"
        mv -f "$tmp_hw" /etc/hw-release
    fi

    mkdir -p /usr/share/ssu/board-mappings.d
    [ -L "$BOARD_INI" ] && rm -f "$BOARD_INI"
    tmp_ini="$(mktemp /usr/share/ssu/board-mappings.d/.90-droidspaces.ini.XXXXXX)"
    {
        printf '# Dual-layer SSU board mapping (Droidspaces + Jolla Store aarch64 compat)\n'
        printf '# Do NOT add [file.exists] for %s here: libssu evaluates [file.exists] before\n' "$code"
        printf '# [hwrelease.device], which would bypass the %s Store catalog mapping.\n\n' "$STORE_COMPAT_MODEL"
        printf '[hwrelease.device]\n'
        printf '%s=%s\n\n' "$STORE_COMPAT_MODEL" "$code"
        printf '[arch.equals]\n'
        printf '%s=aarch64\n\n' "$STORE_COMPAT_MODEL"
        printf '[variants]\n'
        printf '%s=%s\n' "$STORE_COMPAT_MODEL" "$STORE_COMPAT_MODEL"
        if [ "$code" != "$STORE_COMPAT_MODEL" ]; then
            printf '%s=%s\n' "$code" "$code"
        fi
        printf '\n[%s]\n' "$STORE_COMPAT_MODEL"
        printf 'arch=aarch64\n'
        printf 'family=droidspaces\n'
        printf 'deviceManufacturer=%s\n' "$mfg"
        printf 'prettyModel=%s\n' "$pretty"
        printf 'deviceDesignation=%s\n' "$STORE_COMPAT_MODEL"
        printf 'img-arch=aarch64\n'
        printf 'img-type=fs\n\n'
        printf '[var-%s]\n' "$STORE_COMPAT_MODEL"
        printf 'vendor=%s\n' "$mfg"
        printf 'maintainer=droidspaces\n'
        if [ "$code" != "$STORE_COMPAT_MODEL" ]; then
            printf '\n[%s]\n' "$code"
            printf 'arch=aarch64\n'
            printf 'family=droidspaces\n'
            printf 'deviceManufacturer=%s\n' "$mfg"
            printf 'prettyModel=%s\n' "$pretty"
            printf 'deviceDesignation=%s\n' "$model"
            printf 'img-arch=aarch64\n'
            printf 'img-type=fs\n'
        fi
    } > "$tmp_ini"
    chmod 0644 "$tmp_ini"
    mv -f "$tmp_ini" "$BOARD_INI"

    if [ -n "$serial" ]; then
        mkdir -p /run/config /config/serial
        tmp_s1="$(mktemp /run/config/.serial.XXXXXX)"
        printf '%s\n' "$serial" > "$tmp_s1" && chmod 0644 "$tmp_s1" && mv -f "$tmp_s1" /run/config/serial || rm -f "$tmp_s1"
        tmp_s2="$(mktemp /config/serial/.serial.XXXXXX)"
        printf '%s\n' "$serial" > "$tmp_s2" && chmod 0644 "$tmp_s2" && mv -f "$tmp_s2" /config/serial/serial.txt || rm -f "$tmp_s2"
    fi

    rm -f /var/cache/ssu/board-mappings.ini 2>/dev/null || true

    log "applied dual-layer SSU mapping: hw=$code ($mfg / $pretty / $model) -> store=$STORE_COMPAT_MODEL"
}

# ---------------------------------------------------------------------------
# 5. Configure SSU release/domain/brand/mode & register Chum + SailfishClub repos
# ---------------------------------------------------------------------------
ensure_ssu_repo() {
    repo_name="$1"
    repo_url="$2"
    cur_url=""
    if [ -r /etc/ssu/ssu.ini ]; then
        cur_url="$(read_ini_section_val /etc/ssu/ssu.ini "repository-urls" "$repo_name")"
    fi
    if [ -n "$cur_url" ] && [ "$cur_url" != "$repo_url" ]; then
        ssu rr "$repo_name" >/dev/null 2>&1 || true
    fi
    ssu ar "$repo_name" "$repo_url" >/dev/null 2>&1 || true
    ssu er "$repo_name" >/dev/null 2>&1 || true
}

configure_ssu_repos() {
    if [ "$SKIP_REPOS" -eq 1 ]; then
        log "skipping SSU repo registration (--skip-repos)"
        return 0
    fi

    if ! command -v ssu >/dev/null 2>&1; then
        warn "ssu CLI not found; skipping repository registration"
        return 0
    fi

    ssu mode ReleaseMode >/dev/null 2>&1 || ssu mode 4 >/dev/null 2>&1 || true
    ssu release "$SAILFISH_RELEASE" >/dev/null 2>&1 || true
    ssu domain sales >/dev/null 2>&1 || true
    ssu brand Jolla >/dev/null 2>&1 || true

    ensure_ssu_repo "$CHUM_REPO_NAME" "$CHUM_REPO_URL"
    ensure_ssu_repo "$CLUB_REPO_NAME" "$CLUB_REPO_URL"

    ssu ur >/dev/null 2>&1 || true
    log "registered SSU repos: $CHUM_REPO_NAME ($CHUM_REPO_URL) + $CLUB_REPO_NAME ($CLUB_REPO_URL)"
}

# ---------------------------------------------------------------------------
# 6. Seed default Sailfish OS launcher grid order (preserves user customization)
# ---------------------------------------------------------------------------
configure_launcher_order() {
    if [ "$FORCE_LAUNCHER" -eq 0 ] && [ -s "$LAUNCHER_MENU" ] && [ ! -L "$LAUNCHER_MENU" ]; then
        log "preserving existing launcher grid order ($LAUNCHER_MENU)"
        return 0
    fi

    for anc in /home /home/defaultuser /home/defaultuser/.config /home/defaultuser/.config/lipstick "$LAUNCHER_MENU"; do
        [ -L "$anc" ] && rm -f "$anc"
    done

    if run_as_defaultuser /bin/sh -c '
        mkdir -p "$HOME/.config/lipstick"
        tmpm="$(mktemp "$HOME/.config/lipstick/.applications.menu.XXXXXX")"
        cat > "$tmpm" << "EOF"
<?xml version="1.0" encoding="UTF-8"?>
<Menu>
    <Name>Applications</Name>
    <Filename>voicecall-ui.desktop</Filename>
    <Filename>jolla-messages.desktop</Filename>
    <Filename>sailfish-browser.desktop</Filename>
    <Filename>jolla-camera.desktop</Filename>
    <Filename>jolla-contacts.desktop</Filename>
    <Filename>store-client.desktop</Filename>
    <Filename>jolla-gallery.desktop</Filename>
    <Filename>jolla-settings.desktop</Filename>
    <Filename>sailfish-tutorial.desktop</Filename>
    <Filename>jolla-calendar.desktop</Filename>
    <Filename>jolla-email.desktop</Filename>
    <Filename>jolla-mediaplayer.desktop</Filename>
    <Filename>sailfish-office.desktop</Filename>
    <Filename>jolla-notes.desktop</Filename>
    <Filename>sailfish-maps.desktop</Filename>
    <Filename>jolla-clock.desktop</Filename>
    <Filename>jolla-calculator.desktop</Filename>
    <Filename>sailfish-weather.desktop</Filename>
    <Filename>fingerterm.desktop</Filename>
    <Filename>sailfishos-chum-gui.desktop</Filename>
    <Filename>harbour-storeman.desktop</Filename>
    <Filename>harbour-sailfishclub-repo.desktop</Filename>
</Menu>
EOF
        chmod 0644 "$tmpm"
        mv -f "$tmpm" "$HOME/.config/lipstick/applications.menu"
    '; then
        log "seeded default Sailfish launcher grid order ($LAUNCHER_MENU)"
    else
        warn "could not drop privileges to defaultuser for launcher grid seeding"
    fi
}

# ---------------------------------------------------------------------------
# 7. Refresh Sailjail Allowlist for all installed apps (incl. newly installed stores)
# ---------------------------------------------------------------------------
refresh_sailjail_allowlist() {
    mkdir -p /etc/sailjail/config
    [ -L "$SAILJAIL_CONF" ] && rm -f "$SAILJAIL_CONF"
    tmp_sj="$(mktemp /etc/sailjail/config/.90-droidspaces.XXXXXX)"
    {
        printf '[Default Profile]\n'
        printf 'Enabled=false\n\n'
        printf '[Allowlist]\n'
        for f in /usr/share/applications/*.desktop /etc/sailjail/applications/*.desktop; do
            [ -f "$f" ] || continue
            bn="$(basename "$f" .desktop)"
            case "$bn" in
                *.*) ;;
                *) printf '%s=always\n' "$bn" ;;
            esac
        done | sort -u
    } > "$tmp_sj"
    chmod 0644 "$tmp_sj"
    mv -f "$tmp_sj" "$SAILJAIL_CONF"
    cnt="$(grep -c '=always$' "$SAILJAIL_CONF" 2>/dev/null || printf '0')"
    log "refreshed $SAILJAIL_CONF ($cnt allowlisted apps)"
}

# ---------------------------------------------------------------------------
# 8. Optional live service refresh (--restart-ui)
# ---------------------------------------------------------------------------
restart_live_services() {
    if [ "$RESTART_UI" -ne 1 ]; then
        return 0
    fi

    if [ ! -d /run/systemd/system ]; then
        log "systemd not running (chroot mode); skipping --restart-ui"
        return 0
    fi

    pkill -x ssud >/dev/null 2>&1 || true
    systemctl try-restart sailjaild.service >/dev/null 2>&1 || true

    if systemctl is-active --quiet user@100000.service 2>/dev/null; then
        log "restarting user@100000.service to apply locale, fontconfig & newly installed apps"
        systemctl restart user@100000.service || true
    fi
}

# ---------------------------------------------------------------------------
# Run all phases & print concise verification summary
# ---------------------------------------------------------------------------
install_ecosystem_rpms
fix_privileged_dir
verify_base_ecosystem_assets
configure_locale
configure_fontconfig
configure_ssu_dual_mapping
configure_ssu_repos
configure_launcher_order
refresh_sailjail_allowlist
restart_live_services

log "=== Summary ==="
if command -v ssu >/dev/null 2>&1; then
    ssu status 2>/dev/null | sed 's/^/  [ssu] /' || true
fi
if command -v ssu-sysinfo >/dev/null 2>&1; then
    printf '  [ssu-sysinfo] model=%s mfg=%s pretty=%s desig=%s\n' \
        "$(ssu-sysinfo -m 2>/dev/null || printf '?')" \
        "$(ssu-sysinfo -M 2>/dev/null || printf '?')" \
        "$(ssu-sysinfo -p 2>/dev/null || printf '?')" \
        "$(ssu-sysinfo -d 2>/dev/null || printf '?')"
fi
if command -v python3 >/dev/null 2>&1; then
    python3 -c 'import dbus, gi, cairo, xdg, sqlite3; from gi.repository import GLib, Gio; print("  [python3] OK:", GLib.MAJOR_VERSION, "dbus/gi/cairo/xdg/sqlite3")' 2>&1 || true
fi
log "DONE"
