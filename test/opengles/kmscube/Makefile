# SPDX-License-Identifier: MIT
# Copyright (C) 2026 Intel Corporation
#
# test/opengles/kmscube/Makefile
#
# Clones kmscube from the upstream freedesktop.org repository (master branch),
# applies the IEGD GBM/EGL display patch, builds and installs the binary.
#
# Usage:
#   make                - clone kmscube, apply patch, build and install
#   make kmscube-clean  - remove kmscube/, kmscube-build/, kmscube-install/
#   make distclean      - alias for kmscube-clean

MAKE += --no-print-directory

# ── kmscube configuration ─────────────────────────────────────────────────────
KMSCUBE_URL     := https://gitlab.freedesktop.org/mesa/kmscube.git
KMSCUBE_BRANCH  := master
KMSCUBE_PATCH   := 0001-kmscube-add-IEGD-dev-iegd-display-support-via-standa.patch

KMSCUBE_DIR     := $(CURDIR)/kmscube
KMSCUBE_BUILD   := $(CURDIR)/kmscube-build
KMSCUBE_INSTALL := $(CURDIR)/kmscube-install

# Sentinel stamp files.
KMSCUBE_PATCHED_STAMP := $(KMSCUBE_DIR)/.iegd-patched
KMSCUBE_BUILT_STAMP   := $(KMSCUBE_BUILD)/.iegd-installed

# ── Build environment ─────────────────────────────────────────────────────────
# Point pkg-config at the Mesa install produced by test/opengles/mesa/Makefile
# so that kmscube picks up the IEGD-patched GBM/EGL libraries.
MESA_INSTALL     ?= $(abspath $(CURDIR)/../mesa/mesa-install)
KMSCUBE_PKG_CONFIG := $(MESA_INSTALL)/lib64/pkgconfig:$(MESA_INSTALL)/share/pkgconfig:/usr/lib64/pkgconfig:/usr/share/pkgconfig

# kmscube includes iegd_ioctl.h for the IEGD scanout modifier.
IEGD_CMN         := $(abspath $(CURDIR)/../../../cmn)

ALLOW_CLOCK_SYNC ?= 0

# ── Top-level target ──────────────────────────────────────────────────────────
all: $(KMSCUBE_BUILT_STAMP)

# ── Phase 1: clone kmscube and apply the IEGD patch ──────────────────────────
$(KMSCUBE_PATCHED_STAMP):
	@if [ ! -d "$(KMSCUBE_DIR)/.git" ]; then \
		echo "Cloning kmscube ($(KMSCUBE_BRANCH)) from $(KMSCUBE_URL)..."; \
		git clone --depth=1 --branch $(KMSCUBE_BRANCH) $(KMSCUBE_URL) $(KMSCUBE_DIR); \
	fi
	@if ! git -C "$(KMSCUBE_DIR)" log --oneline | grep -q "IEGD.*iegd"; then \
		echo "Applying IEGD kmscube patch..."; \
		git -C "$(KMSCUBE_DIR)" am "$(CURDIR)/$(KMSCUBE_PATCH)"; \
	else \
		echo "IEGD kmscube patch already applied — skipping."; \
	fi
	@touch $@

# ── Phase 2: configure, build and install kmscube ────────────────────────────
$(KMSCUBE_BUILT_STAMP): $(KMSCUBE_PATCHED_STAMP)
	@mkdir -p "$(KMSCUBE_BUILD)"
	@TMP=$$(mktemp "$(KMSCUBE_BUILD)/.clocktest-XXXXXX"); \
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
	@if [ ! -f "$(KMSCUBE_BUILD)/build.ninja" ]; then \
		echo "Configuring kmscube..."; \
		PKG_CONFIG_PATH="$(KMSCUBE_PKG_CONFIG)" \
		meson setup "$(KMSCUBE_BUILD)" "$(KMSCUBE_DIR)" \
			--prefix="$(KMSCUBE_INSTALL)" \
			--buildtype=release \
			-Diegd-headers="$(IEGD_CMN)"; \
	fi
	@echo "Building and installing kmscube..."
	ninja -C "$(KMSCUBE_BUILD)" -j8 install
	@touch $@

# ── Housekeeping ──────────────────────────────────────────────────────────────
kmscube-clean:
	@echo "Removing kmscube/, kmscube-build/, kmscube-install/..."
	rm -rf "$(KMSCUBE_DIR)" "$(KMSCUBE_BUILD)" "$(KMSCUBE_INSTALL)"

distclean: kmscube-clean

.PHONY: all kmscube-clean distclean
