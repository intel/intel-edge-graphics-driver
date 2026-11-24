# SPDX-License-Identifier: MIT
# Copyright (C) 2026 Intel Corporation
#
# test/opengles/mesa/Makefile
#
# Before building the OpenGL ES test applications this Makefile will:
#   1. Clone Mesa at MESA_TAG (if not already present).
#   2. Apply the IEGD OpenGL ES patch on top of that tag (if not already applied).
#   3. Configure and build the Intel iris Gallium driver with meson/ninja.
#   4. Install it under mesa-install/ (local to this directory).
#
# The resulting iris driver and EGL/GBM libraries are used at runtime via
# LD_LIBRARY_PATH and GBM_BACKENDS_PATH.
#
# Usage:
#   make              - clone Mesa, apply patch, build and install
#   make mesa-clean   - remove mesa/, mesa-build/, mesa-install/
#   make distclean    - clean everything

MAKE += --no-print-directory

# ── Mesa configuration ────────────────────────────────────────────────────────
MESA_URL     := https://gitlab.freedesktop.org/mesa/mesa.git
MESA_TAG     := mesa-26.1.1
MESA_PATCH   := 0001-iris-gbm-egl-wayland-add-IEGD-dev-iegd-OpenGL-ES-Wes.patch

# INTEL_KMD_TYPE_IEGD groundwork: the KMD probe, the shared intel/common
# switches and the Tile-64-Xe2 modifier, kept separate because it is what any
# IEGD Mesa backend needs.  Applied before the iris patch.
MESA_COMMON_PATCH := $(abspath $(CURDIR)/../../mesa-common/0001-intel-add-INTEL_KMD_TYPE_IEGD-and-the-IEGD-Tile-64-X.patch)

MESA_DIR     := $(CURDIR)/mesa
MESA_BUILD   := $(CURDIR)/mesa-build
MESA_INSTALL := $(CURDIR)/mesa-install

# The IEGD backends compile against this repository's UAPI headers.
IEGD_CMN     := $(abspath $(CURDIR)/../../../cmn)

# Sentinel stamp files — each phase creates one on success.
MESA_PATCHED_STAMP := $(MESA_DIR)/.iegd-patched
MESA_BUILT_STAMP   := $(MESA_BUILD)/.iegd-installed

# ── Build environment ─────────────────────────────────────────────────────────
# If WLD is set in the environment, prepend its pkgconfig paths so that
# out-of-tree dependencies are found by meson.
# Defaults to /usr (system-wide pkg-config paths).
WLD              ?= /usr
MESA_PKG_CONFIG  := $(WLD)/lib64/pkgconfig:$(WLD)/share/pkgconfig

# Set to 1 to allow advancing the system clock when NFS clock skew is
# detected without an interactive prompt.
ALLOW_CLOCK_SYNC ?= 0

# ── Top-level target ──────────────────────────────────────────────────────────
all: $(MESA_BUILT_STAMP)

# ── Phase 1: clone Mesa and apply the IEGD OpenGL ES patch ───────────────────
#
# Check each patch independently so a retry can resume after the groundwork
# commit applied but the OpenGL ES patch failed.
#
# The Mesa build reads iegd_ioctl.h and iegd_types.h straight out of this
# repository's cmn/ directory, via -Diegd-headers below, rather than carrying
# copies of those headers inside the Mesa tree.
$(MESA_PATCHED_STAMP):
	@if [ ! -d "$(MESA_DIR)/.git" ]; then \
		echo "Cloning Mesa $(MESA_TAG) from $(MESA_URL)..."; \
		git clone --depth=1 --branch $(MESA_TAG) $(MESA_URL) $(MESA_DIR); \
	fi
	@set -eu; \
	 am_dir="$$(git -C "$(MESA_DIR)" rev-parse --absolute-git-dir)/rebase-apply"; \
	 if [ -f "$$am_dir/applying" ]; then \
		echo "Aborting incomplete previous Mesa patch application..."; \
		git -C "$(MESA_DIR)" am --abort; \
	 fi; \
	 common_applied=0; patch_applied=0; \
	 if git -C "$(MESA_DIR)" log --format=%s | grep -Fq "intel: add INTEL_KMD_TYPE_IEGD and the IEGD Tile-64-Xe2 modifier"; then common_applied=1; fi; \
	 if git -C "$(MESA_DIR)" log --format=%s | grep -Fq "iris/gbm/egl/wayland: add IEGD (/dev/iegd) OpenGL ES"; then patch_applied=1; fi; \
	 if [ "$$patch_applied" -eq 1 ] && [ "$$common_applied" -eq 0 ]; then \
		echo "ERROR: Mesa OpenGL ES patch is present without its required groundwork commit."; \
		exit 1; \
	 fi; \
	 if [ "$$common_applied" -eq 0 ]; then \
		echo "Applying IEGD Mesa groundwork patch..."; \
		git -C "$(MESA_DIR)" am "$(MESA_COMMON_PATCH)"; \
	 fi; \
	 if [ "$$patch_applied" -eq 0 ]; then \
		echo "Applying IEGD OpenGL ES patch..."; \
		git -C "$(MESA_DIR)" am "$(CURDIR)/$(MESA_PATCH)"; \
	 fi
	@touch $@

# ── Phase 2: configure, build and install Mesa ────────────────────────────────
#
# Builds the Intel iris Gallium driver with GBM/EGL/Wayland/X11 support and
# the llvmpipe software fallback.  The ANV Vulkan driver is included so the
# full Intel driver stack is present in one install prefix.
#
# Clock-skew guard: detect NFS filesystem clock skew and either abort or
# advance the system clock depending on ALLOW_CLOCK_SYNC.
$(MESA_BUILT_STAMP): $(MESA_PATCHED_STAMP)
	@mkdir -p "$(MESA_BUILD)"
	@TMP=$$(mktemp "$(MESA_BUILD)/.clocktest-XXXXXX"); \
	 FS_TIME=$$(stat -c %Y "$$TMP" 2>/dev/null || echo 0); \
	 SYS_TIME=$$(date +%s); \
	 rm -f "$$TMP"; \
	 SKEW=$$(( FS_TIME - SYS_TIME )); \
	 if [ "$$SKEW" -gt 1 ]; then \
		echo ""; \
		echo "ERROR: build filesystem clock is $$SKEW s ahead of the system clock."; \
		echo "  meson/ninja will abort with 'clock skew detected' without a correction."; \
		echo "  Fix the NFS server time, or rerun with ALLOW_CLOCK_SYNC=1 to allow"; \
		echo "  advancing the system clock (affects all processes: TLS, caches, etc.)."; \
		echo ""; \
		if [ "$(ALLOW_CLOCK_SYNC)" = "1" ]; then \
			echo "Advancing system clock by $$SKEW s (ALLOW_CLOCK_SYNC=1)..."; \
			date -s "@$$(( SYS_TIME + SKEW + 1 ))" > /dev/null; \
		else \
			exit 1; \
		fi; \
	 fi
	@if [ ! -f "$(MESA_BUILD)/build.ninja" ]; then \
		echo "Configuring Mesa (iris Gallium, OpenGL ES, release)..."; \
		CFLAGS="$(CFLAGS)" PKG_CONFIG_PATH="$(MESA_PKG_CONFIG)" \
		meson setup "$(MESA_BUILD)" "$(MESA_DIR)" \
			--prefix="$(MESA_INSTALL)" \
			--buildtype=release \
			-Dplatforms=x11,wayland \
			-Dvulkan-drivers=intel \
			-Dgallium-drivers=iris,llvmpipe \
			-Dglx=dri \
			-Dglx-direct=true \
			-Degl=enabled \
			-Dopengl=true \
			-Dgles1=enabled \
			-Dgles2=enabled \
			-Dshared-glapi=enabled \
			-Dgbm=enabled \
			-Dlibunwind=disabled \
			-Dtools=nir,glsl \
			-Diegd-headers="$(IEGD_CMN)"; \
	fi
	@# NFS with root_squash blocks ld from opening thin-archive members via
	@# O_NOATIME.  Convert all thin archives to fat archives before linking.
	@if grep -q 'csrDT' "$(MESA_BUILD)/build.ninja" 2>/dev/null; then \
		echo "Patching build.ninja: disabling thin archives (NFS root_squash workaround)..."; \
		sed -i 's/csrDT/csrD/g' "$(MESA_BUILD)/build.ninja"; \
	fi
	@echo "Building and installing Mesa (iris/EGL/GBM)..."
	ninja -C "$(MESA_BUILD)" -j8 install
	@touch $@

# ── Housekeeping ──────────────────────────────────────────────────────────────
mesa-clean:
	@echo "Removing mesa/, mesa-build/, mesa-install/..."
	rm -rf "$(MESA_DIR)" "$(MESA_BUILD)" "$(MESA_INSTALL)"

distclean: mesa-clean

.PHONY: all mesa-clean distclean
