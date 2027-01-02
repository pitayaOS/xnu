# Credits

## Tanuj Ravi Rao

Tanuj Ravi Rao first ported XNU to the Raspberry Pi 5: <https://github.com/tansanrao/xnu>, branch
`xnu-on-pi`. This tree started from commit `0c7ff3823a5e` (September 2026), and most of the board
support still comes from there:

- the interrupt controller, secondary core bring-up, the serial port, the platform expert
  (`iokit/Kernel/arm/BCM2712*`, `osfmk/arm64/machine_routines_bcm2712.c`,
  `osfmk/arm64/bcm2712_interrupt.h`, `pexpert/pexpert/arm64/BCM2712.h`, `pexpert/arm/pe_serial.c`)
- the first support for the hardware random number generator (`osfmk/arm64/bcm2712_entropy.*`; the
  register code in `pexpert/pexpert/arm64/bcm2712_rng.h` has been written anew)
- the use of BearSSL in place of Apple's corecrypto (`libkern/crypto/bearssl_*`,
  `osfmk/prng/bearssl_prng.c`)
- the kernel configuration (`config/MASTER.arm64.bcm2712`), and the changes that let the kernel
  build without parts that Apple does not publish

Their Raspberry Pi 4 (BCM2711) files are included (`config/MASTER.arm64.bcm2711` and the files with
`BCM2711` or `bcm2711` in their names).

The patches in `tools/bcm2712` come from their forks of HFS and libpthread:
<https://github.com/tansanrao/hfs> (commit `52c2f1626bed`) and
<https://github.com/tansanrao/libpthread> (commit `ce20b31243d1`).

## Alex Garcia

The work since then (December 2026): running arm64e programs and kexts on a processor without pointer
authentication (`osfmk/arm64/arm64e_compat.c`), the changes needed to boot macOS to the desktop,
use of the firmware's mailbox and of the board's clock, memory below the kernel, debugging aids
(`osfmk/arm64/bcm2712_debug.c`), running the kernel at EL2 (`osfmk/arm64/start.s`), the workarounds for faults of
the Cortex-A76 (`osfmk/arm64/cortex_a76.c`), its counters (`osfmk/arm64/cpc_pmuv3.c`), sleep, hibernation
(`osfmk/arm64/hibernate_asm.s` and what was missing around it), the kernel's side of
Apple's Hypervisor.framework (`osfmk/arm64/hv/`; the names are from Apple's published unit tests, and
`hv_kern_types.h` and `osfmk/kern/hv_support_kern.h` are Apple's own, from the macOS SDK), starting
macOS 27 (`osfmk/kern/macos27.h`, `bsd/kern/macos27.c`), and bug fixes. `bsd/kern/trace_codes`, a file
without comments, was changed too.

## Apple

XNU, libpthread, HFS, libdispatch, libplatform, AvailabilityVersions and bootstrap_cmds are Apple's:
<https://github.com/apple-oss-distributions>. XNU and all changes to it here are under the Apple Public
Source License 2.0, in [APPLE_LICENSE](APPLE_LICENSE), except where a file says otherwise.

## blacktop

<https://github.com/blacktop/darwin-xnu-build>. `tools/bcm2712/build.sh` is based on the `build.sh` there.
Also from that project are `EXTERNAL_HEADERS/iBoot/boot_args_abi.h` and the changes for building
outside Apple in `bsd/sys/make_symbol_aliasing.sh`, `makedefs/MakeInc.cmd`, `makedefs/MakeInc.def`,
`makedefs/MakeInc.kernel`, `osfmk/arm64/proc_reg.h`, `osfmk/vm/vm_shared_region.c` and
`pexpert/pexpert/arm64/VMAPPLE.h`.

    MIT License

    Copyright (c) 2023-2025 blacktop

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all
    copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
    SOFTWARE.

## BearSSL

<https://www.bearssl.org>, by Thomas Pornin. The build downloads it and links it into the kernel.

    Copyright (c) 2016 Thomas Pornin <pornin@bolet.org>

    Permission is hereby granted, free of charge, to any person obtaining
    a copy of this software and associated documentation files (the
    "Software"), to deal in the Software without restriction, including
    without limitation the rights to use, copy, modify, merge, publish,
    distribute, sublicense, and/or sell copies of the Software, and to
    permit persons to whom the Software is furnished to do so, subject to
    the following conditions:

    The above copyright notice and this permission notice shall be
    included in all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
    EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
    MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
    NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
    BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
    ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
    CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
    SOFTWARE.

## NetBSD and OpenBSD

The register offsets and bits in `pexpert/pexpert/arm64/bcm2712_rng.h` are from NetBSD's
`sys/dev/ic/rng200reg.h` and OpenBSD's `sys/dev/fdt/bcm2711_rng.c`.
