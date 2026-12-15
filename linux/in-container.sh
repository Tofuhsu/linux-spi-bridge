#!/bin/bash
# Runs inside the build container. /build is a Docker volume (case sensitive,
# which the kernel needs and the macOS file system is not); /work is the repo.
set -euo pipefail
LINUX=6.18.68 BUILDROOT=2026.08.2
SRC=/build/linux-$LINUX BR=/build/buildroot-$BUILDROOT
BOARD=/work/linux/br-external/board/virt OUT=/work/out
mkdir -p "$OUT"

unpack() {
	[ -d "$SRC" ] || tar xf "/work/dl/linux-$LINUX.tar.xz" -C /build
	[ -d "$BR" ] || tar xf "/work/dl/buildroot-$BUILDROOT.tar.xz" -C /build
}

kernel() { # normal | debug
	local o=/build/k-$1 frags=$BOARD/kernel.fragment
	[ "$1" = debug ] && frags="$frags $BOARD/debug.fragment"
	mkdir -p "$o"
	make -s -C "$SRC" ARCH=arm64 O="$o" allnoconfig
	(cd "$SRC" && ./scripts/kconfig/merge_config.sh -m -O "$o" "$o/.config" $frags) >"$o/merge.log"
	make -s -C "$SRC" ARCH=arm64 O="$o" olddefconfig
	make -s -C "$SRC" ARCH=arm64 O="$o" -j"$(nproc)" Image modules
	mkdir -p "$OUT/$1"
	cp "$o/arch/arm64/boot/Image" "$OUT/$1/"
	find "$o/drivers" -name '*.ko' -exec cp {} "$OUT/$1/" \;
	cp "$o/.config" "$OUT/$1/config"
}

rootfs() {
	make -s -C "$BR" O=/build/br BR2_EXTERNAL=/work/linux/br-external lsb_virt_defconfig
	make -C "$BR" O=/build/br BR2_EXTERNAL=/work/linux/br-external >/build/br.log 2>&1 ||
		{ tail -40 /build/br.log; exit 1; }
	cp /build/br/images/rootfs.cpio.gz "$OUT/"
}

modules() { # normal | debug
	# Out-of-tree build on a copy, so no build files land in the repo.
	rm -rf "/build/m-$1" && cp -r /work/drivers "/build/m-$1"
	if [ "$1" = debug ]; then
		cp /work/tests/selfcheck/lsb_selfcheck.c "/build/m-$1/"
		echo 'obj-m += lsb_selfcheck.o' >>"/build/m-$1/Makefile"
	fi
	make -s -C "$SRC" ARCH=arm64 O="/build/k-$1" M="/build/m-$1" W=1 "${@:2}" modules
	mkdir -p "$OUT/$1"
	cp "/build/m-$1"/*.ko "$OUT/$1/"
}

unpack
"$@"
