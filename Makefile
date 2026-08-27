# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation

# Phony targets for cleanliness and utility
.PHONY: all clean test debug sparse sparse-full coccicheck coccicheck-patch coccicheck-context check print-kdir help install uninstall clang-tidy clang-tidy-fix doxygen configurator

MAKE += --no-print-directory
obj-m += iegd.o

IEGD_ENABLE_HDMI ?= 1
IEGD_ENABLE_DP ?= 1
IEGD_ENABLE_SYSFS ?= 1

ifeq ($(IEGD_ENABLE_HDMI)$(IEGD_ENABLE_DP),00)
$(error At least one of IEGD_ENABLE_HDMI or IEGD_ENABLE_DP must be 1)
endif

KDIR ?= /lib/modules/$(shell uname -r)/build

# Collect all .c files from oal, hal, and ial directories.
# When invoked by kbuild the CWD is the kernel source tree, so use
# $(src) (module source dir) as the wildcard base and strip it back off.
_MODSRC := $(if $(src),$(src),$(CURDIR))
OAL_SRCS := $(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/oal/*.c))
HAL_SRCS := $(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/hal/*.c)) \
	$(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/hal/display/*.c)) \
	$(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/hal/pmu/*.c))
IAL_SRCS := $(patsubst $(_MODSRC)/%,%,$(wildcard $(_MODSRC)/ial/*.c))

ifeq ($(IEGD_ENABLE_DP),0)
HAL_SRCS := $(filter-out hal/display/dp.c,$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_HDMI),0)
HAL_SRCS := $(filter-out hal/display/hdmi.c,$(HAL_SRCS))
endif

ifeq ($(IEGD_ENABLE_SYSFS),0)
IAL_SRCS := $(filter-out ial/iegd_sysfs.c,$(IAL_SRCS))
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
ccflags-y += -I$(src)/hal/regs
ccflags-y += -I$(src)/hal/pmu
ccflags-y += -DIEGD_ENABLE_HDMI=$(IEGD_ENABLE_HDMI)
ccflags-y += -DIEGD_ENABLE_DP=$(IEGD_ENABLE_DP)
ccflags-y += -DIEGD_ENABLE_SYSFS=$(IEGD_ENABLE_SYSFS)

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
OBJ_DIRS := obj obj/oal obj/hal obj/hal/display obj/ial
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
	$(CMD_PREFIX)$(MAKE) -C $(KDIR) M=$(PWD) modules
	$(CMD_PREFIX)$(MOVE_OBJS)
	@echo "Building test programs..."
	$(CMD_PREFIX)$(MAKE) -C test

# Print current KDIR setting
print-kdir:
	@echo "KDIR = $(KDIR)"

# Show available targets
help:
	@echo "Available targets:"
	@echo "  all              - Build kernel module and test programs (default)"
	@echo "  debug            - Build kernel module and test programs with debug symbols"
	@echo "  test             - Build test programs only (iegd_mmio_test, iegd_info_test, iegd_mode_test, iegd_reg)"
	@echo "  sparse           - Run sparse static analysis"
	@echo "  sparse-full      - Run thorough sparse analysis"
	@echo "  coccicheck       - Run Coccinelle semantic patches"
	@echo "  check            - Run static analysis (sparse)"
	@echo "  doxygen          - Generate documentation using Doxygen"
	@echo "  configurator     - Run the local HTML5 customer bundle generator"
	@echo "  print-kdir       - Show current KDIR setting"
	@echo "  clean            - Clean all build artifacts"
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
