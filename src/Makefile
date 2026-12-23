# Leonida Enhanced Edition: everything that ships is built from this repository.
#
#   make         -> leonida-ee.elf, after building every part it embeds:
#                   radio/vi-radio.elf  (radio player, CMake against third_party/onionhen)  -> vi_radio_elf.h
#                   radio/custom/radiocustom.elf (Custom station tool, nasm + SDK)          -> radiocustom_elf.h
#                   radioinject/ri.c, icon.c (in-game caves, host gcc/ld/objcopy)          -> ri_cave.h, ri_iconhook.h
#                   icon/*.rgba (Custom wheel icon)                                         -> ri_icon.h
#                   and checks the cave map (check_caves.py).
#   make clean   -> removes every build output.
#
# Needs the PS5 Payload SDK (PS5_PAYLOAD_SDK), clang/lld, nasm, xxd, gcc, binutils, cmake, ninja, python3: the image in
# ../build/Dockerfile has all of them (../build/build.sh runs this Makefile in it). Hand-kept, not generated:
# patches.h (the patch bytes) and iconpick2.h (icon pick cave, no source).
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
CFLAGS := -Wall -Wextra -O2
ICON ?= icon/custom-icon-flat.rgba
ONIONHEN := $(CURDIR)/../third_party/onionhen/source
RADIO_OBJ := $(CURDIR)/obj/radio

GEN := vi_radio_elf.h radiocustom_elf.h ri_cave.h ri_iconhook.h ri_icon.h

all: leonida-ee.elf

leonida-ee.elf: vipatch.c game_build.h proc_rw.h patches.h cash.h cash_picker.h colorfilter.h live_code.h names_site.h cave_guard.h weather.h weather_runtime.h world_rows.h water_sun.h label_text.h tab_base.h tab_pointers.h radio_stall.h radio_scan.h radio/game_data.h iconpick2.h \
               caves.map port/caves.map check_caves.py port/check_asm.py port/tab_pointers.py port/tabrows.py $(wildcard asm/*.asm hz120/*.asm) $(GEN)
	python3 check_caves.py
	python3 port/check_asm.py
	python3 -B port/tab_pointers.py
	python3 fnv.py --header vi_radio_elf.h radiocustom_elf.h
	$(CC) $(CFLAGS) -o $@ vipatch.c

ri_icon.h: $(ICON) mk_icon_h.py
	python3 mk_icon_h.py $(ICON) ri_icon.h

ri_cave.h: radioinject/ri.c radioinject/link.ld radioinject/build.sh
	bash radioinject/build.sh

ri_iconhook.h: radioinject/icon.c radioinject/icon.ld radioinject/build_icon.sh
	bash radioinject/build_icon.sh

radiocustom_elf.h: radio/custom/radiocustom.elf
	xxd -i -n radiocustom_elf $< > $@

radio/custom/radiocustom.elf: radio/custom/radiocustom.c radio/game_data.h game_build.h proc_rw.h radio/custom/offcave.asm radio/custom/skipcave.asm radio/custom/build.sh
	bash radio/custom/build.sh

vi_radio_elf.h: radio/vi-radio.elf
	xxd -i -n vi_radio_elf $< > $@

radio/vi-radio.elf: radio/CMakeLists.txt radio/game_data.h game_build.h $(wildcard radio/player/*.[ch] radio/svc/*.[ch] radio/third_party/*)
	$(PS5_PAYLOAD_SDK)/bin/prospero-cmake -S $(ONIONHEN) -B $(RADIO_OBJ) -G Ninja -DCMAKE_BUILD_TYPE=Release \
	  -DPS5_PAYLOAD_SDK=$(PS5_PAYLOAD_SDK) -DVI_PATCH_RADIO_DIR=$(CURDIR)/radio >/dev/null
	ninja -C $(RADIO_OBJ) vi_radio
	cp $(RADIO_OBJ)/bin/vi-radio.elf $@

clean:
	rm -rf obj leonida-ee.elf $(GEN) radio/vi-radio.elf radio/custom/radiocustom.elf radio/custom/offcave.bin \
	  radio/custom/offcave.h radio/custom/skipcave.bin radio/custom/skipcave.h \
	  radioinject/ri.o radioinject/ri.elf radioinject/ri.bin radioinject/icon.o radioinject/icon.elf radioinject/icon.bin

.PHONY: all clean
