# XNU for the Raspberry Pi 5

The macOS 26.5 kernel (`xnu-12377.121.6`), ported to the Raspberry Pi 5.

Based on [Tanuj Ravi Rao's port](https://github.com/tansanrao/xnu); see [CREDITS.md](../CREDITS.md).

> [!WARNING]
> This is experimental. Use it only with disks whose data you can afford to lose.

## Status

Development builds boot macOS 26.5 (25F71) to the desktop on all four cores, with Apple's unmodified
kexts. Tested on three boards, steppings C1 and D0. This tree is a cleaned-up version of those builds.
Its DEVELOPMENT kernel has been booted to the desktop once, on one board (stepping D0).

You also need a boot loader that starts the kernel the way iBoot does, with a device tree for the board,
and drivers for the hardware. The drivers are not public yet.

Known limitations:

- **Sleep** does not work, and cores cannot be taken offline.
- The Cortex-A76 has no **pointer authentication**. The kernel patches the PAC instructions of arm64e
  programs and kexts in memory, to NOPs or their unauthenticated forms.
- Do not rely on **code signing**. Unsigned programs run, and with `amfi_get_out_of_my_way=1` any program
  can claim any entitlement. The kernel notices changed code pages, but only ends programs signed with
  `codesign -o kill`.
- Copying programs with **rsync** while they are being started can give a wrong copy with a broken code
  signature. A program that maps a file, as rsync does, can read instructions that the kernel has
  replaced in memory; the file on the disk does not change. Use `cp`, `ditto`, `cat` or `tar`.
- A **RELEASE** kernel builds but does not boot macOS: in QEMU it stops before `launchd` starts.
- macOS 27 and other boards with the BCM2712 are untested.
- The Raspberry Pi 4 (BCM2711) kernel builds but has never been booted here.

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

The port's own arguments are experimental and off by default, except `ssbs` and `vcmirror`:

| Argument | What it does |
|---|---|
| `hwhash=1` | Uses the CPU's SHA-256 instructions |
| `a64e_dyld=1` | Patches the PAC instructions in dyld's own pages, once for all processes instead of once per process |
| `a64e_rows=1` | Emulates a run of SHA3 instructions in a single trap |
| `a64e_stubs=1` | Replaces SHA3, `ldapur` and `stlur` instructions with branches to equivalent code. **Not ready:** very large programs can get much slower |
| `a64e_kext_eor3=1` | Emulates EOR3 in kexts. Tested in QEMU only |
| `lowmem=1` | Uses memory below the kernel. **Can destroy data** without a loader and drivers made for it |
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
