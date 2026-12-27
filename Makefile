# Zelda3 (A Link to the Past) -> Nintendo 64 port.
#
# Targets:
#   make n64               Build the Nintendo 64 ROM (zelda64.z64) using libdragon.
#   make headless          Test-only host harness (tools/headless). Not a playable build.
#   make test              Run the harness against the recorded reference hashes.
#   make web               Update docs/ base ROM and extractor bundle for GitHub Pages.
#   make zelda3_assets.dat Extract game assets from zelda3.sfc (US ROM).

PYTHON := /usr/bin/env python3

# Game core shared by all targets. NOTE: only "-I ." is used; never add
# "-I src" because src/features.h would shadow the C library's <features.h>.
CORE_SRCS := $(wildcard src/*.c) snes/ppu.c snes/dma.c snes/dsp.c

HOST_CC ?= cc
HOST_CFLAGS ?= -O2 -fno-strict-aliasing -Wall -Wno-parentheses -Wno-unused-function -Wno-unused-variable \
               -Wno-unused-but-set-variable -Wno-misleading-indentation
HOST_BUILD := build/host
HEADLESS_SRCS := $(CORE_SRCS) tools/headless/headless_main.c
HEADLESS_OBJS := $(HEADLESS_SRCS:%.c=$(HOST_BUILD)/%.o)
HEADLESS := $(HOST_BUILD)/headless

.PHONY: all n64 headless test web clean

all: n64

n64: zelda3_assets.dat
	$(MAKE) -C platform/n64 all

web:
	$(PYTHON) tools/make_web_bundle.py

headless: $(HEADLESS)

$(HEADLESS): $(HEADLESS_OBJS)
	$(HOST_CC) $^ -o $@ -lm

$(HOST_BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -c $(HOST_CFLAGS) -I . -MMD -MP $< -o $@

-include $(HEADLESS_OBJS:.o=.d)

test: $(HEADLESS) zelda3_assets.dat
	tools/headless/run_tests.sh $(HEADLESS)

zelda3_assets.dat:
	@echo "Extracting game resources"
	$(PYTHON) assets/restool.py --extract-from-rom

clean:
	rm -rf build zelda64.z64
