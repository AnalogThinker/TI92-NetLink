# TI92-NetLink Calculator Application

Native GCC4TI application for the TI-92 Plus.

## Requirements

- TI-92 Plus
- AMS 2.09 (tested)
- GCC4TI toolchain
- Linux build environment

## Building

From the repository root:

    ./calculator/build.sh

The script compiles `netlink.c` using GCC4TI with `-Os`.

Output: `calculator/netlink.9xz`

## Validated build

- Calculator application: v4.4.6
- Compiler optimization: `-Os`
- Executable size: 20,985 bytes
- Target: TI-92 Plus, AMS 2.09
- No external kernel required

## Notes

The application uses GCC4TI's NoStub format and calls AMS
services directly.

AMS 2.04+ may be compatible but has not been tested.
