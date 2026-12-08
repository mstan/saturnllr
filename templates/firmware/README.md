# Sega Saturn BIOS

The original Saturn boot screen and system menu, using saturnllr's shared
launcher and native runtime. Select your original MPR-17933 BIOS in the normal
launcher, then Play. No disc is required. The supported 512 KiB image has
SHA-256 `96e106f740ab448cf89f0dd49dfbac7fe5391cb6bd6e14ad5e3061c13330266f`.
Original firmware and generated code are local build inputs and are not in
this repository. Player builds contain compiled code; players install no tools.

This title supplies its identity and artwork. saturnllr owns the machine,
launcher, settings, controllers, Mods, input preparation, build and packaging.
Native Saturn saves and settings stay in the player's profile.

Clone recursively, then use the engine's developer entry points:

```sh
python saturnllr/tools/build_title.py --title-root . --bios ORIGINAL_BIOS --build BUILD --profile release --jobs 4
python saturnllr/tools/package_title.py --title-root . --bios ORIGINAL_BIOS --build BUILD --runtime-dir MINGW_BIN --stage STAGE --archive SaturnBIOSRecomp.zip --jobs 4
```

Windows source builds need Python, CMake, Ninja, a supported C/C++ compiler,
SDL3 and the Windows SDK shader compiler. Packaging requires clean default
branch source and optimized builds. Other platform packages are unqualified.

This source integration does not claim new human visual, audio or control
acceptance. Existing engine/title acceptance remains separate.
