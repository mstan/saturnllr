"""Find the code of a program that no recorded run executed, and entries that native code needs besides calls."""
import struct

from sh2_flow import CONST, TABLE, VALID, Flow


def pointers(image, base, first, end):
    """The even addresses in [first, end) that the image holds as aligned longs."""
    return {value for (value,) in struct.iter_unpack('>I', image[:len(image) & ~3]) if first <= value < end and not value & 1}


def table_targets(flow, pc, value, call):
    """Where an indirect branch goes, if the code itself tells."""
    if value and value[0] == CONST:
        return [value[1]] if flow.holds(value[1]) and VALID[flow.word(value[1])] else []
    if not value or value[0] != TABLE:
        return []
    # A table of distances from an address in the code. It ends at the first code after it that it leads to.
    # One that leads into the table itself, such as 0, stands for nothing.
    _, base, table, size = value
    targets, at = [], table
    while flow.holds(at, size) and not any(table < target <= at for target in targets):
        target = base + int.from_bytes(flow.image[at - flow.base:at - flow.base + size], 'big', signed=True)
        if target < table or target >= at + size:
            if target & 1 or not flow.holds(target) or not VALID[flow.word(target)]:
                break
            targets.append(target)
        at += size
    return targets


def endless_loops(flow, entries):
    """The loop heads of functions without a return instruction.

    The native frame of such a function lasts until something drops it. After that, only an
    entry inside its loop brings the function back to native code."""
    heads = set()
    for entry in entries:
        inside, work, returns = set(), [entry], False
        while work and not returns:
            pc = work.pop()
            if pc in inside:
                continue
            inside.add(pc)
            returns = pc in flow.next and flow.next[pc] is None and flow.word(pc) in (0x000b, 0x002b)
            work += flow.next.get(pc) or []
        if not returns:
            heads |= {target for pc in inside for target in flow.next.get(pc) or [] if target <= pc}
    return heads


class Findings:
    """What static analysis adds to a program whose observed entries are known."""
    def __init__(self, image, base, entries, moving=frozenset(), outside=(), live=None, labels=()):
        """labels: observed targets of jumps inside the program. moving: words known to change that are no declared live words. outside: addresses that other code holds.

        live: the words that each declared live word may hold."""
        self.image, self.base, self.moving, self.live = image, base, moving, live or {}
        self.entries, self.labels = set(entries), set(labels)
        self.known = self.walk(self.entries | self.labels)
        # Certain: the code itself names these. A return address may be loaded instead of coming from a call.
        returns = {value[1] & ~self.known.alias for value in self.known.returns.values()
                   if value and value[0] == CONST and self.known.holds(value[1])}
        self.returns = {pc for pc in returns if not self.walk([pc]).errors} | self.known.resumed
        self.loops = endless_loops(self.known, set(entries) | self.known.targets.keys())
        self.calls = {(pc, target) for target, callers in self.known.targets.items() for pc in callers if pc in self.known.calls}
        self.jumps = {(pc, target) for pc, value in self.known.calls.items() if self.known.word(pc) & 0xf0ff in (0x402b, 0x0023)
                      for target in table_targets(self.known, pc, value, False)}
        self.found, self.rejected = self.search(set(outside))

    def walk(self, entries):
        flow = Flow(self.image, self.base, self.live)
        flow.follow(entries, table_targets)
        return flow

    def search(self, outside):
        """Entries that something points at, and whose whole code is possible.

        A pointer is a literal or an address that reached code computes, or an aligned long anywhere
        in the program or of other code. All the code reached from it must be instructions, and none
        of it may be a word that code loads or accesses as data, or one that is known to change.
        A pointer into the middle of a function counts: native code is entered only at an entry."""
        end = self.base + len(self.image)
        candidates = pointers(self.image, self.base, self.base, end) | {
            pc for pc in outside if self.base <= pc < end and not pc & 1}
        closures, found = {}, set()
        while True:
            flow = self.whole(found)
            data = flow.literals() | flow.data - flow.states.keys() | self.moving
            fresh = set()
            for pc in (candidates | {pc for pc in flow.constants if not pc & 1}) - self.entries - found - flow.targets.keys():
                if pc in flow.slots or pc in data:
                    continue
                if pc not in closures:
                    walked = self.walk([pc])
                    closures[pc] = None if walked.errors else walked.code
                if closures[pc] and not closures[pc] & data:
                    fresh.add(pc)
            if not fresh:
                # A store to a word takes it for data, whatever pointed there.
                wrong = {pc for pc in found if closures[pc] & flow.stores.keys() - self.known.code - self.live.keys()}
                if not wrong:
                    return found, candidates - flow.states.keys()
                closures.update(dict.fromkeys(wrong))
                found -= wrong
                continue
            found |= fresh

    def whole(self, found=None):
        """The program with its found code. Each entry starts with unknown registers, so walk from nothing else."""
        found = self.found if found is None else found
        return self.walk(self.entries | self.labels | found) if found else self.known

    def stores_to_code(self, code=None):
        """Code words that an instruction stores to at a constant address: {word: {writer: value or None}}.

        code: of another program that these stores can reach. A pointer that is loaded stays unseen."""
        flow = self.whole()
        code = flow.code - self.live.keys() if code is None else code
        return {pc: writers for pc, writers in sorted(flow.stores.items()) if pc in code}

    def separate(self):
        """The found code as a program of its own: its entries, words and transfers (source, target).

        It holds whole functions, and calls those that the known code already has. So nothing that is
        wrong with a found function, such as a word that the program rewrites, reaches the known code."""
        flow = self.whole()
        compiled = self.entries | self.known.targets.keys() | self.returns | self.loops
        callees, words, entries, edges, work = {}, set(), set(), set(), sorted(self.found)
        for target, callers in flow.targets.items():
            for pc in callers:
                callees.setdefault(pc, set()).add(target)
        while work:
            entry = work.pop()
            if entry in entries or entry in compiled:
                continue
            entries.add(entry)
            inside, body = set(), [entry]
            while body:
                pc = body.pop()
                if pc in inside:
                    continue
                inside.add(pc)
                body += flow.next.get(pc) or []
                work += callees.get(pc, ())
            words |= inside
            entries |= inside & flow.resumed
        for pc in words & flow.calls.keys():
            value, call = flow.calls[pc], flow.word(pc) & 0xf0ff in (0x400b, 0x0003)
            targets = table_targets(flow, pc, value, call)
            if not targets and not call:
                # The compiler wants to know every jump. This one leaves for wherever it goes at run time.
                targets = [value[1] if value and value[0] == CONST and not value[1] & 1 else 0]
            edges |= {(pc, target) for target in targets}
        # A trap has no native form, and ends whatever reaches it.
        words = {pc for pc in words if flow.word(pc) >> 8 != 0xc3}
        return entries & words, words | {pc + 2 for pc in words if pc + 2 in flow.slots}, edges
