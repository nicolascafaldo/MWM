Name:           modernwm
Version:        0.1.0
Release:        1%{?dist}
Summary:        ModernWM (Modern Window Manager) — Native wlroots Wayland tiling compositor with built-in wallpaper engine
License:        MIT
URL:            https://github.com/nicolascafaldo/ModernWM
Source0:        %{name}-%{version}.tar.gz

# Native C11 wlroots-0.20 compositor validated on Fedora 44 and Fedora 45 (Kernel >= 7.1.0)
ExclusiveArch:  x86_64 aarch64
Provides:       modernwm-main = %{version}-%{release}

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  pkgconf-pkg-config
BuildRequires:  wlroots-devel
BuildRequires:  wayland-devel
BuildRequires:  wayland-protocols-devel
BuildRequires:  wlr-protocols-devel
BuildRequires:  libxkbcommon-devel
BuildRequires:  pixman-devel
BuildRequires:  libdrm-devel
BuildRequires:  lcms2-devel
BuildRequires:  pango-devel
BuildRequires:  cairo-devel
BuildRequires:  libjpeg-turbo-devel
BuildRequires:  pam-devel
BuildRequires:  systemd-devel
BuildRequires:  openssl-devel
BuildRequires:  vulkan-headers
BuildRequires:  libxcb-devel
BuildRequires:  xcb-util-wm-devel
BuildRequires:  xcb-util-errors-devel

Requires:       wlroots
Requires:       xorg-x11-server-Xwayland
Requires:       libwayland-server
Requires:       libwayland-client
Requires:       libxcb
Requires:       xcb-util-wm
Requires:       xcb-util-errors
Requires:       libxkbcommon
Requires:       xkeyboard-config
Requires:       pixman
Requires:       mesa-dri-drivers
Requires:       mesa-libEGL
Requires:       mesa-libGLES
Requires:       vulkan-loader
Requires:       lcms2
Requires:       pango
Requires:       cairo
Requires:       libjpeg-turbo
Requires:       pam
Requires:       systemd-libs
Requires:       openssl-libs
Requires:       fontconfig
Requires:       libdrm
Requires:       dbus-daemon
Requires:       dbus-tools
Requires:       xdg-desktop-portal
Requires:       xdg-desktop-portal-wlr
Recommends:     xdg-desktop-portal-gtk
Requires:       shared-mime-info
Requires:       pipewire
Requires:       wireplumber
Requires:       polkit
Requires:       rtkit
Requires:       xrdb
Requires:       xhost
Requires:       xdg-user-dirs
Requires:       xdg-utils
Requires:       desktop-file-utils
Recommends:     mesa-vulkan-drivers
Recommends:     modernwm-launcher = %{version}-%{release}
Recommends:     mwm-bar = %{version}-%{release}
Recommends:     mwm-menu = %{version}-%{release}
Recommends:     mwm-config-cli = %{version}-%{release}

%description
ModernWM (modernwm-main v0.1.0) is a foundation-free native C11 Wayland compositor
(wlroots 0.20) targeted at Fedora 44 / 45 featuring a built-in wallpaper engine and
image loader (PNG/JPEG/BMP/PNM), numbered workspaces with zero-dependency Linux
namespaces + Landlock LSM sandboxing (msandbox), 7 autotiling layouts, chromatic
borders, localized backdrop blur, POSIX regex per-app window rules, built-in idle
locking with native PAM locker (mlock), native Wayland/sd-bus notifications
(mnotify), native screencopy screenshots (mshot), native data-control clipboard
history (mclip), and native sysfs backlight & D-Bus MPRIS media controls.

%package -n modernwm-launcher
Summary:        ModernWM Launcher — CLI fuzzy application launcher for ModernWM (v0.1.0)

%description -n modernwm-launcher
Zero-dependency C11 fuzzy application launcher scanning XDG .desktop entries
and $PATH executables with interactive raw-termios UI and one-shot CLI mode.

%package -n mwm-bar
Summary:        mbar — Wayland layer-shell status bar & tray for ModernWM (v0.1.0)
Requires:       libwayland-client
Requires:       pango
Requires:       cairo

%description -n mwm-bar
Lightweight Wayland layer-shell status bar (wlr-layer-shell-unstable-v1) with
full-brightness chromatic borders, floating pill option, live workspace & sandbox
indicators, and toggleable hardware telemetry modules.

%package -n mwm-menu
Summary:        mmenu — Wayland layer-shell system menu for ModernWM (v0.1.0)
Requires:       libwayland-client
Requires:       pango
Requires:       cairo

%description -n mwm-menu
Lightweight Wayland layer-shell overlay system menu for ModernWM supporting
workspace switching, layout cycling, ModernWM Launcher, and ModernWM Configuration.

%package -n mwm-config-cli
Summary:        ModernWM Configuration — Native Wayland GUI & CLI configurator (v0.1.0)
Requires:       libwayland-client
Requires:       pango
Requires:       cairo
Requires:       libxkbcommon

%description -n mwm-config-cli
Native Wayland PangoCairo GUI, terminal TUI configurator, and wallpaper setter
CLI (mwm-config-cli) for ~/.config/modernwm/modernwm.config with live reload.

%prep
%autosetup -n %{name}-%{version}

%build
%set_build_flags
make %{?_smp_mflags} build

%install
make install DESTDIR=%{buildroot} PREFIX=%{_prefix} PAM_DIR=%{_libdir}/security

%files
%license LICENSE
%{_bindir}/modernwm-compositor
%{_bindir}/modernwm
%{_bindir}/modernwm-session
%{_bindir}/mlock
%{_bindir}/mnotify
%{_bindir}/mshot
%{_bindir}/mclip
%{_bindir}/msandbox
%{_bindir}/waykeyd
%{_bindir}/waykey
%{_libdir}/security/pam_waykey.so
%config(noreplace) /etc/pam.d/mlock
%dir %{_datadir}/modernwm
%{_datadir}/modernwm/LICENSE
%{_datadir}/modernwm/waykey-policy.json
%{_datadir}/modernwm/wallpapers/
%{_datadir}/applications/modernwm.desktop
%{_datadir}/wayland-sessions/modernwm.desktop
%{_datadir}/xdg-desktop-portal/modernwm-portals.conf
%{_datadir}/fonts/modernwm/
%{_datadir}/fontconfig/conf.avail/99-modernwm-fonts.conf
/etc/fonts/conf.d/99-modernwm-fonts.conf

%post
fc-cache -f %{_datadir}/fonts/modernwm >/dev/null 2>&1 || :
update-desktop-database -q %{_datadir}/applications >/dev/null 2>&1 || :
# NOTE: /etc/pam.d is owned by other packages / authselect, so this package does not
# edit it. To enable auto-unlock wire pam_waykey.so via an authselect custom profile.
if command -v restorecon >/dev/null 2>&1; then
  restorecon -RF %{_bindir}/modernwm* %{_bindir}/mlock %{_bindir}/mnotify %{_bindir}/mshot %{_bindir}/mclip %{_bindir}/msandbox %{_bindir}/waykeyd %{_bindir}/waykey %{_libdir}/security/pam_waykey.so /etc/pam.d/mlock /etc/pam.d/gdm-password /etc/pam.d/sddm /etc/pam.d/login /etc/pam.d/greetd /etc/pam.d/passwd %{_datadir}/modernwm %{_datadir}/wayland-sessions/modernwm.desktop %{_datadir}/xdg-desktop-portal/modernwm-portals.conf %{_datadir}/fonts/modernwm >/dev/null 2>&1 || :
fi

%preun
if [ "$1" -eq 0 ]; then
  for pam_file in /etc/pam.d/gdm-password /etc/pam.d/sddm /etc/pam.d/login /etc/pam.d/greetd /etc/pam.d/passwd; do
    if [ -f "$pam_file" ] && grep -q 'pam_waykey\.so' "$pam_file" 2>/dev/null; then
      sed -i '/pam_waykey\.so/d' "$pam_file" || :
      if command -v restorecon >/dev/null 2>&1; then
        restorecon -F "$pam_file" >/dev/null 2>&1 || :
      fi
    fi
  done
fi

%post -n mwm-bar
if command -v restorecon >/dev/null 2>&1; then
  restorecon -F %{_bindir}/mbar >/dev/null 2>&1 || :
fi

%post -n mwm-menu
if command -v restorecon >/dev/null 2>&1; then
  restorecon -F %{_bindir}/mmenu >/dev/null 2>&1 || :
fi

%post -n mwm-config-cli
if command -v restorecon >/dev/null 2>&1; then
  restorecon -F %{_bindir}/mwm-config-cli >/dev/null 2>&1 || :
fi

%files -n modernwm-launcher
%{_bindir}/modernwm-launcher

%files -n mwm-bar
%{_bindir}/mbar

%files -n mwm-menu
%{_bindir}/mmenu

%files -n mwm-config-cli
%{_bindir}/mwm-config-cli
%{_datadir}/applications/mwm-config-cli.desktop

%changelog
* Tue Dec 01 2026 ModernWM Contributors <nicolascafaldo@gmail.com> - 0.1.0-1
- Modularize multi-package C11 codebase under src/, add compiler hardening and SO_PEERCRED IPC verification, ship foundation-free native tools (mshot, mclip, msandbox, mnotify --send, sysfs backlight, sd-bus MPRIS), and drop GNOME/KDE/MATE/third-party desktop utilities from hard Requires

