# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (C) 2026 Intel Corporation

CC ?= gcc

CFLAGS  := -Wall -Wextra -Werror -std=gnu11 -D_GNU_SOURCE -I./lib -I../../cmn -I../.. -I..
LDFLAGS :=
LDLIBS  := -lpthread -lm

OBJDIR := build
BINDIR := $(OBJDIR)/bin
TESTCASE_SRCS := $(wildcard testcases/*.c)
TESTCASE_OBJS := $(patsubst testcases/%.c,$(OBJDIR)/testcases/%.o,$(TESTCASE_SRCS))
PROGRAMS     := $(patsubst testcases/%.c,$(BINDIR)/%,$(TESTCASE_SRCS))
LIB_OBJS := $(OBJDIR)/lib/iegd_igt_core.o $(OBJDIR)/lib/iegd_igt_lib.o $(OBJDIR)/lib/iegd_igt_kmod.o \
            $(OBJDIR)/lib/iegd_igt_image.o $(OBJDIR)/lib/iegd_igt_display.o \
            $(OBJDIR)/lib/iegd_igt_visual_verify.o $(OBJDIR)/lib/iegd_igt_time.o

# The vendored stb_image decoder (pulled in only by iegd_igt_image.c) is not
# clean under -Wextra -Werror, so relax the strict warning set for just that TU.
# The narrow iegd_igt_image.h wrapper it exposes is still built strictly.
# Derive from the global CFLAGS (keeping user-supplied flags like -g and all
# include paths) and only drop the strict-warning flags for this one TU.
$(OBJDIR)/lib/iegd_igt_image.o: override CFLAGS := $(filter-out -Wextra -Werror,$(CFLAGS))
TOOL_OBJS := $(OBJDIR)/tools/iegd_igt_gettime.o
OBJS := $(LIB_OBJS) $(TESTCASE_OBJS) $(TOOL_OBJS)
DEPS := $(OBJS:.o=.d)

all: $(PROGRAMS) $(BINDIR)/iegd_igt_gettime $(BINDIR)/configurator

$(BINDIR)/iegd_igt_gettime: $(OBJDIR)/tools/iegd_igt_gettime.o
	@mkdir -p $(BINDIR)
	@echo "Linking $@..."
	@$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# The configurator test is a self-contained Python harness (not a C binary).
# Symlink it into build/bin under the name run-tests.sh expects so it is
# discovered automatically via --list-subtests / --run-subtest, exactly like
# the compiled testcases.  The executable py file carries its own shebang.
# tools/test_configurator.py is tracked in git with the executable bit set,
# so the build does not need to (and must not) mutate the source file.
$(BINDIR)/configurator: tools/test_configurator.py
	@mkdir -p $(BINDIR)
	@echo "Linking $@ (python harness)..."
	@ln -sfn $(abspath $<) $@

$(BINDIR)/%: $(OBJDIR)/testcases/%.o $(LIB_OBJS)
	@mkdir -p $(BINDIR)
	@echo "Linking $@..."
	@$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(OBJDIR)/%.o: %.c
	@echo "Compiling $<..."
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@
	@if [ ! -f $(OBJDIR)/.gitignore ]; then \
		printf '# Generated build artifacts\n*\n!.gitignore\n' > $(OBJDIR)/.gitignore; \
	fi

check: all
	@./run-tests.sh -b $(BINDIR); rc=$$?; \
	if [ $$rc -eq 77 ]; then \
		echo "All subtests skipped (exit 77) — driver not loaded or insufficient permissions"; \
		exit 0; \
	fi; \
	[ $$rc -eq 0 ] || exit $$rc

debug:
	@$(MAKE) CFLAGS="$(CFLAGS) -g -DDEBUGON"

# Run the configurator harness directly (Python path), independent of the IGT
# runner.  All layers run by default; the .ko-build layer self-skips without
# kernel headers, and the disruptive insmod proto-gating layer self-skips
# unless run as root.
test-configurator:
	@python3 tools/test_configurator.py -v

clean:
	@echo "Cleaning iegd-igt..."
	@rm -rf $(OBJDIR)

install:
	@echo "No install target — run binaries directly from $(BINDIR) or use run-tests.sh"

# ---------------------------------------------------------------------------
# PCI ID sync
#
# testcases/get_info_api.c contains a hand-copied table of PCI IDs
# sourced from hal/pciids.h.  Run 'make check-pci-ids-sync' (run in CI) to
# verify the three are in sync.  Update the table manually
# when hal/pciids.h gains or removes IDs.
# ---------------------------------------------------------------------------
PCIIDS_H := ../../hal/pciids.h

check-pci-ids-sync:
	@if [ ! -f "$(PCIIDS_H)" ]; then \
		echo "SKIP: $(PCIIDS_H) not found — standalone build, skipping PCI ID sync check"; \
	else \
		driver_ids=$$( { awk '/^#define INTEL_TGL_GT1_IDS/,!/\\$$/' "$(PCIIDS_H)"; \
			           awk '/^#define INTEL_TGL_GT2_IDS/,!/\\$$/' "$(PCIIDS_H)"; \
			           awk '/^#define INTEL_PTL_IDS/,!/\\$$/' "$(PCIIDS_H)"; \
			           awk '/^#define INTEL_WCL_IDS/,!/\\$$/' "$(PCIIDS_H)"; } | grep -oE '0x[0-9A-F]{4}' | sort); \
		test_ids=$$(awk '/^static const unsigned int known_device_ids/,/^\};/' testcases/get_info_api.c | grep -oE '0x[0-9A-F]{4}' | sort); \
		if [ "$$driver_ids" != "$$test_ids" ]; then \
			echo "ERROR: PCI IDs in testcases/get_info_api.c differ from $(PCIIDS_H)"; \
			echo "  Driver IDs: $$driver_ids"; \
			echo "  Test IDs:   $$test_ids"; \
			exit 1; \
		fi; \
		echo "OK: TGL/PTL/WCL PCI IDs in get_info_api.c are in sync with $(PCIIDS_H)"; \
	fi

-include $(DEPS)

.PHONY: all check check-pci-ids-sync clean debug install test-configurator