DEVKITPRO ?= /opt/devkitpro
DEVKITA64 ?= $(DEVKITPRO)/devkitA64
TOOLCHAIN := $(DEVKITA64)/bin/aarch64-none-elf-
OUT := ../../build/devtools

.PHONY: all nca-lib
all: nx_release
nca-lib: $(OUT)/libdevtools-nca.a

$(OUT)/nca.o: nca/nca.c nca/nca.h Makefile
	mkdir -p $(OUT)
	$(TOOLCHAIN)gcc -std=c11 -march=armv8-a -O2 -fPIE -ffunction-sections -fdata-sections \
	    -Wall -Wextra -Werror -I$(DEVKITPRO)/libnx/include -c $< -o $@

$(OUT)/libdevtools-nca.a: $(OUT)/nca.o
	$(TOOLCHAIN)ar rcs $@ $<

.PHONY: nx_release nx_debug nx_audit
nx_release nx_debug nx_audit:
	$(MAKE) -f Makefile.native VARIANT=$(@:nx_%=%)
