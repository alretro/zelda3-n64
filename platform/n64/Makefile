N64_INST ?= /opt/libdragon
BUILD_DIR := ../../build/n64
N64_MKDFS_ROOT := $(BUILD_DIR)/dfs

include $(N64_INST)/include/n64.mk

N64_ROM_TITLE = "Zelda64"
N64_ROM_SAVETYPE = sram256k
N64_ROM_REGIONFREE = true
N64_ROM_CONTROLLER1 = n64,pak=rumble

ROOT := ../..
CORE_SRCS := $(wildcard $(ROOT)/src/*.c) $(ROOT)/snes/ppu.c $(ROOT)/snes/dma.c $(ROOT)/snes/dsp.c
N64_SRCS := n64_main.c n64_video.c n64_rdp_ppu.c n64_map3d.c n64_input.c n64_rumble.c n64_audio.c n64_sram.c n64_options.c n64_c_items.c

CORE_OBJS := $(patsubst $(ROOT)/%.c,$(BUILD_DIR)/core/%.o,$(CORE_SRCS))
N64_OBJS := $(patsubst %.c,$(BUILD_DIR)/n64/%.o,$(N64_SRCS))
OBJS := $(CORE_OBJS) $(N64_OBJS)

# Only -I $(ROOT); never add -I $(ROOT)/src (src/features.h shadows <features.h>).
# N64 16-bpp framebuffer is big-endian RGBA5551.
ZELDA64_CFLAGS := -I $(ROOT) -fno-strict-aliasing \
  -Werror=scalar-storage-order \
  -Wno-parentheses -Wno-misleading-indentation \
  -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
  -DPPU_OUTPUT_16BPP

CFLAGS += $(ZELDA64_CFLAGS)

.PHONY: all clean

all: $(ROOT)/zelda64.z64

$(ROOT)/zelda64.z64: $(BUILD_DIR)/zelda64.dfs $(BUILD_DIR)/zelda64.elf
	@echo "    [Z64] $@"
	$(N64_SYM) $(BUILD_DIR)/zelda64.elf $(BUILD_DIR)/zelda64.elf.sym
	cp $(BUILD_DIR)/zelda64.elf $(BUILD_DIR)/zelda64.elf.stripped
	$(N64_STRIP) -s $(BUILD_DIR)/zelda64.elf.stripped
	$(N64_ELFCOMPRESS) -o $(BUILD_DIR)/ -c $(N64_ROM_ELFCOMPRESS) $(BUILD_DIR)/zelda64.elf.stripped
	@rm -f $@
	$(N64_TOOL) $(N64_TOOLFLAGS) --toc --output $@ \
		--align 256 $(BUILD_DIR)/zelda64.elf.stripped \
		--align 8 $(BUILD_DIR)/zelda64.elf.sym \
		--align 16 $(BUILD_DIR)/zelda64.dfs
	$(N64_ED64ROMCONFIG) $(N64_ED64ROMCONFIGFLAGS) $@

$(BUILD_DIR)/zelda64.dfs: $(N64_MKDFS_ROOT)/zelda3_assets.dat
	@echo "    [DFS] $@"
	$(N64_MKDFS) $@ "$(N64_MKDFS_ROOT)" >/dev/null

$(N64_MKDFS_ROOT)/zelda3_assets.dat: $(ROOT)/zelda3_assets.dat
	@mkdir -p $(dir $@)
	cp $< $@

$(BUILD_DIR)/zelda64.elf: $(OBJS)
	@mkdir -p $(dir $@)
	@echo "    [LD] $@"
	$(N64_CXX) -o $@ $(OBJS) -lc -mabi=o64 $(patsubst %,-Wl$(COMMA)%,$(N64_LDFLAGS)) -Wl,-Map=$(BUILD_DIR)/zelda64.map
	$(N64_SIZE) -G $@

# Hot inner-loop units: -O3 and disable stack-pattern auto-init overhead.
$(BUILD_DIR)/core/snes/ppu.o $(BUILD_DIR)/core/snes/dsp.o \
$(BUILD_DIR)/n64/n64_rdp_ppu.o $(BUILD_DIR)/n64/n64_map3d.o $(BUILD_DIR)/n64/n64_audio.o: ZELDA64_CFLAGS += -O3 -ftrivial-auto-var-init=uninitialized

$(BUILD_DIR)/core/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	$(N64_CC) -c $(N64_CFLAGS) $(ZELDA64_CFLAGS) -MMD -MP $< -o $@

$(BUILD_DIR)/n64/%.o: %.c
	@mkdir -p $(dir $@)
	$(N64_CC) -c $(N64_CFLAGS) $(ZELDA64_CFLAGS) -MMD -MP $< -o $@

-include $(OBJS:.o=.d)

clean:
	rm -rf $(BUILD_DIR) $(ROOT)/zelda64.z64
