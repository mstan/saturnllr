"""Saturn release boundary tests use synthetic PE/asset inputs only."""
import copy
import importlib.util
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("saturn_release", ROOT / "tools/release/stage_windows.py")
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)


def pe(path, imports=(), machine=0x8664):
    data = bytearray(2048); data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3c, 0x80); data[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HH", data, 0x84, machine, 1)
    struct.pack_into("<H", data, 0x94, 0xf0); struct.pack_into("<H", data, 0x98, 0x20b)
    struct.pack_into("<II", data, 0x98 + 56, 0x2000, 0x200)
    struct.pack_into("<I", data, 0x98 + 108, 16)
    struct.pack_into("<II", data, 0x98 + 120, 0x1000 if imports else 0, 20 * (len(imports) + 1) if imports else 0)
    struct.pack_into("<IIII", data, 0x188 + 8, 1024, 0x1000, 1024, 0x200)
    offset = 0x300
    for index, name in enumerate(imports):
        struct.pack_into("<I", data, 0x200 + 20 * index + 12, 0x1000 + offset - 0x200)
        raw = name.encode("ascii") + b"\0"; data[offset:offset + len(raw)] = raw; offset += len(raw)
    path.write_bytes(data)


@unittest.skipUnless(os.name == "nt", "Windows dependency staging")
class ReleaseTests(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix="saturn-release-")
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        source = self.root / "inputs"; source.mkdir()
        runtime = self.root / "runtime"; runtime.mkdir()
        pe(source / "sonic-r.exe", ["SDL3.dll", "libstdc++-6.dll"])
        with (source / "sonic-r.exe").open("ab") as program:
            program.write(release.RELEASE_QUALITY + b"".join(letter * 40 for letter in (b"a", b"b", b"c")))
        pe(source / "SDL3.dll", ["libiconv-2.dll"])
        pe(runtime / "libstdc++-6.dll"); pe(runtime / "libiconv-2.dll")
        (source / "cover.png").write_bytes(b"synthetic asset")
        (source / "notice.txt").write_text("Synthetic notice", encoding="utf-8")
        self.recipe = {"schema": release.SCHEMA, "title": "Sonic R", "executable": "sonic-r.exe", "archive_name": "SonicR.zip",
                       "runtime_engine": "a" * 40, "runtime_ui": "b" * 40,
                       "files": {name: {"root": "build", "path": name} for name in ("sonic-r.exe", "SDL3.dll")}}
        self.recipe["files"].update({"assets/img/cover.png": {"root": "build", "path": "cover.png"},
                                     "licenses/runtime.txt": {"root": "build", "path": "notice.txt"}})
        self.provenance = {"schema": release.SCHEMA, "platform": "windows", "architecture": "x64",
                           "compiler_abi": "mingw-w64", "cpu_execution_profile": "native-with-counted-fallbacks", "runtime_profile": "release",
                           "source_revisions": {"engine": "a" * 40, "ui": "b" * 40, "game": "c" * 40},
                           "files": {name: release.digest(source / entry["path"])
                                     for name, entry in self.recipe["files"].items()}}
        self.provenance["files"].update({path.name: release.digest(path) for path in runtime.iterdir()})

    def stage(self, archive=None):
        return release.stage_windows(self.recipe, self.provenance, {"build": self.root / "inputs"},
                                     self.root / "runtime", self.root / "stage", archive)

    def test_transitive_sdl3_and_mingw_closure_exact_archive(self):
        before = {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()}
        archive = self.root / "SonicR.zip"
        manifest = self.stage(archive)
        self.assertEqual({f["path"] for f in manifest["files"]}, set(self.provenance["files"]))
        self.assertEqual(manifest["title"], "Sonic R")
        self.assertFalse(manifest["owner_media_copied"])
        with zipfile.ZipFile(archive) as output:
            self.assertEqual(set(output.namelist()), set(self.provenance["files"]) | {"release-manifest.json"})
            for name, sha in self.provenance["files"].items():
                import hashlib
                self.assertEqual(hashlib.sha256(output.read(name)).hexdigest(), sha)
        self.assertTrue(all(p.read_bytes() == value for p, value in before.items()))

    def test_unresolved_wrong_architecture_and_malformed_dependencies_rollback(self):
        path = self.root / "runtime/libiconv-2.dll"
        original = path.read_bytes()
        for data in (None, b"bad PE", bytearray(original)):
            if data is None:
                path.unlink()
            elif isinstance(data, bytearray):
                struct.pack_into("<H", data, 0x84, 0x14c); path.write_bytes(data)
            else:
                path.write_bytes(data)
            with self.assertRaises(Exception):
                self.stage()
            self.assertFalse((self.root / "stage").exists())
            path.write_bytes(original)

    def test_changed_payload_and_unrecorded_dependency_are_rejected(self):
        original = copy.deepcopy(self.provenance)
        self.provenance["files"]["assets/img/cover.png"] = "0" * 64
        with self.assertRaises(ValueError): self.stage()
        self.assertFalse((self.root / "stage").exists())
        self.provenance = original
        del self.provenance["files"]["libiconv-2.dll"]
        with self.assertRaises(ValueError): self.stage()
        self.assertFalse((self.root / "stage").exists())

    def test_private_media_traversal_and_binary_notices_are_rejected(self):
        original = copy.deepcopy(self.recipe)
        for name in ("disc.bin", "../escape.txt", "saves/profile.json", "diagnostics/trace.json"):
            self.recipe = copy.deepcopy(original)
            self.recipe["files"][name] = {"root": "build", "path": "notice.txt"}
            with self.assertRaises(ValueError): self.stage()
            self.assertFalse((self.root / "stage").exists())
        self.recipe = original
        (self.root / "inputs/notice.txt").write_bytes(b"binary\0notice")
        self.provenance["files"]["licenses/runtime.txt"] = release.digest(self.root / "inputs/notice.txt")
        with self.assertRaises(ValueError): self.stage()

    def test_exact_runtime_identity_hle_platform_and_notice_are_required(self):
        original = copy.deepcopy(self.provenance)
        for key, value in (("platform", "linux"), ("architecture", "x86"), ("compiler_abi", "unknown"), ("cpu_execution_profile", "interpreted")):
            self.provenance = copy.deepcopy(original); self.provenance[key] = value
            with self.assertRaises(ValueError): self.stage()
        self.provenance = original
        self.provenance["source_revisions"]["ui"] = "d" * 40
        with self.assertRaises(ValueError): self.stage()
        self.provenance = copy.deepcopy(original); self.provenance["source_revisions"]["ui"] = "b" * 40
        del self.recipe["files"]["licenses/runtime.txt"]
        with self.assertRaises(ValueError): self.stage()

    def test_existing_stage_and_archive_survive(self):
        stage = self.root / "stage"; stage.mkdir(); (stage / "save.txt").write_text("preserve")
        with self.assertRaises(ValueError): self.stage()
        self.assertEqual((stage / "save.txt").read_text(), "preserve")
        (stage / "save.txt").unlink(); stage.rmdir()
        archive = self.root / "SonicR.zip"; archive.write_bytes(b"preserve")
        with self.assertRaises(ValueError): self.stage(archive)
        self.assertEqual(archive.read_bytes(), b"preserve")
        self.assertFalse(stage.exists())


if __name__ == "__main__":
    unittest.main()
