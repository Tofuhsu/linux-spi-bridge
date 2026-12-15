# Runs on macOS with an Apple silicon CPU. Needs Docker, qemu, dtc,
# arm-none-eabi-gcc, python3 and a C compiler.
LINUX     := linux-6.18.68
BUILDROOT := buildroot-2026.08.2
EMU_REPO  := https://github.com/Tofuhsu/cortex-m-emu.git
EMU_BASE  := 830d019

.PHONY: fetch linux modules firmware test test-debug unit clean

fetch:
	mkdir -p dl
	cd dl && curl -fLO https://cdn.kernel.org/pub/linux/kernel/v6.x/$(LINUX).tar.xz
	cd dl && curl -fLO https://buildroot.org/downloads/$(BUILDROOT).tar.xz
	cd dl && shasum -a 256 -c ../linux/SHA256SUMS

# The first run takes longest, because it builds the cross compiler.
linux:
	linux/build.sh rootfs
	linux/build.sh kernel normal
	linux/build.sh kernel debug

modules:
	linux/build.sh modules normal
	linux/build.sh modules debug

firmware:
	$(MAKE) -C firmware

# My emulator plus a live UART and a removable sensor.
emu:
	git clone -q $(EMU_REPO) emu
	cd emu && git checkout -q $(EMU_BASE) && git apply ../tests/emulator.patch

emu/build/cortex-m-emu: | emu
	$(MAKE) -C emu build/cortex-m-emu

build/comp: tests/comp.c tests/firmware_comp.c drivers/lsb_bme280_comp.h
	@mkdir -p build
	cc -std=c11 -O2 -Wall -Wextra -fwrapv -Itests/shim -Idrivers -Itests tests/comp.c tests/firmware_comp.c -o $@
	cc -std=c11 -O1 -Wall -Wextra -fsanitize=undefined -fno-sanitize-recover=all -Itests/shim -Idrivers -Itests \
	    tests/comp.c tests/firmware_comp.c -o $@_ub

# No Linux needed: the arithmetic, and the firmware on the emulator.
unit: build/comp firmware emu/build/cortex-m-emu
	build/comp 20000000 1
	build/comp_ub 5000000 3 room
	cd tests && python3 -m unittest test_bridge

test: unit modules
	cd tests && python3 -m unittest -v test_system

test-debug: unit modules
	cd tests && LSB_KERNEL=debug python3 -m unittest -v test_system

clean:
	rm -rf build out
	$(MAKE) -C firmware clean
