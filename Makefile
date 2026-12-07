# SPDX-License-Identifier: GPL-2.0-only
# KaiHEN Updater: a homebrew app that updates kaiHEN and reloads it without a
# restart of the console.
#   make REPOSITORY=NAME/kaihen   updates from a fork's releases
DEVKITPRO ?= /opt/devkitpro
LIBOUNCE ?= $(DEVKITPRO)/libounce
PORTLIBS ?= $(DEVKITPRO)/portlibs/switch
REPOSITORY ?= ouncebrew/kaihen
VERSION ?= 1.0.0
include $(LIBOUNCE)/switch2_cpu.mk
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
OUT := build
OBJECTS := $(patsubst source/%.c,$(OUT)/%.o,$(wildcard source/*.c))
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections \
    -fdata-sections -MMD -MP -D__SWITCH__ -D__SWITCH2__ \
    -DREPOSITORY='"$(REPOSITORY)"' \
    -Ithird_party/libkaihen -I$(LIBOUNCE)/include -isystem $(PORTLIBS)/include
LDFLAGS := $(ARCH) -specs=$(OUT)/switch.specs -Wl,--gc-sections
LIBS := -L$(LIBOUNCE)/lib -L$(PORTLIBS)/lib -ljson-c -lminizip -lz -lounce_core -lm

all: $(OUT)/kaihen-updater.nro

$(OUT):
	mkdir -p $@

$(OUT)/switch.specs: $(LIBOUNCE)/switch.specs | $(OUT)
	sed 's|%:getenv(DEVKITPRO /libnx/switch.ld)|$(abspath $(LIBOUNCE))/switch.ld|' $< > $@

# Changes only when REPOSITORY does.
$(OUT)/repository: FORCE | $(OUT)
	echo '$(REPOSITORY)' | cmp -s - $@ || echo '$(REPOSITORY)' > $@

$(OUT)/update.o: $(OUT)/repository

$(OUT)/%.o: source/%.c | $(OUT)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(OUT)/kaihen-updater.elf: $(OBJECTS) $(OUT)/switch.specs
	$(PREFIX)gcc $(LDFLAGS) $(OBJECTS) $(LIBS) -o $@

$(OUT)/kaihen-updater.nacp: Makefile | $(OUT)
	$(DEVKITPRO)/tools/bin/nacptool --create "KaiHEN Updater" "kaiHEN" "$(VERSION)" $@

$(OUT)/kaihen-updater.nro: $(OUT)/kaihen-updater.elf $(OUT)/kaihen-updater.nacp icon.jpg
	$(DEVKITPRO)/tools/bin/elf2nro $< $@ --nacp=$(OUT)/kaihen-updater.nacp --icon=icon.jpg

clean:
	rm -rf $(OUT)

FORCE:

-include $(OBJECTS:.o=.d)
.PHONY: all clean FORCE
