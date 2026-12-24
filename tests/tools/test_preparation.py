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


def program(folder, name, words, base=BASE, size=64, executed=None, unsettled=(), targets=()):
    """What the runner writes for one program of a window."""
    image = b"".join(word.to_bytes(2, "big") for word in words).ljust(size, b"\0")
    executed = range(len(words)) if executed is None else executed
    spans = [[f"{base + 2 * i:08x}", f"{base + 2 * i + 2:08x}"] for i in executed]
    (folder / f"{name}.bin").write_bytes(image)
    (folder / f"{name}.json").write_text(json.dumps({
        "schema": 2,
        "image": {"base": f"{base:08x}", "size": size, "first_field": 5, "last_field": 9, "samples": 4,
                  "executed_words": len(spans), "patched": [],
                  "unsettled_ranges_end_exclusive": [[f"{first:08x}", f"{last:08x}"] for first, last in unsettled]},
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


    def test_uncovered_code(self):
        evidence = {"executed_ranges_end_exclusive": {"bios": [["00000100", "00000200"]], "low_wram": [], "high_wram": [
            ["06004000", "06004010"], ["060b0000", "060b0010"], ["060b003c", "060b0050"], ["060b0060", "060b0062"]]}}
        self.assertEqual(prep.uncovered_code(evidence, [(0, 0x80000), (0x06004000, 0x06005000), (BASE, BASE + 64)]),
                         [[BASE + 0x40, BASE + 0x62]])
        self.assertEqual(prep.uncovered_code(evidence, [(0x06000000, 0x06100000)]), [[0x100, 0x200]])


class FunctionInputTests(Work):
    """A recorded program through function-inputs.py, with the compiler's part recorded."""
    WORDS = [0xe001, 0x8b02, 0x000b, 0x0009, 0x0000, 0xe002, 0x000b, 0x0009]

    def generate(self, ranges, unsettled=()):
        program(self.root, "stage_v0", self.WORDS, executed=[0, 1, 2, 3], unsettled=unsettled,
                targets=[(0x06004000, BASE, "indirect_call", 0x400b)])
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
                                    "--output", str(self.root / "stage_v0.c"), "--follow-static"]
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
            Path(argv[argv.index("--output") + 1]).write_text("code of " + argv[argv.index("--map") + 1])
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
        for flag, size in (("--dump-sound-ram", 0x80000), ("--dump-scu-dsp", 16), ("--dump-low-ram", 16), ("--dump-high-ram", 16)):
            path[flag].write_bytes(bytes(size))
        path["--record-pad-reads"].write_text(pads(self.record), encoding="ascii")
        for index in range(self.programs):
            program(self.tree / "native-inputs/programs", f"stage_v{index}", [0xe001 + index, 0x000b, 0x0009])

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


if __name__ == "__main__":
    unittest.main()
