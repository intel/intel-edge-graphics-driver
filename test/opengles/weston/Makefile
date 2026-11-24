# SPDX-License-Identifier: MIT
# Copyright (C) 2026 Intel Corporation
#
# test/opengles/weston/Makefile
#
# Clones Weston at WESTON_TAG (15.0.0), applies the IEGD backend patch,
# builds and installs Weston with the IEGD backend enabled.
#
# Usage:
#   make               - clone Weston, apply patch, build and install
#   make weston-clean  - remove weston/, weston-build/, weston-install/
#   make distclean     - alias for weston-clean

MAKE += --no-print-directory

# ── Weston configuration ──────────────────────────────────────────────────────
WESTON_URL     := https://gitlab.freedesktop.org/wayland/weston.git
WESTON_TAG     := 15.0.0
WESTON_PATCH   := 0001-iegd-add-IEGD-dev-iegd-Weston-compositor-backend.patch

WESTON_DIR     := $(CURDIR)/weston
WESTON_BUILD   := $(CURDIR)/weston-build
WESTON_INSTALL := $(CURDIR)/weston-install

# Sentinel stamp files.
WESTON_PATCHED_STAMP := $(WESTON_DIR)/.iegd-patched
WESTON_BUILT_STAMP   := $(WESTON_BUILD)/.iegd-installed

# ── Build environment ─────────────────────────────────────────────────────────
# Point pkg-config at the Mesa install produced by test/opengles/mesa/Makefile
# so that Weston picks up the IEGD-patched EGL/GBM libraries.
MESA_INSTALL       ?= $(abspath $(CURDIR)/../mesa/mesa-install)
WESTON_PKG_CONFIG  := $(MESA_INSTALL)/lib64/pkgconfig:$(MESA_INSTALL)/share/pkgconfig:/usr/lib64/pkgconfig:/usr/share/pkgconfig

# The IEGD backend includes iegd_ioctl.h from this repository's cmn/ directory.
IEGD_CMN           := $(abspath $(CURDIR)/../../../cmn)

ALLOW_CLOCK_SYNC ?= 0

# ── Top-level target ──────────────────────────────────────────────────────────
all: $(WESTON_BUILT_STAMP)

# ── Phase 1: clone Weston and apply the IEGD backend patch ───────────────────
$(WESTON_PATCHED_STAMP):
	@if [ ! -d "$(WESTON_DIR)/.git" ]; then \
		echo "Cloning Weston $(WESTON_TAG) from $(WESTON_URL)..."; \
		git clone --depth=1 --branch $(WESTON_TAG) $(WESTON_URL) $(WESTON_DIR); \
	fi
	@if ! git -C "$(WESTON_DIR)" log --oneline | grep -q "iegd.*IEGD\|IEGD.*iegd"; then \
		echo "Applying IEGD Weston backend patch..."; \
		git -C "$(WESTON_DIR)" am "$(CURDIR)/$(WESTON_PATCH)"; \
	else \
		echo "IEGD Weston patch already applied — skipping."; \
	fi
	@touch $@

# ── Phase 2: configure, build and install Weston ─────────────────────────────
$(WESTON_BUILT_STAMP): $(WESTON_PATCHED_STAMP)
	@mkdir -p "$(WESTON_BUILD)"
	@TMP=$$(mktemp "$(WESTON_BUILD)/.clocktest-XXXXXX"); \
	 FS_TIME=$$(stat -c %Y "$$TMP" 2>/dev/null || echo 0); \
	 SYS_TIME=$$(date +%s); \
	 rm -f "$$TMP"; \
	 SKEW=$$(( FS_TIME - SYS_TIME )); \
	 if [ "$$SKEW" -gt 1 ]; then \
		echo ""; \
		echo "ERROR: build filesystem clock is $$SKEW s ahead of the system clock."; \
		if [ "$(ALLOW_CLOCK_SYNC)" = "1" ]; then \
			echo "Advancing system clock by $$SKEW s (ALLOW_CLOCK_SYNC=1)..."; \
			date -s "@$$(( SYS_TIME + SKEW + 1 ))" > /dev/null; \
		else \
			exit 1; \
		fi; \
	 fi
	@if [ ! -f "$(WESTON_BUILD)/build.ninja" ]; then \
		echo "Configuring Weston (with IEGD backend, release)..."; \
		PKG_CONFIG_PATH="$(WESTON_PKG_CONFIG)" \
		meson setup "$(WESTON_BUILD)" "$(WESTON_DIR)" \
			--prefix="$(WESTON_INSTALL)" \
			--buildtype=release \
			-Dbackend-iegd=true \
			-Dbackend-drm=true \
			-Dbackend-headless=false \
			-Dbackend-pipewire=false \
			-Dbackend-rdp=false \
			-Dbackend-vnc=false \
			-Dbackend-wayland=false \
			-Dbackend-x11=false \
			-Drenderer-gl=true \
			-Drenderer-vulkan=false \
			-Dtools= \
			-Dcolor-management-lcms=false \
			-Dremoting=false \
			-Dpipewire=false \
			-Dxwayland=false \
			-Ddoc=false \
			-Diegd-headers="$(IEGD_CMN)"; \
	fi
	@echo "Building and installing Weston..."
	ninja -C "$(WESTON_BUILD)" -j8 install
	@touch $@

# ── Housekeeping ──────────────────────────────────────────────────────────────
weston-clean:
	@echo "Removing weston/, weston-build/, weston-install/..."
	rm -rf "$(WESTON_DIR)" "$(WESTON_BUILD)" "$(WESTON_INSTALL)"

distclean: weston-clean

.PHONY: all weston-clean distclean
