# XNU for the Raspberry Pi 5

The macOS 26.5 kernel (`xnu-12377.121.6`), ported to the Raspberry Pi 5.

Based on [Tanuj Ravi Rao's port](https://github.com/tansanrao/xnu); see [CREDITS.md](../CREDITS.md).

> [!WARNING]
> This is experimental. Use it only with disks whose data you can afford to lose.

## Status

Development builds boot macOS 26.5 (25F71) to the desktop on all four cores, with Apple's unmodified
kexts. Tested on three boards, steppings C1 and D0. This tree is a cleaned-up version of those builds.
Its DEVELOPMENT kernel has been booted to the desktop once, on one board (stepping D0), and the kernel
of the version before it on another (stepping C1).

You also need:

- a boot loader that starts the kernel the way iBoot does. **It is not public yet.**
- a [device tree](https://github.com/pitayaOS/DeviceTrees) for the board
- drivers: [BroadcomBCM2712](https://github.com/pitayaOS/BroadcomBCM2712) (NVMe, clocks, the pins of the
  radio chip), [RP1](https://github.com/pitayaOS/RP1) (USB, Ethernet, fan, header),
  [InfineonCYW43455](https://github.com/pitayaOS/InfineonCYW43455) (Wi-Fi, Bluetooth) and
  [BroadcomV3D71](https://github.com/pitayaOS/BroadcomV3D71) (Metal). The display's driver is not public
  yet.

Known limitations:

- **Sleep** does not work, and cores cannot be taken offline.
- The Cortex-A76 has no **pointer authentication**. The kernel patches the PAC instructions of arm64e
  programs and kexts in memory, to NOPs or their unauthenticated forms.
- Do not rely on **code signing**. Unsigned programs run, and with `amfi_get_out_of_my_way=1` any program
  can claim any entitlement. The kernel notices changed code pages, but only ends programs signed with
  `codesign -o kill`.
- The **shared cache** (`dyld_shared_cache_arm64e.*`): `cat`, `cp`, `tar` and `ditto` copy it correctly
  (`cat` checked on a Raspberry Pi, the others in QEMU). Programs that map its files see the
  instructions that the kernel has replaced in memory; `rsync` stops with an error and makes no copy.
  The files on the disk do not change. How Time Machine and Apple's installer read them is not known.
- A program that maps another program's file before that one's very first start can see replaced
  instructions in it. `rsync` can, if it is copying the file at that moment.
- **Swap** is written to the disk unencrypted, although `sysctl vm.swapusage` says "encrypted".
- The **seal of the system volume** is not checked at startup.
- **Do not update macOS.** The kernel accepts no trust caches, and in QEMU Apple's installer ended with an
  error.
- After a program has read `/usr/lib/dyld`, for a copy or a checksum, program starts can stay about 15 %
  slower until the next restart. `a64e_dyld=1` avoids that.
- **`dtrace`** is not built in.
- HFS+ and pthread support are built in. With Apple's `HFS.kext` or `pthread.kext` in the kernel
  collection, the kernel panics at startup.
- A **RELEASE** kernel builds but does not boot macOS: in QEMU it stops before `launchd` starts.
- macOS 27 and other boards with the BCM2712 are untested.
- The Raspberry Pi 4 (BCM2711) kernel builds but has never been booted here.

## Fixed since the first version

In the first version of this tree (`68a0e580f`):

- The kernel panicked when macOS prepared an update.
- Without `wsmetal=1`, programs other than WindowServer could be changed in memory by mistake. They then
  took a wrong branch, without any error message.
- `rsync` could make a wrong copy of a program that was being started. Copies of the shared cache had
  wrong pages, also those made by `cp` or `cat`.
- The serial console's output could stop for good. After more input the kernel panicked.
- `fs_usage`, `sc_usage` and `ktrace` ended with "Invalid argument".
- Compressed files on HFS+ disks looked empty, and `cp` made empty copies of them.
- `cpus=` with fewer than four cores, and `cpumask=`, made the kernel panic at startup.
- A fault of the hardware random number generator made the kernel panic.
- The text of a panic could be missing on the serial port while the console was also on the screen.
- Programs that use `ldapur` or `stlur` at an unaligned address were ended.
- The two versions before this one did not protect the system code that all programs share in memory
  well enough: a program could change it for the others. Please do not use them any more. The new
  protection was checked by reading the code and by normal starts, not by a test that tries to get
  around it.

## Building

You need:

- a Mac with Apple silicon, and Xcode (tested with 27.3); the Command Line Tools alone are not enough
- Apple's **Kernel Debug Kit 26.5 (25F71)**, from <https://developer.apple.com/download/all/>
- about 1 GB of free space, and an internet connection for the first build

Then run:

```sh
tools/bcm2712/build.sh              # or: tools/bcm2712/build.sh RELEASE
```

The script downloads the other sources it needs from Apple's GitHub and bearssl.org. The kernel ends up
in `BUILD/development/xnu/kernel.development.bcm2712`. Delete `BUILD` to start over.

The kernel contains your user name and the build path.

## Boot arguments

To boot macOS:

```
fips_mode=0x40 dyld_flags=0x9 -wdt-no-iokit -no_sigsys amfi_get_out_of_my_way=1 amfi_allow_any_signature=1
```

| Argument | Without it |
|---|---|
| `fips_mode=0x40` | corecrypto's self-test panics |
| `dyld_flags=0x9` | Booting stops before `launchd` starts. Has no effect in a RELEASE kernel |
| `-wdt-no-iokit` | IOKit's busy timeout panics during startup in QEMU. Not tried on a Raspberry Pi |
| `-no_sigsys` | Programs get a SIGSYS signal for unknown system calls. DEVELOPMENT kernels only |
| `amfi_get_out_of_my_way=1` | Ad-hoc signed programs with Apple's private entitlements are killed |
| `amfi_allow_any_signature=1` | No difference found so far |

The port's own arguments are experimental and off by default, except `ssbs`, `vcmirror`, `a64e_shown` and
`a64e_cacheread`:

| Argument | What it does |
|---|---|
| `hwhash=1` | Uses the CPU's SHA-256 instructions |
| `a64e_dyld=1` | Patches the PAC instructions in dyld's own pages, once for all processes instead of once per process |
| `a64e_rows=1` | Emulates a run of SHA3 instructions in a single trap |
| `a64e_stubs=1` | Replaces SHA3, `ldapur` and `stlur` instructions with branches to equivalent code. Tested on one board. Has no effect on libraries that a program brings along |
| `a64e_kext_eor3=1` | Emulates EOR3 in kexts. Tested in QEMU only |
| `lowmem=1` | Uses memory below the kernel. **Can destroy data** without a loader and drivers made for it |
| `a64e_shown=0` | A program's file seen through a mapping can have replaced instructions, as copies by `rsync` then do |
| `a64e_cacheread=0` | `cp`, `cat` and others read the shared cache's files with replaced instructions |
| `wsmetal=1` | WindowServer is not changed to draw without a GPU. For use with BroadcomV3D71 |
| `ssbs=0` | Switches speculative store bypass off. The default leaves Spectre variant 4 open |
| `vcmirror=0` | Does not copy the serial console to the screen |

For debugging: `proclog=1` logs every exec and exit, and `systrace=<pid>` logs the system calls of
that process.

## Where things are

| | |
|---|---|
| `osfmk/arm64/arm64e_compat.c` | arm64e programs and kexts on a processor without pointer authentication |
| `osfmk/arm64/machine_routines_bcm2712.c` | Interrupt controller, timer and processor cores |
| `iokit/Kernel/arm/BCM2712*` | Platform expert, processors, interrupts and serial port for IOKit |
| `osfmk/arm64/bcm2712_debug.c` | Debugging aids |
| `config/MASTER.arm64.bcm2712` | The kernel's configuration |
| `tools/bcm2712` | The build script, and patches for HFS and libpthread |

Board-specific code in Apple's files is mostly inside `#if defined(ARM64_BOARD_CONFIG_BCM2712)`.
Some changes are unconditional, or are `#if`s for options this configuration leaves out (`IPSEC`,
`KPERF`).

## Licence

XNU and the changes to it are under the [Apple Public Source License 2.0](../APPLE_LICENSE). The build
script and `EXTERNAL_HEADERS/iBoot/boot_args_abi.h` are under the MIT licence.

Raspberry Pi is a trademark of Raspberry Pi Ltd. macOS and Apple are trademarks of Apple Inc. This
project is not affiliated with either.
