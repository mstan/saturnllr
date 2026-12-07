#!/usr/bin/env python3
"""Strict Windows staging for Saturn consumers, independent of runtime builds.

The title recipe owns its payload. A qualified build record binds every byte,
runtime profile and source revision; original images and user profiles are not
package inputs. Windows PE discovery belongs to the pinned release provider.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import zipfile

ENGINE = Path(__file__).resolve().parents[2]
SCHEMA = "saturnllr-windows-release-1"
RELEASE_QUALITY = (b"SATURNLLR_BUILD_V1|profile=release|rings=0|optimized=1|ndebug=1|qa_stop=0|lle=0|END\0")
FORBIDDEN = {".bin", ".cue", ".iso", ".chd", ".rom", ".ram", ".sav", ".battery",
             ".state", ".wav", ".c", ".cpp", ".h", ".log", ".pdb", ".map"}


def digest(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def relative(value: str) -> str:
    path = PurePosixPath(value)
    if not value or "\\" in value or ":" in value or path.is_absolute() or any(
            part in ("", ".", "..") for part in value.split("/")):
        raise ValueError(f"Unsafe package path: {value}")
    if path.suffix.lower() in FORBIDDEN or any(part.lower() in {
            "userdata", "saves", "settings", "diagnostics", "private"} for part in path.parts):
        raise ValueError(f"Private or retail input is not release payload: {value}")
    return value


def no_redirect(path: Path) -> None:
    # A symlink/junction at any level must not redirect package input/output.
    for item in (path, *path.parents):
        if item.exists() and (item.is_symlink() or getattr(item, "is_junction", lambda: False)()):
            raise ValueError(f"Redirected path is not permitted: {item}")


def regular(path: Path) -> Path:
    no_redirect(path)
    if not path.is_file():
        raise ValueError(f"Missing regular package input: {path}")
    return path


def check_hash(path: Path, expected: str) -> None:
    if not re.fullmatch(r"[0-9a-f]{64}", expected) or digest(regular(path)) != expected:
        raise ValueError(f"Build provenance differs: {path.name}")


def text_notice(path: Path) -> None:
    data = regular(path).read_bytes()
    if not data or len(data) > 2 * 1024 * 1024:
        raise ValueError(f"Invalid notice: {path}")
    text = data.decode("utf-8-sig")
    # GNU license documents use form feeds between pages; retain them verbatim.
    if any(ord(char) < 32 and char not in "\n\r\t\f" for char in text):
        raise ValueError(f"Notice contains binary input: {path}")


def archive_stage(stage: Path, archive: Path) -> None:
    no_redirect(archive)
    if archive.drive.lower() == "c:" or stage == archive or stage in archive.parents:
        raise ValueError("Archive must be outside the stage and C:")
    if archive.exists():
        raise ValueError("Archive already exists; verify a replacement before delivery")
    archive.parent.mkdir(parents=True, exist_ok=True)
    pending = archive.with_suffix(archive.suffix + ".pending")
    if pending.exists():
        raise ValueError("Pending archive already exists")
    try:
        files = sorted(p for p in stage.rglob("*") if p.is_file())
        with zipfile.ZipFile(pending, "x", compression=zipfile.ZIP_DEFLATED) as output:
            for path in files:
                output.write(regular(path), path.relative_to(stage).as_posix())
        with zipfile.ZipFile(pending) as output:
            if output.namelist() != [p.relative_to(stage).as_posix() for p in files]:
                raise ValueError("Archive inventory differs")
            for entry, path in zip(output.infolist(), files):
                if hashlib.sha256(output.read(entry)).hexdigest() != digest(path):
                    raise ValueError(f"Archive bytes differ: {entry.filename}")
        pending.rename(archive)
    finally:
        pending.unlink(missing_ok=True)


def stage_windows(recipe: dict, provenance: dict, roots: dict[str, Path],
                  runtime_dir: Path, stage: Path, archive: Path | None = None) -> dict:
    if recipe.get("schema") != SCHEMA or provenance.get("schema") != SCHEMA:
        raise ValueError("Unsupported release recipe or build provenance")
    archive_name = relative(recipe["archive_name"])
    if "/" in archive_name or not archive_name.endswith(".zip") or (archive and archive.name != archive_name):
        raise ValueError("Archive identity differs from the title recipe")
    if provenance.get("platform") != "windows" or provenance.get("architecture") != "x64" or \
            provenance.get("compiler_abi") != "mingw-w64":
        raise ValueError("Unqualified platform, architecture or compiler ABI")
    # This names CPU execution, not a claim that every device is native/HLE.
    # Staging never selects or changes the qualified runtime's execution path.
    if provenance.get("cpu_execution_profile") != "native-with-counted-fallbacks":
        raise ValueError("A native CPU build record with counted fallbacks is required")
    revisions = provenance.get("source_revisions", {})
    if not all(re.fullmatch(r"[0-9a-f]{40}", revisions.get(key, "")) for key in ("game", "engine", "ui")):
        raise ValueError("Exact source revisions are required")
    if revisions["engine"] != recipe["runtime_engine"] or revisions["ui"] != recipe["runtime_ui"]:
        raise ValueError("Runtime/UI provenance differs from the title recipe")
    profile = provenance.get("runtime_profile", "")
    if profile != "release":
        raise ValueError("Release packaging refuses a quick, LLE or QA tree")
    binary = regular(roots['build'] / recipe['executable']).read_bytes()
    records = set(re.findall(rb'SATURNLLR_BUILD_V1\|[^\0\r\n]{1,256}?\|END\0', binary))
    if records != {RELEASE_QUALITY}:
        raise ValueError("The compiled program is not an optimized player release; rebuild with the engine release profile")
    for value in revisions.values():
        if value.encode('ascii') not in binary:
            raise ValueError("The compiled program does not match the configured sources")
    stage = stage.absolute()
    no_redirect(stage)
    if stage.exists() or stage.drive.lower() == "c:":
        raise ValueError("Stage must be a new directory outside C:")
    payload = recipe["files"]
    if not payload or recipe["executable"] not in payload or "SDL3.dll" not in payload:
        raise ValueError("Title executable and SDL3 are required")
    expected = provenance["files"]
    names: set[str] = set()
    inputs = []
    for name, source in payload.items():
        relative(name)
        if PurePosixPath(name).suffix.lower() in {".exe", ".dll"} and "/" in name:
            raise ValueError("Runtime binaries must be beside the title executable")
        if name.casefold() in names or name.casefold() == "release-manifest.json":
            raise ValueError("Duplicate or reserved payload path")
        names.add(name.casefold())
        if set(source) != {"root", "path"} or source["root"] not in roots:
            raise ValueError("Unknown payload source root")
        source_path = relative(source["path"])
        path = roots[source["root"]] if source["root"] == "runtime-notice" else roots[source["root"]] / source_path
        check_hash(path, expected[name])
        if name.startswith("licenses/"):
            text_notice(path)
        inputs.append((name, path))
    if not any(name.startswith("licenses/") for name in payload):
        raise ValueError("Source and dependency notices are required")
    # Runtime redistributables must also have an explicit notice and byte record.
    if "licenses/runtime.txt" not in payload:
        raise ValueError("Runtime redistributable notice is required")
    stage.mkdir(parents=True)
    try:
        for name, source in inputs:
            destination = stage / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, destination)
        subprocess.run(["powershell.exe", "-NoProfile", "-File", str(ENGINE / "tools/release/stage_runtime.ps1"),
                        "-StageDir", str(stage), "-RuntimeDir", str(runtime_dir), "-Architecture", "x64"],
                       check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        actual = {p.relative_to(stage).as_posix(): p for p in stage.rglob("*") if p.is_file()}
        if provenance.get('discover_runtime') is True:
            # The shared PE closure copied these exact installed runtime bytes.
            # Bind each added DLL to that explicit root before recording it.
            expected = dict(expected)
            for name in actual.keys() - payload.keys():
                if '/' in name or not name.lower().endswith('.dll'):
                    raise ValueError('Unexpected runtime dependency payload')
                expected[name] = digest(regular(runtime_dir / name))
        if set(actual) != set(expected):
            raise ValueError("Staged payload/dependency inventory differs from build provenance")
        for name, path in actual.items():
            relative(name)
            if name not in payload and ("/" in name or not name.lower().endswith(".dll")):
                raise ValueError("Unexpected dependency payload")
            check_hash(path, expected[name])
        manifest = {"schema": SCHEMA, "title": recipe["title"], "platform": "windows", "architecture": "x64",
                    "compiler_abi": provenance["compiler_abi"], "execution_profile": "native-with-counted-fallbacks",
                    "source_revisions": {key: revisions[key] for key in ("game", "engine", "ui")}, "runtime_profile": profile,
                    "owner_media_copied": False,
                    "files": [{"path": name, "bytes": path.stat().st_size, "sha256": digest(path)}
                              for name, path in sorted(actual.items())]}
        (stage / "release-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        if archive:
            archive_stage(stage, archive)
        return manifest
    except BaseException:
        # Only this newly created directory is disposable. Inputs and an existing
        # archive/profile are never replaced or recursively swept.
        shutil.rmtree(stage)
        raise


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("recipe", "provenance", "game-root", "build-root", "ui-root", "runtime-dir", "stage"):
        p.add_argument("--" + name, type=Path, required=True)
    p.add_argument("--runtime-notice", type=Path, required=True)
    p.add_argument("--archive", type=Path)
    args = p.parse_args()
    stage_windows(json.loads(args.recipe.read_text(encoding="utf-8")),
                  json.loads(args.provenance.read_text(encoding="utf-8")),
                  {"engine": ENGINE, "game": args.game_root, "build": args.build_root,
                   "ui": args.ui_root, "runtime-notice": args.runtime_notice},
                  args.runtime_dir, args.stage, args.archive)


if __name__ == "__main__":
    main()
