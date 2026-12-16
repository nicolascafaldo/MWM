#!/usr/bin/env bash
# modernwm-env.sh — Shared session environment for ModernWM launchers.
#
# Sourced by modernwm-session and modernwm. Provides one canonical
# XDG_RUNTIME_DIR resolver and one Wayland/XDG environment block so both
# entrypoints cannot drift apart (audit finding FS-03).
#
# Defines:
#   ensure_xdg_runtime_dir   — set/export XDG_RUNTIME_DIR, chmod 0700
#   export_wayland_env        — XDG_CURRENT_DESKTOP, toolkit backends, cursors
#   setup_session_sockets     — DBUS_SESSION_BUS_ADDRESS, WAYKEY_CONTROL_SOCK

ensure_xdg_runtime_dir() {
  local uid_num rt_dir
  uid_num="$(id -u)"
  rt_dir="${XDG_RUNTIME_DIR:-}"
  if [ -n "$rt_dir" ] && [ -d "$rt_dir" ] && [ -O "$rt_dir" ]; then
    chmod 0700 "$rt_dir" 2>/dev/null || true
    export XDG_RUNTIME_DIR="$rt_dir"
    return 0
  fi
  if [ -d "/run/user/$uid_num" ] && [ -O "/run/user/$uid_num" ]; then
    chmod 0700 "/run/user/$uid_num" 2>/dev/null || true
    export XDG_RUNTIME_DIR="/run/user/$uid_num"
    return 0
  fi
  if mkdir -p "/run/user/$uid_num" 2>/dev/null && chmod 0700 "/run/user/$uid_num" 2>/dev/null; then
    export XDG_RUNTIME_DIR="/run/user/$uid_num"
    return 0
  fi
  rt_dir="$(mktemp -d "/tmp/modernwm-runtime-${uid_num}.XXXXXX" 2>/dev/null || true)"
  if [ -n "$rt_dir" ]; then
    chmod 0700 "$rt_dir" 2>/dev/null || true
    export XDG_RUNTIME_DIR="$rt_dir"
    TMP_RUNTIME_DIR="$rt_dir"   # removed on exit by the caller (via trap)
  fi
}

export_wayland_env() {
  export XDG_CURRENT_DESKTOP="${XDG_CURRENT_DESKTOP:-ModernWM:wlroots}"
  export XDG_SESSION_DESKTOP="${XDG_SESSION_DESKTOP:-ModernWM}"
  export XDG_SESSION_TYPE=wayland
  export MOZ_ENABLE_WAYLAND=1
  export GDK_BACKEND="${GDK_BACKEND:-wayland,x11,*}"
  export CLUTTER_BACKEND="${CLUTTER_BACKEND:-wayland}"
  export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-wayland;xcb}"
  export ELECTRON_OZONE_PLATFORM_HINT="${ELECTRON_OZONE_PLATFORM_HINT:-auto}"
  export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-wayland,x11}"
  export _JAVA_AWT_WM_NONREPARENTING=1
  export XCURSOR_THEME="${XCURSOR_THEME:-Adwaita}"
  export XCURSOR_SIZE="${XCURSOR_SIZE:-24}"
}

setup_session_sockets() {
  if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && [ -S "${XDG_RUNTIME_DIR}/bus" ]; then
    export DBUS_SESSION_BUS_ADDRESS="unix:path=${XDG_RUNTIME_DIR}/bus"
  fi
  if command -v waykeyd >/dev/null 2>&1; then
    export WAYKEY_CONTROL_SOCK="${XDG_RUNTIME_DIR}/waykey/control.sock"
  fi
}

# Initialized here (not inside ensure_xdg_runtime_dir) so callers using
# `set -u` can safely test [ -n "$TMP_RUNTIME_DIR" ] even when no temp
# runtime dir was created (the common /run/user/$uid path).
TMP_RUNTIME_DIR=""
