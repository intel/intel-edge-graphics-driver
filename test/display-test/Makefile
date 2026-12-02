# SPDX-FileCopyrightText: Copyright (C) 2024 Intel Corporation
# SPDX-License-Identifier: MIT

# Set the compiler
CC := gcc

# Set the compiler flags
CFLAGS := -Wall -I. -I.. -I../../cmn

# Directory for libraries
LIBDIR :=

# Automatically find all .c files (excluding splash_frame_data.c which is huge)
SOURCES := $(filter-out splash_frame_data.c, $(wildcard *.c))

# Generate program names from source files (remove .c extension)
PROGRAMS := $(SOURCES:.c=)

# Set the object directory
OBJDIR := obj
.DEFAULT_GOAL := all

TILE_HELPER_PROGRAMS := cpu_scanout_demo display_image_copy_bmp play_intel_animation
TILE_HELPER_DEPS := ../iegd_tiles_helper.h ../../cmn/iegd_ioctl.h
$(TILE_HELPER_PROGRAMS): $(TILE_HELPER_DEPS)
$(addprefix $(OBJDIR)/,$(addsuffix .o,$(TILE_HELPER_PROGRAMS))): $(TILE_HELPER_DEPS)

# Default target builds all programs
all: $(PROGRAMS)

# Prevent Make from deleting intermediate object files
.SECONDARY: $(patsubst %,$(OBJDIR)/%.o,$(PROGRAMS))

# Generic rule to build any program from its object file
%: $(OBJDIR)/%.o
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

# Include dependency files
-include $(OBJDIR)/*.d

# Phony targets for cleanliness and utility
.PHONY: all clean debug

# Clean the build artifacts
clean:
	@echo "Cleaning up..."
	@rm -rf $(OBJDIR)
	@rm -f $(PROGRAMS)
	@rm -f display_image display_image_copy \
		generate_dog_animation generate_intel_splash generate_test_bmps
	@echo "Clean complete"
