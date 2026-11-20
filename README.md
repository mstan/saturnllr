# saturnllr

Shared engine for Sega Saturn low-level recompilation. The engine owns Saturn's
memory map and hardware state. The SH-2 core is pinned directly from the same
repository used by [32xllr](../32xllr). Sonic R is the first retail target and
lives in the separate [SonicRRecomp](../SonicRRecomp) consumer.

## Build

Use a C11 and C++17 toolchain. The current SH-2 submodule URL resolves to the
sibling `sh2-recomp-core` repository. Enable file transport for these local
trusted checkouts.

```sh
git -c protocol.file.allow=always submodule update --init
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure --timeout 0
```

Set `-DSATURNLLR_BIOS=path/to/bios.bin` at configure time to build the strict
`saturn-bios` probe with a native firmware catalog. The generated C stays in
the build directory. Supply the same original 512 KiB BIOS at runtime.

```sh
saturn-bios path/to/bios.bin 2000000
```

For the portable CPU reference, configure a separate build with
`-DSATURNLLR_SH2_INTERPRETER=ON`. This probe accepts the same arguments and
runs through the same Saturn memory map and device models.

Pass `--disc path/to/disc.cue` to provision the CD block with a real track
layout. The CD block currently exposes its reset signature, early command
status and table-of-contents transfer.

## Bring-up

The original MPR-17933 firmware starts at its reset vector in an NTSC-U
machine. The master SH-2 executes cache and work-RAM initialization, SMPC status
queries, the CD block startup check, and initial SCU and video configuration.
Native dispatch checks the live fetched instruction at the current address,
including the firmware code copied to high work RAM. The slave holds reset
during this part of startup. The headless probe reports the first unsupported
operation and its address, access width and value.

The shared media reader opens the supported multi-file mixed-mode BIN/CUE layout,
preserves audio pregaps, reads MODE1 sectors and identifies the Saturn initial
program and ISO 9660 first-read file. The CD block uses its track layout. Guest
sector transfer and disc boot still need implementation.

The first remaining firmware boundary is the SCSP common control register.
Full BIOS presentation and the retail handoff still need SCSP and its 68000,
video rendering, SCU DMA, SMPC peripherals and the remainder of the CD
protocol. Use the completed original route to qualify a selectable
host-native boot service that can consolidate media transfer and BIOS setup at
the guest's handoff boundary.

Hardware references are Sega's [Boot ROM manual](https://antime.kapsi.fi/sega/files/ST-079B-R3-011895.pdf),
[SMPC manual](https://antime.kapsi.fi/sega/files/ST-169-R1-072694.pdf),
[SCU manual](https://antime.kapsi.fi/sega/files/ST-097-R5-072694.pdf), and
[disc format specification](https://antime.kapsi.fi/sega/files/ST-040-R4-051795.pdf).
