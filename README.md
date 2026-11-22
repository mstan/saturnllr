# saturnllr

Shared engine for Sega Saturn low-level recompilation. The engine owns Saturn's
memory map and hardware state. The SH-2 and 68000 cores come from the same
shared projects used by [32xllr](../32xllr). Sonic R is the first retail target and
lives in the separate [SonicRRecomp](../SonicRRecomp) consumer.

## Build

Use a C11 and C++17 toolchain. The Saturn-specific SH-2 and 68000 revisions
come from dependency branches in the private SaturnLLR repository.

```sh
git submodule update --init --recursive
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

The headless probe can capture the current composed frame with
`--frame path/to/new-file.ppm` and 44.1 kHz stereo audio with
`--audio path/to/new-file.wav`. To exercise input during development, pass
`--pad <step:steps:hex-mask>` with a Saturn button mask such as `0400` for A.
Use `--frames <count>` to express pad pulses in frames and enable periodic
frame captures with `--capture-every <interval> <directory>`.

Configure `SATURNLLR_DESKTOP=ON` with SDL3 and run `saturn-bios path/to/bios.bin
--window` for normal windowed video, audio and input. The arrow keys steer,
Return is Start, Z/X/C map to A/B/C, A/S/D map to X/Y/Z, and Q/E map to L/R.
An SDL gamepad is supported. Pass `--battery <file>` to keep the Saturn's
backup RAM and firmware settings across launches. The first windowed boot
prefills Set Clock from the host's local time. Headless captures can select
the same behavior with `--host-clock`.

To run the standalone BIOS, omit `--disc`. The BIOS starts at the original
firmware reset vector and opens the Saturn system screens and empty-drive CD
player. For a native BIOS build, supply the locally generated BIOS function
modules and sound catalogs with `SATURNLLR_CPU=function`,
`SATURNLLR_TIME=events`, `SATURNLLR_AUDIO=block`, and `SATURNLLR_VIDEO=gpu`.
The direct boot provider selects its game boot path when a disc is mounted.

`--perf <file>` writes the retained performance report at exit. A desktop run
with `--perf-port <port>` also accepts a newline-terminated `first:count`
request on `127.0.0.1` and replies with the same JSON for that field range.

For the portable SH-2 reference, configure a separate build with
`-DSATURNLLR_SH2_INTERPRETER=ON`. This probe accepts the same arguments and
runs through the same Saturn memory map and device models. It interprets
the SCSP and SCU DSP programs. Enable `-DSATURNLLR_M68K_FALLBACK=ON` and initialize
the `external/musashi` submodule for an independent sound CPU interpreter.
Leave the native 68000 catalog inputs empty to interpret all sound CPU code.
A fallback build with those inputs present counts interpreted catalog misses.

`SATURNLLR_FRT_WAIT_HLE=ON` enables the native slave capture-wait provider in a
separate strict build. It recognizes the guarded four-instruction FRT polling
loop and parks the slave until the peer's capture pulse or a write to the loop's
code. The normal build retains instruction-by-instruction execution.

Pass `--disc path/to/disc.cue` to mount a mixed-mode image through the shared
media reader. The CD block exposes timed status, authentication from the
disc's data area, directory operations, data transfers, and CD audio.

## Private firmware inputs

The original NTSC-U MPR-17933 BIOS unpacks the sound driver and the system
program during startup. Use the probe's `--dump-sound-ram <new-file>` and
`--dump-high-ram <new-file>` options to inspect the live images at a diagnostic
stop. These files and the generated catalogs belong outside Git.

1. Run the portable SH-2 probe without a sound catalog. At the first sound
   dispatch stop, take the first `0x5180` bytes of the sound RAM dump as the
   BIOS driver image. Set `SATURNLLR_SOUND_IMAGE` to this file and
   `SATURNLLR_M68K_STEP_RECOMP` to the shared `M68kStepRecomp` tool built from
   the Genesis recompiler at the pinned 68000 core revision.
2. Rebuild the portable SH-2 probe with the sound catalog and run it through
   the original BIOS entry at `0x06028000`. Use the high RAM dump to obtain
   bytes `0x26000` through `0x4dfff`, inclusive. Set `SATURNLLR_BIOS_RAM_IMAGE`
   to the extracted bytes in the strict build.
3. Run the portable SH-2 probe through the later firmware entry at `0x060f0000`.
   Extract bytes `0xf0000` through `0xf3837` from a high RAM dump. Set
   `SATURNLLR_BIOS_LATE_IMAGE` to that file in the strict build.
4. Advance through the original language and clock screens using pad input.
   During the firmware restart, capture the program installed in high work RAM
   at `0x06010000`. Set `SATURNLLR_BIOS_RESTART_IMAGE` to the bytes from
   `0x10000` through `0x13fff` in the high RAM dump.
5. Rebuild the strict probe with the original BIOS and the prepared images.
   At runtime the guest installs these images itself. Dispatch in work RAM
   and sound RAM checks the bytes fetched from the running machine.
6. The restart program installs another code range at `0x06039000`. Add the
   bytes from `0x39000` through `0x3bfff` as a `0x06039000=path` entry in
   `SATURNLLR_BIOS_ADDITIONAL_RAM`. This option accepts a CMake list for
   separate ranges and overlapping overlays.
7. Obtain the 1024-byte SCSP effects program from live sound RAM at `0x20140`
   after restart. Set `SATURNLLR_DSP_PROGRAMS` to that private file. The
   catalog guards each live DSP operation, including words observed while a
   program is being installed.
8. The NTSC-U restart program uploads 32 SCU DSP instructions from work RAM
   at `0x06013280`. Set `SATURNLLR_SCU_DSP_PROGRAMS` to the private 128-byte
   program. The strict build guards each instruction against the program the
   BIOS uploads.

Retail programs may install further code in either bank of work RAM or patch
the active sound driver. Use the live low- or high-RAM and sound dumps to map
those bytes into `SATURNLLR_BIOS_ADDITIONAL_RAM` and `SATURNLLR_SOUND_ADDITIONAL`
at the correct guest addresses. Add each observed code variant to the list.
Use `--dump-scu-dsp` for separately uploaded SCU DSP programs.

## Bring-up

The original MPR-17933 firmware starts at its reset vector in an NTSC-U
machine. The master SH-2 executes cache and work-RAM initialization, SMPC status
queries, the CD block startup check, and initial SCU and video configuration.
The BIOS uploads the sound driver to SCSP RAM, releases the 68000 and polls
a standard Saturn pad through SMPC. VDP2 blanking edges drive the BIOS's
frame handlers, and VDP1 runs the initial clipping and draw-end commands.
The master SH-2 continues into the programs it unpacked in high work RAM.
The slave holds reset during this part of startup. The headless probe reports
the first unsupported operation with CPU and bus details.

The shared media reader opens the supported multi-file mixed-mode BIN/CUE layout,
preserves audio pregaps, reads raw or MODE1 sectors and identifies the Saturn
initial program and ISO 9660 first-read file. The original BIOS authenticates
the mounted image, copies the Initial Program into work RAM and enters it.
The Sonic R Initial Program loads the original first-read file through the BIOS
and CD block. Retail execution coverage is still in development.

The probe renders the original BIOS language and clock screens, the startup
logo, and the empty-drive CD player through the shared VDP1 and VDP2 providers.
The original 68000 program drives navigation cues through the SCSP slot mixer
and uploads the effects program. The strict probe executes the effects and SCU
DSP programs through compiled catalogs. SCU DMA moves guest data through the
shared bus and signals completion to the firmware.

Hardware references are Sega's [Boot ROM manual](https://antime.kapsi.fi/sega/files/ST-079B-R3-011895.pdf),
[SMPC manual](https://antime.kapsi.fi/sega/files/ST-169-R1-072694.pdf),
[SCSP manual](https://antime.kapsi.fi/sega/files/ST-077-R2-052594.pdf),
[SCU manual](https://antime.kapsi.fi/sega/files/ST-097-R5-072694.pdf), and
[disc format specification](https://antime.kapsi.fi/sega/files/ST-040-R4-051795.pdf).
