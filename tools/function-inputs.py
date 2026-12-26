"""Generate one native function module from a private Saturn image and execution maps."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile


def guest_address(text):
    return int(text, 0)


def relative_jump_table(text):
    try:
        address, count = (int(value, 0) for value in text.split(":"))
    except ValueError as error:
        raise argparse.ArgumentTypeError("Expected JMP_ADDRESS:ENTRY_COUNT") from error
    if address < 6 or address & 1 or count < 1:
        raise argparse.ArgumentTypeError("Expected an aligned JMP address and a positive entry count")
    return address, count


def table_edges(image, base, address, count):
    offset = address - base
    if not 6 <= offset <= len(image) - 2:
        raise ValueError(f"Jump table dispatcher is outside the image: {address:#x}")
    mova, load, add, jump = (
        int.from_bytes(image[index:index + 2], "big") for index in range(offset - 6, offset + 1, 2)
    )
    register = (load >> 8) & 15
    index_register = (load >> 4) & 15
    size = {0xC: 1, 0xD: 2}.get(load & 15)
    # mova @(disp,pc),r0; mov.b/w @(r0,rN),rN; add rN,r0; jmp @r0
    if (mova >> 8 != 0xC7 or load >> 12 or index_register != register or not register or
            not size or add != (0x300C | (register << 4)) or jump != 0x402B):
        raise ValueError(f"Unexpected relative jump table dispatcher at {address:#x}")
    mova_pc = address - 6
    table = ((mova_pc + 4) & ~3) + (mova & 255) * 4
    first = table - base
    if not 0 <= first <= len(image) - count * size:
        raise ValueError(f"Relative jump table is outside the image: {table:#x}")
    result = set()
    for index in range(first, first + count * size, size):
        target = table + int.from_bytes(image[index:index + size], "big", signed=True)
        if not base <= target < base + len(image) or target & 1:
            raise ValueError(f"Invalid relative jump target {target:#x} at {base + index:#x}")
        result.add((address, target))
    return result


def absolute_jump_table(text):
    try:
        address, table, count = (int(value, 0) for value in text.split(":"))
    except ValueError as error:
        raise argparse.ArgumentTypeError("Expected JMP_ADDRESS:TABLE_ADDRESS:ENTRY_COUNT") from error
    if address < 2 or (address | table) & 1 or count < 1:
        raise argparse.ArgumentTypeError("Expected aligned addresses and a positive entry count")
    return address, table, count


def explicit_targets(text):
    try:
        address, targets = text.split(":")
        return int(address, 0), [int(value, 0) for value in targets.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("Expected SOURCE:TARGET[,TARGET...]") from error


def absolute_table_edges(image, base, address, table, count):
    offset, first = address - base, table - base
    if not 2 <= offset <= len(image) - 2 or not 0 <= first <= len(image) - count * 4:
        raise ValueError(f"Absolute jump table is outside the image: {address:#x}")
    load = int.from_bytes(image[offset - 2:offset], "big")
    jump = int.from_bytes(image[offset:offset + 2], "big")
    register = (jump >> 8) & 15
    if jump != 0x402B | register << 8 or load not in (
        0x000E | register << 8 | register << 4, 0x6002 | register << 8 | register << 4
    ):
        raise ValueError(f"Unexpected absolute jump table dispatcher at {address:#x}")
    return {(address, int.from_bytes(image[i:i + 4], "big"))
            for i in range(first, first + count * 4, 4)}


def compiled_ranges(source, symbol):
    """The guest byte ranges, relative to the module, that a generated source compiles."""
    table = re.search(r"static const Sh2FunctionCodeRange " + re.escape(symbol) + r"_code\[\] = \{(.*?)\};",
                      source.read_text(encoding="utf-8"), re.S)
    if not table:
        raise ValueError(f"Missing compiled code ranges in {source}")
    return [(int(first), int(size)) for first, size in re.findall(r"\{(\d+), (\d+)\}", table.group(1))]


def live_words(path):
    """The words each rewritten address may hold: <address> <mask> <value>... in hexadecimal."""
    rows = {}
    for line in path.read_text(encoding="ascii").splitlines() if path else []:
        address, _, *values = (int(value, 16) for value in line.split())
        rows[address] = set(values)
    return rows


def compile_functions(args, command):
    # Python owns portable exclusive creation; the shared compiler only emits
    # to its inherited stdout. Publish a complete file, preserving any previous
    # generated source when compilation fails.
    stream = tempfile.NamedTemporaryFile(mode="wb", prefix=args.output.stem + ".", suffix=".pending.c",
                                         dir=args.output.parent, delete=False)
    pending = Path(stream.name)
    try:
        with stream:
            subprocess.run(command, stdout=stream, check=True)
        pending.replace(args.output)
    finally:
        pending.unlink(missing_ok=True)


def prepare(args):
    images = {"bios": 0, "low_wram": 0x00200000, "high_wram": 0x06000000}
    ranges = {name: [] for name in images}
    precise_ram = False
    words = set()
    edges = set()
    unsettled = []
    for path in args.maps:
        with path.open(encoding="utf-8") as stream:
            evidence = json.load(stream)
        if evidence["schema"] not in (1, 2) or evidence["targets_truncated"] or evidence.get("variants_truncated"):
            raise ValueError(f"Missing complete SH-2 execution evidence: {path}")
        if evidence["schema"] == 2:
            precise_ram = True
            words.update((int(pc, 16), int(word, 16)) for pc, word in evidence["ram_words"])
        unsettled.extend((int(first, 16), int(last, 16)) for first, last in
                         evidence.get("image", {}).get("unsettled_ranges_end_exclusive", []))
        for name, spans in evidence["executed_ranges_end_exclusive"].items():
            ranges[name].extend((int(first, 16), int(last, 16)) for first, last in spans)
        edges.update(
            (int(row["pc"], 16), int(row["target"], 16), row["kind"], int(row["word"], 16) if "word" in row else None)
            for row in evidence["targets"]
        )

    image = args.image.read_bytes()
    size = len(image)
    base = args.base
    if not size or (base | size) & 1:
        raise ValueError("The input image must start and end on an SH-2 word boundary")
    name = next((name for name, start in images.items() if start <= base < start + 0x100000), None)
    if name is None:
        raise ValueError(f"Address {base:#x} is outside the BIOS and both work-RAM banks")

    def contains(pc):
        return base <= pc < base + size

    def canonical(pc):
        return pc & ~args.alias

    def source_word(pc):
        offset = pc - base
        return image[offset] << 8 | image[offset + 1]

    live = live_words(args.live_words)
    for pc, values in live.items():
        if not contains(pc) or source_word(pc) not in values:
            raise ValueError(f"The image does not hold a declared value at the live code word {pc:08x}")

    def holds(pc, word):
        return word in live[pc] if pc in live else word == source_word(pc)

    bitmap = bytearray((size + 15) // 16)

    def mark(pc):
        word = (pc - base) // 2
        bitmap[word >> 3] |= 1 << (word & 7)

    if name != "bios" and precise_ram:
        for pc, word in words:
            if contains(pc) and holds(pc, word):
                mark(pc)
    else:
        for first, last in ranges[name]:
            for pc in range(max(first, base), min(last, base + size), 2):
                mark(pc)

    def observed(pc):
        if not contains(pc) or pc & 1:
            return False
        word = (pc - base) // 2
        return (bitmap[word >> 3] & (1 << (word & 7))) != 0

    roots = {canonical(pc) for pc in args.roots}
    declared = set(roots)
    if args.follow_static and not all(contains(pc) and not pc & 1 for pc in declared):
        raise ValueError("Declared roots must be aligned addresses inside the image")
    regular_returns = {source + 4 for source, _, kind, _ in edges if kind in ("call", "indirect_call")}
    indirect = set()
    for source, target, kind, word in edges:
        pc = canonical(source)
        if kind in ("indirect_call", "indirect_jump") and observed(pc) and (
            (word is not None and holds(pc, word)) or (word is None and (name == "bios" or not precise_ram))
        ):
            indirect.add((source, target))
        if observed(canonical(target)) and (
            kind in ("call", "indirect_call", "interrupt")
            or (kind == "indirect_jump" and not contains(canonical(source)))
            or (kind == "return" and word == 0x000B and target not in regular_returns and not contains(canonical(source)))
        ):
            roots.add(canonical(target))
    if not roots or not all(observed(pc) or (args.follow_static and pc in declared) for pc in roots):
        missing = sorted(pc for pc in roots if not observed(pc) and not (args.follow_static and pc in declared))
        raise ValueError(f"Missing observed entry evidence for {args.symbol}: {missing!r}")
    for address, count in args.relative_jump_tables:
        indirect.update(table_edges(image, base, canonical(address), count))

    declared_edges = set()
    for address, table, count in args.absolute_jump_tables:
        declared_edges.update((source, canonical(target)) for source, target in
                              absolute_table_edges(image, base, canonical(address), canonical(table), count))
    for address, targets in args.indirect_targets:
        address = canonical(address)
        if not contains(address) or address & 1 or source_word(address) & 0xF0FF not in (0x0023, 0x0003, 0x402B, 0x400B):
            raise ValueError(f"Invalid declared indirect dispatcher: {address:#x}")
        declared_edges.update((address, canonical(target)) for target in targets)
    if any(not contains(target) or target & 1 for _, target in declared_edges):
        raise ValueError("Declared indirect targets must be aligned addresses inside the image")
    indirect.update(declared_edges)
    for line in args.edges.read_text(encoding="ascii").splitlines() if args.edges else []:
        source, target = (int(value, 16) for value in line.split())
        if not contains(source) or (source | target) & 1:
            raise ValueError(f"Invalid transfer at {source:08x} to {target:08x}")
        indirect.add((source, target))

    args.output.parent.mkdir(parents=True, exist_ok=True)
    targets = args.output.with_suffix(".targets")
    executed = args.output.with_suffix(".executed")
    targets.write_text("".join(f"{source:08x} {target:08x}\n" for source, target in sorted(indirect)), encoding="ascii")
    executed.write_bytes(bitmap)
    command = [
        str(args.aot), str(args.image), "-", args.symbol, hex(base),
        f"--alias={args.alias:#x}", f"--targets={targets}", f"--executed={executed}",
    ]
    if args.local_handoffs:
        command.append(f"--local-handoffs={args.local_handoffs}")
    if args.live_words:
        command.append(f"--live-words={args.live_words}")
    entries = [hex(pc) for pc in sorted(roots)]
    compile_functions(args, command + ["--follow-static"] * args.follow_static + entries)
    if args.follow_static and unsettled:
        # A recorded program's unexecuted words are code only if they held still. A module that
        # compiles changing data would never match memory, so keep to what was seen running.
        reached = [base + first for first, length in compiled_ranges(args.output, args.symbol)
                   if any(base + first < last and start < base + first + length for start, last in unsettled)]
        if reached:
            print(f"{args.symbol}: static flow reaches changing data in the code at {reached[0]:#x}; "
                  "compiling only its executed code", flush=True)
            compile_functions(args, command + entries)
    symbol = re.compile(r"#define fn_([0-9a-f]{8}) (" + re.escape(args.symbol) + r"_fn_[0-9a-f]{8})\s*$")
    functions = {}
    with args.output.open(encoding="utf-8") as source:
        for line in source:
            if line.startswith("static const Sh2Function "):
                break
            match = symbol.fullmatch(line)
            if match:
                pc, name = match.groups()
                functions[name] = pc
    if functions:
        map_path = args.output.with_suffix(".symbols.json")
        map_path.write_text(json.dumps({
            "schema": 1, "module": args.symbol, "guest_base": f"{base:08x}",
            "alias_mask": f"{args.alias:08x}", "guest_pc_by_host_symbol": functions,
        }, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--map", dest="maps", type=Path, action="append", required=True)
    parser.add_argument("--root", dest="roots", type=guest_address, action="append", default=[])
    parser.add_argument("--base", type=guest_address, required=True)
    parser.add_argument("--alias", type=guest_address, default=0x20000000)
    parser.add_argument("--aot", type=Path, required=True)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--symbol", required=True)
    parser.add_argument("--local-handoffs", type=Path, metavar="HEX_PAIRS")
    parser.add_argument("--live-words", type=Path, metavar="HEX_ROWS",
                        help="Code words the program rewrites, with every value they may hold")
    parser.add_argument("--edges", type=Path, metavar="HEX_PAIRS",
                        help="Further targets of indirect branches: a source and a target in each line")
    parser.add_argument("--follow-static", action="store_true",
                        help="Follow decoded direct successors in an immutable loaded image")
    parser.add_argument("--relative-jump-table", dest="relative_jump_tables", action="append", default=[],
                        type=relative_jump_table, metavar="JMP_ADDRESS:ENTRY_COUNT",
                        help="Follow a checked PC-relative byte or word jump table in the loaded image")
    parser.add_argument("--absolute-jump-table", dest="absolute_jump_tables", action="append", default=[],
                        type=absolute_jump_table, metavar="JMP_ADDRESS:TABLE_ADDRESS:ENTRY_COUNT")
    parser.add_argument("--indirect-targets", action="append", default=[], type=explicit_targets,
                        metavar="SOURCE:TARGET[,TARGET...]")
    args = parser.parse_args()
    if (args.relative_jump_tables or args.absolute_jump_tables or args.indirect_targets) and not args.follow_static:
        parser.error("Declared jump tables and indirect targets require --follow-static")
    try:
        prepare(args)
    except subprocess.CalledProcessError as error:
        parser.exit(error.returncode, "Native function generation failed\n")
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
