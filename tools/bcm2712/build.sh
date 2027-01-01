#!/bin/bash
#
# Builds the kernel for the Raspberry Pi 5 (BCM2712) or the Raspberry Pi 4 (BCM2711).
#
#   tools/bcm2712/build.sh [DEVELOPMENT|RELEASE] [BCM2712|BCM2711]        default: DEVELOPMENT BCM2712
#
# Needs an Apple silicon Mac with Xcode and Apple's Kernel Debug Kit of the macOS that the kernel is for:
# 26.5 (25F71), or 27.3.1 (26C91) with KDKROOT.
# The other sources are downloaded from Apple's GitHub and bearssl.org.
# Everything is written to BUILD/. Delete it to start over.
#
# Environment: KDKROOT       the Kernel Debug Kit
#              BUILD_DIR     the build directory
#              DEVELOPER_DIR the Xcode to use
#
# SPDX-License-Identifier: MIT
# Based on build.sh of https://github.com/blacktop/darwin-xnu-build,
# Copyright (c) 2023-2025 blacktop. The licence text is in CREDITS.md.

set -euo pipefail

config="${1:-DEVELOPMENT}"
board="${2:-BCM2712}"
case "$config $board" in
"DEVELOPMENT BCM2712" | "RELEASE BCM2712") cpu=cortex-a76 ;;
"DEVELOPMENT BCM2711" | "RELEASE BCM2711") cpu=cortex-a72 ;;
*) sed -n '3,13s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac

here="$(cd "$(dirname "$0")" && pwd)"
xnu="$(cd "$here/../.." && pwd)"
: "${BUILD_DIR:=$xnu/BUILD}"
: "${KDKROOT:=/Library/Developer/KDKs/KDK_26.5_25F71.kdk}"
KDKROOT="${KDKROOT%/}"

darwin_version=25.5.0
apple=https://github.com/apple-oss-distributions
# macOS 26.5 versions:
# https://github.com/apple-oss-distributions/distribution-macOS/blob/macos-265/release.json
bootstrap_cmds=bootstrap_cmds-138
availability=AvailabilityVersions-157.2
libplatform=libplatform-375.120.2
libdispatch=libdispatch-1542.100.32
libpthread=libpthread-539.100.4
hfs=hfs-715.120.4
bearssl=7bea48e5e850ab4cafbe68d3765cdaba13a86d6f

say() { printf '\n==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = Darwin ] || die "this needs a Mac"
xcodebuild -version >/dev/null 2>&1 || die "Xcode is missing (the Command Line Tools alone are not enough); see xcode-select -p"
platform_headers="$KDKROOT/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform"
for f in "$platform_headers/CoreEntitlements/V2/API.h" "$KDKROOT/System/Library/KernelSupport/CoreEntitlements/V2/Kernel.h"; do
	[ -f "$f" ] || die "not found: $f
Install the Kernel Debug Kit from https://developer.apple.com/download/all/, 26.5 (25F71) for macOS 26, or set KDKROOT to another one"
done

# GNU tools from Homebrew break the build.
PATH="$(xcode-select -p)/Toolchains/XcodeDefault.xctoolchain/usr/bin:$(xcode-select -p)/usr/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export PATH
cc="$(xcrun -find clang)"
cxx="$(xcrun -find clang++)"
ar="$(xcrun -find ar)"
sdk="$(xcrun --sdk macosx --show-sdk-path)"

mkdir -p "$BUILD_DIR"
BUILD_DIR="$(cd "$BUILD_DIR" && pwd)"
[ -e "$BUILD_DIR/.gitignore" ] || echo '*' > "$BUILD_DIR/.gitignore"
src="$BUILD_DIR/src"
[ "$board" = BCM2712 ] || BUILD_DIR="$BUILD_DIR/$board"
out="$BUILD_DIR/out"
export FAKEROOT_DIR="$BUILD_DIR/fakeroot"       # tools and headers that xnu's makefiles look for
mkdir -p "$src" "$out" "$FAKEROOT_DIR"

# fetch <name> <tag>
fetch() {
	local dir="$src/$1"
	[ -f "$dir/.ready" ] && return
	rm -rf "$dir"
	git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$2" "$apple/$1.git" "$dir"
	if [ -f "$here/$1.patch" ]; then
		git -C "$dir" apply "$here/$1.patch"
	fi
	touch "$dir/.ready"
}

# once <name> <command>...
once() {
	local mark="$out/.$1"
	shift
	[ -f "$mark" ] && return
	"$@"
	touch "$mark"
}

xnu_make() {
	make -C "$xnu" SDKROOT=macosx "TARGET_CONFIGS=$config ARM64 $board" "ARCH_CONFIGS=ARM64" \
		BUILD_WERROR=0 CWARNFLAGS_STD=-w CXXWARNFLAGS_STD=-w BUILD_LTO=0 DO_CTFMERGE=0 \
		"FAKEROOT_DIR=$FAKEROOT_DIR" "DSTROOT=$FAKEROOT_DIR" "KDKROOT=$KDKROOT" \
		"BEARSSL_INCDIR=$src/bearssl/inc" TIGHTBEAMC=tightbeamc-not-supported "RC_DARWIN_KERNEL_VERSION=$darwin_version" "$@"
}

build_mig() {
	fetch bootstrap_cmds "$bootstrap_cmds"
	sed -i '' 's|-o root -g wheel||g' "$src/bootstrap_cmds/xcodescripts/install-mig.sh"
	(cd "$src/bootstrap_cmds" && env LD="$cc" LDPLUSPLUS="$cxx" xcodebuild install -quiet -sdk macosx -project mig.xcodeproj \
		ARCHS=arm64 CODE_SIGN_IDENTITY=- "OBJROOT=$out/mig.obj" "SYMROOT=$out/mig.sym" "DSTROOT=$FAKEROOT_DIR" \
		"RC_ProjectNameAndSourceVersion=$bootstrap_cmds")
}

# The macOS part of AvailabilityVersions' CMakeLists.txt. Xcode has neither cmake nor ninja.
install_availability() {
	local f from="$src/AvailabilityVersions" to="$out/availability"
	local kernel_framework="$FAKEROOT_DIR/System/Library/Frameworks/Kernel.framework/Versions/A" up=../../../../../../..
	local public=(Availability.h AvailabilityInternal.h AvailabilityInternalLegacy.h AvailabilityMacros.h AvailabilityVersions.h)
	local private=(AvailabilityInternalPrivate.h AvailabilityProhibitedInternal.h)
	local dyld=(VersionMap.h for_dyld_priv.inc)
	fetch AvailabilityVersions "$availability"
	mkdir -p "$to" "$kernel_framework/Headers/os" "$kernel_framework/PrivateHeaders" "$FAKEROOT_DIR/usr/include/os" \
		"$FAKEROOT_DIR/usr/local/include/dyld" "$FAKEROOT_DIR/usr/local/include/mach-o" "$FAKEROOT_DIR/usr/local/libexec"
	"$from/availability" --av_version "$availability" --preprocess "$from/availability" "$to/availability"
	for f in "${public[@]}" "${private[@]}" "${dyld[@]}" dyld_version_defines.h os_availability.h; do
		"$to/availability" --preprocess "$from/templates/$f" "$to/$f"
	done
	for f in "${public[@]}"; do
		install -m 644 "$to/$f" "$FAKEROOT_DIR/usr/include/$f"
		ln -sf "$up/usr/include/$f" "$kernel_framework/Headers/$f"
	done
	for f in "${private[@]}"; do
		install -m 644 "$to/$f" "$FAKEROOT_DIR/usr/local/include/$f"
		ln -sf "$up/usr/local/include/$f" "$kernel_framework/PrivateHeaders/$f"
	done
	for f in "${dyld[@]}"; do
		install -m 644 "$to/$f" "$FAKEROOT_DIR/usr/local/include/dyld/$f"
	done
	install -m 644 "$to/dyld_version_defines.h" "$FAKEROOT_DIR/usr/local/include/mach-o/dyld_version_defines.h"
	install -m 644 "$to/os_availability.h" "$FAKEROOT_DIR/usr/include/os/availability.h"
	ln -sf "../$up/usr/include/os/availability.h" "$kernel_framework/Headers/os/availability.h"
	install -m 755 "$to/availability" "$FAKEROOT_DIR/usr/local/libexec/availability.pl"
}

install_headers() {
	install_availability
	xnu_make "OBJROOT=$out/headers.obj" "SYMROOT=$out/headers.sym" installhdrs
	fetch libplatform "$libplatform"
	ditto "$src/libplatform/include" "$FAKEROOT_DIR/usr/local/include"
	ditto "$src/libplatform/private" "$FAKEROOT_DIR/usr/local/include"
}

build_firehose() {
	fetch libdispatch "$libdispatch"
	# shellcheck disable=SC2016 # Xcode's variables
	sed -i '' -e 's|$(SDKROOT)/System/Library/Frameworks/Kernel.framework/PrivateHeaders|$(FAKEROOT_DIR)/System/Library/Frameworks/Kernel.framework/PrivateHeaders|g' \
		-e 's|$(SDKROOT)/usr/local/include|$(FAKEROOT_DIR)/usr/local/include|g' "$src/libdispatch/xcodeconfig/libfirehose_kernel.xcconfig"
	# shellcheck disable=SC2016
	(cd "$src/libdispatch" && env LD="$cc" LDPLUSPLUS="$cxx" xcodebuild install -quiet -target libfirehose_kernel -sdk macosx \
		ARCHS=arm64 VALID_ARCHS=arm64 "OTHER_CFLAGS=\$(inherited) -mcpu=$cpu" "OBJROOT=$out/firehose.obj" \
		"SYMROOT=$out/firehose.sym" "DSTROOT=$FAKEROOT_DIR" "FAKEROOT_DIR=$FAKEROOT_DIR")
	mv "$FAKEROOT_DIR/usr/local/lib/kernel/liblibfirehose_kernel.a" "$FAKEROOT_DIR/usr/local/lib/kernel/libfirehose_kernel.a"
}

common=(-arch arm64 "-mcpu=$cpu" -Os -g -isysroot "$sdk" -mkernel -fno-builtin -fno-common -w
	"-fmacro-prefix-map=$src/=" "-fmacro-prefix-map=$BUILD_DIR/=")
kdk_kernel="$KDKROOT/System/Library/Frameworks/Kernel.framework"
sdk_kernel="$sdk/System/Library/Frameworks/Kernel.framework"

# MACH_KERNEL_PRIVATE is defined, but xnu's installed headers have those sections stripped.
build_pthread() {
	local f xnu_kernel="$FAKEROOT_DIR/System/Library/Frameworks/Kernel.framework"
	fetch libpthread "$libpthread"
	mkdir -p "$objects/pthread"
	for f in kern_init kern_support kern_synch; do
		"$cc" "${common[@]}" -std=gnu11 -nostdinc \
			-DXNU_KERNEL_PRIVATE -DMACH_KERNEL_PRIVATE -DABSOLUTETIME_SCALAR_TYPE -DNEEDS_SCHED_CALL_T \
			-D__PTHREAD_EXPOSE_INTERNALS__ "-D$config" -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
			-D_PTHREAD_CONFIG_JIT_WRITE_PROTECT=0 -Wno-int-conversion \
			-Dpthread_kern=pthread_kec_callbacks -Dcurrent_uthread=pthread_kec_current_uthread \
			-I"$src/libpthread/private" -I"$src/libpthread/include" -I"$src/libpthread" \
			-isystem "$xnu_kernel/PrivateHeaders" -isystem "$xnu_kernel/Headers" \
			-isystem "$kdk_kernel/PrivateHeaders" -isystem "$kdk_kernel/Headers" -isystem "$sdk_kernel/Headers" \
			-c "$src/libpthread/kern/$f.c" -o "$objects/pthread/$f.o"
	done
	"$ar" rcs "$objects/libpthread_kernel.a" "$objects"/pthread/*.o
}

build_bearssl() {
	local f
	if [ "$(git -C "$src/bearssl" rev-parse HEAD 2>/dev/null)" != "$bearssl" ]; then
		rm -rf "$src/bearssl"
		git clone --quiet https://www.bearssl.org/git/BearSSL "$src/bearssl"
		git -C "$src/bearssl" -c advice.detachedHead=false checkout --quiet "$bearssl"
	fi
	mkdir -p "$objects/bearssl"
	for f in hash/md5 hash/sha1 hash/sha2small hash/sha2big mac/hmac rand/hmac_drbg \
		codec/dec32le codec/enc32le codec/dec32be codec/enc32be codec/dec64be codec/enc64be; do
		"$cc" "${common[@]}" -std=c99 -mgeneral-regs-only -ffreestanding -fno-stack-protector \
			-I"$src/bearssl/inc" -I"$src/bearssl/src" -c "$src/bearssl/src/$f.c" -o "$objects/bearssl/$(basename "$f").o"
	done
	"$ar" rcs "$objects/libbearssl_kernel.a" "$objects"/bearssl/*.o
}

# Linked into the kernel for an HFS+ RAM disk as root.
build_hfs() {
	local f component rename=() compression=1
	[ "$board" = BCM2712 ] || compression=0      # its kernel has no fs_compression
	local flags=(-nostdinc -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DPRIVATE "-DARM64_BOARD_CONFIG_$board"
		-DCONFIG_HFS_STATIC=1 "-DHFS_COMPRESSION=$compression" -DFIFO=0 -DQUOTA=0 -DNAMEDSTREAMS=0 -DCONFIG_HFS_DIRLINK=0
		-DCONFIG_SEARCHFS=0 -DCONFIG_PROTECT=0 -UTARGET_OS_OSX -DTARGET_OS_OSX=0 -DTARGET_OS_IPHONE=0
		-I"$src/hfs/core")
	local headers=() platform=(-DXNU_PLATFORM_MacOSX -DXNU_TARGET_OS_OSX=1)
	[ "$board" = BCM2712 ] || platform=(-DXNU_PLATFORM_Darwin)
	fetch hfs "$hfs"
	for component in osfmk bsd iokit libkern pexpert security; do
		headers+=(-isystem "$objects/xnu/EXPORT_HDRS/$component")
	done
	headers+=(-isystem "$kdk_kernel/Headers" -isystem "$kdk_kernel/PrivateHeaders"
		-isystem "$sdk_kernel/PrivateHeaders" -isystem "$sdk_kernel/Headers")
	mkdir -p "$objects/hfs"
	for f in "$src"/hfs/core/*.c "$src"/hfs/hfs_encodings/*.c; do
		rename=()
		case "$f" in */hfs_encodings/*) rename=(-Dhfs_allocated=hfs_encodings_allocated) ;; esac   # both parts have one
		"$cc" "${common[@]}" -std=gnu11 "${flags[@]}" ${rename[@]+"${rename[@]}"} "${headers[@]}" \
			-c "$f" -o "$objects/hfs/$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	"$cc" "${common[@]}" -std=gnu++17 -fno-exceptions -fno-rtti "${flags[@]}" \
		-DXNU_KERNEL_PRIVATE "${platform[@]}" "${headers[@]}" \
		-c "$src/hfs/core/hfs_iokit.cpp" -o "$objects/hfs/core_hfs_iokit.o"
	"$ar" rcs "$objects/libhfs_kernel.a" "$objects"/hfs/*.o
}

lower="$(printf %s "$config" | tr '[:upper:]' '[:lower:]')"
objects="$BUILD_DIR/$lower"
kernel="$objects/xnu/kernel.$lower.$(printf %s "$board" | tr '[:upper:]' '[:lower:]')"
mkdir -p "$objects"

say "Tools and headers"
once mig build_mig
once headers install_headers
once firehose build_firehose

say "Exported headers ($config)"
xnu_make "OBJROOT=$objects/xnu" "SYMROOT=$objects/sym" exporthdrs

say "libpthread, BearSSL, HFS+ ($config)"
build_pthread
build_bearssl
build_hfs

say "Kernel ($config $board)"
archives="$FAKEROOT_DIR/usr/local/lib/kernel/libfirehose_kernel.a"
for f in pthread bearssl hfs; do
	archives="$archives $objects/lib${f}_kernel.a"
done
xnu_make "OBJROOT=$objects/xnu" "SYMROOT=$objects/sym" "LD_KERNEL_ARCHIVES=$archives" build
[ -f "$kernel" ] || die "make succeeded but $kernel is missing"
say "Done: $kernel"
