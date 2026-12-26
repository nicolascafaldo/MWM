#!/usr/bin/env bash
set -euo pipefail

# Privileged-context PATH hygiene (F10): when run under sudo/root, drop any
# caller-supplied PATH (which may name a user-writable directory first) and
# use only system directories for every helper resolved below. Non-root
# runs keep the caller's PATH (their own build tools may legitimately live
# there; sudo's secure_path governs the sudo subprocesses themselves).
if [ -x /usr/bin/id ] && [ "$(/usr/bin/id -u)" -eq 0 ]; then
  PATH="/usr/sbin:/usr/bin:/sbin:/bin"
  export PATH
fi

# ModernWM Wayland Desktop Environment Installer
# Supported distribution: Fedora 44 - 45 (dnf / dnf5)
# Minimum Linux kernel: 7.1.0 (validated on Fedora 45 kernel 7.3.11 / 7.4-ready)

TARGET_USER="${SUDO_USER:-$USER}"
TARGET_HOME="$HOME"
if [ "$(id -u)" -eq 0 ] && [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != "root" ]; then
  TARGET_HOME="$(getent passwd "$SUDO_USER" 2>/dev/null | cut -d: -f6 || printf '%s' "$HOME")"
fi
MODERNWM_CONFIG_DIR="${XDG_CONFIG_HOME:-$TARGET_HOME/.config}/modernwm"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DEPS_ONLY=0
CLEAN_ONLY=0
PURGE_CONFIG=0
SKIP_DEPS=0
ENABLE_PAM=0

while [ $# -gt 0 ]; do
  case "$1" in
    --deps-only)
      DEPS_ONLY=1
      shift
      ;;
    --clean-only|--uninstall)
      CLEAN_ONLY=1
      shift
      ;;
    --purge-config)
      PURGE_CONFIG=1
      shift
      ;;
    --enable-pam)
      ENABLE_PAM=1
      shift
      ;;
    --rebuild|--skip-deps)
      SKIP_DEPS=1
      shift
      ;;
    -h|--help)
      cat <<'EOF'
Usage: bash ./packaging/install.sh [OPTIONS]

Cleans any previous ModernWM installations and stale build outputs,
installs minimal native Fedora OS/build dependencies, compiles a fresh native C23 build
(modernwm-compositor, modernwm-launcher, mmenu, mlock, mnotify, mshot, mclip, msandbox, waykeyd, waykey, pam_waykey.so, mwm-config-cli),
and installs ModernWM v0.1.0.
(User config in ~/.config/modernwm is preserved unless --purge-config is passed.)

Options:
  --rebuild        Clean previous ModernWM installs & build outputs, then compile/install without re-running dnf
  --deps-only      Install minimal native Fedora OS dependencies only
  --clean-only     Remove previous ModernWM system installs and repo build files, then exit
  --purge-config   Also remove ~/.config/modernwm (only when resetting config)
  --enable-pam     Opt in: append optional pam_waykey.so lines to /etc/pam.d/{gdm-password,sddm,login,greetd,passwd}
                   (default: PAM stacks are NOT modified; prefer an authselect custom profile on Fedora)
  -h, --help       Show this help message
EOF
      exit 0
      ;;
    *)
      printf 'install.sh: unknown option: %s (see --help)\n' "$1" >&2
      exit 2
      ;;
  esac
done

info()  { printf '[modernwm] %s\n' "$*"; }
warn()  { printf '[modernwm:warn] %s\n' "$*" >&2; }
die()   { printf '[modernwm:error] %s\n' "$*" >&2; exit 1; }

# Guard for rm -rf targets derived from the environment (F10): refuse the
# empty string and the filesystem root before any recursive removal.
require_safe_rm_target() {
  case "${1:-}" in
    ''|/) die "Refusing recursive removal on empty/root path for $2." ;;
  esac
}

as_root() {
  if [ "$(id -u)" -eq 0 ]; then
    "$@"
  elif [ -x /usr/bin/sudo ]; then
    /usr/bin/sudo "$@"
  elif command -v sudo >/dev/null 2>&1; then
    sudo "$@"
  else
    die "Root privileges required for '$*' (run as root or install sudo)."
  fi
}

refresh_system_caches() {
  local dir
  if command -v update-desktop-database >/dev/null 2>&1; then
    for dir in /usr/share/applications /usr/local/share/applications; do
      if [ -d "$dir" ]; then
        as_root update-desktop-database -q "$dir" >/dev/null 2>&1 || true
      fi
    done
    if [ -d "$TARGET_HOME/.local/share/applications" ]; then
      update-desktop-database -q "$TARGET_HOME/.local/share/applications" >/dev/null 2>&1 || true
    fi
  fi
  if command -v fc-cache >/dev/null 2>&1; then
    as_root fc-cache -f >/dev/null 2>&1 || true
  fi
  hash -r 2>/dev/null || true
}

check_kernel() {
  local raw ver_major ver_minor
  raw="$(uname -r)"
  ver_major="$(printf '%s' "$raw" | cut -d. -f1)"
  ver_minor="$(printf '%s' "$raw" | cut -d. -f2 | sed 's/[^0-9].*//')"
  if [ "${ver_major:-0}" -lt 7 ] || { [ "${ver_major:-0}" -eq 7 ] && [ "${ver_minor:-0}" -lt 1 ]; }; then
    warn "Detected Linux kernel $raw; ModernWM targets >= 7.1.0 (validated on Fedora 45 kernel 7.3.11 / 7.4)."
  else
    info "Kernel check passed: $raw (>= 7.1.0)"
  fi
}

# Print the unquoted value of key $1 from /etc/os-release WITHOUT sourcing
# the file as shell code (F10): os-release is data controlled by the base
# system image, and executing it would run any $(...) payloads it contained
# in this privileged script. Callers validate the charset before use.
os_release_value() {
  local key="$1" val=""
  val="$(sed -n "s/^${key}=//p" /etc/os-release 2>/dev/null | head -n 1)"
  case "$val" in
    \"*\") val="${val:1:${#val}-2}" ;;
    \'*\') val="${val:1:${#val}-2}" ;;
  esac
  printf '%s' "$val"
}

detect_distro() {
  DISTRO="unknown"
  if [ ! -r /etc/os-release ]; then
    if [ "$CLEAN_ONLY" -eq 1 ] || [ "$SKIP_DEPS" -eq 1 ]; then
      return 0
    fi
    die "Cannot read /etc/os-release to detect distribution."
  fi

  local os_id os_id_like os_ver
  os_id="$(os_release_value ID)"
  os_id_like="$(os_release_value ID_LIKE)"
  os_ver="$(os_release_value VERSION_ID)"
  # Strict validation before these values touch messages, paths or tests:
  # anything outside the os-release token charset is discarded, never used.
  [[ "$os_id" =~ ^[A-Za-z0-9._-]+$ ]] || os_id=""
  [[ -z "$os_id_like" || "$os_id_like" =~ ^[A-Za-z0-9._-]+( [A-Za-z0-9._-]+)*$ ]] || os_id_like=""
  [[ "$os_ver" =~ ^[A-Za-z0-9._-]+$ ]] || os_ver=""

  case "$os_id" in
    fedora)
      local fver="${os_ver%%.*}"
      if [ "$fver" != "44" ] && [ "$fver" != "45" ]; then
        warn "Fedora ${os_ver:-unknown} detected; validated target is Fedora 44 - 45."
      else
        info "Detected Fedora ${os_ver} (supported)"
      fi
      DISTRO="fedora"
      ;;
    *)
      if printf '%s' "$os_id_like" | grep -qiE 'fedora'; then
        info "Detected Fedora-compatible distribution (${os_id:-unknown})"
        DISTRO="fedora"
      elif [ "$CLEAN_ONLY" -eq 1 ] || [ "$SKIP_DEPS" -eq 1 ]; then
        DISTRO="unknown"
      else
        die "Unsupported distribution '${os_id:-unknown}'. ModernWM targets Fedora 44 - 45."
      fi
      ;;
  esac
}

clean_previous_install() {
  # Env-derived roots used by rm -rf below must never be empty or "/" (F10).
  require_safe_rm_target "${REPO_ROOT:-}" "repo root"
  require_safe_rm_target "${TARGET_HOME:-}" "target home"
  info "Cleaning previous ModernWM installations..."

  # Scoped process cleanup: only terminate ecosystem daemons whose executable
  # lives under a ModernWM install prefix. Blind pkill -x by name would kill
  # an unrelated user's same-named daemon (audit FS-07). Cross-install PID
  # tracking requires compositor cooperation (out of shell scope here), so we
  # approximate by checking /proc/<pid>/exe against known prefixes.
  if command -v pgrep >/dev/null 2>&1 && command -v readlink >/dev/null 2>&1; then
    local proc_name pid exe kill_pids=""
    for proc_name in mwm-config-cli mmenu mlock mnotify mclip mshot waykeyd modernwm-launcher; do
      for pid in $(pgrep -x "$proc_name" 2>/dev/null || true); do
        exe="$(readlink "/proc/$pid/exe" 2>/dev/null || true)"
        case "$exe" in
          /usr/bin/*|/usr/local/bin/*|"${PREFIX:-/nonexistent}"/bin/*|"$TARGET_HOME"/.local/bin/*)
            kill_pids="$kill_pids $pid" ;;
          *)
            warn "Not killing unrelated $proc_name (pid $pid, exe ${exe:-unknown}): not a ModernWM-installed binary." ;;
        esac
      done
    done
    [ -n "$kill_pids" ] && kill $kill_pids >/dev/null 2>&1 || true
  elif command -v pkill >/dev/null 2>&1; then
    warn "pgrep unavailable; skipping scoped process cleanup (would blindly pkill by name otherwise)."
  fi

  if command -v systemctl >/dev/null 2>&1; then
    systemctl --user stop modernwm-session.target >/dev/null 2>&1 || true
    systemctl --user disable modernwm-session.target >/dev/null 2>&1 || true
  fi

  local known_pkgs=(
    modernwm
    modernwm-main
    modernwm-launcher
    mwm-bar
    mwm-menu
    mwm-config-cli
  )

  if [ "${DISTRO:-}" = "fedora" ] && command -v rpm >/dev/null 2>&1; then
    local rpm_pkgs=() pkg
    for pkg in "${known_pkgs[@]}"; do
      if rpm -q "$pkg" >/dev/null 2>&1; then
        rpm_pkgs+=("$pkg")
      fi
    done
    if [ "${#rpm_pkgs[@]}" -gt 0 ]; then
      info "Removing previously installed RPM packages: ${rpm_pkgs[*]}"
      as_root dnf remove -y "${rpm_pkgs[@]}" || true
    fi
  fi

  # PREFIX validation (F10): guard the clean paths against empty, root, or
  # parent-traversal values before PREFIX is used in rm targets.
  if [ -n "${PREFIX:-}" ] && [ "${PREFIX}" != "/usr" ] && [ "${PREFIX}" != "/usr/local" ]; then
    case "$PREFIX" in
      /*) ;;
      *) die "Refusing non-absolute PREFIX '$PREFIX' for cleanup paths." ;;
    esac
    case "$PREFIX" in
      /|*/../*|*/..) die "Refusing unsafe PREFIX '$PREFIX' for cleanup paths." ;;
    esac
  fi

  local bin_names=(
    modernwm
    modernwm-compositor
    modernwm-session
    modernwm-launcher
    mmenu
    mlock
    mnotify
    mshot
    mclip
    msandbox
    waykeyd
    waykey
    mwm-config-cli
  )
  local app_desktops=(
    modernwm.desktop
    mwm-config-cli.desktop
    mlock.desktop
  )

  # Manifest-driven removal: only remove files ModernWM actually installed,
  # never operator-managed files or unrelated user data (audit FS-07).
  local sys_paths=() manifest m prefix
  for prefix in /usr /usr/local "${PREFIX:-/nonexistent}" "${TARGET_HOME}/.local"; do
    case "$prefix" in
      /*) manifest="$prefix/share/modernwm/install-manifest" ;;
      *) continue ;;
    esac
    [ -f "$manifest" ] || continue
    while IFS= read -r m; do
      [ -n "$m" ] || continue
      case "$m" in
        /*) sys_paths+=("$m") ;;
      esac
    done < "$manifest"
  done
  if [ "${#sys_paths[@]}" -gt 0 ]; then
    info "Removing ModernWM-installed files (manifest-driven)..."
    as_root rm -rf -- "${sys_paths[@]}"
  fi
  # Remove the manifest files themselves (and empty ModernWM share dirs).
  for prefix in /usr /usr/local "${PREFIX:-/nonexistent}" "${TARGET_HOME}/.local"; do
    manifest="$prefix/share/modernwm/install-manifest"
    if [ -e "$manifest" ] || [ -L "$manifest" ]; then
      as_root rm -f -- "$manifest"
      as_root rmdir "$prefix/share/modernwm" 2>/dev/null || true
    fi
  done

  local user_paths=()
  for name in "${bin_names[@]}"; do
    p="$TARGET_HOME/.local/bin/$name"
    if [ -e "$p" ] || [ -L "$p" ]; then
      user_paths+=("$p")
    fi
  done
  for name in "${app_desktops[@]}"; do
    p="$TARGET_HOME/.local/share/applications/$name"
    if [ -e "$p" ] || [ -L "$p" ]; then
      user_paths+=("$p")
    fi
  done
  for p in \
    "$TARGET_HOME/.local/share/wayland-sessions/modernwm.desktop" \
    "$TARGET_HOME/.local/share/xdg-desktop-portal/modernwm-portals.conf" \
    "$TARGET_HOME/.config/systemd/user/modernwm-session.target" \
    "$TARGET_HOME/.local/share/fonts/modernwm" \
    "$TARGET_HOME/.config/fontconfig/conf.d/99-modernwm-fonts.conf" \
    "$TARGET_HOME/.local/share/modernwm"; do
    if [ -e "$p" ] || [ -L "$p" ]; then
      user_paths+=("$p")
    fi
  done
  if [ "${#user_paths[@]}" -gt 0 ]; then
    info "Removing leftover per-user install files..."
    rm -rf -- "${user_paths[@]}"
  fi

  local resolved
  for name in "${bin_names[@]}"; do
    while IFS= read -r resolved; do
      [ -n "$resolved" ] || continue
      # Only touch binaries under known install prefixes; never arbitrary PATH entries.
      case "$resolved" in
        "$REPO_ROOT"/*) continue ;;
        /usr/bin/*|/usr/local/bin/*|"${PREFIX:-/nonexistent}"/bin/*|"$TARGET_HOME"/.local/bin/*) ;;
        *) continue ;;
      esac
      if [ -w "$(dirname "$resolved")" ]; then
        rm -f -- "$resolved" || true
      else
        as_root rm -f -- "$resolved" || true
      fi
    done < <(type -ap "$name" 2>/dev/null || true)
  done

  local pam_f
  for pam_f in /etc/pam.d/gdm-password /etc/pam.d/sddm /etc/pam.d/login /etc/pam.d/greetd /etc/pam.d/passwd; do
    # Only undo PAM changes ModernWM itself made (tracked via .modernwm.bak).
    # Never strip pam_waykey.so lines an operator added manually (audit FS-07).
    if [ -f "$pam_f" ] && [ -f "${pam_f}.modernwm.bak" ] && grep -q 'pam_waykey\.so' "$pam_f" 2>/dev/null; then
      as_root sed -i '/pam_waykey\.so/d' "$pam_f" || true
      if command -v restorecon >/dev/null 2>&1; then
        as_root restorecon -F "$pam_f" >/dev/null 2>&1 || true
      fi
    fi
  done

  if command -v systemctl >/dev/null 2>&1; then
    systemctl --user daemon-reload >/dev/null 2>&1 || true
  fi

  if [ -f "$REPO_ROOT/Makefile" ]; then
    info "Cleaning stale build artifacts in $REPO_ROOT ..."
    make -C "$REPO_ROOT" clean >/dev/null 2>&1 || true
  fi
  rm -rf -- \
    "$REPO_ROOT/build" \
    "$REPO_ROOT"/src/compositor/xdg-shell-protocol.h \
    "$REPO_ROOT"/src/compositor/xdg-shell-client-protocol.h \
    "$REPO_ROOT"/src/compositor/xdg-shell-protocol.c \
    "$REPO_ROOT"/src/compositor/wlr-layer-shell-unstable-v1-protocol.h \
    "$REPO_ROOT"/src/compositor/wlr-layer-shell-unstable-v1-client-protocol.h \
    "$REPO_ROOT"/src/compositor/wlr-layer-shell-unstable-v1-protocol.c \
    "$REPO_ROOT"/src/compositor/ext-session-lock-v1-client-protocol.h \
    "$REPO_ROOT"/src/compositor/ext-session-lock-v1-protocol.c \
    "$REPO_ROOT"/src/compositor/wlr-screencopy-unstable-v1-client-protocol.h \
    "$REPO_ROOT"/src/compositor/wlr-screencopy-unstable-v1-protocol.c \
    "$REPO_ROOT"/src/compositor/wlr-data-control-unstable-v1-client-protocol.h \
    "$REPO_ROOT"/src/compositor/wlr-data-control-unstable-v1-protocol.c \
    "$REPO_ROOT"/modernwm-*.tar.gz

  refresh_system_caches

  if [ "$PURGE_CONFIG" -eq 1 ] && [ -d "$MODERNWM_CONFIG_DIR" ]; then
    require_safe_rm_target "$MODERNWM_CONFIG_DIR" "ModernWM config dir"
    info "Removing user config directory $MODERNWM_CONFIG_DIR (--purge-config)..."
    rm -rf -- "$MODERNWM_CONFIG_DIR"
  fi
}

install_fedora_deps() {
  info "Installing minimal ModernWM native Wayland dependencies via dnf (Fedora 44 - 45)..."
  local extra_mesa=()
  if rpm -q mesa-vulkan-drivers-freeworld >/dev/null 2>&1; then
    info "Detected RPM Fusion mesa-vulkan-drivers-freeworld; keeping existing freeworld Vulkan driver."
  elif ! rpm -q mesa-vulkan-drivers >/dev/null 2>&1; then
    extra_mesa+=(mesa-vulkan-drivers)
  fi

  as_root dnf install -y \
    gcc make pkgconf-pkg-config \
    wlroots-devel wayland-devel wayland-protocols-devel wlr-protocols-devel \
    libxkbcommon-devel xkeyboard-config pixman-devel libdrm-devel \
    pango-devel cairo-devel libjpeg-turbo-devel lcms2-devel \
    pam-devel systemd-devel openssl-devel vulkan-headers \
    libxcb-devel xcb-util-wm-devel xcb-util-errors-devel xorg-x11-server-Xwayland \
    mesa-dri-drivers mesa-libEGL libglvnd-gles vulkan-loader "${extra_mesa[@]}" \
    fontconfig dbus-broker dbus-tools xdg-desktop-portal xdg-desktop-portal-wlr xdg-desktop-portal-gtk \
    shared-mime-info pipewire wireplumber polkit rtkit xrdb xhost \
    xdg-user-dirs xdg-utils desktop-file-utils policycoreutils
}

check_seat_conflicts() {
  if command -v systemctl >/dev/null 2>&1; then
    if systemctl is-active --quiet systemd-logind 2>/dev/null && \
       systemctl is-active --quiet seatd 2>/dev/null; then
      warn "Both systemd-logind and seatd are active; run only one seat manager to avoid /dev/dri & VT conflicts."
    fi
  fi
}

configure_realtime_scheduling() {
  local comp_bin
  if command -v systemctl >/dev/null 2>&1 && systemctl list-unit-files rtkit-daemon.service >/dev/null 2>&1; then
    as_root systemctl enable --now rtkit-daemon >/dev/null 2>&1 || true
  fi
  # Strip any legacy cap_sys_nice file capability: rtkit provides safe realtime scheduling
  # without setting AT_SECURE=1 or triggering SELinux capability/env-scrubbing restrictions.
  comp_bin="$(command -v modernwm-compositor 2>/dev/null || printf '/usr/bin/modernwm-compositor')"
  if command -v setcap >/dev/null 2>&1 && [ -x "$comp_bin" ]; then
    as_root setcap -r "$comp_bin" 2>/dev/null || true
  fi
}

configure_selinux_and_session() {
  if command -v restorecon >/dev/null 2>&1; then
    local relabel_paths=() p
    for p in \
      /usr/bin/modernwm-compositor \
      /usr/bin/modernwm \
      /usr/bin/modernwm-session \
      /usr/bin/modernwm-launcher \
      /usr/bin/mmenu \
      /usr/bin/mlock \
      /usr/bin/mnotify \
      /usr/bin/mshot \
      /usr/bin/mclip \
      /usr/bin/msandbox \
      /usr/bin/waykeyd \
      /usr/bin/waykey \
      /usr/lib64/security/pam_waykey.so \
      /usr/bin/mwm-config-cli \
      /etc/pam.d/mlock \
      /usr/share/wayland-sessions/modernwm.desktop \
      /usr/share/xdg-desktop-portal/modernwm-portals.conf \
      /usr/lib/systemd/user/modernwm-session.target \
      /usr/share/applications/modernwm.desktop \
      /usr/share/applications/mwm-config-cli.desktop \
      /usr/share/fonts/modernwm \
      /usr/share/fontconfig/conf.avail/99-modernwm-fonts.conf \
      /etc/fonts/conf.d/99-modernwm-fonts.conf \
      /usr/share/modernwm; do
      if [ -e "$p" ] || [ -L "$p" ]; then
        relabel_paths+=("$p")
      fi
    done
    if [ "${#relabel_paths[@]}" -gt 0 ]; then
      as_root restorecon -RF "${relabel_paths[@]}" >/dev/null 2>&1 || true
      info "Applied SELinux file contexts (restorecon) to installed ModernWM files."
    fi
  fi
  if command -v systemctl >/dev/null 2>&1 && systemctl list-unit-files polkit.service >/dev/null 2>&1; then
    if ! systemctl is-active --quiet polkit.service 2>/dev/null; then
      as_root systemctl start polkit.service >/dev/null 2>&1 || true
    fi
  fi
}

configure_pam_waykey() {
  if [ ! -f /usr/lib64/security/pam_waykey.so ] && [ ! -f /usr/lib/security/pam_waykey.so ]; then
    return 0
  fi
  local pam_file
  for pam_file in /etc/pam.d/gdm-password /etc/pam.d/sddm /etc/pam.d/login /etc/pam.d/greetd; do
    [ -f "$pam_file" ] || continue
    if grep -q 'pam_waykey\.so' "$pam_file" 2>/dev/null; then
      continue
    fi
    if [ ! -f "${pam_file}.modernwm.bak" ]; then
      as_root cp -a "$pam_file" "${pam_file}.modernwm.bak" 2>/dev/null || true
    fi
    # Append safe optional lines (placed after auth & session setup) so login can never fail
    as_root bash -c '
      f="$1"
      tmp="$(mktemp "$f.modernwm.XXXXXX")"
      awk "
        { lines[NR] = \$0; if (\$0 ~ /^[[:space:]]*-?auth[[:space:]]/) last_auth = NR }
        END {
          for (i = 1; i <= NR; i++) {
            print lines[i]
            if (last_auth > 0 && i == last_auth) print \"-auth       optional     pam_waykey.so\"
          }
          print \"-session    optional     pam_waykey.so\"
          print \"-password   optional     pam_waykey.so\"
        }
      " "$f" > "$tmp" && chmod 0644 "$tmp" && mv "$tmp" "$f"
    ' _ "$pam_file" && info "Enabled optional pam_waykey.so auto-unlock in $pam_file" || true
    if command -v restorecon >/dev/null 2>&1; then
      as_root restorecon -F "$pam_file" >/dev/null 2>&1 || true
    fi
  done
  if [ -f /etc/pam.d/passwd ] && ! grep -q 'pam_waykey\.so' /etc/pam.d/passwd 2>/dev/null; then
    if [ ! -f /etc/pam.d/passwd.modernwm.bak ]; then
      as_root cp -a /etc/pam.d/passwd /etc/pam.d/passwd.modernwm.bak 2>/dev/null || true
    fi
    as_root bash -c '
      printf "%s\n" "-password   optional     pam_waykey.so" >> /etc/pam.d/passwd
    ' && info "Enabled optional pam_waykey.so password-sync in /etc/pam.d/passwd" || true
    if command -v restorecon >/dev/null 2>&1; then
      as_root restorecon -F /etc/pam.d/passwd >/dev/null 2>&1 || true
    fi
  fi
}

check_hardware_permissions() {
  local can_read_dri=0 can_write_uinput=0
  if [ -e /dev/dri/renderD128 ]; then
    if [ "$(id -u)" -eq 0 ] && [ "$TARGET_USER" != "root" ] && command -v sudo >/dev/null 2>&1; then
      sudo -u "$TARGET_USER" test -r /dev/dri/renderD128 && can_read_dri=1 || can_read_dri=0
    else
      [ -r /dev/dri/renderD128 ] && can_read_dri=1 || can_read_dri=0
    fi
    if [ "$can_read_dri" -eq 0 ]; then
      warn "User ($TARGET_USER) cannot read /dev/dri/renderD128; xdg-desktop-portal-wlr screen sharing requires 'render'/'video' group access (run: sudo usermod -aG render,video $TARGET_USER)."
    fi
  fi
  if [ -e /dev/uinput ]; then
    if [ "$(id -u)" -eq 0 ] && [ "$TARGET_USER" != "root" ] && command -v sudo >/dev/null 2>&1; then
      sudo -u "$TARGET_USER" test -w /dev/uinput && can_write_uinput=1 || can_write_uinput=0
    else
      [ -w /dev/uinput ] && can_write_uinput=1 || can_write_uinput=0
    fi
    if [ "$can_write_uinput" -eq 0 ]; then
      info "Note: /dev/uinput is not user-writable (virtual input tools like ydotool require an 'input'/udev rule; virtual-keyboard-v1/virtual-pointer-v1 remain active)."
    fi
  fi
}

bootstrap_user_configs_impl() {
  umask 022
  info "Bootstrapping ModernWM configuration tree in $MODERNWM_CONFIG_DIR ..."
  mkdir -p "$MODERNWM_CONFIG_DIR/plugins"

  local portal_cfg_dir="${XDG_CONFIG_HOME:-$TARGET_HOME/.config}/xdg-desktop-portal"
  mkdir -p "$portal_cfg_dir"
  local portal_needs_write=0
  if [ ! -f "$portal_cfg_dir/portals.conf" ]; then
    portal_needs_write=1
  elif grep -Eq '^[[:space:]]*default[[:space:]]*=[[:space:]]*wlr[[:space:]]*$' "$portal_cfg_dir/portals.conf" 2>/dev/null; then
    portal_needs_write=1
  fi
  if [ "$portal_needs_write" -eq 1 ]; then
    local portal_defaults=""
    for _pb in kde gtk gnome lxqt; do
      if [ -r "/usr/share/xdg-desktop-portal/portals/${_pb}.portal" ] || \
         [ -r "/usr/local/share/xdg-desktop-portal/portals/${_pb}.portal" ]; then
        portal_defaults="${portal_defaults:+${portal_defaults};}${_pb}"
      fi
    done
    [ -n "$portal_defaults" ] || portal_defaults="kde;gtk;gnome"
    {
      printf '[preferred]\n'
      printf 'default=%s\n' "$portal_defaults"
      if [ -r "/usr/share/xdg-desktop-portal/portals/wlr.portal" ] || \
         [ -r "/usr/local/share/xdg-desktop-portal/portals/wlr.portal" ]; then
        printf 'org.freedesktop.impl.portal.ScreenCast=wlr\n'
        printf 'org.freedesktop.impl.portal.Screenshot=wlr\n'
      fi
    } > "$portal_cfg_dir/portals.conf"
  fi

  local default_wp=""
  if [ -f "/usr/share/modernwm/wallpapers/alpine-dusk.png" ]; then
    default_wp="/usr/share/modernwm/wallpapers/alpine-dusk.png"
  elif [ -f "$REPO_ROOT/assets/wallpapers/alpine-dusk.png" ]; then
    default_wp="$REPO_ROOT/assets/wallpapers/alpine-dusk.png"
  fi
  local term_rule='rule = "match=/^(foot|alacritty|kitty|wezterm|ghostty|ptyxis|konsole|gnome-terminal|xterm)$/i; blur=on; glassmorph=on; opacity=0.80; rounding=10; border=inherit; shadow=on"'

  if [ ! -f "$MODERNWM_CONFIG_DIR/modernwm.config" ]; then
    cat > "$MODERNWM_CONFIG_DIR/modernwm.config" <<EOF
# ~/.config/modernwm/modernwm.config
# ModernWM — Linux >= 7.1.0

[wallpaper]
path = "$default_wp"
mode = "fill"
color = ""

[workspaces]
count = 5

[renderer]
backend = "auto"

[decoration]
rounding = 10
blur = true
blur_size = 10
blur_passes = 2
border_size = 2
border_angle = 45
border_style = "chromatic-ring"
border_color_a = ""
border_color_b = ""
active_opacity = 0.96
dim_inactive = true
shadow = true
$term_rule

[tiling]
enabled = true
layout = "dwindle"
gaps_in = 8
gaps_out = 14
master_ratio = 0.56
spiral_ratio = 0.618

[palette]
preset = "astral-cyan"

[status_bar]
enabled = true
floating = true
position = "top"
show_workspaces = true
show_clock = true
show_layout = false
show_cfg = false
show_cpu_mem = false
show_gpu = false
show_battery = false
show_network = false
show_bluetooth = false
show_volume = false
show_media = false

[menu]
command = "mmenu"

[idle]
lock_timeout = 600

[session]
polkit_agent = "auto"
secret_service = "auto"
keyring_lock_with_mlock = true

[sandbox]
net = false
gpu = false
audio = false
clipboard = "isolated"

[keybinds]
terminal = "Alt+Return"
browser = "Alt+W"
file_manager = "Alt+E"
launcher = "Alt+D"
system_menu = "Alt+M"
config_tui = "Alt+T"
kill_active = "Alt+K"
cycle_layout = "Alt+G"
toggle_floating = "Alt+V"
toggle_sandbox = "Alt+Shift+S"
fullscreen = "Alt+F"
reload_config = "Alt+R"
exit_compositor = "Alt+Shift+Escape"
EOF
  else
    local cfg="$MODERNWM_CONFIG_DIR/modernwm.config"
    local tmp_cfg=""
    if [ -n "$default_wp" ] && grep -qE '^[[:space:]]*path[[:space:]]*=[[:space:]]*""[[:space:]]*$' "$cfg"; then
      tmp_cfg="$(mktemp "$MODERNWM_CONFIG_DIR/modernwm.config.XXXXXX")"
      WP_PATH="$default_wp" awk '
        BEGIN { wp = ENVIRON["WP_PATH"] }
        /^[[:space:]]*path[[:space:]]*=[[:space:]]*""[[:space:]]*$/ {
          print "path = \"" wp "\""
          next
        }
        { print }
      ' "$cfg" > "$tmp_cfg" && mv "$tmp_cfg" "$cfg"
      info "Applied default preset wallpaper ($default_wp) to existing modernwm.config."
    fi
    if ! grep -qE '^[[:space:]]*rule[[:space:]]*=' "$cfg"; then
      sed -i 's/^[[:space:]]*blur[[:space:]]*=[[:space:]]*false[[:space:]]*$/blur = true/' "$cfg"
      sed -i 's/^[[:space:]]*blur_size[[:space:]]*=[[:space:]]*8[[:space:]]*$/blur_size = 10/' "$cfg"
      sed -i 's/^[[:space:]]*active_opacity[[:space:]]*=[[:space:]]*1\.00[[:space:]]*$/active_opacity = 0.96/' "$cfg"
      sed -i 's/^[[:space:]]*border_style[[:space:]]*=[[:space:]]*"dual-diagonal"[[:space:]]*$/border_style = "chromatic-ring"/' "$cfg"
      tmp_cfg="$(mktemp "$MODERNWM_CONFIG_DIR/modernwm.config.XXXXXX")"
      TERM_RULE="$term_rule" awk '
        BEGIN { in_deco = 0; inserted = 0; rule = ENVIRON["TERM_RULE"] }
        /^\[decoration\]/ { in_deco = 1; print; next }
        /^\[/ {
          if (in_deco && !inserted) { print rule; inserted = 1 }
          in_deco = 0; print; next
        }
        { print }
        END { if (in_deco && !inserted) print rule }
      ' "$cfg" > "$tmp_cfg" && mv "$tmp_cfg" "$cfg"
      info "Enabled default frosted terminal blur & chromatic borders in existing modernwm.config."
    fi
    if grep -qE '^[[:space:]]*rule[[:space:]]*=' "$cfg"; then
      tmp_cfg="$(mktemp "$MODERNWM_CONFIG_DIR/modernwm.config.XXXXXX")"
      awk '
        /^[[:space:]]*rule[[:space:]]*=/ {
          if (seen[$0]++) next
        }
        { print }
      ' "$cfg" > "$tmp_cfg" && mv "$tmp_cfg" "$cfg"
    fi
    if grep -qE '^[[:space:]]*void_bg[[:space:]]*=[[:space:]]*"#(080705|11100[eE]|12100[cC]|060911|060[cC]09|0[aA]060[bB]|090[cC]12)"[[:space:]]*$' "$cfg"; then
      sed -i -E '/^[[:space:]]*(void_bg|surface_bg|panel_bg|border_color|accent_color|secondary_color|text_color|muted_color)[[:space:]]*=/d' "$cfg"
      sed -i -E 's/^[[:space:]]*preset[[:space:]]*=[[:space:]]*"(phosphor-amber|custom)"[[:space:]]*$/preset = "astral-cyan"/' "$cfg"
      info "Upgraded legacy pitch-black/amber palette hexes to Dark Ash (astral-cyan) in existing modernwm.config."
    elif grep -qE '^[[:space:]]*preset[[:space:]]*=[[:space:]]*"(astral-cyan|pc98-emerald|solaris-crimson|nordic-mono|phosphor-amber)"[[:space:]]*$' "$cfg" && \
         grep -qE '^[[:space:]]*(void_bg|surface_bg|panel_bg|border_color|accent_color|secondary_color|text_color|muted_color)[[:space:]]*=' "$cfg"; then
      sed -i -E '/^[[:space:]]*(void_bg|surface_bg|panel_bg|border_color|accent_color|secondary_color|text_color|muted_color)[[:space:]]*=/d' "$cfg"
      info "Removed stale individual color overrides so active preset controls palette cleanly."
    fi
    if grep -qE '^[[:space:]]*preset[[:space:]]*=[[:space:]]*"phosphor-amber"[[:space:]]*$' "$cfg" && \
       ! grep -qE '^[[:space:]]*void_bg[[:space:]]*=' "$cfg"; then
      sed -i 's/^[[:space:]]*preset[[:space:]]*=[[:space:]]*"phosphor-amber"[[:space:]]*$/preset = "astral-cyan"/' "$cfg"
      info "Upgraded default theme preset to astral-cyan in existing modernwm.config."
    fi
  fi
}

bootstrap_user_configs() {
  if [ "$(id -u)" -eq 0 ] && [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != "root" ]; then
    local runner=()
    if command -v runuser >/dev/null 2>&1; then
      runner=(runuser -u "$SUDO_USER" --)
    elif command -v sudo >/dev/null 2>&1; then
      runner=(sudo -u "$SUDO_USER" --)
    fi
    if [ "${#runner[@]}" -gt 0 ]; then
      "${runner[@]}" env \
        TARGET_HOME="$TARGET_HOME" \
        MODERNWM_CONFIG_DIR="$MODERNWM_CONFIG_DIR" \
        REPO_ROOT="$REPO_ROOT" \
        XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-$TARGET_HOME/.config}" \
        bash -s <<EOF
set -euo pipefail
$(declare -f info bootstrap_user_configs_impl)
bootstrap_user_configs_impl
EOF
      return 0
    fi
  fi
  bootstrap_user_configs_impl
}

main() {
  check_kernel
  detect_distro

  if [ "$CLEAN_ONLY" -eq 1 ]; then
    clean_previous_install
    info "Previous ModernWM installations removed."
    exit 0
  fi

  if [ "$DEPS_ONLY" -eq 1 ]; then
    install_fedora_deps
    info "Native Fedora OS dependencies installed. Run 'make fresh' (or 'bash ./packaging/install.sh --rebuild') to compile and install a clean build."
    exit 0
  fi

  clean_previous_install

  if [ "$SKIP_DEPS" -eq 0 ]; then
    install_fedora_deps
  else
    info "Skipping OS dependency installation (--rebuild)."
  fi

  if [ -f "$REPO_ROOT/Makefile" ]; then
    info "Compiling and installing fresh native ModernWM v0.1.0 build via make..."
    if [ "$(id -u)" -eq 0 ] && [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != "root" ]; then
      # Don't leave root-owned build artifacts in the user's checkout.
      sudo -u "$SUDO_USER" -H make -C "$REPO_ROOT" native
    else
      make -C "$REPO_ROOT" native
    fi
    as_root make -C "$REPO_ROOT" install-native
    refresh_system_caches
  fi

  bootstrap_user_configs
  check_seat_conflicts
  configure_realtime_scheduling
  configure_selinux_and_session
  if [ "$ENABLE_PAM" -eq 1 ]; then
    configure_pam_waykey
  else
    info "Skipping /etc/pam.d changes (pass --enable-pam to wire pam_waykey.so; not recommended on authselect systems)."
  fi
  check_hardware_permissions

  info "Installation complete (pure native C23)."
  info "Select 'ModernWM (Wayland)' on your login screen (reboot or log out so GDM/SDDM picks up the new session)."
  info "Launch ModernWM compositor with: modernwm (or 'make run')"
  info "Set wallpaper with: modernwm --wallpaper /path/to/image.png fill"
  info "Launch CLI app launcher with: modernwm-launcher (or 'modernwm --launcher')"
  info "Launch ModernWM Configuration with: mwm-config-cli (or 'modernwm --config')"
}

main "$@"
