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


prep = tool("title_preparation", "title_preparation.py")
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

    def test_programs_become_modules(self):
        program(self.root, "stage_v0", [0xe001, 0x000b, 0x0009])
        program(self.root, "stage_v1", [0xe002, 0xe003, 0xe004, 0x000b, 0x0009])
        windows = [self.window(programs=2, reason="r")]
        programs = prep.collect_programs(windows, self.root)
        prep.check_programs(windows, programs)
        self.assertEqual([row["symbol"] for row in programs["stage"]], ["stage_v0", "stage_v1"])
        self.assertEqual(programs["stage"][0]["image"], hashlib.sha256((self.root / "stage_v0.bin").read_bytes()).hexdigest())
        for bad, text in ((self.window(programs=3), "ran 2 programs instead of 3"), (self.window(symbol="movie"), "movie ran no code")):
            with self.assertRaisesRegex(ValueError, text):
                prep.check_programs([bad], prep.collect_programs([bad], self.root))
        with self.assertRaisesRegex(ValueError, "differs from its window"):
            prep.collect_programs([self.window(size=128)], self.root)

        static = {"symbol": "main", "source": "first_read", "base": 0x06004000}
        modules, transfers = prep.expand_modules({
            "function_modules": [static, *windows],
            "reloads": [{"module": "stage", "addresses": [BASE + 6, BASE]}, {"module": "main", "addresses": [1, 2]}],
            "handoffs": [{"module": "stage", "addresses": [0x20000000 | BASE]}]}, programs, self.root)
        self.assertEqual([module["symbol"] for module, _, _ in modules], ["main", "stage_v0", "stage_v1"])
        self.assertEqual(modules[0], (static, None, None))
        self.assertEqual(modules[2][1:], (self.root / "stage_v1.bin", self.root / "stage_v1.json"))
        self.assertEqual([item["module"] for item in transfers["reloads"]], ["stage_v1", "main"])
        self.assertEqual([item["module"] for item in transfers["handoffs"]], ["stage_v0", "stage_v1"])
        with self.assertRaisesRegex(ValueError, "No program of stage ran the restart"):
            prep.expand_modules({"function_modules": windows, "restarts": [{"module": "stage", "addresses": [BASE + 32]}]},
                                programs, self.root)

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

    def test_uncovered_code(self):
        evidence = {"executed_ranges_end_exclusive": {"bios": [["00000100", "00000200"]], "low_wram": [], "high_wram": [
            ["06004000", "06004010"], ["060b0000", "060b0010"], ["060b003c", "060b0050"], ["060b0060", "060b0062"]]}}
        self.assertEqual(prep.uncovered_code(evidence, [(0, 0x80000), (0x06004000, 0x06005000), (BASE, BASE + 64)]),
                         [[BASE + 0x40, BASE + 0x62]])
        self.assertEqual(prep.uncovered_code(evidence, [(0x06000000, 0x06100000)]), [[0x100, 0x200]])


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
        self.stage, self.main, self.high = {}, None, bytes(16)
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
        path["--execution-map"].write_text(json.dumps({
            "schema": 2, "ram_words": [], "executed_ranges_end_exclusive": {"bios": [], "low_wram": [], "high_wram": []}}))
        for flag, size in (("--dump-sound-ram", 0x80000), ("--dump-scu-dsp", 16), ("--dump-low-ram", 16)):
            path[flag].write_bytes(bytes(size))
        path["--dump-high-ram"].write_bytes(self.high)
        path["--record-pad-reads"].write_text(pads(self.record), encoding="ascii")
        for index in range(self.programs):
            program(self.tree / "native-inputs/programs", f"stage_v{index}", [0xe001 + index, 0x000b, 0x0009], **self.stage)
        if self.main:
            program(self.tree / "native-inputs/modules", "main_v0", base=0x06000000, **self.main)

    def drive(self):
        self.commands, argv = [], sys.argv
        sys.argv = ["build_title.py", "--title-root", str(self.title), "--bios", str(self.bios), "--build", str(self.tree),
                    "--profile", "lle", "--jobs", "1"]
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
        captures = json.loads((self.tree / "native-inputs/captures.json").read_text())
        self.assertEqual(captures["replay"]["last_field_drift"], 1)
        # The same inputs run nothing again; the replay's bytes and a damaged image do.
        self.assertEqual((self.drive(), self.generated()), (0, []))
        (self.title / "route.csv").write_text(pads([(3, 1, "0800"), (5, 1, "0000")]), encoding="ascii")
        self.assertEqual(self.drive(), 1)
        (self.tree / "native-inputs/programs/stage_v1.bin").write_bytes(bytes(64))
        self.assertEqual(self.drive(), 1)

    def test_failed_runs_leave_no_receipt(self):
        self.assertEqual(self.drive(), 1)
        receipt = self.tree / "native-inputs/identity.json"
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
