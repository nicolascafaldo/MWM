PKG_NAME := modernwm
PKG_VER  := 0.1.0
TARBALL  := $(PKG_NAME)-$(PKG_VER).tar.gz

PREFIX   ?= /usr
DESTDIR  ?=
PAM_DIR  ?= $(shell if [ -d /usr/lib64/security ]; then echo /usr/lib64/security; else echo $(PREFIX)/lib64/security; fi)
CC       ?= gcc
PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner

SHELL    := /usr/bin/env bash
C_STD    := $(shell printf 'int main(void){return 0;}\n' | "$(CC)" -std=c23 -x c - -o /dev/null >/dev/null 2>&1 && echo -std=c23 || echo -std=c2x)

# Caller-supplied CPPFLAGS/CFLAGS/LDFLAGS (e.g. RPM %set_build_flags) come first so the
# project's hardening flags still win on conflict.
HARDEN_CFLAGS  := $(CPPFLAGS) $(CFLAGS) -U_FORTIFY_SOURCE -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIE
HARDEN_LDFLAGS := $(LDFLAGS) -pie -Wl,-z,relro,-z,now

COMMON_SRC := \
	src/common/modernwm-common.c \
	src/common/mwm_layout.c \
	src/common/mwm_keybind.c \
	src/common/mwm_ipc_proto.c \
	src/common/mwm_backlight.c \
	src/common/mwm_mpris.c \
	src/common/mwm_sandbox_policy.c

COMP_BIN := build/modernwm-compositor
COMP_SRC := \
	src/compositor/mwm_session.c \
	src/compositor/mwm_metrics.c \
	src/compositor/mwm_config.c \
	src/compositor/mwm_tiling.c \
	src/compositor/mwm_shell.c \
	src/compositor/mwm_input.c \
	src/compositor/mwm_output.c \
	src/compositor/mwm_ipc.c \
	src/compositor/mwm_main.c \
	src/compositor/modernwm-render.c \
	src/common/modernwm-img.c \
	$(COMMON_SRC)

LAUNCHER_BIN := build/modernwm-launcher
LAUNCHER_SRC := src/launcher/modernwm-launcher.c src/common/modernwm-common.c src/common/mwm_ipc_proto.c
MMENU_BIN    := build/mmenu
MMENU_SRC    := src/mmenu/mmenu.c src/common/modernwm-common.c src/common/mwm_ipc_proto.c
MLOCK_BIN    := build/mlock
MLOCK_SRC    := src/mlock/mlock.c src/common/modernwm-common.c src/common/modernwm-img.c src/waykey/waykey_common.c
MNOTIFY_BIN  := build/mnotify
MNOTIFY_SRC  := src/mnotify/mnotify.c src/common/modernwm-common.c
CFG_BIN      := build/mwm-config-cli
CFG_SRC      := src/mwm-config/mwm-config-engine.c src/common/modernwm-common.c src/common/mwm_ipc_proto.c
CFG_GUI_SRC  := src/mwm-config/mwm-config-wayland.c src/common/modernwm-img.c
# mwm-config-cli is a single Wayland GUI entry point (the legacy terminal
# CLI/TUI has been removed); the same binary also carries the wallpaper flags.
MSHOT_BIN    := build/mshot
MSHOT_SRC    := src/mshot/mshot.c src/common/modernwm-common.c src/common/mwm_ipc_proto.c
MCLIP_BIN    := build/mclip
MCLIP_SRC    := src/mclip/mclip.c src/common/modernwm-common.c src/common/mwm_ipc_proto.c
MSANDBOX_BIN := build/msandbox
MSANDBOX_SRC := src/msandbox/msandbox.c src/common/mwm_sandbox_policy.c src/common/modernwm-common.c
WAYKEYD_BIN  := build/waykeyd
WAYKEYD_SRC  := src/waykey/waykeyd.c src/waykey/waykey_common.c src/waykey/waykey_policy.c src/waykey/waykey_vault.c src/waykey/waykey_ui.c
WAYKEY_BIN   := build/waykey
WAYKEY_SRC   := src/waykey/waykey_cli.c src/waykey/waykey_common.c src/waykey/waykey_policy.c
PAM_WAYKEY_SO := build/pam_waykey.so
PAM_WAYKEY_SRC := src/waykey/pam_waykey.c src/waykey/waykey_common.c
MTRASH_BIN    := build/mtrash
MTRASH_SRC    := src/mtrash/mtrash.c src/common/modernwm-common.c

PROTO_H                    := src/compositor/xdg-shell-protocol.h
CLIENT_PROTO_H             := src/compositor/xdg-shell-client-protocol.h
PROTO_C                    := src/compositor/xdg-shell-protocol.c
LAYER_PROTO_H              := src/compositor/wlr-layer-shell-unstable-v1-protocol.h
LAYER_CLIENT_PROTO_H       := src/compositor/wlr-layer-shell-unstable-v1-client-protocol.h
LAYER_PROTO_C              := src/compositor/wlr-layer-shell-unstable-v1-protocol.c
EXT_LOCK_CLIENT_PROTO_H    := src/compositor/ext-session-lock-v1-client-protocol.h
EXT_LOCK_PROTO_C           := src/compositor/ext-session-lock-v1-protocol.c
SCREENCOPY_CLIENT_PROTO_H  := src/compositor/wlr-screencopy-unstable-v1-client-protocol.h
SCREENCOPY_PROTO_C         := src/compositor/wlr-screencopy-unstable-v1-protocol.c
DATACTRL_CLIENT_PROTO_H    := src/compositor/wlr-data-control-unstable-v1-client-protocol.h
DATACTRL_PROTO_C           := src/compositor/wlr-data-control-unstable-v1-protocol.c

# Protocol XML paths + atomic per-file scanner targets (safe under make -j)
PROTO_DIR_WK       = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols 2>/dev/null)
WLR_PROTO_DIR_WK   = $(shell $(PKG_CONFIG) --variable=pkgdatadir wlr-protocols 2>/dev/null)
XDG_SHELL_XML      = $(PROTO_DIR_WK)/stable/xdg-shell/xdg-shell.xml
LAYER_SHELL_XML    = $(if $(wildcard $(WLR_PROTO_DIR_WK)/unstable/wlr-layer-shell-unstable-v1.xml),$(WLR_PROTO_DIR_WK)/unstable/wlr-layer-shell-unstable-v1.xml,src/compositor/protocols/wlr-layer-shell-unstable-v1.xml)
EXT_LOCK_XML       = $(PROTO_DIR_WK)/staging/ext-session-lock/ext-session-lock-v1.xml
SCREENCOPY_XML     = $(if $(wildcard $(WLR_PROTO_DIR_WK)/unstable/wlr-screencopy-unstable-v1.xml),$(WLR_PROTO_DIR_WK)/unstable/wlr-screencopy-unstable-v1.xml,src/compositor/protocols/wlr-screencopy-unstable-v1.xml)
DATACTRL_XML       = $(if $(wildcard $(WLR_PROTO_DIR_WK)/unstable/wlr-data-control-unstable-v1.xml),$(WLR_PROTO_DIR_WK)/unstable/wlr-data-control-unstable-v1.xml,src/compositor/protocols/wlr-data-control-unstable-v1.xml)

$(PROTO_H):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(XDG_SHELL_XML)" || { echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" server-header "$(XDG_SHELL_XML)" "$$t" && mv -f "$$t" "$@"

$(CLIENT_PROTO_H):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(XDG_SHELL_XML)" || { echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" client-header "$(XDG_SHELL_XML)" "$$t" && mv -f "$$t" "$@"

$(PROTO_C):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(XDG_SHELL_XML)" || { echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" private-code "$(XDG_SHELL_XML)" "$$t" && mv -f "$$t" "$@"

$(LAYER_PROTO_H):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(LAYER_SHELL_XML)" || { echo "[modernwm:error] wlr-layer-shell-unstable-v1.xml not found."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" server-header "$(LAYER_SHELL_XML)" "$$t" && mv -f "$$t" "$@"

$(LAYER_CLIENT_PROTO_H):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(LAYER_SHELL_XML)" || { echo "[modernwm:error] wlr-layer-shell-unstable-v1.xml not found."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" client-header "$(LAYER_SHELL_XML)" "$$t" && mv -f "$$t" "$@"

$(LAYER_PROTO_C):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(LAYER_SHELL_XML)" || { echo "[modernwm:error] wlr-layer-shell-unstable-v1.xml not found."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" private-code "$(LAYER_SHELL_XML)" "$$t" && mv -f "$$t" "$@"

$(EXT_LOCK_CLIENT_PROTO_H):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(EXT_LOCK_XML)" || { echo "[modernwm:error] wayland-protocols ext-session-lock-v1.xml not found. Run 'make deps' first."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" client-header "$(EXT_LOCK_XML)" "$$t" && mv -f "$$t" "$@"

$(EXT_LOCK_PROTO_C):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(EXT_LOCK_XML)" || { echo "[modernwm:error] wayland-protocols ext-session-lock-v1.xml not found. Run 'make deps' first."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" private-code "$(EXT_LOCK_XML)" "$$t" && mv -f "$$t" "$@"

$(SCREENCOPY_CLIENT_PROTO_H):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(SCREENCOPY_XML)" || { echo "[modernwm:error] wlr-screencopy-unstable-v1.xml not found."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" client-header "$(SCREENCOPY_XML)" "$$t" && mv -f "$$t" "$@"

$(SCREENCOPY_PROTO_C):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(SCREENCOPY_XML)" || { echo "[modernwm:error] wlr-screencopy-unstable-v1.xml not found."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" private-code "$(SCREENCOPY_XML)" "$$t" && mv -f "$$t" "$@"

$(DATACTRL_CLIENT_PROTO_H):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(DATACTRL_XML)" || { echo "[modernwm:error] wlr-data-control-unstable-v1.xml not found."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" client-header "$(DATACTRL_XML)" "$$t" && mv -f "$$t" "$@"

$(DATACTRL_PROTO_C):
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@test -f "$(DATACTRL_XML)" || { echo "[modernwm:error] wlr-data-control-unstable-v1.xml not found."; exit 1; }
	@t="$@.tmp.$$$$"; "$(WAYLAND_SCANNER)" private-code "$(DATACTRL_XML)" "$$t" && mv -f "$$t" "$@"

.PHONY: all build native compositor launcher mmenu mlock mnotify mshot mclip msandbox mtrash waykeyd waykey-cli pam-waykey waykey config-cli deps build-check \
        install install-native uninstall clean-install fresh \
        run config-run test mutate tarball rpm clean help

all: build

help:
	@echo "ModernWM ($(PKG_NAME) $(PKG_VER)) — Native Wayland Tiling Compositor with Sandboxed Workspaces"
	@echo "Target: Fedora 44/45 (Kernel >= 7.1.0, wlroots 0.20)"
	@echo ""
	@echo "Packages / Modules:"
	@echo "  modernwm-main (v0.1.0)       Native Wayland compositor + wallpaper, backlight, MPRIS & idle engine (build/modernwm-compositor)"
	@echo "  modernwm-launcher (v0.1.0)   CLI fuzzy app launcher (build/modernwm-launcher)"
	@echo "  mwm-menu (v0.1.0)            Layer-shell system menu (build/mmenu)"
	@echo "  mlock (v0.1.0)               Native ext-session-lock-v1 + PAM screen locker (build/mlock)"
	@echo "  mnotify (v0.1.0)             Native Wayland layer-shell + sd-bus notification daemon & --send CLI (build/mnotify)"
	@echo "  mshot (v0.1.0)               Native wlr-screencopy full-screen & region screenshot tool (build/mshot)"
	@echo "  mclip (v0.1.0)               Native wlr-data-control clipboard daemon & history manager (build/mclip)" \
	@echo "  mtrash (v0.1.0)              Free Desktop XDG Trash tool: move-to-trash, empty, list, restore (build/mtrash)" \
	@echo "  msandbox (v0.1.0)            Zero-dependency Linux namespaces + Landlock LSM workspace sandbox runner (build/msandbox)"
	@echo "  waykey (v0.1.0)              Unified Polkit agent + Secret Service daemon, CLI & PAM module (build/waykeyd, build/waykey, build/pam_waykey.so)"
	@echo "  mwm-config-cli (v0.1.0)      ModernWM Configuration Wayland GUI + wallpaper setter (build/mwm-config-cli)"
	@echo ""
	@echo "Targets:"
	@echo "  make deps            Install minimal Fedora native OS packages (wlroots-devel, wayland-protocols, etc.)"
	@echo "  make                 Compile all native C23 ModernWM binaries"
	@echo "  make native          Compile all native C23 binaries"
	@echo "  make compositor      Compile only $(COMP_BIN)"
	@echo "  make launcher        Compile only $(LAUNCHER_BIN)"
	@echo "  make mmenu           Compile only $(MMENU_BIN)"
	@echo "  make mlock           Compile only $(MLOCK_BIN)"
	@echo "  make mnotify         Compile only $(MNOTIFY_BIN)"
	@echo "  make mshot           Compile only $(MSHOT_BIN)"
	@echo "  make mclip           Compile only $(MCLIP_BIN)" \
	@echo "  make mtrash          Compile only $(MTRASH_BIN)" \
	@echo "  make msandbox        Compile only $(MSANDBOX_BIN)"
	@echo "  make waykey          Compile unified Polkit & Secret Service suite ($(WAYKEYD_BIN), $(WAYKEY_BIN), $(PAM_WAYKEY_SO))"
	@echo "  make config-cli      Compile only $(CFG_BIN)"
	@echo "  make install         Install native C23 binaries, PAM config, fonts, portals, and desktop sessions"
	@echo "  make install-native  Alias for make install"
	@echo "  make clean-install   Remove previous ModernWM installs & build cache"
	@echo "  make fresh           Clean previous ModernWM installs & build cache, compile fresh, and install cleanly"
	@echo "  make run             Compile and launch the native ModernWM Wayland compositor"
	@echo "  make config-run      Compile and launch ModernWM Configuration (mwm-config-cli)"
	@echo "  make test            Build and run native C23 unit & fault-injection tests (ASan+UBSan)"
	@echo "  make mutate          Run source-level mutation testing harness against core C23 modules"
	@echo "  make tarball         Create distributable pure-native source tarball ($(TARBALL))"
	@echo "  make rpm             Build native Fedora RPM packages via rpmbuild"
	@echo "  make clean           Remove build outputs and generated protocol/tarball files"

compositor: $(COMP_BIN)

$(COMP_BIN): $(COMP_SRC) $(PROTO_H) $(PROTO_C) $(LAYER_PROTO_H) $(LAYER_PROTO_C)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(PKG_CONFIG)" >/dev/null 2>&1 || { echo "[modernwm:error] $(PKG_CONFIG) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@WLR_PKG=""; \
	for p in wlroots-0.20; do \
		if "$(PKG_CONFIG)" --exists "$$p" 2>/dev/null; then WLR_PKG="$$p"; break; fi; \
	done; \
	if [ -z "$$WLR_PKG" ]; then \
		echo "[modernwm:error] wlroots development headers not found (expected wlroots-0.20). Run 'make deps' first."; \
		exit 1; \
	fi; \
	PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wayland-protocols 2>/dev/null || true)"; \
	XDG_XML="$$PROTO_DIR/stable/xdg-shell/xdg-shell.xml"; \
	if [ ! -f "$$XDG_XML" ]; then \
		echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; \
		exit 1; \
	fi; \
	WLR_PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wlr-protocols 2>/dev/null || true)"; \
	LAYER_XML="$$WLR_PROTO_DIR/unstable/wlr-layer-shell-unstable-v1.xml"; \
	if [ ! -f "$$LAYER_XML" ]; then \
		LAYER_XML="src/compositor/protocols/wlr-layer-shell-unstable-v1.xml"; \
	fi; \
	mkdir -p build; \
	XCB_CFLAGS="$$("$(PKG_CONFIG)" --exists xcb 2>/dev/null && "$(PKG_CONFIG)" --cflags xcb || true)"; \
	XCB_LIBS="$$("$(PKG_CONFIG)" --exists xcb 2>/dev/null && "$(PKG_CONFIG)" --libs xcb || true)"; \
	XCB_WM_CFLAGS=""; XCB_WM_LIBS=""; \
	if "$(PKG_CONFIG)" --exists xcb-icccm xcb-ewmh 2>/dev/null; then \
		XCB_WM_CFLAGS="-DMODERNWM_HAS_XCB_WM=1 $$("$(PKG_CONFIG)" --cflags xcb-icccm xcb-ewmh)"; \
		XCB_WM_LIBS="$$("$(PKG_CONFIG)" --libs xcb-icccm xcb-ewmh)"; \
	fi; \
	XCB_ERR_CFLAGS=""; XCB_ERR_LIBS=""; \
	if "$(PKG_CONFIG)" --exists xcb-errors 2>/dev/null; then \
		XCB_ERR_CFLAGS="-DMODERNWM_HAS_XCB_ERRORS=1 $$("$(PKG_CONFIG)" --cflags xcb-errors)"; \
		XCB_ERR_LIBS="$$("$(PKG_CONFIG)" --libs xcb-errors)"; \
	fi; \
	LCMS_CFLAGS=""; LCMS_LIBS=""; \
	if "$(PKG_CONFIG)" --exists lcms2 2>/dev/null; then \
		LCMS_CFLAGS="-DMODERNWM_HAS_LCMS2=1 $$("$(PKG_CONFIG)" --cflags lcms2)"; \
		LCMS_LIBS="$$("$(PKG_CONFIG)" --libs lcms2)"; \
	fi; \
	UI_CFLAGS=""; UI_LIBS=""; \
	if "$(PKG_CONFIG)" --exists pangocairo cairo 2>/dev/null; then \
		UI_CFLAGS="-DMODERNWM_HAS_CAIRO_PANGO=1 $$("$(PKG_CONFIG)" --cflags pangocairo cairo)"; \
		UI_LIBS="$$("$(PKG_CONFIG)" --libs pangocairo cairo)"; \
	fi; \
	JPEG_CFLAGS=""; JPEG_LIBS=""; \
	if "$(PKG_CONFIG)" --exists libjpeg 2>/dev/null; then \
		JPEG_CFLAGS="-DMODERNWM_HAS_LIBJPEG=1 $$("$(PKG_CONFIG)" --cflags libjpeg)"; \
		JPEG_LIBS="$$("$(PKG_CONFIG)" --libs libjpeg)"; \
	fi; \
	SD_CFLAGS=""; SD_LIBS=""; \
	if "$(PKG_CONFIG)" --exists libsystemd 2>/dev/null; then \
		SD_CFLAGS="-DMODERNWM_HAS_SYSTEMD=1 $$("$(PKG_CONFIG)" --cflags libsystemd)"; \
		SD_LIBS="$$("$(PKG_CONFIG)" --libs libsystemd)"; \
	fi; \
	BUILD_CFLAGS="$(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -DWLR_USE_UNSTABLE -Isrc/compositor -Isrc/common $$("$(PKG_CONFIG)" --cflags "$$WLR_PKG" wayland-server xkbcommon pixman-1 libdrm) $$XCB_CFLAGS $$XCB_WM_CFLAGS $$XCB_ERR_CFLAGS $$LCMS_CFLAGS $$UI_CFLAGS $$JPEG_CFLAGS $$SD_CFLAGS"; \
	LIBS="$$("$(PKG_CONFIG)" --libs "$$WLR_PKG" wayland-server xkbcommon pixman-1 libdrm) $$XCB_LIBS $$XCB_WM_LIBS $$XCB_ERR_LIBS $$LCMS_LIBS $$UI_LIBS $$JPEG_LIBS $$SD_LIBS -lm"; \
	echo "[modernwm] Compiling native Wayland compositor against $$WLR_PKG..."; \
	"$(CC)" $$BUILD_CFLAGS -o "$(COMP_BIN)" $(COMP_SRC) "$(PROTO_C)" "$(LAYER_PROTO_C)" $(HARDEN_LDFLAGS) $$LIBS

launcher: $(LAUNCHER_BIN)

$(LAUNCHER_BIN): $(LAUNCHER_SRC)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	mkdir -p build
	@echo "[modernwm] Compiling CLI application launcher (modernwm-launcher)..."
	"$(CC)" $(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/common -Isrc/compositor -o "$(LAUNCHER_BIN)" $(LAUNCHER_SRC) $(HARDEN_LDFLAGS) -lm

mmenu: $(MMENU_BIN)

$(MMENU_BIN): $(MMENU_SRC) $(PROTO_C) $(LAYER_CLIENT_PROTO_H) $(LAYER_PROTO_C)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(PKG_CONFIG)" >/dev/null 2>&1 || { echo "[modernwm:error] $(PKG_CONFIG) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@if ! "$(PKG_CONFIG)" --exists wayland-client pangocairo cairo xkbcommon 2>/dev/null; then \
		echo "[modernwm:error] wayland-client, pangocairo, cairo, and xkbcommon are required for mmenu. Run 'make deps' first."; \
		exit 1; \
	fi; \
	PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wayland-protocols 2>/dev/null || true)"; \
	XDG_XML="$$PROTO_DIR/stable/xdg-shell/xdg-shell.xml"; \
	if [ ! -f "$$XDG_XML" ]; then \
		echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; \
		exit 1; \
	fi; \
	WLR_PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wlr-protocols 2>/dev/null || true)"; \
	LAYER_XML="$$WLR_PROTO_DIR/unstable/wlr-layer-shell-unstable-v1.xml"; \
	if [ ! -f "$$LAYER_XML" ]; then \
		LAYER_XML="src/compositor/protocols/wlr-layer-shell-unstable-v1.xml"; \
	fi; \
	mkdir -p build; \
	BUILD_CFLAGS="$(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/compositor -Isrc/common $$("$(PKG_CONFIG)" --cflags wayland-client pangocairo cairo xkbcommon)"; \
	LIBS="$$("$(PKG_CONFIG)" --libs wayland-client pangocairo cairo xkbcommon) -lm"; \
	echo "[modernwm] Compiling Wayland layer-shell system menu (mmenu)..."; \
	"$(CC)" $$BUILD_CFLAGS -o "$(MMENU_BIN)" $(MMENU_SRC) "$(PROTO_C)" "$(LAYER_PROTO_C)" $(HARDEN_LDFLAGS) $$LIBS

mlock: $(MLOCK_BIN)

$(MLOCK_BIN): $(MLOCK_SRC) $(EXT_LOCK_CLIENT_PROTO_H) $(EXT_LOCK_PROTO_C)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(PKG_CONFIG)" >/dev/null 2>&1 || { echo "[modernwm:error] $(PKG_CONFIG) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@if ! "$(PKG_CONFIG)" --exists wayland-client pangocairo cairo xkbcommon 2>/dev/null; then \
		echo "[modernwm:error] wayland-client, pangocairo, cairo, and xkbcommon are required for mlock. Run 'make deps' first."; \
		exit 1; \
	fi; \
	PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wayland-protocols 2>/dev/null || true)"; \
	EXT_LOCK_XML="$$PROTO_DIR/staging/ext-session-lock/ext-session-lock-v1.xml"; \
	if [ ! -f "$$EXT_LOCK_XML" ]; then \
		echo "[modernwm:error] wayland-protocols ext-session-lock-v1.xml not found. Run 'make deps' first."; \
		exit 1; \
	fi; \
	mkdir -p build; \
	JPEG_CFLAGS=""; JPEG_LIBS=""; \
	if "$(PKG_CONFIG)" --exists libjpeg 2>/dev/null; then \
		JPEG_CFLAGS="-DMODERNWM_HAS_LIBJPEG=1 $$("$(PKG_CONFIG)" --cflags libjpeg)"; \
		JPEG_LIBS="$$("$(PKG_CONFIG)" --libs libjpeg)"; \
	fi; \
	BUILD_CFLAGS="$(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -DMODERNWM_HAS_CAIRO_PANGO=1 -Isrc/compositor -Isrc/common -Isrc/waykey $$("$(PKG_CONFIG)" --cflags wayland-client pangocairo cairo xkbcommon) $$JPEG_CFLAGS"; \
	LIBS="$$("$(PKG_CONFIG)" --libs wayland-client pangocairo cairo xkbcommon) $$JPEG_LIBS -lpam -lm"; \
	echo "[modernwm] Compiling native Wayland PAM screen locker (mlock)..."; \
	"$(CC)" $$BUILD_CFLAGS -o "$(MLOCK_BIN)" $(MLOCK_SRC) "$(EXT_LOCK_PROTO_C)" $(HARDEN_LDFLAGS) $$LIBS

mnotify: $(MNOTIFY_BIN)

$(MNOTIFY_BIN): $(MNOTIFY_SRC) $(PROTO_C) $(LAYER_CLIENT_PROTO_H) $(LAYER_PROTO_C)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(PKG_CONFIG)" >/dev/null 2>&1 || { echo "[modernwm:error] $(PKG_CONFIG) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@if ! "$(PKG_CONFIG)" --exists wayland-client pangocairo cairo libsystemd 2>/dev/null; then \
		echo "[modernwm:error] wayland-client, pangocairo, cairo, and libsystemd are required for mnotify. Run 'make deps' first."; \
		exit 1; \
	fi; \
	PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wayland-protocols 2>/dev/null || true)"; \
	XDG_XML="$$PROTO_DIR/stable/xdg-shell/xdg-shell.xml"; \
	if [ ! -f "$$XDG_XML" ]; then \
		echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; \
		exit 1; \
	fi; \
	WLR_PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wlr-protocols 2>/dev/null || true)"; \
	LAYER_XML="$$WLR_PROTO_DIR/unstable/wlr-layer-shell-unstable-v1.xml"; \
	if [ ! -f "$$LAYER_XML" ]; then \
		LAYER_XML="src/compositor/protocols/wlr-layer-shell-unstable-v1.xml"; \
	fi; \
	mkdir -p build; \
	BUILD_CFLAGS="$(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/compositor -Isrc/common $$("$(PKG_CONFIG)" --cflags wayland-client pangocairo cairo libsystemd)"; \
	LIBS="$$("$(PKG_CONFIG)" --libs wayland-client pangocairo cairo libsystemd) -lm"; \
	echo "[modernwm] Compiling native Wayland + sd-bus notification daemon (mnotify)..."; \
	"$(CC)" $$BUILD_CFLAGS -o "$(MNOTIFY_BIN)" $(MNOTIFY_SRC) "$(PROTO_C)" "$(LAYER_PROTO_C)" $(HARDEN_LDFLAGS) $$LIBS

mshot: $(MSHOT_BIN)

$(MSHOT_BIN): $(MSHOT_SRC) $(PROTO_C) $(LAYER_CLIENT_PROTO_H) $(LAYER_PROTO_C) $(SCREENCOPY_CLIENT_PROTO_H) $(SCREENCOPY_PROTO_C)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(PKG_CONFIG)" >/dev/null 2>&1 || { echo "[modernwm:error] $(PKG_CONFIG) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@if ! "$(PKG_CONFIG)" --exists wayland-client cairo 2>/dev/null; then \
		echo "[modernwm:error] wayland-client and cairo are required for mshot. Run 'make deps' first."; \
		exit 1; \
	fi; \
	PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wayland-protocols 2>/dev/null || true)"; \
	XDG_XML="$$PROTO_DIR/stable/xdg-shell/xdg-shell.xml"; \
	if [ ! -f "$$XDG_XML" ]; then \
		echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; \
		exit 1; \
	fi; \
	WLR_PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wlr-protocols 2>/dev/null || true)"; \
	LAYER_XML="$$WLR_PROTO_DIR/unstable/wlr-layer-shell-unstable-v1.xml"; \
	if [ ! -f "$$LAYER_XML" ]; then \
		LAYER_XML="src/compositor/protocols/wlr-layer-shell-unstable-v1.xml"; \
	fi; \
	SC_XML="$$WLR_PROTO_DIR/unstable/wlr-screencopy-unstable-v1.xml"; \
	if [ ! -f "$$SC_XML" ]; then \
		SC_XML="src/compositor/protocols/wlr-screencopy-unstable-v1.xml"; \
	fi; \
	mkdir -p build; \
	BUILD_CFLAGS="$(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/compositor -Isrc/common $$("$(PKG_CONFIG)" --cflags wayland-client cairo)"; \
	LIBS="$$("$(PKG_CONFIG)" --libs wayland-client cairo) -lm"; \
	echo "[modernwm] Compiling native Wayland screenshot tool (mshot)..."; \
	"$(CC)" $$BUILD_CFLAGS -o "$(MSHOT_BIN)" $(MSHOT_SRC) "$(PROTO_C)" "$(LAYER_PROTO_C)" "$(SCREENCOPY_PROTO_C)" $(HARDEN_LDFLAGS) $$LIBS

mclip: $(MCLIP_BIN)

$(MCLIP_BIN): $(MCLIP_SRC) $(DATACTRL_CLIENT_PROTO_H) $(DATACTRL_PROTO_C)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(PKG_CONFIG)" >/dev/null 2>&1 || { echo "[modernwm:error] $(PKG_CONFIG) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@if ! "$(PKG_CONFIG)" --exists wayland-client 2>/dev/null; then \
		echo "[modernwm:error] wayland-client is required for mclip. Run 'make deps' first."; \
		exit 1; \
	fi; \
	WLR_PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wlr-protocols 2>/dev/null || true)"; \
	DC_XML="$$WLR_PROTO_DIR/unstable/wlr-data-control-unstable-v1.xml"; \
	if [ ! -f "$$DC_XML" ]; then \
		DC_XML="src/compositor/protocols/wlr-data-control-unstable-v1.xml"; \
	fi; \
	mkdir -p build; \
	BUILD_CFLAGS="$(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/compositor -Isrc/common $$("$(PKG_CONFIG)" --cflags wayland-client)"; \
	LIBS="$$("$(PKG_CONFIG)" --libs wayland-client)"; \
	echo "[modernwm] Compiling native Wayland clipboard & history manager (mclip)..."; \
	"$(CC)" $$BUILD_CFLAGS -o "$(MCLIP_BIN)" $(MCLIP_SRC) "$(DATACTRL_PROTO_C)" $(HARDEN_LDFLAGS) $$LIBS

mtrash: $(MTRASH_BIN)

$(MTRASH_BIN): $(MTRASH_SRC)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	mkdir -p build
	@echo "[modernwm] Compiling XDG Trash tool (mtrash)..."
	"$(CC)" $(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/common -o "$(MTRASH_BIN)" $(MTRASH_SRC) $(HARDEN_LDFLAGS)

msandbox: $(MSANDBOX_BIN)

$(MSANDBOX_BIN): $(MSANDBOX_SRC)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	mkdir -p build
	@echo "[modernwm] Compiling zero-dependency workspace sandbox runner (msandbox)..."
	"$(CC)" $(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/common -o "$(MSANDBOX_BIN)" $(MSANDBOX_SRC) $(HARDEN_LDFLAGS)

waykeyd: $(WAYKEYD_BIN)

$(WAYKEYD_BIN): $(WAYKEYD_SRC) $(PROTO_C) $(LAYER_CLIENT_PROTO_H) $(LAYER_PROTO_C)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(PKG_CONFIG)" >/dev/null 2>&1 || { echo "[modernwm:error] $(PKG_CONFIG) not found. Run 'make deps' first."; exit 1; }
	@command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 || { echo "[modernwm:error] $(WAYLAND_SCANNER) not found. Run 'make deps' first."; exit 1; }
	@if ! "$(PKG_CONFIG)" --exists wayland-client pangocairo cairo xkbcommon libsystemd libcrypto 2>/dev/null; then \
		echo "[modernwm:error] wayland-client, pangocairo, cairo, xkbcommon, libsystemd, and openssl-devel (libcrypto) are required for waykeyd. Run 'make deps' first."; \
		exit 1; \
	fi; \
	PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wayland-protocols 2>/dev/null || true)"; \
	XDG_XML="$$PROTO_DIR/stable/xdg-shell/xdg-shell.xml"; \
	if [ ! -f "$$XDG_XML" ]; then \
		echo "[modernwm:error] wayland-protocols xdg-shell.xml not found. Run 'make deps' first."; \
		exit 1; \
	fi; \
	WLR_PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wlr-protocols 2>/dev/null || true)"; \
	LAYER_XML="$$WLR_PROTO_DIR/unstable/wlr-layer-shell-unstable-v1.xml"; \
	if [ ! -f "$$LAYER_XML" ]; then \
		LAYER_XML="src/compositor/protocols/wlr-layer-shell-unstable-v1.xml"; \
	fi; \
	mkdir -p build; \
	BUILD_CFLAGS="$(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -DWAYKEY_USE_OPENSSL=1 -Isrc/waykey -Isrc/compositor -Isrc/common $$("$(PKG_CONFIG)" --cflags wayland-client pangocairo cairo xkbcommon libsystemd libcrypto)"; \
	LIBS="$$("$(PKG_CONFIG)" --libs wayland-client pangocairo cairo xkbcommon libsystemd libcrypto) -lm"; \
	echo "[modernwm] Compiling unified Polkit & Secret Service daemon (waykeyd)..."; \
	"$(CC)" $$BUILD_CFLAGS -o "$(WAYKEYD_BIN)" $(WAYKEYD_SRC) "$(PROTO_C)" "$(LAYER_PROTO_C)" $(HARDEN_LDFLAGS) $$LIBS

waykey-cli: $(WAYKEY_BIN)

$(WAYKEY_BIN): $(WAYKEY_SRC)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	mkdir -p build
	@SD_CFLAGS=""; SD_LIBS=""; \
	if command -v "$(PKG_CONFIG)" >/dev/null 2>&1 && "$(PKG_CONFIG)" --exists libsystemd 2>/dev/null; then \
		SD_CFLAGS="-DWAYKEY_HAS_SYSTEMD=1 $$("$(PKG_CONFIG)" --cflags libsystemd)"; \
		SD_LIBS="$$("$(PKG_CONFIG)" --libs libsystemd)"; \
	fi; \
	echo "[modernwm] Compiling waykey CLI (waykey)..."; \
	"$(CC)" $(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter -Isrc/waykey $$SD_CFLAGS -o "$(WAYKEY_BIN)" $(WAYKEY_SRC) $(HARDEN_LDFLAGS) $$SD_LIBS

pam-waykey: $(PAM_WAYKEY_SO)

$(PAM_WAYKEY_SO): $(PAM_WAYKEY_SRC)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	mkdir -p build
	@echo "[modernwm] Compiling Fedora PAM auto-unlock module (pam_waykey.so)..."
	"$(CC)" $(CPPFLAGS) $(CFLAGS) $(C_STD) -O2 -U_FORTIFY_SOURCE -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIC -shared -Wall -Wextra -Wno-unused-parameter -Isrc/waykey -o "$(PAM_WAYKEY_SO)" $(PAM_WAYKEY_SRC) $(LDFLAGS) -Wl,-z,relro,-z,now -lpam

waykey: waykeyd waykey-cli pam-waykey

config-cli: $(CFG_BIN)

$(CFG_BIN): $(CFG_SRC) $(CFG_GUI_SRC)
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found. Run 'make deps' first."; exit 1; }
	mkdir -p build
	@PROTO_DIR="$$("$(PKG_CONFIG)" --variable=pkgdatadir wayland-protocols 2>/dev/null || true)"; \
	XDG_XML="$$PROTO_DIR/stable/xdg-shell/xdg-shell.xml"; \
	if command -v "$(PKG_CONFIG)" >/dev/null 2>&1 && \
	   command -v "$(WAYLAND_SCANNER)" >/dev/null 2>&1 && \
	   [ -f "$$XDG_XML" ] && \
	   "$(PKG_CONFIG)" --exists wayland-client pangocairo cairo xkbcommon 2>/dev/null; then \
		$(MAKE) "$(CLIENT_PROTO_H)" "$(PROTO_C)"; \
		GUI_CFLAGS="-DMODERNWM_HAS_WAYLAND_GUI=1 -DMODERNWM_HAS_CAIRO_PANGO=1 -Isrc/compositor -Isrc/common -Isrc/mwm-config $$("$(PKG_CONFIG)" --cflags wayland-client pangocairo cairo xkbcommon)"; \
		GUI_LIBS="$$("$(PKG_CONFIG)" --libs wayland-client pangocairo cairo xkbcommon) -lm"; \
		if "$(PKG_CONFIG)" --exists libjpeg 2>/dev/null; then \
			GUI_CFLAGS="$$GUI_CFLAGS -DMODERNWM_HAS_LIBJPEG=1 $$("$(PKG_CONFIG)" --cflags libjpeg)"; \
			GUI_LIBS="$$GUI_LIBS $$("$(PKG_CONFIG)" --libs libjpeg)"; \
		fi; \
		echo "[modernwm] Compiling native Wayland configurator (mwm-config-cli)..."; \
		"$(CC)" $(C_STD) -O2 $(HARDEN_CFLAGS) -Wall -Wextra -Wno-unused-parameter $$GUI_CFLAGS -o "$(CFG_BIN)" $(CFG_SRC) $(CFG_GUI_SRC) "$(PROTO_C)" $(HARDEN_LDFLAGS) $$GUI_LIBS; \
	else \
		echo "[modernwm:error] mwm-config-cli requires Wayland GUI dependencies."; \
		echo "  Install wayland-client, wayland-protocols, pangocairo, cairo, xkbcommon (try 'make deps')."; \
		exit 1; \
	fi

native: compositor launcher mmenu mlock mnotify mshot mclip mtrash msandbox waykey config-cli
	@mkdir -p build && touch build/.native-stamp

build: native

deps:
	bash ./packaging/install.sh --deps-only

install-native: native
	install -Dm755 "$(COMP_BIN)" "$(DESTDIR)$(PREFIX)/bin/modernwm-compositor"
	install -Dm755 "$(LAUNCHER_BIN)" "$(DESTDIR)$(PREFIX)/bin/modernwm-launcher"
	install -Dm755 "$(MMENU_BIN)" "$(DESTDIR)$(PREFIX)/bin/mmenu"
	install -Dm755 "$(MLOCK_BIN)" "$(DESTDIR)$(PREFIX)/bin/mlock"
	install -Dm755 "$(MNOTIFY_BIN)" "$(DESTDIR)$(PREFIX)/bin/mnotify"
	install -Dm755 "$(MSHOT_BIN)" "$(DESTDIR)$(PREFIX)/bin/mshot"
	install -Dm755 "$(MCLIP_BIN)" "$(DESTDIR)$(PREFIX)/bin/mclip"
	install -Dm755 "$(MTRASH_BIN)" "$(DESTDIR)$(PREFIX)/bin/mtrash"
	install -Dm755 "$(MSANDBOX_BIN)" "$(DESTDIR)$(PREFIX)/bin/msandbox"
	install -Dm755 "$(WAYKEYD_BIN)" "$(DESTDIR)$(PREFIX)/bin/waykeyd"
	install -Dm755 "$(WAYKEY_BIN)" "$(DESTDIR)$(PREFIX)/bin/waykey"
	install -Dm755 "$(PAM_WAYKEY_SO)" "$(DESTDIR)$(PAM_DIR)/pam_waykey.so"
	install -Dm755 "$(CFG_BIN)" "$(DESTDIR)$(PREFIX)/bin/mwm-config-cli"
	install -Dm644 packaging/pam/mlock "$(DESTDIR)/etc/pam.d/mlock"
	install -Dm644 packaging/waykey/waykey-policy.json "$(DESTDIR)$(PREFIX)/share/modernwm/waykey-policy.json"
	install -Dm644 LICENSE "$(DESTDIR)$(PREFIX)/share/modernwm/LICENSE"
	install -d "$(DESTDIR)$(PREFIX)/share/modernwm/wallpapers"
	install -m644 assets/wallpapers/*.png "$(DESTDIR)$(PREFIX)/share/modernwm/wallpapers/"
	install -Dm755 packaging/bin/modernwm "$(DESTDIR)$(PREFIX)/bin/modernwm"
	install -Dm755 packaging/bin/modernwm-session "$(DESTDIR)$(PREFIX)/bin/modernwm-session"
	install -Dm644 packaging/systemd/user/modernwm-session.target "$(DESTDIR)$(PREFIX)/lib/systemd/user/modernwm-session.target"
	install -Dm644 packaging/wayland/modernwm.desktop "$(DESTDIR)$(PREFIX)/share/wayland-sessions/modernwm.desktop"
	install -Dm644 packaging/wayland/modernwm-portals.conf "$(DESTDIR)$(PREFIX)/share/xdg-desktop-portal/modernwm-portals.conf"
	install -Dm644 packaging/wayland/modernwm-app.desktop "$(DESTDIR)$(PREFIX)/share/applications/modernwm.desktop"
	install -Dm644 packaging/wayland/mwm-config-cli.desktop "$(DESTDIR)$(PREFIX)/share/applications/mwm-config-cli.desktop"
	install -Dm644 packaging/wayland/mlock.desktop "$(DESTDIR)$(PREFIX)/share/applications/mlock.desktop"
	install -d "$(DESTDIR)$(PREFIX)/share/fonts/modernwm"
	install -m644 assets/fonts/*.ttf assets/fonts/LICENSES.txt "$(DESTDIR)$(PREFIX)/share/fonts/modernwm/"
	install -d "$(DESTDIR)$(PREFIX)/share/fontconfig/conf.avail"
	sed 's#/usr/share/fonts/modernwm#$(PREFIX)/share/fonts/modernwm#g' packaging/wayland/99-modernwm-fonts.conf > "$(DESTDIR)$(PREFIX)/share/fontconfig/conf.avail/99-modernwm-fonts.conf"
	chmod 0644 "$(DESTDIR)$(PREFIX)/share/fontconfig/conf.avail/99-modernwm-fonts.conf"
	install -d "$(DESTDIR)/etc/fonts/conf.d"
	ln -sf "$(PREFIX)/share/fontconfig/conf.avail/99-modernwm-fonts.conf" "$(DESTDIR)/etc/fonts/conf.d/99-modernwm-fonts.conf"
	# Install manifest: record every path ModernWM actually installs so the
	# installer's clean path can remove exactly those files and nothing else
	# (audit FS-07). Paths are PREFIX-resolved (DESTDIR stripped) so the
	# manifest is valid both for direct installs and DESTDIR-staged RPM builds.
	install -d "$(DESTDIR)$(PREFIX)/share/modernwm"
	: > "$(DESTDIR)$(PREFIX)/share/modernwm/install-manifest"
	for f in \
	  bin/modernwm-compositor \
	  bin/modernwm-launcher \
	  bin/mmenu \
	  bin/mlock \
	  bin/mnotify \
	  bin/mshot \
	  bin/mclip \
	  bin/mtrash \
	  bin/msandbox \
	  bin/waykeyd \
	  bin/waykey \
	  bin/mwm-config-cli \
	  bin/modernwm \
	  bin/modernwm-session \
	  lib/systemd/user/modernwm-session.target \
	  share/wayland-sessions/modernwm.desktop \
	  share/xdg-desktop-portal/modernwm-portals.conf \
	  share/applications/modernwm.desktop \
	  share/applications/mwm-config-cli.desktop \
	  share/applications/mlock.desktop \
	  share/modernwm/LICENSE \
	  share/modernwm/waykey-policy.json \
	  share/fontconfig/conf.avail/99-modernwm-fonts.conf; do \
	  echo "$(PREFIX)/$$f" >> "$(DESTDIR)$(PREFIX)/share/modernwm/install-manifest"; \
	done
	# glob-installed assets — strip any DESTDIR staging prefix.
	find "$(DESTDIR)$(PREFIX)/share/modernwm/wallpapers" -type f 2>/dev/null \
	  | sed "s#^$(DESTDIR)##" >> "$(DESTDIR)$(PREFIX)/share/modernwm/install-manifest" || true
	find "$(DESTDIR)$(PREFIX)/share/fonts/modernwm" -type f 2>/dev/null \
	  | sed "s#^$(DESTDIR)##" >> "$(DESTDIR)$(PREFIX)/share/modernwm/install-manifest" || true
	# system-wide files outside PREFIX
	echo "/etc/pam.d/mlock" >> "$(DESTDIR)$(PREFIX)/share/modernwm/install-manifest"
	echo "/etc/fonts/conf.d/99-modernwm-fonts.conf" >> "$(DESTDIR)$(PREFIX)/share/modernwm/install-manifest"
	echo "$(PAM_DIR)/pam_waykey.so" >> "$(DESTDIR)$(PREFIX)/share/modernwm/install-manifest"
	@if [ -z "$(DESTDIR)" ] && command -v fc-cache >/dev/null 2>&1; then \
		fc-cache -f "$(PREFIX)/share/fonts/modernwm" >/dev/null 2>&1 || true; \
	fi
	@if [ -z "$(DESTDIR)" ] && command -v update-desktop-database >/dev/null 2>&1; then \
		update-desktop-database -q "$(PREFIX)/share/applications" >/dev/null 2>&1 || true; \
	fi
	@if [ -z "$(DESTDIR)" ] && command -v setcap >/dev/null 2>&1 && [ -x "$(PREFIX)/bin/modernwm-compositor" ]; then \
		setcap -r "$(PREFIX)/bin/modernwm-compositor" 2>/dev/null || true; \
	fi
	@if [ -z "$(DESTDIR)" ] && command -v restorecon >/dev/null 2>&1; then \
		restorecon -RF \
			"$(PREFIX)/bin/modernwm-compositor" \
			"$(PREFIX)/bin/modernwm" \
			"$(PREFIX)/bin/modernwm-session" \
			"$(PREFIX)/lib/systemd/user/modernwm-session.target" \
			"$(PREFIX)/bin/modernwm-launcher" \
			"$(PREFIX)/bin/mmenu" \
			"$(PREFIX)/bin/mlock" \
			"$(PREFIX)/bin/mnotify" \
			"$(PREFIX)/bin/mshot" \
			"$(PREFIX)/bin/mclip" \
			"$(PREFIX)/bin/msandbox" \
			"$(PREFIX)/bin/waykeyd" \
			"$(PREFIX)/bin/waykey" \
			"$(PAM_DIR)/pam_waykey.so" \
			"$(PREFIX)/bin/mwm-config-cli" \
			"/etc/pam.d/mlock" \
			"$(PREFIX)/share/wayland-sessions/modernwm.desktop" \
			"$(PREFIX)/share/xdg-desktop-portal/modernwm-portals.conf" \
			"$(PREFIX)/share/applications/modernwm.desktop" \
			"$(PREFIX)/share/applications/mwm-config-cli.desktop" \
			"$(PREFIX)/share/fonts/modernwm" \
			"$(PREFIX)/share/fontconfig/conf.avail/99-modernwm-fonts.conf" \
			"/etc/fonts/conf.d/99-modernwm-fonts.conf" \
			"$(PREFIX)/share/modernwm" >/dev/null 2>&1 || true; \
	fi

install: install-native

uninstall:
	@if [ -z "$(PREFIX)" ] || [ "$(PREFIX)" = "/" ]; then echo "[modernwm:error] Refusing uninstall with empty or root PREFIX." >&2; exit 1; fi
	rm -f "$(DESTDIR)$(PREFIX)/bin/modernwm-compositor"
	rm -f "$(DESTDIR)$(PREFIX)/bin/modernwm"
	rm -f "$(DESTDIR)$(PREFIX)/bin/modernwm-session"
	rm -f "$(DESTDIR)$(PREFIX)/bin/modernwm-launcher"
	rm -f "$(DESTDIR)$(PREFIX)/bin/mmenu"
	rm -f "$(DESTDIR)$(PREFIX)/bin/mlock"
	rm -f "$(DESTDIR)$(PREFIX)/bin/mnotify"
	rm -f "$(DESTDIR)$(PREFIX)/bin/mshot"
	rm -f "$(DESTDIR)$(PREFIX)/bin/mclip"
	rm -f "$(DESTDIR)$(PREFIX)/bin/mtrash"
	rm -f "$(DESTDIR)$(PREFIX)/bin/msandbox"
	rm -f "$(DESTDIR)$(PREFIX)/bin/waykeyd"
	rm -f "$(DESTDIR)$(PREFIX)/bin/waykey"
	rm -f "$(DESTDIR)$(PAM_DIR)/pam_waykey.so"
	rm -f "$(DESTDIR)$(PREFIX)/bin/mwm-config-cli"
	rm -f "$(DESTDIR)/etc/pam.d/mlock"
	rm -f "$(DESTDIR)$(PREFIX)/share/wayland-sessions/modernwm.desktop"
	rm -f "$(DESTDIR)$(PREFIX)/share/xdg-desktop-portal/modernwm-portals.conf"
	rm -f "$(DESTDIR)$(PREFIX)/share/applications/modernwm.desktop"
	rm -f "$(DESTDIR)$(PREFIX)/share/applications/mwm-config-cli.desktop"
	rm -f "$(DESTDIR)$(PREFIX)/share/applications/mlock.desktop"
	# modernwm.service was never shipped/installed; do not reference it.
	# The session unit that *is* shipped is modernwm-session.target.
	rm -f "$(DESTDIR)$(PREFIX)/lib/systemd/user/modernwm-session.target"
	rm -f "$(DESTDIR)/etc/fonts/conf.d/99-modernwm-fonts.conf"
	rm -f "$(DESTDIR)$(PREFIX)/share/fontconfig/conf.avail/99-modernwm-fonts.conf"
	rm -rf -- "$(DESTDIR)$(PREFIX)/share/fonts/modernwm"
	rm -rf -- "$(DESTDIR)$(PREFIX)/share/modernwm"
	@if [ -z "$(DESTDIR)" ] && command -v update-desktop-database >/dev/null 2>&1; then \
		update-desktop-database -q "$(PREFIX)/share/applications" >/dev/null 2>&1 || true; \
	fi
	@if [ -z "$(DESTDIR)" ] && command -v fc-cache >/dev/null 2>&1; then \
		fc-cache -f >/dev/null 2>&1 || true; \
	fi

clean-install:
	PREFIX="$(PREFIX)" bash ./packaging/install.sh --clean-only

fresh: clean-install build
	@if [ "$$(id -u)" -eq 0 ]; then \
		$(MAKE) install PREFIX="$(PREFIX)"; \
	else \
		sudo $(MAKE) install PREFIX="$(PREFIX)"; \
	fi

run: native
	MODERNWM_COMPOSITOR="$(CURDIR)/$(COMP_BIN)" bash ./packaging/bin/modernwm

config-run: config-cli
	./$(CFG_BIN)

test:
	@command -v "$(CC)" >/dev/null 2>&1 || { echo "[modernwm:error] $(CC) not found."; exit 1; }
	@mkdir -p build
	@SAN_FLAGS=""; \
	if printf 'int main(void){return 0;}\n' | "$(CC)" -x c -fsanitize=address,undefined -o build/.asan_probe - >/dev/null 2>&1; then \
		rm -f build/.asan_probe; \
		SAN_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"; \
		echo "[modernwm] Running C23 unit & fault-injection suite (ASan + UBSan + LSan)..."; \
	else \
		rm -f build/.asan_probe; \
		echo "[modernwm:warn] libasan/libubsan not installed; running C23 unit suite without sanitizers (install via: sudo dnf install libasan libubsan)"; \
	fi; \
	CRYPTO_CFLAGS="-DWAYKEY_ALLOW_TEST_CRYPTO=1 -DWAYKEY_BUILD_TEST=1"; CRYPTO_LIBS=""; \
	if command -v "$(PKG_CONFIG)" >/dev/null 2>&1 && "$(PKG_CONFIG)" --exists libcrypto 2>/dev/null; then \
		CRYPTO_CFLAGS="-DWAYKEY_USE_OPENSSL=1 $$("$(PKG_CONFIG)" --cflags libcrypto)"; \
		CRYPTO_LIBS="$$("$(PKG_CONFIG)" --libs libcrypto)"; \
	fi; \
	"$(CC)" $(C_STD) -O1 $$SAN_FLAGS -Wall -Wextra -Wno-unused-parameter -Werror $$CRYPTO_CFLAGS -Isrc/common -Isrc/compositor -Isrc/waykey \
		tests/test_modernwm.c src/common/modernwm-img.c $(COMMON_SRC) \
		src/waykey/waykey_common.c src/waykey/waykey_policy.c src/waykey/waykey_vault.c $$CRYPTO_LIBS -lm -o build/test_modernwm && \
	if [ -n "$$SAN_FLAGS" ]; then \
		ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ./build/test_modernwm; \
	else \
		./build/test_modernwm; \
	fi

mutate:
	@python3 tests/run_mutation_tests.py

tarball:
	@tmpdir="$$(mktemp -d)"; \
	stage="$$tmpdir/$(PKG_NAME)-$(PKG_VER)"; \
	mkdir -p "$$stage"; \
	for item in LICENSE README.md USER_GUIDE.md Makefile .gitignore assets packaging src tests; do \
		if [ -e "$$item" ]; then cp -a "$$item" "$$stage/"; fi; \
	done; \
	rm -f "$$stage/src/compositor/xdg-shell-protocol.h" "$$stage/src/compositor/xdg-shell-client-protocol.h" "$$stage/src/compositor/xdg-shell-protocol.c" \
	      "$$stage/src/compositor/wlr-layer-shell-unstable-v1-protocol.h" "$$stage/src/compositor/wlr-layer-shell-unstable-v1-client-protocol.h" \
	      "$$stage/src/compositor/wlr-layer-shell-unstable-v1-protocol.c" \
	      "$$stage/src/compositor/ext-session-lock-v1-client-protocol.h" "$$stage/src/compositor/ext-session-lock-v1-protocol.c" \
	      "$$stage/src/compositor/wlr-screencopy-unstable-v1-client-protocol.h" "$$stage/src/compositor/wlr-screencopy-unstable-v1-protocol.c" \
	      "$$stage/src/compositor/wlr-data-control-unstable-v1-client-protocol.h" "$$stage/src/compositor/wlr-data-control-unstable-v1-protocol.c"; \
	tar -C "$$tmpdir" -czf "$(CURDIR)/$(TARBALL)" "$(PKG_NAME)-$(PKG_VER)"; \
	rm -rf -- "$$tmpdir"; \
	echo "[modernwm] Created $(TARBALL)"

rpm: tarball
	@command -v rpmbuild >/dev/null 2>&1 || { echo "[modernwm:error] rpmbuild not found. Install rpm-build first."; exit 1; }
	@mkdir -p "$(HOME)/rpmbuild/"{BUILD,RPMS,SOURCES,SPECS,SRPMS}
	cp "$(CURDIR)/$(TARBALL)" "$(HOME)/rpmbuild/SOURCES/$(TARBALL)"
	cp "$(CURDIR)/packaging/fedora/modernwm.spec" "$(HOME)/rpmbuild/SPECS/modernwm.spec"
	rpmbuild -ba "$(HOME)/rpmbuild/SPECS/modernwm.spec"
	@echo "[modernwm] Native RPM packages written under $(HOME)/rpmbuild/RPMS/"

clean:
	rm -rf -- build \
		"$(PROTO_H)" "$(CLIENT_PROTO_H)" "$(PROTO_C)" \
		"$(LAYER_PROTO_H)" "$(LAYER_CLIENT_PROTO_H)" "$(LAYER_PROTO_C)" \
		"$(EXT_LOCK_CLIENT_PROTO_H)" "$(EXT_LOCK_PROTO_C)" \
		"$(SCREENCOPY_CLIENT_PROTO_H)" "$(SCREENCOPY_PROTO_C)" \
		"$(DATACTRL_CLIENT_PROTO_H)" "$(DATACTRL_PROTO_C)" \
		"$(TARBALL)"
