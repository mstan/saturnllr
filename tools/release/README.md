# Saturn release staging

`stage_windows.py` assembles a new Windows x64 stage from a consumer-owned JSON
recipe. It supports explicit MinGW-w64 or MSVC build provenance. It uses the
pinned `external/release-tools` provider for transitive PE imports, architecture
checks and unresolved-import rejection. It does not build or select a runtime.
Other operating-system layouts are not qualified by this command.

The recipe names the executable, exact UI assets, source/dependency notices and
qualified runtime/UI revisions. The build record must use schema
`saturnllr-windows-release-1`, `platform: windows`, `architecture: x64`, an explicit
`compiler_abi` (`mingw-w64` or `msvc`),
`cpu_execution_profile: native-with-counted-fallbacks`, a public `runtime_profile`
name and exact `source_revisions` (`game`, `engine`, `ui`). The CPU label does not
claim that the sound and video devices are all native/HLE. Its `files` object maps
every final payload and transitive DLL path to its lowercase SHA-256 digest.
No unrecorded file is accepted. The record attests an already qualified build;
the tool does not turn a runtime profile into HLE or establish gameplay coverage.

Pass the original runtime output directory as `--build-root`, a redistributable
directory as `--runtime-dir`, and the corresponding combined SDL3/compiler
redistributable notice as `--runtime-notice`. The recipe's source roots are
`build`, `game`, `engine`, `ui`, and `runtime-notice` (the specified notice file).
All shipped dependencies need applicable license notices in the recipe. Keep
the private build record outside the source repository. Only public source
identities, profile name, file sizes and hashes enter the release manifest.

Stages must be new directories. An optional `--archive` produces a new ZIP and
verifies its inventory and every file's bytes before committing it. Existing
archives are preserved. Package input never includes disc images, firmware,
generated source, saves, settings or diagnostics. Source assets are copied only
through the explicit recipe; there is no build-directory sweep. The engine's
SCSP attribution and pinned dependency notices must accompany the title payload.
Shader code is embedded by Saturn's existing shader builder.

The consumer's normal launcher still selects original disc/BIOS images and
owns its profile, settings, artwork and gameplay behavior. Packaging does not
change that flow or copy selected images into the archive.
