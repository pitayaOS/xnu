# XNU for the Raspberry Pi 5

The macOS 26.5 kernel (`xnu-12377.121.6`) for the Raspberry Pi 5. It starts macOS to the desktop on all four cores, with Apple's unmodified kexts.

macOS on Apple silicon is built for processors with pointer authentication, which the Pi's Cortex-A76 does not have. The kernel patches these instructions in memory when it loads programs and kexts. The files on the disk stay as they are.

It is based on [Tanuj Ravi Rao's port](https://github.com/tansanrao/xnu); see [CREDITS.md](../CREDITS.md). Apple's own README is [here](../README.md).

## What you need

- a Raspberry Pi 5 and a copy of macOS 26.5 (25F71)
- a boot loader that starts the kernel the way iBoot does, such as [planckBoot](https://github.com/pitayaOS/planckBoot)
- a [device tree](https://github.com/pitayaOS/DeviceTrees) for the board
- drivers: [BroadcomBCM2712](https://github.com/pitayaOS/BroadcomBCM2712), [RP1](https://github.com/pitayaOS/RP1), [InfineonCYW43455](https://github.com/pitayaOS/InfineonCYW43455) and [BroadcomV3D71](https://github.com/pitayaOS/BroadcomV3D71)

## Building

You need a Mac with Apple silicon, Xcode, and Apple's [Kernel Debug Kit 26.5 (25F71)](https://developer.apple.com/download/all/).

```sh
tools/bcm2712/build.sh
```

The script downloads the other sources from Apple's GitHub and bearssl.org. The kernel ends up in `BUILD/development/xnu/kernel.development.bcm2712`, and contains your user name and the build path.

[bcm2712.md](../doc/bcm2712.md) has the boot arguments, what the kernel reads from the device tree, the limits and a map of the source.

## Security

Do not rely on code signing: unsigned programs run. The seal of the system volume is checked only if the device tree asks for it. See [bcm2712.md](../doc/bcm2712.md#security).

## Licence

XNU and the changes to it are under the [Apple Public Source License 2.0](../APPLE_LICENSE). `tools/bcm2712/build.sh` and `EXTERNAL_HEADERS/iBoot/boot_args_abi.h` are under the MIT licence. This project is not affiliated with or endorsed by Apple Inc. or Raspberry Pi Ltd. macOS and Mac are trademarks of Apple Inc. Raspberry Pi is a trademark of Raspberry Pi Ltd.
