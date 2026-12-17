# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation

# Phony targets for cleanliness and utility
.PHONY: all clean test debug sparse sparse-full coccicheck coccicheck-patch coccicheck-context check print-kdir help install uninstall clang-tidy clang-tidy-fix doxygen configurator \
	menuconfig config defconfig oldconfig olddefconfig savedefconfig alldefconfig allnoconfig allyesconfig mrproper distclean

MAKE += --no-print-directory
obj-m += iegd.o

KDIR ?= /lib/modules/$(shell uname -r)/build

# When invoked by kbuild the CWD is the kernel source tree, so use
# $(src) (module source dir) as the base and strip it back off.
_MODSRC := $(if $(src),$(src),$(CURDIR))

# Path of the driver's own configuration.  This is deliberately not
# KCONFIG_CONFIG: that is the kernel build system's variable for the *kernel*
# configuration, and handing it to "make -C $(KDIR)" makes kbuild check (and,
# on some trees, syncconfig) the driver's .config as if it were the kernel's.
# KCONFIG_CONFIG is only ever set in the environment of conf/mconf below, which
# is the interface those tools read.
IEGD_KCONFIG_CONFIG ?= $(_MODSRC)/.config

# Normalise IEGD_KCONFIG_CONFIG to an absolute path, resolving a relative value
# against the module source dir rather than whatever the current make's CWD
# happens to be.  "make IEGD_KCONFIG_CONFIG=myconfig" is resolved by the top-level
# make in this directory, but kbuild re-parses this file for the recursive
# modules build; a relative value that the recursion resolved differently
# would silently miss the file and fall back to the all-features defaults,
# leaving the compiled objects and the -DIEGD_ENABLE_* macros disagreeing with
# the selected configuration.  override is required because a value given on
# the command line is otherwise immutable.
override IEGD_KCONFIG_CONFIG := $(abspath $(if $(filter /%,$(IEGD_KCONFIG_CONFIG)),$(IEGD_KCONFIG_CONFIG),$(_MODSRC)/$(IEGD_KCONFIG_CONFIG)))

CONF ?= $(KDIR)/scripts/kconfig/conf
MCONF ?= $(KDIR)/scripts/kconfig/mconf

# Goals that must not touch the configuration:
#   * the *config targets manage it themselves;
#   * informational / cleanup targets must have no side effects ("make clean"
#     keeps an existing .config and must not create a missing one);
#   * targets that never reach kbuild and so never consume IEGD_ENABLE_*.
#     "test" builds the programs under test/, install/uninstall just move
#     iegd.ko, doxygen and configurator do not compile the driver, and
#     run-clang-tidy.sh supplies its own -DIEGD_ENABLE_* values.  Requiring a
#     configuration for these would make them fail wherever the kconfig tools
#     are unavailable, for no benefit.
#
# Everything else -- all, debug, sparse, coccicheck and friends -- does invoke
# kbuild with the config-derived source lists and ccflags, so it bootstraps.
# This stays a denylist rather than an allowlist on purpose: a target missing
# from an allowlist would silently build with the all-features defaults instead
# of the selected configuration, which is a far worse failure than the spurious
# bootstrap a missing denylist entry causes.
NO_CONFIG_GOALS := %config help clean mrproper distclean print-kdir \
	test install uninstall clang-tidy clang-tidy-fix doxygen configurator

# kbuild re-parses this file with no goals of our own (KERNELRELEASE set) for
# both "modules" and "clean"; the top-level invocation has already bootstrapped
# the configuration by then, so never generate one from a kbuild recursion.
ifeq ($(KERNELRELEASE),)
_NEEDS_CONFIG := $(filter-out $(NO_CONFIG_GOALS),$(if $(MAKECMDGOALS),$(MAKECMDGOALS),all))
else
_NEEDS_CONFIG :=
endif

# Auto-generate .config from defconfig if not present.  The flag values below
# are needed at parse time, so this cannot be expressed as a prerequisite;
# gate it on the goals instead so only build-related targets bootstrap it.
#
# Every failure here is fatal: silently continuing would fall through to the
# all-features defaults below and build something that does not match the
# requested configuration, while hiding the real setup problem.  "cp defconfig
# $(IEGD_KCONFIG_CONFIG)" is a valid escape hatch — defconfig and .config use the
# same CONFIG_x=y syntax, so a tree without the kconfig tools can still build a
# configured module.
ifneq ($(_NEEDS_CONFIG),)
ifeq ($(wildcard $(IEGD_KCONFIG_CONFIG)),)

ifeq ($(shell [ -x $(CONF) ] && echo ok),)
$(error No configuration at $(IEGD_KCONFIG_CONFIG) and $(CONF) is missing or not executable. \
Install the kernel headers/source providing scripts/kconfig/conf for $(KDIR), \
set CONF=<path to conf>, or seed a configuration with "cp $(_MODSRC)/defconfig $(IEGD_KCONFIG_CONFIG)")
endif

_CONF_STATUS := $(shell KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --defconfig=$(_MODSRC)/defconfig \
	$(_MODSRC)/Kconfig >/dev/null 2>&1; echo $$?)
ifneq ($(_CONF_STATUS),0)
$(error Failed to generate $(IEGD_KCONFIG_CONFIG) from $(_MODSRC)/defconfig ($(CONF) exited $(_CONF_STATUS)). \
Re-run "$(CONF) --defconfig=$(_MODSRC)/defconfig $(_MODSRC)/Kconfig" to see the error)
endif

ifeq ($(wildcard $(IEGD_KCONFIG_CONFIG)),)
$(error $(CONF) reported success but did not create $(IEGD_KCONFIG_CONFIG))
endif

endif
endif

# Load Kconfig configuration if present
-include $(IEGD_KCONFIG_CONFIG)

IEGD_FEATURES := HDMI DP SYSFS EDID RENDER PTL TGL TGL_DKL TGL_COMBO OPENGL_FEATURES

ifneq ($(wildcard $(IEGD_KCONFIG_CONFIG)),)
# The configuration is authoritative.  An IEGD_ENABLE_* value from the command
# line or environment would bypass both the Kconfig dependencies (e.g.
# OPENGL_FEATURES without RENDER) and the configurator's constrain_kconfig(),
# which prunes sources from a bundle and removes the symbol's prompt -- so
# "make IEGD_ENABLE_HDMI=1" in a DP-only bundle would select HDMI with
# hdmi.c gone.  Reject such an override outright rather than silently ignoring
# it, which would build something other than what was asked for.  Only the
# top-level parse checks; a kbuild recursion inherits the same command line.
#
# The CONFIG_IEGD_ENABLE_* values themselves are guarded first, since the
# IEGD_ENABLE_* check and derivation trust them.  A command-line value wins
# over the assignment in the included .config, and an environment value
# survives wherever .config disables the symbol (that is only a "# ... is not
# set" comment, so nothing reassigns it).  When .config does assign it, origin
# is "file" and the value is the configuration's own, so only genuinely
# external values are caught.  These are always rejected, even when they match:
# the configuration's real value is no longer observable to compare against.
ifneq ($(_NEEDS_CONFIG),)
$(foreach f,$(IEGD_FEATURES),\
  $(if $(filter command environment override,$(origin CONFIG_IEGD_ENABLE_$(f))),\
    $(error CONFIG_IEGD_ENABLE_$(f) is set from the $(origin CONFIG_IEGD_ENABLE_$(f)), \
which overrides $(IEGD_KCONFIG_CONFIG). Features are selected through Kconfig only; \
unset it and use "make menuconfig" (or another *config target) instead)))
$(foreach f,$(IEGD_FEATURES),\
  $(if $(filter command environment override,$(origin IEGD_ENABLE_$(f))),\
    $(if $(filter-out $(if $(filter y,$(CONFIG_IEGD_ENABLE_$(f))),1,0),$(IEGD_ENABLE_$(f))),\
      $(error IEGD_ENABLE_$(f)=$(IEGD_ENABLE_$(f)) conflicts with CONFIG_IEGD_ENABLE_$(f) in \
$(IEGD_KCONFIG_CONFIG). Features are selected through Kconfig only; change it with \
"make menuconfig" (or another *config target) instead))))
endif

override IEGD_ENABLE_HDMI := $(if $(filter y,$(CONFIG_IEGD_ENABLE_HDMI)),1,0)
override IEGD_ENABLE_DP := $(if $(filter y,$(CONFIG_IEGD_ENABLE_DP)),1,0)
override IEGD_ENABLE_SYSFS := $(if $(filter y,$(CONFIG_IEGD_ENABLE_SYSFS)),1,0)
override IEGD_ENABLE_EDID := $(if $(filter y,$(CONFIG_IEGD_ENABLE_EDID)),1,0)
override IEGD_ENABLE_RENDER := $(if $(filter y,$(CONFIG_IEGD_ENABLE_RENDER)),1,0)
override IEGD_ENABLE_PTL := $(if $(filter y,$(CONFIG_IEGD_ENABLE_PTL)),1,0)
override IEGD_ENABLE_TGL := $(if $(filter y,$(CONFIG_IEGD_ENABLE_TGL)),1,0)
override IEGD_ENABLE_TGL_DKL := $(if $(filter y,$(CONFIG_IEGD_ENABLE_TGL_DKL)),1,0)
override IEGD_ENABLE_TGL_COMBO := $(if $(filter y,$(CONFIG_IEGD_ENABLE_TGL_COMBO)),1,0)
override IEGD_ENABLE_OPENGL_FEATURES := $(if $(filter y,$(CONFIG_IEGD_ENABLE_OPENGL_FEATURES)),1,0)
else
IEGD_ENABLE_HDMI ?= 1
IEGD_ENABLE_DP ?= 1
IEGD_ENABLE_SYSFS ?= 1
IEGD_ENABLE_EDID ?= 1
IEGD_ENABLE_RENDER ?= 1
IEGD_ENABLE_PTL ?= 1
IEGD_ENABLE_TGL ?= 1
IEGD_ENABLE_TGL_DKL ?= 1
IEGD_ENABLE_TGL_COMBO ?= 1
IEGD_ENABLE_OPENGL_FEATURES ?= 1
endif

ifneq ($(_NEEDS_CONFIG),)
ifeq ($(IEGD_ENABLE_HDMI)$(IEGD_ENABLE_DP),00)
$(error At least one of IEGD_ENABLE_HDMI or IEGD_ENABLE_DP must be 1)
endif

ifeq ($(IEGD_ENABLE_PTL)$(IEGD_ENABLE_TGL),00)
$(error At least one platform must be enabled)
endif

ifeq ($(IEGD_ENABLE_TGL)$(IEGD_ENABLE_TGL_COMBO)$(IEGD_ENABLE_TGL_DKL),100)
$(error Tiger Lake needs at least one of IEGD_ENABLE_TGL_COMBO or IEGD_ENABLE_TGL_DKL. \
A configuration made before IEGD_ENABLE_TGL_COMBO existed lacks it: run "make olddefconfig" to add it)
endif
endif

# Collect all .c files from oal, hal, and ial directories.
OAL_SRCS := $(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/oal/*.c))
HAL_SRCS := $(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/hal/*.c)) \
	$(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/hal/display/*.c)) \
	$(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/hal/pmu/*.c)) \
	$(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/hal/platform/*.c))
IAL_SRCS := $(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/ial/*.c))

# Platform backends rely on feature-guarded declarations and register headers,
# so drop every source belonging to a disabled platform (WCL is part of PTL).
PTL_SRCS := hal/%_ptl.c hal/display/%_ptl.c hal/display/%_wcl.c hal/platform/platform_ptl.c hal/platform/platform_wcl.c
TGL_SRCS := hal/%_tgl.c hal/display/%_tgl.c hal/platform/platform_tgl.c

ifeq ($(IEGD_ENABLE_PTL),0)
HAL_SRCS := $(filter-out $(PTL_SRCS),$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_TGL),0)
HAL_SRCS := $(filter-out $(TGL_SRCS),$(HAL_SRCS))
endif

# Tiger Lake combo and Dekel PHY support; their sources also match TGL_SRCS above.
ifeq ($(IEGD_ENABLE_TGL_COMBO),0)
HAL_SRCS := $(filter-out hal/display/combo_tgl.c,$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_TGL_DKL),0)
HAL_SRCS := $(filter-out hal/display/dkl_tgl.c hal/display/tc_tgl.c,$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_DP),0)
HAL_SRCS := $(filter-out hal/display/dp.c hal/display/dp_ptl.c hal/display/dp_tgl.c,$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_HDMI),0)
HAL_SRCS := $(filter-out hal/display/hdmi.c,$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_SYSFS),0)
IAL_SRCS := $(filter-out ial/iegd_sysfs.c,$(IAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_EDID),0)
HAL_SRCS := $(filter-out hal/display/edid.c hal/display/info.c,$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_RENDER),0)
HAL_SRCS := $(filter-out hal/exec_queue.c hal/exec_queue_seqno.c hal/guc.c hal/guc_ct.c hal/guc_pc.c hal/guc_pc_ptl.c hal/guc_pc_tgl.c hal/guc_submit.c \
	hal/guc_fence_wait.c hal/buffer_bind.c \
	hal/gt_irq.c hal/hangcheck.c hal/hw_engine.c hal/hw_fence.c hal/lrc.c hal/mocs.c hal/ppgtt.c hal/render.c hal/render_buffer.c \
	hal/ring_ops.c \
	hal/lrc_ptl.c hal/lrc_tgl.c hal/mocs_ptl.c hal/mocs_tgl.c hal/ppgtt_ptl.c hal/ppgtt_tgl.c \
	hal/telemetry.c hal/wopcm.c hal/pmu/%.c,$(HAL_SRCS))
IAL_SRCS := $(filter-out ial/iegd_sysfs.c ial/iegd_ioctl_render.c,$(IAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_OPENGL_FEATURES),0)
HAL_SRCS := $(filter-out hal/exec_queue_seqno.c hal/guc_fence_wait.c hal/buffer_bind.c,$(HAL_SRCS))
IAL_SRCS := $(filter-out ial/iegd_page_flip_async.c,$(IAL_SRCS))
endif

# Convert .c files to .o files for the module
OAL_OBJS := $(OAL_SRCS:.c=.o)
HAL_OBJS := $(HAL_SRCS:.c=.o)
IAL_OBJS := $(IAL_SRCS:.c=.o)

# Link all object files into the iegd.ko module
iegd-objs := $(OAL_OBJS) $(HAL_OBJS) $(IAL_OBJS)

# Include paths
ccflags-y += -I$(src)/cmn
ccflags-y += -I$(src)/ial
ccflags-y += -I$(src)/oal
ccflags-y += -I$(src)/hal
ccflags-y += -I$(src)/hal/platform
ccflags-y += -I$(src)/hal/regs
ccflags-y += -I$(src)/hal/pmu
ccflags-y += -DIEGD_ENABLE_HDMI=$(IEGD_ENABLE_HDMI)
ccflags-y += -DIEGD_ENABLE_DP=$(IEGD_ENABLE_DP)
ccflags-y += -DIEGD_ENABLE_SYSFS=$(IEGD_ENABLE_SYSFS)
ccflags-y += -DIEGD_ENABLE_EDID=$(IEGD_ENABLE_EDID)
ccflags-y += -DIEGD_ENABLE_RENDER=$(IEGD_ENABLE_RENDER)
ccflags-y += -DIEGD_ENABLE_PTL=$(IEGD_ENABLE_PTL)
ccflags-y += -DIEGD_ENABLE_TGL=$(IEGD_ENABLE_TGL)
ccflags-y += -DIEGD_ENABLE_TGL_DKL=$(IEGD_ENABLE_TGL_DKL)
ccflags-y += -DIEGD_ENABLE_TGL_COMBO=$(IEGD_ENABLE_TGL_COMBO)
ccflags-y += -DIEGD_ENABLE_OPENGL_FEATURES=$(IEGD_ENABLE_OPENGL_FEATURES)

# Enhanced compiler flags for stricter checking (kernel-appropriate)
ccflags-y += -Wall
ccflags-y += -Wextra
ccflags-y += -Werror
ccflags-y += -Wundef
ccflags-y += -Wstrict-prototypes
ccflags-y += -Wno-trigraphs
ccflags-y += -fno-strict-aliasing
ccflags-y += -fno-common
ccflags-y += -Wno-format-security
ccflags-y += -Wvla
ccflags-y += -Wformat=2
ccflags-y += -Wno-shadow
ccflags-y += -Wmissing-prototypes
ccflags-y += -Wold-style-definition
ccflags-y += -Wmissing-include-dirs
ccflags-y += -Wunused-but-set-variable
ccflags-y += -Wunused-const-variable

# Check if VERBOSE is set to 1, if not, silence the commands
ifeq ($(VERBOSE),1)
CMD_PREFIX=
else
CMD_PREFIX=@
endif

# Debug build option
ifdef DEBUG
ccflags-y += -DDEBUG -g -O1
else
ccflags-y += -O2
endif

# Create obj directory structure
OBJ_DIRS := $(_MODSRC)/obj $(_MODSRC)/obj/oal $(_MODSRC)/obj/hal \
	$(_MODSRC)/obj/hal/display $(_MODSRC)/obj/hal/pmu \
	$(_MODSRC)/obj/hal/platform $(_MODSRC)/obj/ial
$(shell mkdir -p $(OBJ_DIRS))

# Check and create build symlink if missing
$(shell [ -e "$(KDIR)" ] || sudo ln -sfn /usr/src/linux-headers-$$(uname -r) "$(KDIR)" 2>/dev/null)

# Helper command to move object files and build artifacts to obj directory
MOVE_OBJS = \
	find oal hal ial -name "*.o" -exec sh -c 'dir=$$(dirname "$$1"); \
	base=$$(basename "$$1"); \
	mv "$$1" "obj/$$dir/$$base" 2>/dev/null || mv "$$1" "obj/" 2>/dev/null || true' _ {} \; && \
	find oal hal ial -name ".*.cmd" -exec sh -c 'dir=$$(dirname "$$1"); \
	base=$$(basename "$$1"); \
	mv "$$1" "obj/$$dir/$$base" 2>/dev/null || mv "$$1" "obj/" 2>/dev/null || true' _ {} \; && \
	for file in *.o *.mod.c *.mod.o *.mod modules.order Module.symvers .*.cmd .module-common.o; \
	do \
		[ -f "$$file" ] && mv "$$file" obj/ 2>/dev/null || true; \
	done

all:
	@echo "Building with KDIR: $(KDIR)"
	$(CMD_PREFIX)$(MAKE) -C $(KDIR) M=$(PWD) IEGD_KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) modules
	$(CMD_PREFIX)$(MOVE_OBJS)
	@echo "Building test programs..."
	$(CMD_PREFIX)$(MAKE) -C test

# Kconfig configuration targets
#
# menuconfig needs an ncurses Kconfig front-end (mconf).  Resolution order:
#   1. $(MCONF) -- the kernel tree's own, if it has already been built
#   2. kconfig-mconf / mconf on $PATH (e.g. the kconfig-frontends package)
#   3. built through the kernel's scripts/kconfig rules, but ONLY when $(KDIR)
#      is writable
#
# Step 3 is deliberately conditional: a distro headers package lives under
# /usr/src and is root-owned, so building there floods the terminal with
# "mkdir: Permission denied" and starts syncing the kernel's own config into a
# shared system directory.  Never write into a kernel tree we do not own; fall
# through to an actionable error instead.  Never hand-link mconf's private
# objects either -- its generated lexer/parser only exist inside that build
# system.
MCONF_SEARCH := kconfig-mconf mconf

menuconfig:
	$(CMD_PREFIX)mconf=""; \
	if [ -x "$(MCONF)" ]; then \
		mconf="$(MCONF)"; \
	else \
		for cand in $(MCONF_SEARCH); do \
			found=$$(command -v $$cand 2>/dev/null) && { mconf="$$found"; break; }; \
		done; \
	fi; \
	if [ -z "$$mconf" ] && [ -w "$(KDIR)/scripts/kconfig" ]; then \
		echo "Building $(MCONF) via the kernel Kconfig rules..."; \
		$(MAKE) -C $(KDIR) scripts/kconfig/mconf || true; \
		[ -x "$(MCONF)" ] && mconf="$(MCONF)"; \
	fi; \
	if [ -z "$$mconf" ]; then \
		echo "Error: no ncurses Kconfig front-end (mconf) is available." >&2; \
		echo "" >&2; \
		echo "  $(KDIR) has no prebuilt scripts/kconfig/mconf, none of" >&2; \
		echo "  ($(MCONF_SEARCH)) is on PATH, and it could not be built" >&2; \
		echo "  from $(KDIR) (not writable, or the build failed above)." >&2; \
		echo "" >&2; \
		echo "Pick one of:" >&2; \
		echo "  * make config                 text-based configuration (no mconf needed)" >&2; \
		echo "  * install kconfig-frontends   provides a standalone kconfig-mconf" >&2; \
		echo "  * make MCONF=/path/to/mconf menuconfig" >&2; \
		exit 1; \
	fi; \
	KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) "$$mconf" $(_MODSRC)/Kconfig

config:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --oldaskconfig $(_MODSRC)/Kconfig

defconfig:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --defconfig=$(_MODSRC)/defconfig $(_MODSRC)/Kconfig

oldconfig:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --oldconfig $(_MODSRC)/Kconfig

olddefconfig:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --olddefconfig $(_MODSRC)/Kconfig

savedefconfig:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --savedefconfig=$(_MODSRC)/defconfig $(_MODSRC)/Kconfig

alldefconfig:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --alldefconfig $(_MODSRC)/Kconfig

allnoconfig:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --allnoconfig $(_MODSRC)/Kconfig

allyesconfig:
	$(CMD_PREFIX)KCONFIG_CONFIG=$(IEGD_KCONFIG_CONFIG) $(CONF) --allyesconfig $(_MODSRC)/Kconfig

# Print current KDIR setting
print-kdir:
	@echo "KDIR = $(KDIR)"

# Show available targets
help:
	@echo "Available targets:"
	@echo "  all              - Build kernel module and test programs (default)"
	@echo "  debug            - Build kernel module and test programs with debug symbols"
	@echo "  menuconfig       - Interactive curses-based configuration"
	@echo "  config           - Interactive line-oriented configuration"
	@echo "  defconfig        - Restore configuration from defconfig"
	@echo "  oldconfig        - Update configuration with existing .config"
	@echo "  olddefconfig     - Update configuration setting new symbols to default"
	@echo "  savedefconfig    - Save minimal configuration to defconfig"
	@echo "  allnoconfig      - Configuration with all options disabled"
	@echo "  allyesconfig     - Configuration with all options enabled"
	@echo "  test             - Build test programs only (iegd_mmio_test, iegd_info_test, iegd_reg)"
	@echo "  sparse           - Run sparse static analysis"
	@echo "  sparse-full      - Run thorough sparse analysis"
	@echo "  coccicheck       - Run Coccinelle semantic patches"
	@echo "  check            - Run static analysis (sparse)"
	@echo "  doxygen          - Generate documentation using Doxygen"
	@echo "  configurator     - Run the local HTML5 customer bundle generator"
	@echo "  print-kdir       - Show current KDIR setting"
	@echo "  clean            - Clean build artifacts (keeps .config)"
	@echo "  mrproper         - Clean all build artifacts and remove .config"
	@echo "  install          - Install kernel module"
	@echo "  uninstall        - Uninstall kernel module"
	@echo "  help             - Show this help message"

# Debug build
debug:
	@echo "Building debug with KDIR: $(KDIR)"
	$(CMD_PREFIX)+$(MAKE) DEBUG=1 -C $(KDIR) M=$(PWD) modules
	$(CMD_PREFIX)$(MOVE_OBJS)
	@echo "Building test programs in debug mode..."
	$(CMD_PREFIX)$(MAKE) -C test debug

# Check for sparse static analysis warnings
sparse:
	$(CMD_PREFIX)echo "Running sparse static analysis..."
	$(CMD_PREFIX)which sparse > /dev/null || (echo "Error: sparse not installed. Install with: sudo apt install sparse" && exit 1)
	$(CMD_PREFIX)+$(MAKE) C=1 -C $(KDIR) M=$(PWD) modules
	$(CMD_PREFIX)$(MOVE_OBJS)

# Run more thorough sparse checking
sparse-full:
	$(CMD_PREFIX)echo "Running thorough sparse analysis..."
	$(CMD_PREFIX)which sparse > /dev/null || (echo "Error: sparse not installed. Install with: sudo apt install sparse" && exit 1)
	$(CMD_PREFIX)+$(MAKE) C=2 -C $(KDIR) M=$(PWD) modules
	$(CMD_PREFIX)$(MOVE_OBJS)

# Check with coccinelle semantic patches
coccicheck:
	$(CMD_PREFIX)echo "Running Coccinelle semantic patch analysis..."
	$(CMD_PREFIX)which spatch > /dev/null || (echo "Error: coccinelle not installed. Install with: sudo apt install coccinelle" && exit 1)
	$(CMD_PREFIX)+$(MAKE) coccicheck MODE=report -C $(KDIR) M=$(PWD) || echo "Coccinelle analysis completed (some patches may not apply - this is normal)"
	$(CMD_PREFIX)$(MOVE_OBJS)

# Run coccinelle with different modes
coccicheck-patch:
	$(CMD_PREFIX)echo "Running Coccinelle in patch mode..."
	$(CMD_PREFIX)which spatch > /dev/null || (echo "Error: coccinelle not installed. Install with: sudo apt install coccinelle" && exit 1)
	$(CMD_PREFIX)+$(MAKE) coccicheck MODE=patch -C $(KDIR) M=$(PWD) || echo "Coccinelle patch analysis completed (some patches may not apply - this is normal)"
	$(CMD_PREFIX)$(MOVE_OBJS)

coccicheck-context:
	$(CMD_PREFIX)echo "Running Coccinelle in context mode..."
	$(CMD_PREFIX)which spatch > /dev/null || (echo "Error: coccinelle not installed. Install with: sudo apt install coccinelle" && exit 1)
	$(CMD_PREFIX)+$(MAKE) coccicheck MODE=context -C $(KDIR) M=$(PWD) || echo "Coccinelle context analysis completed (some patches may not apply - this is normal)"
	$(CMD_PREFIX)$(MOVE_OBJS)

# Build with additional checks
check: sparse

# Build test program
test:
	@echo "Building test programs..."
	$(CMD_PREFIX)$(MAKE) -C test

clean:
	$(CMD_PREFIX)$(MAKE) -C $(KDIR) M=$(PWD) clean 2>/dev/null || true
	$(CMD_PREFIX)[ -w obj ] && rm -rf obj || sudo rm -rf obj 2>/dev/null || true
	$(CMD_PREFIX)find . -maxdepth 1 \( -name "*.ko" -o -name "*.o" -o -name "*.mod" -o -name "*.mod.c" -o -name ".*.cmd" -o -name "modules.order" -o -name "Module.symvers" -o -name ".module-common.o" \) -exec sh -c 'if [ -w "$$1" ]; then rm -f "$$1"; else sudo rm -f "$$1"; fi' _ {} \; 2>/dev/null || true
	$(CMD_PREFIX)rm -f oal/Module.symvers oal/.Module.symvers.cmd oal/modules.order oal/.modules.order.cmd 2>/dev/null || sudo rm -f oal/Module.symvers oal/.Module.symvers.cmd oal/modules.order oal/.modules.order.cmd 2>/dev/null || true
	$(CMD_PREFIX)rm -f hal/Module.symvers hal/.Module.symvers.cmd hal/modules.order hal/.modules.order.cmd 2>/dev/null || sudo rm -f hal/Module.symvers hal/.Module.symvers.cmd hal/modules.order hal/.modules.order.cmd 2>/dev/null || true
	$(CMD_PREFIX)$(MAKE) -C test clean 2>/dev/null || true

mrproper distclean: clean
	$(CMD_PREFIX)rm -f $(IEGD_KCONFIG_CONFIG) $(IEGD_KCONFIG_CONFIG).old

install:
	$(CMD_PREFIX)[ -f iegd.ko ] || { echo "Module not built. Please run 'make' first."; exit 1; }
	$(CMD_PREFIX)sudo mkdir -p /lib/modules/$(shell uname -r)/iegd
	$(CMD_PREFIX)sudo cp iegd.ko /lib/modules/$(shell uname -r)/iegd/
	$(CMD_PREFIX)sudo depmod -a

uninstall:
	$(CMD_PREFIX)sudo rm -rf /lib/modules/$(shell uname -r)/iegd
	$(CMD_PREFIX)sudo depmod -a

# clang-tidy targets for code quality enforcement
clang-tidy:
	@echo "Running clang-tidy with clean output (no diagnostic errors)..."
	@./run-clang-tidy.sh 2>&1 | \
		grep -v -E "(clang-diagnostic-error|'asm/.*\.h' file not found|Found compiler error|Use-header-filter)" | \
		grep -v -E "(Suppressed.*warnings|warnings and.*error generated|Error while processing)" | \
		grep -v -E "(include <asm/|\^\~+)" | \
		grep -v "^      |"

clang-tidy-fix:
	@echo "Running clang-tidy with automatic fixes..."
	@./run-clang-tidy.sh --fix

# Generate documentation with Doxygen
doxygen:
	@echo "Generating documentation with Doxygen..."
	$(CMD_PREFIX)which doxygen > /dev/null || (echo "Error: doxygen not installed. Install with: sudo apt install doxygen graphviz" && exit 1)
	$(CMD_PREFIX)which dot > /dev/null || (echo "Error: graphviz not installed. Install with: sudo apt install graphviz" && exit 1)
	$(CMD_PREFIX)doxygen Doxyfile

configurator:
	@echo "Starting IEGD customer bundle configurator on http://127.0.0.1:8000"
	@url="http://127.0.0.1:8000"; \
	if command -v xdg-open >/dev/null 2>&1; then \
		(xdg-open $$url >/dev/null 2>&1 &) ; \
	elif command -v gio >/dev/null 2>&1; then \
		(gio open $$url >/dev/null 2>&1 &) ; \
	else \
		(python3 -c "import webbrowser; webbrowser.open('$$url')" >/dev/null 2>&1 &) ; \
	fi
	$(CMD_PREFIX)python3 tools/configurator/server.py --host 127.0.0.1 --port 8000
