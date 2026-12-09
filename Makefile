# sa3-3ds top-level build.
#
# Two halves, as in pmd-red-3ds:
#   make prelink   (Linux/WSL, where your ROM and an arm-none-eabi GCC are)
#                  builds SAT-R/sa3 with PLATFORM=3ds, game + platform core
#                  partially linked -> build/sa3-game.o
#                  It contains data from your ROM: keep it to yourself.
#                  instead of the GBA's 240x160.
#   make 3ds       (devkitPro) links the 3DS backend with build/sa3-game.o
#                  -> build/sa3-3ds.3dsx
#
# The shared build (what GitHub Actions makes, .github/workflows/build.yml):
#   make prelink-shared   the game half without the ROM's data, which the
#                  .3dsx copies in from the player's own sa3.gba at start
#                  (port/core/romdata.c) -> build/sa3-game-shared.o
#   make 3ds PRELINK=build/sa3-game-shared.o
#   make romdata-list     (with the ROM) remakes port/romdata.list.xz, after
#                  sa3's commit or the patch changes

ROOT     := $(abspath .)
UPSTREAM ?= $(ROOT)/build/upstream
BUILD    := $(ROOT)/build
JOBS     ?= $(shell nproc 2>/dev/null || echo 4)

.PHONY: all prelink 3ds clean test render_dump prelink-shared romdata-list
all: 3ds

# ---------------------------------------------------------------------------
# Game half

PRELINK ?= $(BUILD)/sa3-game.o

# A plain target: sa3's own Makefile knows what to rebuild.
prelink:
	@test -f $(UPSTREAM)/baserom_sa3.gba || { echo "Missing $(UPSTREAM)/baserom_sa3.gba (run tools/bootstrap.sh, then copy your ROM there)"; false; }
	@tools/sync_upstream.sh
	@$(MAKE) -C $(UPSTREAM) PLATFORM=3ds PORT_TOOLS=$(ROOT)/tools -j$(JOBS)
	@cp $(UPSTREAM)/sa3-game.o $(PRELINK)
	@echo "  ->   $(PRELINK) (partial)"

# The shared build. tools/rom_scrub.py zeroes every stretch of the game's
# objects that is the ROM's own bytes, as port/romdata.list.xz lists them
# (object, section, offset, ROM offset, length: no data), and writes the table
# romdata.c copies them back with. The list fits objects built exactly as when
# it was made: from sa3's pinned commit with the patch, and xPack's
# arm-none-eabi-gcc 14.2.1 (what the cloud uses). Anywhere else, a stand-in
# ROM of zeros does as well as the real one (head -c 16777216 /dev/zero).
SHARED_GCC     := 14.2.1
PREFIX         ?= arm-none-eabi-
SA3_OBJ        := $(UPSTREAM)/build/3ds/sa3
ROMDATA_LIST   := port/romdata.list.xz
SCRUB          := $(BUILD)/scrub
PRELINK_SHARED := $(BUILD)/sa3-game-shared.o

define check_shared_gcc
	@v=$$($(PREFIX)gcc -dumpfullversion); [ "$$v" = "$(SHARED_GCC)" ] || \
		{ echo "The shared build needs arm-none-eabi-gcc $(SHARED_GCC) (xPack), not $$v: see docs/BUILDING.md"; false; }
endef

prelink-shared:
	$(check_shared_gcc)
	@test -f $(UPSTREAM)/baserom_sa3.gba || { echo "Missing $(UPSTREAM)/baserom_sa3.gba (your ROM, or 16 MiB of zeros)"; false; }
	@tools/sync_upstream.sh
	@$(MAKE) -C $(UPSTREAM) PLATFORM=3ds PORT_TOOLS=$(ROOT)/tools -j$(JOBS)
	@rm -rf $(SCRUB) && mkdir -p $(SCRUB)/game
	@cd $(SA3_OBJ) && python3 $(ROOT)/tools/rom_scrub.py --from-list $(ROOT)/$(ROMDATA_LIST) $(SCRUB)/game \
		$(SCRUB)/romdata_table.s --objcopy $(PREFIX)objcopy $$(cat objects.txt)
	@$(PREFIX)as -o $(SCRUB)/romdata_table.o $(SCRUB)/romdata_table.s
	@cd $(SCRUB)/game && $(PREFIX)ld -r -o $(PRELINK_SHARED) $$(cat $(SA3_OBJ)/objects.txt) $(SCRUB)/romdata_table.o
	@echo "  ->   $(PRELINK_SHARED) (partial, without the ROM's data)"

romdata-list:
	$(check_shared_gcc)
	@$(MAKE) prelink
	@cd $(SA3_OBJ) && python3 $(ROOT)/tools/rom_scrub.py --list $(BUILD)/romdata.list $(UPSTREAM)/baserom_sa3.gba $$(cat objects.txt)
	@xz -9e -c $(BUILD)/romdata.list > $(ROMDATA_LIST)
	@echo "  ->   $(ROMDATA_LIST)"

# The renderer against pmd-red-3ds's reference one, on this computer
# (tools/test/test_renderer.c): needs only a C compiler.
test:
	@mkdir -p $(BUILD)
	@cc -O2 -Wall -Wno-unused-parameter -o $(BUILD)/test_renderer tools/test/test_renderer.c tools/test/ppu_ref.c \
		port/core/pmd/ppu.c port/core/pmd/bgcache.c port/core/pmd/pmd_glue.c port/core/pmd/gpulist.c -Iport/core/pmd
	@$(BUILD)/test_renderer

# A frame dump from the 3DS rendered on this computer (tools/test/render_dump.c):
#   make render_dump && build/render_dump dump-001.bin
render_dump:
	@mkdir -p $(BUILD)
	@cc -O2 -Wall -Wno-unused-parameter -o $(BUILD)/render_dump tools/test/render_dump.c tools/test/ppu_ref.c \
		port/core/pmd/ppu.c port/core/pmd/bgcache.c port/core/pmd/pmd_glue.c port/core/pmd/gpulist.c -Iport/core/pmd
	@echo "  ->   $(BUILD)/render_dump"

clean:
	rm -rf $(BUILD)/3ds $(BUILD)/sa3-game.o $(PRELINK_SHARED) $(SCRUB) $(BUILD)/sa3-3ds.*
	-$(MAKE) -C $(UPSTREAM) PLATFORM=3ds tidy

# ---------------------------------------------------------------------------
# 3DS half

DEVKITPRO ?= /opt/devkitpro
DEVKITARM ?= $(DEVKITPRO)/devkitARM
CTRU      := $(DEVKITPRO)/libctru
TOOLS_3DS := $(DEVKITPRO)/tools/bin
CC_3DS    := $(DEVKITARM)/bin/arm-none-eabi-gcc
ARCH_3DS  := -marm -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

APP_TITLE  := Sonic Advance 3
APP_DESC   ?= sa3-3ds port (personal build)
APP_AUTHOR := SAT-R / sa3-3ds

3DS_OBJ := $(BUILD)/3ds
PORT_BUILD ?= $(shell git rev-parse --short HEAD 2>/dev/null)
3DS_ELF := $(BUILD)/sa3-3ds.elf

$(3DS_OBJ)/main.o: port/3ds/main.c port/3ds/present_shbin.h port/3ds/gpudraw.h port/core/port.h
	@mkdir -p $(dir $@)
	@$(CC_3DS) -O2 -g -Wall $(ARCH_3DS) -D__3DS__ -DPORT_BUILD='"$(PORT_BUILD)"' -I$(CTRU)/include -c $< -o $@
	@echo "  CC   $<"

# GPU Drawing (the drawing list on the GPU): the 3DS side
$(3DS_OBJ)/gpudraw.o: port/3ds/gpudraw.c port/3ds/gpudraw.h port/core/pmd/gpulist.h port/core/pmd/bgcache.h
	@mkdir -p $(dir $@)
	@$(CC_3DS) -O2 -g -Wall $(ARCH_3DS) -D__3DS__ -I$(CTRU)/include -c $< -o $@
	@echo "  CC   $<"

3DS_OBJS := $(3DS_OBJ)/main.o $(3DS_OBJ)/gpudraw.o

$(PRELINK):
	@echo "Missing $(PRELINK). Put sa3-game.o in the build folder (or run make prelink)."
	@false

# Linked twice: the second time with a table of its function names, for the
# crash handler's reports (tools/crash_syms.py; only read-only data is added
# after the code, so nothing moves).
LINK_3DS = $(CC_3DS) -specs=3dsx.specs -g $(ARCH_3DS) -Wl,--no-warn-rwx-segments
NM_3DS   := $(DEVKITARM)/bin/arm-none-eabi-nm
# (Without python3, as in a plain devkitPro shell, it is linked once, without.)
PYTHON_3DS := $(shell command -v python3 2>/dev/null)
$(3DS_ELF): $(3DS_OBJS) $(PRELINK) tools/crash_syms.py
ifneq ($(PYTHON_3DS),)
	@$(LINK_3DS) -o $(BUILD)/sa3-3ds-nosyms.elf $(3DS_OBJS) $(PRELINK) -L$(CTRU)/lib -lcitro3d -lctru -lm
	@$(PYTHON_3DS) tools/crash_syms.py $(NM_3DS) $(BUILD)/sa3-3ds-nosyms.elf > $(3DS_OBJ)/syms.s
	@$(CC_3DS) $(ARCH_3DS) -c $(3DS_OBJ)/syms.s -o $(3DS_OBJ)/syms.o
	@$(LINK_3DS) -Wl,-Map,$(BUILD)/sa3-3ds.map \
		-o $@ $(3DS_OBJS) $(PRELINK) $(3DS_OBJ)/syms.o -L$(CTRU)/lib -lcitro3d -lctru -lm
	@$(PYTHON_3DS) tools/crash_syms.py $(NM_3DS) $(BUILD)/sa3-3ds-nosyms.elf --check $@
	@rm -f $(BUILD)/sa3-3ds-nosyms.elf
else
	@$(LINK_3DS) -Wl,-Map,$(BUILD)/sa3-3ds.map \
		-o $@ $(3DS_OBJS) $(PRELINK) -L$(CTRU)/lib -lcitro3d -lctru -lm
endif
	@echo "  LD   $@"

$(BUILD)/sa3-3ds.smdh: port/3ds/icon.png
	@$(TOOLS_3DS)/smdhtool --create "$(APP_TITLE)" "$(APP_DESC)" "$(APP_AUTHOR)" $< $@

3ds: $(BUILD)/sa3-3ds.3dsx
$(BUILD)/sa3-3ds.3dsx: $(3DS_ELF) $(BUILD)/sa3-3ds.smdh
	@$(TOOLS_3DS)/3dsxtool $< $@ --smdh=$(BUILD)/sa3-3ds.smdh
	@echo "  3DSX $@"
