# Licensing

Required Notice: Copyright (c) 2026 Matthew Stanley (https://github.com/mstan)

Unless a file says otherwise, the original files in this repository are
licensed under the **PolyForm Noncommercial License 1.0.0**. The full text is
in [LICENSE](LICENSE).

saturnllr does not copy or link GPL code. Its borrowed parts keep their own
terms:

- The SCSP envelope timing data and oscillator wave shapes in
  `engine/scsp_voice.c` come from MAME's SCSP device under the BSD 3-Clause
  License. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- [Musashi](https://github.com/kstenerud/Musashi) (MIT), under
  `external/musashi`, builds the 68000 sound CPU reference.
- The shared cores under `external/` are separate repositories with their own
  licenses: sh2-recomp-core, m68k-recomp-core, recomp-mod-core,
  recomp-persistence-core, recomp-input-core, recomp-presentation-core,
  recomp-audio-core and recomp-diagnostics-core are MIT; recomp-image-core
  keeps its own mixed PolyForm Noncommercial and MIT terms.
- `external/release-tools` pins
  [segagenesisrecomp](https://github.com/mstan/segagenesisrecomp) for its 68000
  generator and release utilities, under that repository's license.

Saturn hardware notes cited in comments, such as Mednafen's SCSP DSP
documentation, are references only. No Mednafen code is included.

Game titles built on saturnllr choose the license of their own files. No game
data, BIOS images or generated game code are included.

Earlier commits keep the licenses supplied with them.
