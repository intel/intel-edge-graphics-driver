# SPDX-FileCopyrightText: Copyright (C) 2024 Intel Corporation
# SPDX-License-Identifier: MIT

MAKE += --no-print-directory
# Set the compiler
CC := gcc

# Set the compiler flags
CFLAGS := -Wall -I. -I../cmn -I../oal

# Directory for libraries
LIBDIR :=

# Subdirectories
SUBDIRS := display-test

# Test programs to build in this directory
PROGRAMS := iegd_info_test iegd_mmap_test iegd_mem_stress_test iegd_bb_sdi iegd_bb_blit iegd_mm_benchmark iegd_render_test iegd_3d_primitive multi-thread-bouncing-ball-cpu iegd_parallel_submit_test iegd_buffer_sharing iegd_prism iegd_tile_test iegd_3dcube iegd_hangcheck_test iegd_telemetry_test iegd_telemetry_app

PLATFORM_HELPER_DEPS := iegd_platform_helper.h ../cmn/iegd_caps.h ../cmn/pciids.h ../cmn/iegd_ioctl.h

# Set the object directory
OBJDIR := obj

# Default target builds all programs and subdirectories
all: $(PROGRAMS) subdirs

# Rule to build iegd_info_test
iegd_info_test: $(OBJDIR)/iegd_info_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS)

# Rule to build iegd_mmap_test
iegd_mmap_test: $(OBJDIR)/iegd_mmap_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS)

# Rule to build iegd_mem_stress_test
iegd_mem_stress_test: $(OBJDIR)/iegd_mem_stress_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS)

# Rule to build multi-thread-bouncing-ball-cpu
$(OBJDIR)/multi-thread-bouncing-ball-cpu.o: CFLAGS += -pthread
$(OBJDIR)/multi-thread-bouncing-ball-cpu.o: iegd_tiles_helper.h $(PLATFORM_HELPER_DEPS)
multi-thread-bouncing-ball-cpu: $(OBJDIR)/multi-thread-bouncing-ball-cpu.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS) -lrt -lm

# Rule to build iegd_bb_sdi
iegd_bb_sdi: $(OBJDIR)/iegd_bb_sdi.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS)

# Rule to build iegd_bb_blit
iegd_bb_blit: $(OBJDIR)/iegd_bb_blit.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS)

# Rule to build iegd_buffer_sharing
$(OBJDIR)/iegd_buffer_sharing.o: CFLAGS += -pthread
iegd_buffer_sharing: $(OBJDIR)/iegd_buffer_sharing.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS)

# Rule to build iegd_mm_benchmark
$(OBJDIR)/iegd_mm_benchmark.o: CFLAGS += -pthread
iegd_mm_benchmark: $(OBJDIR)/iegd_mm_benchmark.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS) -lm

# Rule to build iegd_render_test (build_render_bb.h is #included directly)
$(OBJDIR)/iegd_render_test.o: CFLAGS += -pthread
$(OBJDIR)/iegd_render_test.o: build_render_bb.h stb_image.h iegd_tiles_helper.h iegd_prism_client.h $(PLATFORM_HELPER_DEPS)
iegd_render_test: $(OBJDIR)/iegd_render_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS) -lrt -lm

# Rule to build iegd_3d_primitive (build_render_bb.h is #included directly)
$(OBJDIR)/iegd_3d_primitive.o: iegd_3d_primitive.c build_render_bb.h iegd_tiles_helper.h $(PLATFORM_HELPER_DEPS)
iegd_3d_primitive: $(OBJDIR)/iegd_3d_primitive.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS) -lrt -lm

# Rule to build iegd_parallel_submit_test
$(OBJDIR)/iegd_parallel_submit_test.o: CFLAGS += -pthread
iegd_parallel_submit_test: $(OBJDIR)/iegd_parallel_submit_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS)

# Rule to build iegd_tile_test (build_render_bb.h is #included directly)
$(OBJDIR)/iegd_tile_test.o: iegd_tile_test.c build_render_bb.h iegd_tiles_helper.h $(PLATFORM_HELPER_DEPS)
iegd_tile_test: $(OBJDIR)/iegd_tile_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS) -lm

# Rule to build iegd_prism (build_render_bb.h is #included directly)
$(OBJDIR)/iegd_prism.o: CFLAGS += -pthread
$(OBJDIR)/iegd_prism.o: iegd_prism.c build_render_bb.h stb_image.h iegd_tiles_helper.h iegd_prism_client.h $(PLATFORM_HELPER_DEPS)
iegd_prism: $(OBJDIR)/iegd_prism.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS) -lrt -lm

# Rule to build iegd_3dcube (textured rotating 3D cube with depth buffer)
$(OBJDIR)/iegd_3dcube.o: CFLAGS += -pthread
$(OBJDIR)/iegd_3dcube.o: iegd_3dcube.c build_render_bb.h iegd_tiles_helper.h iegd_prism_client.h stb_image.h $(PLATFORM_HELPER_DEPS) gen12_cube_shaders.h
iegd_3dcube: $(OBJDIR)/iegd_3dcube.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS) -lrt -lm

# Rule to build iegd_hangcheck_test (hangcheck/recovery scenario suite)
iegd_hangcheck_test: $(OBJDIR)/iegd_hangcheck_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS)

# Rule to build iegd_telemetry_test (blitter/render load generators need
# pthread; the render batch builder in build_render_bb.h pulls in libm)
$(OBJDIR)/iegd_telemetry_test.o: CFLAGS += -pthread
$(OBJDIR)/iegd_telemetry_test.o: build_render_bb.h $(PLATFORM_HELPER_DEPS)
iegd_telemetry_test: $(OBJDIR)/iegd_telemetry_test.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -pthread -o $@ $< $(LIBS) -lm

# Rule to build iegd_telemetry_app
iegd_telemetry_app: $(OBJDIR)/iegd_telemetry_app.o
	@echo "Linking $@..."
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -o $@ $< $(LIBS)

# Rule to compile the source files
$(OBJDIR)/%.o: %.c
	@echo "Compiling $<..."
	@mkdir -p $(OBJDIR)
	@$(CC) $(DBG_FLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

debug:
	@export DBG_FLAGS='-g -D DEBUGON'; \
	$(MAKE)

# Build subdirectories
subdirs:
	@for dir in $(SUBDIRS); do \
		echo "Building in $$dir..."; \
		$(MAKE) -C $$dir || exit 1; \
	done

# Include dependency files
-include $(OBJDIR)/*.d

# Phony targets for cleanliness and utility
.PHONY: all clean debug subdirs

# Clean the build artifacts
clean:
	@echo "Cleaning up..."
	@rm -rf $(OBJDIR) $(PROGRAMS)
	@for dir in $(SUBDIRS); do \
		echo "Cleaning $$dir..."; \
		$(MAKE) -C $$dir clean || exit 1; \
	done
