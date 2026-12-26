"""Title preparation tests. Every image, replay and recording here is synthetic."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True


def tool(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / "tools" / path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


sys.path.insert(0, str(ROOT / "tools"))
prep = tool("title_preparation", "title_preparation.py")
flow = tool("sh2_flow", "sh2_flow.py")
static = tool("static_code", "static_code.py")
disc = tool("disc_program", "disc_program.py")
splitter = tool("split_functions", "split_functions.py")
build = tool("build_title", "build_title.py")
inputs = tool("function_inputs", "function-inputs.py")
BASE = 0x060b0000


def pads(rows):
    return prep.PADS + "\n" + "".join(f"{poll},{field},{ports},1,{buttons},0,0000\n"
                                      for poll, (field, ports, buttons) in enumerate(rows))


def program(folder, name, words, base=BASE, size=64, executed=None, unsettled=(), targets=(),
            held=None, writes=(), changed=(), truncated=False):
    """What the runner writes for one program of a window. A write is (address, before, after, writer, pc)."""
    image = b"".join(word.to_bytes(2, "big") for word in words).ljust(size, b"\0")
    executed = range(len(words)) if executed is None else executed
    spans = [[f"{base + 2 * i:08x}", f"{base + 2 * i + 2:08x}"] for i in executed]
    (folder / f"{name}.bin").write_bytes(image)
    (folder / f"{name}.json").write_text(json.dumps({
        "schema": 2,
        "image": {"base": f"{base:08x}", "size": size, "first_field": 5, "last_field": 9, "samples": 4,
                  "executed_words": len(spans), "patched": [],
                  "unsettled_ranges_end_exclusive": [[f"{first:08x}", f"{last:08x}"] for first, last in unsettled],
                  "changed_ranges_end_exclusive": [[f"{first:08x}", f"{last:08x}"] for first, last in changed]},
        "written": [{"address": f"{pc:08x}", "values": [f"{value:04x}" for value in values]} for pc, values in (held or {}).items()],
        "written_truncated": truncated, "writes_lost": 0, "same_value_writes_lost": 0,
        "writes": [{"address": f"{pc:08x}", "before": f"{before:04x}", "after": f"{after:04x}", "writer": writer,
                    "pc": f"{at:08x}" if at else None, "first_field": 5, "last_field": 9, "hits": 2}
                   for pc, before, after, writer, at in writes],
        "executed_ranges_end_exclusive": {"bios": [], "low_wram": [], "high_wram": spans},
        "variants_truncated": False, "ram_words": [[f"{base + 2 * i:08x}", f"{words[i]:04x}"] for i in executed],
        "targets_truncated": False,
        "targets": [{"pc": f"{pc:08x}", "target": f"{to:08x}", "kind": kind, "word": f"{word:04x}"}
                    for pc, to, kind, word in targets]}), encoding="utf-8")


class Work(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="saturn-preparation-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)


class PreparationTests(Work):
    def window(self, **more):
        return {"symbol": "stage", "source": "window", "base": BASE, "size": 64, **more}

    def test_pad_inputs(self):
        (self.root / "route.csv").write_text(pads([(3, 1, "0800")]), encoding="ascii")
        self.assertEqual(prep.pad_inputs({}, self.root), ([], None))
        self.assertEqual(prep.pad_inputs({"pad": ["9:7:800"]}, self.root), (["9:7:800"], None))
        self.assertEqual(prep.pad_inputs({"pad_replay": "route.csv"}, self.root), ([], self.root / "route.csv"))
        (self.root / "empty.csv").write_text(prep.PADS + "\n", encoding="ascii")
        (self.root / "other.csv").write_text("a,b\n1,2\n", encoding="ascii")
        for bad in ({"pad": "9:7:800"}, {"pad": ["9:7"]}, {"pad_replay": "../route.csv"}, {"pad_replay": ""},
                    {"pad_replay": str(self.root / "route.csv")}, {"pad_replay": "empty.csv"},
                    {"pad_replay": "other.csv"}, {"pad_replay": "route.csv", "pad": ["9:7:800"]}):
            with self.assertRaises(ValueError, msg=bad):
                prep.pad_inputs(bad, self.root)

    def test_replay_must_be_consumed_unchanged(self):
        route, record = self.root / "route.csv", self.root / "record.csv"
        route.write_text(pads([(3, 1, "0800"), (4, 1, "0000"), (6, 1, "00ab")]), encoding="ascii")
        record.write_text(pads([(3, 1, "0800"), (5, 1, "0000"), (9, 1, "00AB"), (10, 1, "0000")]), encoding="ascii")
        self.assertEqual(prep.check_replay(route, record), {
            "polls": 3, "polls_after_replay": 1, "least_field_drift": 0, "most_field_drift": 3, "last_field_drift": 3})
        record.write_text(pads([(3, 1, "0800"), (5, 1, "0000")]), encoding="ascii")
        with self.assertRaisesRegex(ValueError, "2 of 3"):
            prep.check_replay(route, record)
        for row in ((5, 2, "0000"), (5, 1, "0100")):
            record.write_text(pads([(3, 1, "0800"), row, (9, 1, "00ab")]), encoding="ascii")
            with self.assertRaisesRegex(ValueError, "poll 1"):
                prep.check_replay(route, record)
        record.write_text(prep.PADS + "\n0,3,1,1,0800,0,0000\n2,3,1,1,0800,0,0000\n", encoding="ascii")
        with self.assertRaisesRegex(ValueError, "poll 1"):
            prep.read_pads(record)

    def test_window_declarations(self):
        def windows(*items):
            return prep.code_windows({"function_modules": list(items)})
        main = {"symbol": "main", "source": "first_read", "base": 0x06004000}
        good = self.window(programs=2)
        self.assertEqual(windows(main, good), [good])
        self.assertEqual(prep.window_arguments([good], Path("out/programs")),
                         ["--code-window", "0x60b0000:0x40:out/programs/stage_v"])
        for bad in (self.window(size=63), self.window(size=0), self.window(base=0x060ffff0), self.window(base=0x05c00000),
                    self.window(roots=[BASE]), self.window(offset=0), self.window(programs=0), self.window(symbol="a-b")):
            with self.assertRaises(ValueError, msg=bad):
                windows(bad)
        for other in ({**main, "symbol": "stage"}, {**main, "symbol": "stage_v1"}):
            with self.assertRaises(ValueError):
                windows(good, other)
        with self.assertRaises(ValueError):
            windows(*(self.window(symbol=f"w{i}") for i in range(prep.MAX_WINDOWS + 1)))

    def gather(self, windows, *folders, files=None):
        evidence = self.root / "evidence"
        evidence.mkdir(exist_ok=True)
        return prep.gather_programs(windows, [(folder, prep.collect_programs(windows, folder)) for folder in folders], files or {}, evidence)

    def test_routes(self):
        for name in ("route.csv", "more.csv"):
            (self.root / name).write_text(pads([(3, 1, "0800"), (40, 1, "0000")]), encoding="ascii")
        (self.root / "saved.battery").write_bytes(b"x")
        first = {"frames": 9, "pad_replay": "route.csv"}
        def names(more, sessions=()):
            return [(row["name"], row["frames"], row["after"], row["battery"]) for row in
                    prep.routes({**first, "routes": more}, self.root, sessions)]
        self.assertEqual(names([]), [("first", 9, None, None)])
        self.assertEqual(names([{"name": "again", "frames": 5, "pad": ["1:2:800"], "after": "first"},
                                {"name": "late", "frames": 6, "pad_replay": "more.csv", "battery": "saved.battery", "reason": "r"}]),
                         [("first", 9, None, None), ("again", 5, "first", None), ("late", 6, None, self.root / "saved.battery")])
        for bad in ({"name": "first", "frames": 5}, {"name": "A", "frames": 5}, {"name": "a"}, {"name": "a", "frames": 0},
                    {"name": "a", "frames": 5, "after": "b"}, {"name": "a", "frames": 5, "after": "first", "battery": "saved.battery"},
                    {"name": "a", "frames": 5, "battery": "../saved.battery"}, {"name": "a", "frames": 5, "path": "x"}):
            with self.assertRaises(ValueError, msg=bad):
                names([bad])
        # What a player did runs as recorded, from the backup RAM that session started with, and once.
        sessions = [self.root / name for name in ("one", "two", "three")]
        for folder, buttons in zip(sessions, ("0800", "0100", "0800")):
            folder.mkdir()
            (folder / "input.csv").write_text(pads([(3, 1, buttons), (40, 1, "0000")]), encoding="ascii")
        (sessions[1] / "boot.battery").write_bytes(b"y")
        rows = names([], sessions)
        self.assertEqual([row[1:] for row in rows[1:]], [(640, None, None), (640, None, sessions[1] / "boot.battery")])
        self.assertTrue(rows[1][0].startswith("session-") and rows[1][0] != rows[2][0])

    def test_several_routes_make_one_set_of_programs(self):
        one, two = self.root / "one", self.root / "two"
        for folder in (one, two):
            folder.mkdir()
        # The second route runs further through the first program, and a program of its own.
        code = [0xe001, 0x8b02, 0x000b, 0x0009, 0x0000, 0xe002, 0x000b, 0x0009]
        program(one, "stage_v0", [*code[:4], 0xffff, *code[5:]], executed=[0, 1, 2, 3])
        program(two, "stage_v0", [0xe005, 0x000b, 0x0009])
        program(two, "stage_v1", code, executed=[0, 1, 5, 6, 7])
        found = self.gather([self.window()], one, two)["stage"]
        self.assertEqual([(row.symbol, len(row.maps)) for row in found], [("stage_v0", 2), ("stage_v1", 1)])
        self.assertEqual(found[0].image[8:16], bytes.fromhex("ffffe002000b0009")) # The data in between may differ.
        again = self.gather([self.window()], one, two)["stage"]
        self.assertEqual([row.image for row in found], [row.image for row in again])

    def test_disc_programs(self):
        window = self.window(size=128, disc_programs=[
            {"symbol": "low", "file": "LOW.PRS", "base": BASE}, {"symbol": "high", "file": "HIGH.PRS", "base": BASE + 64},
            {"symbol": "never", "file": "NEVER.PRS", "base": BASE + 64}], discover=True)
        self.assertEqual(prep.code_windows({"function_modules": [window]}), [window])
        low, high = [0xe001 + i for i in range(48)], [0xe101 + i for i in range(20)]
        files = {"low": b"".join(word.to_bytes(2, "big") for word in low), "never": b"\xe3\x01" * 20,
                 "high": b"".join(word.to_bytes(2, "big") for word in high)}
        # One recording: the end of the low program lies under the high one. Another holds neither.
        both = low[:32] + high + [0] * 12
        program(self.root, "stage_v0", both, size=128, executed=[*range(8), *range(32, 48)])
        program(self.root, "stage_v1", [0xe401, 0x000b, 0x0009], size=128)
        found = self.gather([window], self.root, files=files)["stage"]
        self.assertEqual([(row.symbol, row.module["base"], row.module["source"], len(row.maps)) for row in found],
                         [("low", BASE, "disc", 1), ("high", BASE + 64, "disc", 1), ("never", BASE + 64, "disc", 0), ("stage_v0", BASE, "window", 1)])
        self.assertEqual([len(row.evidence()[0]["ram_words"]) for row in found[:2]], [8, 16])
        self.assertEqual(found[0].image, files["low"])
        prep.check_programs([{**window, "programs": 1}], {"stage": found})
        for bad in ({"symbol": "low", "file": "../LOW.PRS", "base": BASE}, {"symbol": "stage", "file": "A", "base": BASE},
                    {"symbol": "stage_v3", "file": "A", "base": BASE}, {"symbol": "low", "file": "A", "base": BASE + 128},
                    {"symbol": "low", "file": "A", "base": BASE, "packing": "zip"}):
            with self.assertRaises(ValueError, msg=bad):
                prep.code_windows({"function_modules": [self.window(size=128, disc_programs=[bad])]})
        with self.assertRaisesRegex(ValueError, "LOW.PRS is larger than stage"):
            self.gather([window], self.root, files={**files, "low": bytes(130)})

    def test_prs(self):
        # Three literals and a short copy that overlaps itself. Then two long copies, one with its size in a byte.
        self.assertEqual(disc.unpack_prs(bytes([0b00100111, *b"abc", 0xfd, 0b1, 0, 0])), b"abcabca")
        self.assertEqual(disc.unpack_prs(bytes([0b01010111, *b"abc", 0xeb, 0xff, 0xe8, 0xff, 9, 0b1, 0, 0])), b"abc" * 6)
        for bad in (bytes([0b00000111, *b"abc"]), bytes([0b00000000, 0xf0])):
            self.assertRaises(ValueError, disc.unpack_prs, bad)

    def test_engine_identity_follows_what_runs(self):
        """A route is recorded again when a source that runs it changes, committed or not, and for nothing else."""
        with tempfile.TemporaryDirectory(prefix="saturn-engine-") as folder:
            engine, core = Path(folder) / "engine", Path(folder) / "core"
            def git(where, *command):
                subprocess.run(["git", "-C", str(where), "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                                "-c", "protocol.file.allow=always", *command], check=True, capture_output=True)
            for tree, parts in ((core, ("src",)), (engine, ("engine", "include", "runner", "tests", "tools"))):
                for part in parts:
                    (tree / part).mkdir(parents=True)
                    (tree / part / "a.c").write_text("1")
                git(tree, "init", "-q")
                git(tree, "add", ".")
                git(tree, "commit", "-q", "-m", "a")
            git(engine, "submodule", "add", core.as_posix(), "external/core")
            git(engine, "commit", "-q", "-m", "b")
            before = prep.engine_sources(engine)
            for part in ("tests", "tools"):
                (engine / part / "a.c").write_text("2")
            git(engine, "commit", "-q", "-a", "-m", "c")
            self.assertEqual(prep.engine_sources(engine), before)
            for source in ("engine/a.c", "include/a.c", "runner/a.c", "external/core/src/a.c"):
                original = (engine / source).read_text()
                (engine / source).write_text("2")
                self.assertNotEqual(prep.engine_sources(engine), before, source)
                (engine / source).write_text(original)
                self.assertEqual(prep.engine_sources(engine), before, source)
            (engine / "runner/b.c").write_text("1")
            self.assertNotEqual(prep.engine_sources(engine), before)
            (engine / "runner/b.c").unlink()
            (engine / "external/core/src/a.c").write_text("2")
            git(engine / "external/core", "commit", "-q", "-a", "-m", "d")
            self.assertNotEqual(prep.engine_sources(engine), before)

    def test_recorded_misses_become_entries(self):
        image = b"".join(word.to_bytes(2, "big") for word in range(0xe001, 0xe041))
        def row(at, entry="call", compiled=False, code=None):
            return {"target": f"{0x20000000 | BASE + at:08x}", "entry": entry, "compiled": compiled,
                    "code": (image[at:at + 16] if code is None else code).hex()}
        path = self.root / "misses.json"
        def entries(*rows, live=None):
            path.write_text(json.dumps({"format": "saturn-native-misses-1", "rows": rows}), encoding="utf-8")
            return prep.miss_entries(prep.read_misses(path), image, BASE, live or {})
        self.assertEqual(entries(row(0), row(16, "loop", True), row(20, "return"), row(24, "resume", True), row(32, "jump")),
                         ({BASE, BASE + 16, BASE + 32}, {0, 1, 4}))
        other = bytes([0xe1]) + image[1:16]
        self.assertEqual(entries(row(0, code=other), row(4, code=b"")), (set(), set())) # Another program was there.
        self.assertEqual(entries(row(0, code=other), live={BASE: (0xff00, [0xe001, 0xe101])}), ({BASE}, {0}))
        path.write_text("{}", encoding="utf-8")
        self.assertRaises(ValueError, prep.read_misses, path)

    def test_programs_become_modules(self):
        program(self.root, "stage_v0", [0xe001, 0x000b, 0x0009])
        program(self.root, "stage_v1", [0xe002, 0xe003, 0xe004, 0x000b, 0x0009])
        windows = [self.window(programs=2, reason="r")]
        programs = prep.collect_programs(windows, self.root)
        self.assertEqual([row["symbol"] for row in programs["stage"]], ["stage_v0", "stage_v1"])
        self.assertEqual(programs["stage"][0]["image"], hashlib.sha256((self.root / "stage_v0.bin").read_bytes()).hexdigest())
        found = self.gather(windows, self.root)
        prep.check_programs(windows, found)
        for bad, text in ((self.window(programs=3), "ran 2 programs instead of 3"), (self.window(symbol="movie"), "movie ran no code")):
            with self.assertRaisesRegex(ValueError, text):
                prep.check_programs([bad], self.gather([bad], self.root))
        with self.assertRaisesRegex(ValueError, "differs from its window"):
            prep.collect_programs([self.window(size=128)], self.root)

        transfers = prep.expand_transfers({
            "reloads": [{"module": "stage", "addresses": [BASE + 6, BASE]}, {"module": "main", "addresses": [1, 2]}],
            "handoffs": [{"module": "stage", "addresses": [0x20000000 | BASE]}]}, found)
        self.assertEqual([item["module"] for item in transfers["reloads"]], ["stage_v1", "main"])
        self.assertEqual([item["module"] for item in transfers["handoffs"]], ["stage_v0", "stage_v1"])
        with self.assertRaisesRegex(ValueError, "No program of stage ran the restart"):
            prep.expand_transfers({"restarts": [{"module": "stage", "addresses": [BASE + 32]}]}, found)

        manifest = self.root / "captures.json"
        self.assertFalse(prep.programs_complete(windows, self.root, manifest))
        manifest.write_text(json.dumps({"programs": programs}), encoding="utf-8")
        self.assertTrue(prep.programs_complete(windows, self.root, manifest))
        (self.root / "stage_v1.bin").write_bytes(bytes(64))
        self.assertFalse(prep.programs_complete(windows, self.root, manifest))
        program(self.root, "stage_v1", [0xe002, 0xe003, 0xe004, 0x000b, 0x0009])
        self.assertFalse(prep.programs_complete(windows, self.root, manifest, self.root))
        manifest.write_text(json.dumps({"programs": programs, "modules": programs}), encoding="utf-8")
        self.assertTrue(prep.programs_complete(windows, self.root, manifest, self.root))
        self.assertFalse(prep.programs_complete(windows, self.root, manifest, self.root / "modules"))

    def test_live_word_declarations(self):
        image = bytes.fromhex("0009 000b 8b05 e001 0009".replace(" ", ""))
        def module(*items, **more):
            return {"symbol": "main", "source": "first_read", "base": BASE, "live_words": list(items), **more}
        def item(addresses, size, *values, reason="r"):
            return {"addresses": addresses, "bytes": size, "values": list(values), "reason": reason}
        rows = prep.live_rows(module(item([f"{BASE:08x}", BASE + 8], 2, "000b", "0009"), item([hex(BASE + 4)], 1, 0x8b, 0x89),
                                     item([BASE + 6], 1, "e0", "e1"), item([BASE + 7], 1, 1, 2)), image)
        self.assertEqual(rows, {BASE: (0xffff, [0x0009, 0x000b]), BASE + 8: (0xffff, [0x0009, 0x000b]),
                                BASE + 4: (0xff00, [0x8905, 0x8b05]), BASE + 6: (0xffff, [0xe001, 0xe002, 0xe101, 0xe102])})
        prep.write_live_rows(rows, self.root / "rows")
        self.assertEqual((self.root / "rows").read_text().splitlines()[1], "060b0004 ff00 8905 8b05")
        self.assertEqual(inputs.live_words(self.root / "rows")[BASE + 4], {0x8905, 0x8b05})
        self.assertEqual((prep.live_rows(module(), image), inputs.live_words(None)), ({}, {}))
        # A window's declaration belongs to the programs it fits.
        other = module(item([BASE + 2], 2, "0009", "e001"))
        self.assertEqual(prep.live_rows(other, image, required=False), {})
        with self.assertRaisesRegex(ValueError, "main holds 000b at the live code word 060b0002"):
            prep.live_rows(other, image)
        for bad in (item([BASE - 2], 2, "0009"), item([BASE + 10], 2, "0009"), item([BASE + 1], 2, "0900"), item([BASE], 4, "0009"),
                    item([BASE], 1, "0009"), item([BASE], 2), item([BASE], 2, "0009", 9), item([BASE, BASE], 2, "0009"),
                    item([BASE], 2, "0009", reason=" "), item(["main"], 2, "0009"), item([True], 2, "0009"),
                    {"addresses": [BASE], "bytes": 2, "values": [9]}):
            with self.assertRaises(ValueError, msg=bad):
                prep.live_rows(module(bad), image)
        with self.assertRaisesRegex(ValueError, "repeated"):
            prep.live_words(module(item([BASE], 2, "0009"), item([BASE + 1], 1, "09")))

    def test_static_spans(self):
        modules = [{"symbol": "bios", "source": "bios", "base": 0}, {"symbol": "main", "source": "first_read", "base": 0x06004000},
                   {"symbol": "ip", "source": "ip", "base": 0x06002000, "offset": 16, "size": 32}, self.window()]
        self.assertEqual(prep.static_spans({"function_modules": modules}, {"first_read": 100, "ip": 200}),
                         [{"symbol": "main", "base": 0x06004000, "size": 100}, {"symbol": "ip", "base": 0x06002000, "size": 32}])

    def writes(self, words, static=True, image=None, **evidence):
        program(self.root, "main_v0", words, **evidence)
        found = prep.CodeWrites("main")
        image = (self.root / "main_v0.bin").read_bytes() if image is None else image
        self.assertEqual(found.add(json.loads((self.root / "main_v0.json").read_text()), image, BASE, static), True)
        return found

    def test_undeclared_code_writes(self):
        words = [0x0009] * 200
        words[4] = 0x8b05
        stores = [(BASE, 0x0009, 0x000b, "master-sh2", 0x06004000), (BASE, 0x000b, 0x0009, "master-sh2", 0x06004002),
                  (BASE + 2, 0x0009, 0x000b, "master-sh2", 0x06004000), (BASE + 2, 0x000b, 0x0009, "master-sh2", 0x06004002),
                  (BASE + 8, 0x8b05, 0x8905, "slave-dmac", None), (BASE + 12, 0x0009, 0x0009, "slave-sh2", 0x06004010)]
        found = self.writes(words, size=400, held={BASE: [9, 11], BASE + 2: [9, 11], BASE + 8: [0x8b05, 0x8905]}, writes=stores)
        report = found.undeclared({})
        self.assertEqual(report, [
            ({"addresses": ["060b0000", "060b0002"], "bytes": 2, "values": ["0009", "000b"], "reason": ""},
             "master-sh2 06004000, master-sh2 06004002"),
            ({"addresses": ["060b0008"], "bytes": 1, "values": ["89", "8b"], "reason": ""}, "slave-dmac")])
        self.assertEqual(found.latent({}), ["main: slave-sh2 06004010 stores what is there to 060b000c"])
        # What it proposes covers what it saw, and nothing less does.
        rows = prep.live_rows({"symbol": "main", "base": BASE, "live_words": [{**item, "reason": "r"} for item, _ in report]},
                              (self.root / "main_v0.bin").read_bytes())
        self.assertEqual(found.undeclared(rows), [])
        self.assertEqual(found.latent({**rows, BASE + 12: (0xffff, [9])}), [])
        partial = found.undeclared({**rows, BASE: (0xffff, [9, 0xe001])})
        self.assertEqual(partial[0][0]["values"], ["0009", "000b", "e001"])
        with self.assertRaisesRegex(ValueError, r"main \(slave-dmac\): .*060b0008"):
            prep.check_code_writes([("main", item, writers) for item, writers in report])
        prep.check_code_writes([])

    def test_writes_nobody_executed_are_reported(self):
        # Stored and taken back before the module ran again.
        stores = [(BASE + 4, 0x0009, 0x000b, "mod", None), (BASE + 4, 0x000b, 0x0009, "mod", None)]
        self.assertEqual(self.writes([9] * 100, size=200, writes=stores).undeclared({})[0][0]["addresses"], ["060b0004"])
        # Changed before the recording saw it run: only the file knows.
        words, image = [9] * 100, b"\0\x09" * 100
        words[7] = 0x000b
        found = self.writes(words, size=200, image=image, changed=[(BASE + 40, BASE + 44)])
        self.assertEqual(found.undeclared({})[0][0], {"addresses": ["060b000e"], "bytes": 2, "values": ["0009", "000b"], "reason": ""})
        self.assertEqual(found.changed, {BASE + 40, BASE + 42})
        with self.assertRaisesRegex(ValueError, "more ways"):
            self.writes(words, size=200, image=image, truncated=True)

    def test_another_program_in_a_static_span(self):
        program(self.root, "main_v0", [0xe001 + i for i in range(40)], size=200)
        found = prep.CodeWrites("main")
        self.assertFalse(found.add(json.loads((self.root / "main_v0.json").read_text()), b"\0\x09" * 100, BASE, True))
        self.assertEqual(found.undeclared({}), [])
        self.assertIn("another program ran in its span in fields 5-9; 40 of its 40 words differ", found.notes[0])

    def test_merged_executions(self):
        rows = []
        for spans, words, target in (([["06004000", "06004004"]], [["06004000", "0009"]], "06004010"),
                                     ([["06004002", "06004008"], ["06004100", "06004102"]], [["06004000", "0009"], ["06004002", "000b"]], "06004020")):
            rows.append({"schema": 2, "variants_truncated": False, "targets_truncated": False, "ram_words": words,
                         "executed_ranges_end_exclusive": {"bios": [], "high_wram": spans},
                         "targets": [{"pc": "06004000", "target": target, "kind": "indirect_call", "word": "400b"}]})
        merged = prep.merge_executions(rows)
        self.assertEqual(merged["executed_ranges_end_exclusive"], {"bios": [], "high_wram": [["06004000", "06004008"], ["06004100", "06004102"]]})
        self.assertEqual((merged["ram_words"], [row["target"] for row in merged["targets"]]),
                         ([["06004000", "0009"], ["06004002", "000b"]], ["06004010", "06004020"]))
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            prep.merge_executions([{**rows[0], "targets_truncated": True}])

    def test_uncovered_code(self):
        evidence = {"executed_ranges_end_exclusive": {"bios": [["00000100", "00000200"]], "low_wram": [], "high_wram": [
            ["06004000", "06004010"], ["060b0000", "060b0010"], ["060b003c", "060b0050"], ["060b0060", "060b0062"]]}}
        self.assertEqual(prep.uncovered_code(evidence, [(0, 0x80000), (0x06004000, 0x06005000), (BASE, BASE + 64)]),
                         [[BASE + 0x40, BASE + 0x62]])
        self.assertEqual(prep.uncovered_code(evidence, [(0x06000000, 0x06100000)]), [[0x100, 0x200]])


class StaticCodeTests(unittest.TestCase):
    """What the code of a program names, in small hand-made programs."""
    @staticmethod
    def image(words, longs=(), size=128):
        data = bytearray(b"".join(word.to_bytes(2, "big") for word in words).ljust(size, b"\0"))
        for at, value in dict(longs).items():
            data[at:at + 4] = value.to_bytes(4, "big")
        return bytes(data)

    def test_calls_through_registers(self):
        # mov.l lit,r8; nop; jsr @r8; nop; jsr @r8; nop; rts; nop. A callee keeps R8 to R14.
        words = [0xd807, 0x0009, 0x480b, 0x0009, 0x480b, 0x0009, 0x000b, 0x0009]
        found = static.Findings(self.image([*words, 0, 0, 0, 0, 0, 0, 0, 0, 0xe001, 0x000b, 0x0009], {32: BASE + 64}), BASE, [BASE])
        self.assertEqual(found.calls, set()) # Nothing but zeros at the target, which is no code.
        image = self.image(words, {32: BASE + 64, 64: 0xe001000b, 68: 0x00090000})
        found = static.Findings(image, BASE, [BASE])
        self.assertEqual(found.calls, {(BASE + 4, BASE + 64), (BASE + 8, BASE + 64)})
        self.assertIn(BASE + 64, found.known.targets)

    def test_jump_table(self):
        # mova table,r0; mov.w @(r0,r1),r1; add r1,r0; jmp @r0; nop. Three distances, then the code they lead to.
        words = [0xc702, 0x011d, 0x301c, 0x402b, 0x0009, 0x0009, 6, 12, 6, 0xe001, 0x000b, 0x0009, 0xe002, 0x000b, 0x0009]
        found = static.Findings(self.image(words), BASE, [BASE])
        self.assertEqual(found.jumps, {(BASE + 6, BASE + 18), (BASE + 6, BASE + 24)})
        self.assertFalse(found.known.errors)
        words[7] = 0 # Leads to the table itself: nothing is there.
        self.assertEqual(static.Findings(self.image(words), BASE, [BASE]).jumps, {(BASE + 6, BASE + 18)})

    def test_loops_without_a_return(self):
        # A main loop that never returns, and a function with a loop that does.
        words = [0xe001, 0xb005, 0x0009, 0xaffc, 0x0009, 0x0009, 0x0009, 0x4110, 0x8bfd, 0x000b, 0x0009]
        words[1] = 0xb000 | (14 - 2 - 4) // 2
        found = static.Findings(self.image(words), BASE, [BASE])
        self.assertEqual(found.loops, {BASE + 2})

    def test_return_address_from_a_literal(self):
        # mov.l lit,r0; lds r0,pr; jmp @r1; nop: the callee returns to the literal.
        found = static.Findings(self.image([0xd003, 0x402a, 0x412b, 0x0009], {16: BASE + 32, 32: 0xe001000b, 36: 0x00090009}), BASE, [BASE])
        self.assertEqual(found.returns, {BASE + 32})

    def test_text_behind_a_call(self):
        # mova next,r0; bsr print; nop; a text; next: rts; nop. print: sts pr,r2; mov r0,r7; mov.b @r2+,r1; jmp @r7; nop.
        words = [0xc703, 0xb00b, 0x0009, 0xffff, 0xffff, 0, 0, 0, 0x000b, 0x0009, 0, 0, 0, 0, 0x022a, 0x6703, 0x6124, 0x472b, 0x0009]
        found = static.Findings(self.image(words), BASE, [BASE])
        self.assertEqual(found.returns, {BASE + 16})
        self.assertFalse(found.known.errors)
        self.assertNotIn(BASE + 6, found.known.code)
        words[17] = 0x000b # It returns, so what follows the call must be code.
        self.assertIn(BASE + 6, static.Findings(self.image(words), BASE, [BASE]).known.errors)

    def test_found_code(self):
        # An entry; a table of pointers; a function only the table names, that calls another and the known one.
        words = [0x000b, 0x0009, 0, 0, 0, 0, 0, 0, 0xb00e, 0x0009, 0xbff4, 0x0009, 0x000b, 0x0009, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xe001, 0x000b, 0x0009]
        image = self.image(words, {80: BASE + 16, 84: BASE + 90, 88: 0xffff0000, 92: BASE + 4})
        found = static.Findings(image, BASE, [BASE])
        self.assertEqual(found.found, {BASE + 16})
        entries, code, edges = found.separate()
        self.assertEqual((entries, edges), ({BASE + 16, BASE + 48}, set()))
        self.assertEqual(code, {*range(BASE + 16, BASE + 28, 2), *range(BASE + 48, BASE + 54, 2)})
        # A pointer into other code of the title counts too, and a word that changes is no code.
        self.assertEqual(static.Findings(self.image(words), BASE, [BASE]).found, set())
        self.assertEqual(static.Findings(self.image(words), BASE, [BASE], outside=[BASE + 16]).found, {BASE + 16})
        self.assertEqual(static.Findings(image, BASE, [BASE], moving={BASE + 48}).found, set())

    def test_pointer_into_a_function(self):
        # mov #1,r0; mov #2,r0; rts; nop. A table names the second instruction, which the function also runs into.
        words = [0xe001, 0xe002, 0x000b, 0x0009]
        found = static.Findings(self.image(words, {60: BASE + 2, 64: BASE}), BASE, [BASE])
        self.assertEqual(found.found, {BASE + 2})
        self.assertEqual(found.separate(), ({BASE + 2}, {BASE + 2, BASE + 4, BASE + 6}, set()))

    def test_unknown_jump_and_trap(self):
        # tst r0,r0; bt trap; jmp @r3; nop; trapa
        words = [0x000b, 0x0009, 0, 0, 0x2008, 0x8901, 0x432b, 0x0009, 0xc301]
        found = static.Findings(self.image(words, {60: BASE + 8}), BASE, [BASE])
        entries, code, edges = found.separate()
        self.assertEqual((entries, edges), ({BASE + 8}, {(BASE + 12, 0)}))
        self.assertEqual(code, {*range(BASE + 8, BASE + 16, 2)})

    def test_stores_to_code(self):
        # mov.l lit,r1; mov #9,r0; mov.w r0,@r1; rts; nop; then what it patches: mov #1,r0; rts; nop
        words = [0xd107, 0xe009, 0x2101, 0x000b, 0x0009, 0xe001, 0x000b, 0x0009]
        image = self.image(words, {32: BASE + 10})
        found = static.Findings(image, BASE, [BASE, BASE + 10])
        self.assertEqual(found.stores_to_code(), {BASE + 10: {BASE + 4: 9}})
        (_, item, text), = prep.static_writes("stage", found.stores_to_code(), image, BASE)
        self.assertEqual((item["addresses"], item["values"], text), ([f"{BASE + 10:08x}"], ["0009", "e001"], "never seen, code at 060b0004"))
        self.assertEqual(static.Findings(image, BASE, [BASE, BASE + 10], live={BASE + 10: [9, 0xe001]}).stores_to_code(), {})


class SplitTests(Work):
    @staticmethod
    def module(count, size):
        entries = [BASE + 16 * i for i in range(count)]
        return ("#define SH2_PC(at) ((at) + pc_bias)\n" + "".join(f"#define fn_{pc:08x} m_fn_{pc:08x}\nstatic Sh2FunctionResult fn_{pc:08x}(Sh2FunctionContext *context);\n" for pc in entries) +
                "\nstatic const Sh2Function m_index[] = {\n};\n\nconst Sh2FunctionCode m_image = {\n};\n\n#define m_lookup(context, pc) sh2_function_lookup_or_resolve(&m_image, context, pc)\n\n" +
                "".join(f"static Sh2FunctionResult fn_{pc:08x}(Sh2FunctionContext *context)\n{{\n    {'x' * size};\n}}\n\n" for pc in entries) +
                "const Sh2FunctionEntry m[] = {\n};\n" + f"const size_t m_count = {count};\n")

    def test_split(self):
        source = self.root / "m.c"
        source.write_text(self.module(6, 100), encoding="utf-8")
        self.assertEqual(splitter.split(source, "m", 100000), [source])
        parts = splitter.split(source, "m", 400)
        self.assertEqual([path.name for path in parts], ["m_part00.c", "m_part01.c", "m_part02.c"])
        text = [path.read_text(encoding="utf-8") for path in parts]
        self.assertTrue(all(value.startswith('#include "m_parts.h"\n') for value in text))
        self.assertTrue("m_index[]" in text[0] and "m_count = 6" in text[0] and "m_lookup" not in text[0])
        self.assertEqual("".join(text).count("Sh2FunctionResult fn_"), 6)
        self.assertNotIn("static Sh2FunctionResult", "".join(text))
        header = (self.root / "m_parts.h").read_text(encoding="utf-8")
        self.assertEqual((header.count("\nSh2FunctionResult fn_"), header.count("m_lookup(context, pc)")), (6, 1))
        self.assertIn("extern const Sh2FunctionCode m_image;", header)
        # The same input touches nothing, and parts that are no longer needed go.
        old = [path.stat().st_mtime_ns for path in parts]
        self.assertEqual([path.stat().st_mtime_ns for path in splitter.split(source, "m", 400)], old)
        self.assertEqual(len(splitter.split(source, "m", 1000)), 2)
        self.assertEqual(splitter.split(source, "m", 100000), [source])
        self.assertEqual([path.name for path in self.root.iterdir()], ["m.c"])
        source.write_text(self.module(6, 100).replace("m_count = 6", "m_count = 7"), encoding="utf-8")
        self.assertRaises(ValueError, splitter.split, source, "m", 400)


class FunctionInputTests(Work):
    """A recorded program through function-inputs.py, with the compiler's part recorded."""
    WORDS = [0xe001, 0x8b02, 0x000b, 0x0009, 0x0000, 0xe002, 0x000b, 0x0009]

    def generate(self, ranges, unsettled=(), more=(), ran=None):
        program(self.root, "stage_v0", ran or self.WORDS, executed=[0, 1, 2, 3], unsettled=unsettled,
                targets=[(0x06004000, BASE, "indirect_call", 0x400b)])
        if ran:
            (self.root / "stage_v0.bin").write_bytes(b"".join(word.to_bytes(2, "big") for word in self.WORDS).ljust(64, b"\0"))
        commands = []

        def compiler(command, stdout, check):
            commands.append(command)
            spans = ranges if "--follow-static" in command else [(0, 8)]
            stdout.write(("static const Sh2FunctionCodeRange stage_v0_code[] = {\n" +
                          "".join(f"    {{{first}, {size}}},\n" for first, size in spans) + "};\n").encode())
        real, inputs.subprocess = inputs.subprocess, type("Compiler", (), {
            "run": staticmethod(compiler), "CalledProcessError": subprocess.CalledProcessError})
        argv, sys.argv = sys.argv, ["function-inputs.py", "--map", str(self.root / "stage_v0.json"), "--base", hex(BASE),
                                    "--aot", "aot", "--image", str(self.root / "stage_v0.bin"), "--symbol", "stage_v0",
                                    "--output", str(self.root / "stage_v0.c"), "--follow-static", *more]
        text = io.StringIO()
        try:
            with contextlib.redirect_stdout(text):
                inputs.main()
        finally:
            inputs.subprocess, sys.argv = real, argv
        return commands, text.getvalue()

    def test_static_flow_through_settled_words(self):
        commands, text = self.generate([(0, 8), (10, 6)], unsettled=[(BASE + 32, BASE + 34)])
        self.assertEqual(len(commands), 1)
        self.assertEqual((commands[0][-1], text), (hex(BASE), ""))
        self.assertEqual((self.root / "stage_v0.executed").read_bytes()[0], 0x0f)

    def test_live_words_reach_the_compiler(self):
        # The recording holds another of the word's values than the image.
        ran = [self.WORDS[0], 0x8902, *self.WORDS[2:]]
        rows = self.root / "rows"
        rows.write_text(f"{BASE + 2:08x} ff00 8902 8b02\n", encoding="ascii")
        commands, _ = self.generate([(0, 8)], ran=ran)
        self.assertEqual((self.root / "stage_v0.executed").read_bytes()[0], 0x0d)
        self.assertFalse(any(value.startswith("--live-words") for value in commands[0]))
        for path in ("stage_v0.c", "stage_v0.executed"):
            (self.root / path).unlink()
        commands, _ = self.generate([(0, 8)], ran=ran, more=["--live-words", str(rows)])
        self.assertEqual((self.root / "stage_v0.executed").read_bytes()[0], 0x0f)
        self.assertIn(f"--live-words={rows}", commands[0])

    def test_changing_data_is_not_compiled(self):
        commands, text = self.generate([(0, 8), (10, 6)], unsettled=[(BASE + 12, BASE + 14)])
        self.assertEqual(["--follow-static" in command for command in commands], [True, False])
        self.assertIn("reaches changing data in the code at 0x60b000a", text)
        self.assertEqual(inputs.compiled_ranges(self.root / "stage_v0.c", "stage_v0"), [(0, 8)])

    @unittest.skipUnless(os.environ.get("SATURN_FUNCTION_AOT"), "Needs the built SH-2 function compiler")
    def test_two_programs_compile_at_one_address(self):
        other = [0xe003, 0x000b, 0x0009]
        for name, words, executed in (("stage_v0", self.WORDS, [0, 1, 2, 3]), ("stage_v1", other, None)):
            program(self.root, name, words, executed=executed, unsettled=[(BASE + 10, BASE + 12)] if executed else [],
                    targets=[(0x06004000, BASE, "indirect_call", 0x400b)])
            result = subprocess.run([sys.executable, "-I", str(ROOT / "tools/function-inputs.py"), "--map",
                                     str(self.root / f"{name}.json"), "--base", hex(BASE), "--aot",
                                     os.environ["SATURN_FUNCTION_AOT"], "--image", str(self.root / f"{name}.bin"),
                                     "--symbol", name, "--output", str(self.root / f"{name}.c"), "--follow-static"],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual("changing data" in result.stdout, bool(executed))
        self.assertEqual(inputs.compiled_ranges(self.root / "stage_v0.c", "stage_v0"), [(0, 8)])
        self.assertEqual(inputs.compiled_ranges(self.root / "stage_v1.c", "stage_v1"), [(0, 6)])


    @unittest.skipUnless(os.environ.get("SATURN_FUNCTION_AOT"), "Needs the built SH-2 function compiler")
    def test_compiled_live_word(self):
        rows = self.root / "rows"
        rows.write_text(f"{BASE:08x} ffff 0009 e001\n", encoding="ascii")
        program(self.root, "stage_v0", self.WORDS, executed=[0, 1, 2, 3], targets=[(0x06004000, BASE, "indirect_call", 0x400b)])
        def compile_with(*more):
            return subprocess.run([sys.executable, "-I", str(ROOT / "tools/function-inputs.py"), "--map",
                                   str(self.root / "stage_v0.json"), "--base", hex(BASE), "--aot", os.environ["SATURN_FUNCTION_AOT"],
                                   "--image", str(self.root / "stage_v0.bin"), "--symbol", "stage_v0", "--output",
                                   str(self.root / "stage_v0.c"), "--follow-static", *more], capture_output=True, text=True)
        result = compile_with("--live-words", str(rows))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Sh2FunctionLiveWord stage_v0_live[]", (self.root / "stage_v0.c").read_text())
        # Values that leave out the image's own, or that cannot run there, stop the build.
        for values, text in (("0009 e002", "does not hold a declared value at the live code word 060b0000"), ("000b e001", "no native instruction at 060b0002")):
            rows.write_text(f"{BASE:08x} ffff {values}\n", encoding="ascii")
            result = compile_with("--live-words", str(rows))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(text, result.stderr)


class DriverTests(Work):
    """build_title.py from declaration to final build, around a recorded runner."""
    def setUp(self):
        super().setUp()
        if self.root.drive.lower() == "c:":
            self.skipTest("Build output must stay off the system drive")
        self.title, self.tree = self.root / "title", self.root / "build"
        self.title.mkdir()
        (self.title / "route.csv").write_text(pads([(3, 1, "0800"), (4, 1, "0000")]), encoding="ascii")
        self.bios = self.root / "bios.bin"
        self.bios.write_bytes(bytes(512))
        self.record = [(3, 1, "0800"), (5, 1, "0000"), (6, 1, "0000")]
        self.programs, self.status, self.commands = 2, 0, []
        self.stage, self.main, self.high, self.saved = {}, None, bytes(16), []
        self.routes = self.tree / "native-inputs/routes"
        self.declare(programs=2)
        real, build.run = build.run, self.run_step
        self.addCleanup(setattr, build, "run", real)

    def declare(self, prepare=(), **window):
        (self.title / "title.json").write_text(json.dumps({
            "schema": "saturn-title-1", "kind": "firmware", "id": "t", "executable": "t", "cover": "c.png", "sources": [],
            "bios_sha256": hashlib.sha256(self.bios.read_bytes()).hexdigest(),
            "prepare": {"frames": 10, "pad_replay": "route.csv", "sound_ranges": [], "function_modules": [
                {"symbol": "stage", "source": "window", "base": BASE, "size": 64, **window}], **dict(prepare)}}),
            encoding="utf-8")

    def run_step(self, argv, **kwargs):
        argv = [str(value) for value in argv]
        self.commands.append(argv)
        if "--output" in argv:
            symbol = argv[argv.index("--symbol") + 1]
            Path(argv[argv.index("--output") + 1]).write_text(
                f"code of {symbol}\nstatic const Sh2FunctionCodeRange {symbol}_code[] = {{\n    {{0, 6}},\n}};\n")
        if "--execution-map" not in argv:
            return
        if self.status:
            kwargs["stdout"].write("replay_failed poll=1\n")
            kwargs["stdout"].flush()
            raise subprocess.CalledProcessError(self.status, argv)
        path = {flag: Path(argv[argv.index(flag) + 1]) for flag in argv if flag.startswith("--") and flag != "--frames"
                and argv[argv.index(flag) + 1:]}
        name = path["--execution-map"].parent.name
        self.saved.append((name, path["--battery"].read_bytes() if path["--battery"].exists() else None))
        path["--battery"].write_bytes(name.encode())
        path["--execution-map"].write_text(json.dumps({
            "schema": 2, "variants_truncated": False, "targets_truncated": False, "targets": [],
            "ram_words": [], "executed_ranges_end_exclusive": {"bios": [], "low_wram": [], "high_wram": []}}))
        for flag, size in (("--dump-sound-ram", 0x80000), ("--dump-scu-dsp", 16), ("--dump-low-ram", 16)):
            path[flag].write_bytes(bytes(size))
        path["--dump-high-ram"].write_bytes(self.high)
        path["--record-pad-reads"].write_text(pads(self.record), encoding="ascii")
        for index in range(self.programs):
            program(self.routes / name / "programs", f"stage_v{index}", [0xe001 + index, 0x000b, 0x0009], **self.stage)
        if self.main:
            program(self.routes / name / "modules", "main_v0", base=0x06000000, **self.main)

    def drive(self, *more):
        self.commands, self.saved, argv = [], [], sys.argv
        sys.argv = ["build_title.py", "--title-root", str(self.title), "--bios", str(self.bios), "--build", str(self.tree),
                    "--profile", "lle", "--jobs", "1", *map(str, more)]
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                build.main()
        finally:
            sys.argv = argv
        return sum("--execution-map" in command for command in self.commands)

    def generated(self):
        return [command[command.index("--symbol") + 1] for command in self.commands if "--symbol" in command]

    def test_replay_to_modules(self):
        self.assertEqual(self.drive(), 1)
        runner = next(command for command in self.commands if "--execution-map" in command)
        self.assertEqual(runner[runner.index("--pad-replay") + 1], str((self.title / "route.csv").resolve()))
        self.assertTrue(runner[runner.index("--code-window") + 1].startswith("0x60b0000:0x40:"))
        self.assertEqual(self.generated(), ["stage_v0", "stage_v1"])
        functions = (self.tree / "native-inputs/functions.cmake").read_text()
        self.assertTrue("stage_v0=" in functions and "stage_v1=" in functions)
        captures = json.loads((self.routes / "first/captures.json").read_text())
        self.assertEqual(captures["replay"]["last_field_drift"], 1)
        # The same inputs run nothing again; the replay's bytes and a damaged image do.
        self.assertEqual((self.drive(), self.generated()), (0, []))
        (self.title / "route.csv").write_text(pads([(3, 1, "0800"), (5, 1, "0000")]), encoding="ascii")
        self.assertEqual(self.drive(), 1)
        (self.routes / "first/programs/stage_v1.bin").write_bytes(bytes(64))
        self.assertEqual(self.drive(), 1)

    def test_failed_runs_leave_no_receipt(self):
        self.assertEqual(self.drive(), 1)
        receipt = self.routes / "first/identity.json"
        self.declare(prepare={"frames": 11}, programs=2)
        self.status = 2
        with self.assertRaisesRegex(SystemExit, "replay_failed poll=1(.|\n)*status 2"):
            self.drive()
        self.assertFalse(receipt.exists() or self.generated())
        self.status, self.record = 0, [(3, 1, "0800")]
        with self.assertRaisesRegex(ValueError, "1 of 2"):
            self.drive()
        self.assertFalse(receipt.exists() or self.generated())
        self.record = [(3, 1, "0800"), (4, 1, "0000")]
        self.assertEqual(self.drive(), 1)

    def test_several_routes(self):
        again = {"name": "again", "frames": 7, "pad": ["1:2:800"], "after": "first"}
        self.declare(prepare={"routes": [again]}, programs=2)
        self.assertEqual((self.drive(), self.saved), (2, [("first", None), ("again", b"first")]))
        self.assertEqual(self.generated(), ["stage_v0", "stage_v1"])
        maps = [sum(value == "--map" for value in command) for command in self.commands if "--symbol" in command]
        self.assertEqual(maps, [2, 2])
        # Each route is kept for itself. A change of one repeats those that continue it.
        self.assertEqual((self.drive(), self.generated()), (0, []))
        self.declare(prepare={"routes": [{**again, "frames": 8}]}, programs=2)
        self.assertEqual((self.drive(), self.saved, self.generated()), (1, [("again", b"first")], []))
        self.declare(prepare={"routes": [again], "frames": 11}, programs=2)
        self.assertEqual(self.drive(), 2)
        # A player's session is one more route, and what it missed adds entries.
        session = self.root / "session"
        session.mkdir()
        (session / "input.csv").write_text(pads([(3, 1, "0800"), (4, 1, "0000")]), encoding="ascii")
        (session / "boot.battery").write_bytes(b"mine")
        (session / "native-misses.json").write_text(json.dumps({"format": "saturn-native-misses-1", "rows": [
            {"target": f"{BASE:08x}", "entry": "call", "compiled": False, "code": "e002000b0009" + "0" * 20}]}), encoding="utf-8")
        self.assertEqual((self.drive("--session", session), self.saved[0][1], self.generated()), (1, b"mine", ["stage_v0", "stage_v1"]))
        roots = [command[command.index("--root") + 1] for command in self.commands if "--root" in command]
        self.assertEqual(roots, [hex(BASE)]) # Only the program with those words.

    def test_program_count_is_checked_without_another_run(self):
        self.programs = 3
        for runs in (1, 0):
            with self.assertRaisesRegex(ValueError, "stage ran 3 programs instead of 2"):
                self.assertEqual(self.drive(), runs)
            self.assertEqual((sum("--execution-map" in command for command in self.commands), self.generated()), (runs, []))
        self.declare(programs=3)
        self.assertEqual((self.drive(), self.generated()), (0, ["stage_v0", "stage_v1", "stage_v2"]))


    def test_undeclared_code_writes_stop_the_build(self):
        address, words = 0x06000004, [0x0009] * 32
        self.high = b"\0\x09" * 32
        main = {"symbol": "main", "source": "high_ram", "base": 0x06000000, "offset": 0, "size": 64, "roots": [0x06000000]}
        live = {"addresses": [f"{address:08x}"], "bytes": 2, "values": ["0009", "000b"], "reason": "r"}
        self.main = {"words": words, "held": {address: [9, 11]}, "writes": [(address, 9, 11, "master-sh2", 0x06004000)]}
        stage = {"symbol": "stage", "source": "window", "base": BASE, "size": 64}
        self.declare(prepare={"function_modules": [main, stage]})
        for runs in (1, 0): # The declaration is corrected without another run.
            with self.assertRaisesRegex(ValueError, "main \\(master-sh2 06004000\\): .*06000004.*0009.*000b"):
                self.drive()
            self.assertEqual((sum("--execution-map" in command for command in self.commands), self.generated()), (runs, []))
        runner = [value for value in self.commands if "--execution-map" in value]
        self.declare(prepare={"function_modules": [{**main, "live_words": [live]}, stage]})
        self.assertEqual((self.drive(), self.generated()), (0, ["main", "stage_v0", "stage_v1"]))
        command = next(value for value in self.commands if "--symbol" in value)
        self.assertEqual(Path(command[command.index("--live-words") + 1]).read_text(), "06000004 ffff 0009 000b\n")
        self.assertEqual(sum("--live-words" in value for value in self.commands), 1)
        # A declaration that fits no recorded program is stale.
        self.declare(prepare={"function_modules": [{**main, "live_words": [live]}, {**stage, "live_words": [
            {**live, "addresses": [f"{BASE:08x}"]}]}]})
        with self.assertRaisesRegex(ValueError, "No recorded program holds the live code words 060b0000"):
            self.drive()

    def test_live_word_of_one_program_in_a_window(self):
        live = {"addresses": [f"{BASE:08x}"], "bytes": 1, "values": ["e0", "e1"], "reason": "r"}
        self.stage = {"held": {BASE: [0xe001, 0xe101]}}
        self.programs = 1
        self.declare(programs=1)
        with self.assertRaisesRegex(ValueError, "stage_v0 .*060b0000.*e0.*e1"):
            self.drive()
        self.declare(programs=1, live_words=[live])
        self.assertEqual((self.drive(), self.generated()), (0, ["stage_v0"]))
        self.assertIn("060b0000 ff00 e001 e101", (self.tree / "native-inputs/stage_v0.live-words").read_text())


if __name__ == "__main__":
    unittest.main()
