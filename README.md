# saturnllr

Shared Sega Saturn engine. A title owns its identity, artwork and hook bodies;
the engine owns the machine, shared recomp-ui app, settings, controllers, Mods,
input preparation, build profiles and release packaging. Sonic R is the first
retail consumer. SH-2 and MC68000 translation comes from the canonical shared
cores; the Genesis dependency supplies its existing MC68000 generator and
release utilities at build time, with no Genesis runtime linked into Saturn.

## Build a title

Initialize a title's submodules recursively. Windows uses MinGW GCC/G++, CMake,
Ninja, SDL3 and a Windows SDK shader compiler. Use the engine command from the
title checkout; submit substantial builds through the shared build queue:

```sh
python saturnllr/tools/build_title.py --title-root . --disc "path/to/game.cue" --bios path/to/bios.bin --build path/to/build --profile quick
```

The command validates the originals, automatically exports boot inputs and
captures the declared finite preparation workload. It compiles native modules
from those inputs with the existing SH-2 function and MC68000 generators.
Unchanged original-derived inputs and generated sources are reused. Captures,
generated code and BIOS/disc bytes belong in the build tree, never Git or a
release. Players select original images once in the application; no compiler,
extracted files or separate asset packs are requested in the player flow.

The ordinary app uses the existing function/events CPU provider, direct disc
access, direct boot, block audio and GPU presentation. These are the previously
released Sonic R providers. VDP and SCSP devices remain modeled; native CPU
translation is not a claim that all devices are high-level implementations.
The supported BIOS is still required for firmware services.

Host delivery uses the pinned shared cores: recomp-presentation-core supplies
the output aspect fit, field pacing at the guest's rational field rate and PNG
captures; recomp-audio-core resamples the SCSP's 44.1 kHz output to the
device rate with drift control and bounded stall concealment. VDP rendering,
SCSP synthesis and CD audio mixing stay in the engine.

`quick` is the default engineering-only profile. `review` uses optimized Release
code with the native review controls and development diagnostics. Use it for
owner playtests. `release` is optimized and excludes debug rings, sampling and
listeners. `lle` is the deliberate portable
reference build. `qa-stop-on-miss` is the explicit diagnostic stop profile.
Development profiles retain queryable rings. Ordinary player builds always link
the real counted SH-2, MC68000 and DSP fallbacks. Missing compiled code runs and
continues; no player setting disables this behavior. The exit report prints
native and interpreted guest instructions and a percentage for all five CPUs.

## Add a title

A consumer has its own `title.json`, assets and hook bodies, plus this small
CMake entry (submodule paths match these names):

```cmake
cmake_minimum_required(VERSION 3.20)
project(MySaturnTitle LANGUAGES C CXX)
include(saturnllr/cmake/SaturnTitle.cmake)
saturnllr_add_title(MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/title.json")
```

For mixed-mode images, disc.track_layout lists one character per track in
CUE order (1 for Mode 1, 2 for raw Mode 2, A for audio). The default is a
Mode 1 boot track followed by audio.
Optional prepare.pad entries use the runner's field:duration:hex-mask
syntax to reach code beyond the menus. The preparation run records its pad
polls under native-inputs for replay through the launcher's test Play action.
For a longer route, prepare.pad_replay names such a recording kept in the title
repository instead. The run must read every poll of it within prepare.frames, so
allow a margin; a shorter run fails and generates nothing.

One run rarely visits everything. `prepare.routes` adds runs, each from power-on, whose
recordings are merged in the order of the list:

```json
"routes": [{"name": "options", "frames": 3000, "pad_replay": "preparation/options.csv", "reason": "..."},
           {"name": "second-visit", "frames": 4000, "pad_replay": "preparation/again.csv", "after": "first", "reason": "..."}]
```

`after` starts from the backup RAM that an earlier route left; the run of `prepare` itself is
named `first`. `battery` starts from a file of the title instead. Each run is kept under
`native-inputs/routes` and repeated only when its own inputs change. A diagnostic folder of
the launcher is a route too: `build_title.py --session FOLDER` replays its `input.csv` from its
`boot.battery`, and turns each arrival in its `native-misses.json` at code without a native
entry into an entry. `--misses FILE`, or `prepare.misses` in the title, takes such a file alone.

Code a title loads over other code is declared as a window in
prepare.function_modules:

```json
{"symbol": "game_stage", "source": "window", "base": 101384192, "size": 131072, "programs": 3}
```

The preparation records every program that runs there, told apart by the words it
executed, whenever and however it was loaded. Each becomes a native module of its
own (`game_stage_v0`, `game_stage_v1` and so on, in order of first execution) and
runs natively only while its own code is in memory. The optional `programs` count
makes a run that recorded another number fail. `captures.json` of each route
lists the recorded programs with their hashes. Loader declarations and hook bindings
that name the window apply to the programs that ran their source address, and to
all of its programs, respectively.

A program that is a file of the disc needs no route. Declared with its address, it is compiled
whether or not a run loaded it, and a recording that matches it is evidence for it:

```json
"disc_programs": [{"symbol": "game_stage_2", "file": "STAGE2.PRS", "packing": "prs", "base": 101384192}]
```

`"discover": true` in a module or window adds the code that no run executed but that the program
itself names: calls through registers whose value is certain, jump tables, and pointers whose
whole code is possible and touches nothing that is loaded, stored or known to change. The latter
becomes a module of its own (`game_main_found`), so a mistake there cannot take proven code away.
A constant store to code stops the build like a recorded one. The build prints how much each
program gained and how many of its executed words this finds without any route.

A game that rewrites its own instructions declares each such word of a module:

```json
"live_words": [{"addresses": ["0601f434", "0601f4a0"], "bytes": 2, "values": ["0009", "000b"], "reason": "..."}]
```

The compiled function reads a live word when it gets there and does what it says. Storing
a declared value is an ordinary store, whoever does it. `bytes: 1` declares only the opcode
or the operand byte. Any other change of compiled code is still allowed: it takes the module
to the counted interpreter until its code is back. The preparation records every store to
executed code with its value and writer. It stops with a declaration to copy when one is
missing, so look for further values its writers can store before adding it. The exit report
lists every such store of the run in `code_write` rows.

The manifest declares identity, disc admission, player count, artwork, optional
hook symbols, function bindings and original-derived preparation spans.
`cmake/SaturnTitle.cmake` owns extraction and application wiring; `build_title.py`
owns generation. A second title needs no launcher, build or packaging script.
The engine's Mods provider supplies supported presentation and recording
features. A title's widescreen data or hook supplies behavior, with shared Fit/16:10/16:9/
21:9/32:9 choices and Off for its original picture.

`widescreen` in the manifest is `true` for a title that is wide whenever RBG0 is on, or an object with
`scenes`, `anchors` and `sites`; `tools/title_widescreen.py` describes the fields. A scene names the
work RAM or VDP2 register values that make the picture wide and the backgrounds that reach over its sides.
Any other picture keeps 4:3 and gets bars. A site is an instruction that knows the screen's width: a side
test, the slope of a culling cone, how far off the game wakes what comes near, or the position of a 2D
object. It carries the word expected there, and code that differs keeps its original width. A change of
site data compiles that program again but does not generate it again. Code that is not compiled is widened
too: the engine looks for its sites as it interprets. The exit report counts the sites, the 2D objects
without a side and the free entries in the game's own lists. Widescreen changes what the game computes, so netplay
peers must agree on it. Internal resolution and scaling only change the picture each player sees.

`saturnllr/mods.h` is the shared guarded mod-plan installation seam. Apply plans
before the first frame or while paused. recomp-mod-core validates original
target identity, expected bytes, overlap and fingerprint and rolls back failed
transactions. RAM and loaded raw-sector image writes are supported in every
profile. A code write invalidates the native modules that own the changed words:
an SH-2 that needs their code continues through the real fallback, the other
stays native, and a module binds again when its bytes match. The loaded-image
view is shared by raw, MODE1 and directory reads; the original disc files stay
read-only. Trusted hook bodies register through the same transactional
interface. This seam does not add an external package importer to the built-in
Mods page.

## Release and review

```sh
python saturnllr/tools/package_title.py --title-root . --disc "path/to/game.cue" --bios path/to/bios.bin --build path/to/release-build --runtime-dir path/to/mingw/bin --stage path/to/new-stage --archive path/to/new-title.zip
```

The packager requires clean default-source identities, builds the engine's
optimized profile and verifies the embedded quality record. It reuses shared
DLL closure and archive verification, stages explicit assets and notices, and
rejects quick/LLE/QA builds and build-machine paths. Disc/BIOS inputs, generated
source, saves, profiles and diagnostics never enter packages.

For a completed release build, `--stage-only` resumes packaging without another
compile. It still validates the compiled source identities and release profile.
A newer default-history engine packager may stage an accepted older runtime pin;
the source identity receipt records the packaging provider separately.

For one unattended startup check, the app's `--launcher --test-play N` interface
activates the real launcher's Play action and runs hidden with muted output.
Use an isolated `--profile-dir`, and `--frame` for a picture. It does not bypass
the launcher. This is startup evidence, not human gameplay acceptance.

`tools/review_title.py --manifest path/to/review.json` provides the native desktop
owner selector. The owner controls the first launch; Play opens the shared
launcher with inputs filled in. Its game starts paused in a normal window with
normal audio. The selector's Play/Resume, Pause, Restart and Capture controls
use the runtime's own review connection, with persistent individual Pass,
Bug found and Deferred notes bound to the executable hash. Closing the selector
leaves an owner game running.

## Standalone firmware application

Firmware applications use the same title entry points with `"kind": "firmware"`
and a BIOS declaration instead of a disc declaration. `templates/firmware` is the
starting point for a separate BIOS title: initialize its `saturnllr` and
`recomp-ui` submodules, and add its own cover artwork. The engine builds native
firmware and sound modules from the developer's original BIOS. Its normal
launcher asks the player only for that BIOS and boots the firmware with no disc.
Build and packaging commands omit `--disc`; player packages contain compiled
code and no firmware image or build tools. The developer's standalone
`saturn-bios` target remains available. Use the named LLE profile only when
explicitly requesting its portable reference.

## License

PolyForm Noncommercial 1.0.0. See [LICENSING.md](LICENSING.md) for borrowed components and their terms.
