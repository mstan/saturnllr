"""Follow SH-2 code through an image, with the register values that are certain from the code itself."""
import struct

# (mask, value): every instruction of the SH7604 that the shared decoder accepts.
_VALID = [(0xffff, v) for v in (0x002b, 0x0019, 0x0008, 0x0018, 0x0009, 0x001b, 0x0028, 0x000b)] + [
    (0xf000, v) for v in (0xe000, 0x7000, 0xa000, 0xb000, 0xd000, 0x9000, 0x1000, 0x5000)] + [
    (0xf00f, v) for v in (0x6003, 0x300c, 0x3000, 0x6006, 0x6005, 0x6004, 0x2000, 0x2001, 0x2002, 0x0004, 0x0005, 0x0006,
                          0x2004, 0x2005, 0x2006, 0x6002, 0x000c, 0x000d, 0x000e, 0x6001, 0x6000, 0x3008, 0x300a, 0x300e,
                          0x600b, 0x2009, 0x200a, 0x200b, 0x200d, 0x200c, 0x300f, 0x300b, 0x600a, 0x6007, 0x200f, 0x200e,
                          0x400f, 0x000f, 0x2007, 0x3004, 0x3002, 0x3003, 0x3006, 0x3007, 0x0007, 0x300d, 0x3005, 0x600d,
                          0x600c, 0x600e, 0x600f, 0x6008, 0x6009, 0x2008)] + [
    (0xff00, v) for v in (0x8900, 0x8b00, 0x8d00, 0x8f00, 0x8000, 0x8100, 0x8400, 0x8500, 0xc400, 0xc500, 0xc600, 0xc000,
                          0xc100, 0xc200, 0xc700, 0xc800, 0xc900, 0xcb00, 0xca00, 0xcc00, 0xcd00, 0xce00, 0xcf00, 0x8800)] + [
    (0xf0ff, v) for v in (0x0029, 0x0003, 0x0023, 0x402b, 0x400b, 0x400e, 0x401e, 0x402e, 0x4007, 0x4017, 0x4027, 0x0002,
                          0x0012, 0x0022, 0x4003, 0x4013, 0x4023, 0x000a, 0x001a, 0x002a, 0x4022, 0x4026, 0x4012, 0x4016,
                          0x402a, 0x400a, 0x401a, 0x4002, 0x4006, 0x4000, 0x4020, 0x4001, 0x4009, 0x4019, 0x4029, 0x4004,
                          0x4005, 0x4024, 0x4025, 0x4021, 0x4008, 0x4018, 0x4028, 0x4011, 0x4015, 0x4010, 0x401b)]
VALID = bytearray(0x10000)
for _mask, _value in _VALID:
    for _word in range(0x10000) if _mask == 0xffff else (
            _value | free for free in range(0x10000) if not free & _mask):
        if _word & _mask == _value:
            VALID[_word] = 1


def transfers(word):
    """A branch or SLEEP, which no delay slot may hold."""
    return (word >> 12 in (0xa, 0xb) or word >> 8 in (0x89, 0x8b, 0x8d, 0x8f) or word in (0x000b, 0x002b, 0x001b) or
            word & 0xf0ff in (0x402b, 0x400b, 0x0023, 0x0003))


def signed(value, bits):
    return value - (1 << bits) if value >> bits - 1 else value


# What a register is known to hold. Anything else is None.
CONST = 'const'      # (CONST, value)
SOMEWHERE = 'in'     # (SOMEWHERE, base): an address some distance past a constant
LOADED = 'at'        # (LOADED, address): the long there when it was read
ENTRY = 'entry'      # (ENTRY, base): a long some distance past a constant
DISTANCE = 'distance' # (DISTANCE, table, size): a byte or word some distance past a constant
TABLE = 'table'      # (TABLE, base, table, size): a constant plus such a byte or word
GIVEN = 'given'      # (GIVEN, n): what register n held when the function was called


class Flow:
    """The code reached from a set of entries, one register state per instruction."""
    def __init__(self, image, base, live=None, alias=0x20000000):
        self.image, self.base, self.alias = image, base, alias
        self.live = live or {}  # Every word an address may hold, for those that change.
        self.states = {}       # pc: 16 register values
        self.slots = set()
        self.calls = {}        # jsr/jmp/bsrf/braf pc: its register's value
        self.returns = {}      # lds Rn,PR pc: the register's value
        self.constants = {}    # Each address in the image that code loads or computes: where it does.
        self.data = set()      # Words that code reads or writes through a constant address.
        self.stores = {}       # Every word written through a constant address: {pc: its value, or None}.
        self.next = {}         # The successors of each instruction inside its function.
        self.targets = {}      # Callers found: pc of the bsr or resolved jsr, and target
        self.errors = {}       # pc: why the code cannot continue there
        self.resumed = set()   # Where callers go on after a function that does not return behind the call.

    def holds(self, address, size=2):
        return address % size == 0 and self.base <= address & ~self.alias and (address & ~self.alias) + size <= self.base + len(self.image)

    def word(self, pc):
        at = (pc & ~self.alias) - self.base
        return self.image[at] << 8 | self.image[at + 1]

    def long(self, address):
        return struct.unpack_from('>I', self.image, (address & ~self.alias) - self.base)[0]

    def follow(self, entries, resolve=None, state=(None,) * 16):
        """Walk from the entries. resolve(self, pc, value, call) names the targets of an indirect branch."""
        work = [(pc & ~self.alias, None, state) for pc in entries]
        while work:
            pc, source, state = work.pop()
            if not self.holds(pc):
                self.errors.setdefault(source, f'leaves the image for {pc:08x}')
                continue
            seen = self.states.get(pc)
            if seen is not None:
                merged = tuple(a if a == b else None for a, b in zip(seen, state))
                if merged == seen:
                    continue
                state = merged
            self.states[pc] = state
            nexts = []
            for word in self.live.get(pc) or (self.word(pc),):
                self.next[pc] = []
                work += [(target, pc, after) for target, after in self._step(pc, word, state, resolve)]
                nexts.append(self.next[pc])
            self.next[pc] = None if None in nexts else sorted({target for group in nexts for target in group})

    @property
    def code(self):
        return self.states.keys() | self.slots

    def literals(self):
        """The words that the code loads as constants next to it."""
        found = set()
        for pc in self.code:
            word = self.word(pc)
            if word >> 12 == 0xd:
                address = (pc + 4 & ~3) + 4 * (word & 255)
                found.update((address, address + 2))
            elif word >> 12 == 0x9:
                found.add(pc + 4 + 2 * (word & 255))
        return found

    def _resuming_register(self, target):
        """The register whose address a function goes on at instead of returning, or None.

        Such a function takes the data behind the call, such as a text, through PR, and only ends
        in a jump to an address that the caller gave it."""
        reads = [self.word(pc) & 0xf0ff == 0x002a for pc in range(target, target + 16, 2) if self.holds(pc)]
        if not any(reads):
            return None
        flow = Flow(self.image, self.base, self.live, self.alias)
        flow.follow([target], lambda *_: [], tuple((GIVEN, n) for n in range(16)))
        ends = {value if flow.word(pc) & 0xf0ff == 0x402b else None for pc, value in flow.calls.items()}
        returns = any(flow.word(pc) in (0x000b, 0x002b) for pc in flow.states)
        if flow.errors or returns or len(ends) != 1:
            return None
        end = ends.pop()
        return end[1] if end and end[0] == GIVEN else None

    def _resume(self, pc, targets, given, after):
        """Where the caller goes on after a call."""
        registers = {self._resuming_register(target & ~self.alias) for target in targets}
        if len(registers) != 1 or registers == {None}:
            return [(pc + 4, after)]
        value = given[registers.pop()]
        if not value or value[0] != CONST or not self.holds(value[1]):
            return []
        self.resumed.add(value[1] & ~self.alias)
        return [(value[1] & ~self.alias, after)]

    def _step(self, pc, word, state, resolve):
        if word >> 8 == 0xc3:
            return []  # TRAPA: legal, but games stop at one only after a failed check.
        if not VALID[word]:
            self.errors[pc] = f'{word:04x} is no instruction'
            return []
        slot_state = state
        delayed = word >> 12 in (0xa, 0xb) or word >> 8 in (0x8d, 0x8f) or word in (0x000b, 0x002b) or word & 0xf0ff in (
            0x402b, 0x400b, 0x0023, 0x0003)
        if delayed:
            if not self.holds(pc + 2):
                self.errors[pc] = 'its delay slot is outside the image'
                return []
            slot = self.word(pc + 2)
            if not VALID[slot] or transfers(slot):
                self.errors[pc + 2] = f'{slot:04x} is no delay slot'
                return []
            self.slots.add(pc + 2)
            slot_state = self._execute(pc + 2, slot, state)
        after = tuple(slot_state[:8] and (None,) * 8) + tuple(slot_state[8:])  # A callee keeps R8 to R14.
        if word >> 12 == 0xa:
            return self._within(pc, [(pc + 4 + 2 * signed(word & 0xfff, 12), slot_state)])
        if word >> 12 == 0xb:
            target = pc + 4 + 2 * signed(word & 0xfff, 12)
            self.targets.setdefault(target, set()).add(pc)
            given = [target] if self.holds(target) else []
            return [(target, (None,) * 16)] + self._within(pc, self._resume(pc, given, slot_state, after))
        if word >> 8 in (0x89, 0x8b, 0x8d, 0x8f):
            return self._within(pc, [(pc + 4 + 2 * signed(word & 0xff, 8), slot_state), (pc + (4 if delayed else 2), slot_state)])
        if word in (0x000b, 0x002b):
            self.next[pc] = None  # It returns.
            return []
        if word & 0xf0ff in (0x402b, 0x400b, 0x0023, 0x0003):
            call = word & 0xf0ff in (0x400b, 0x0003)
            value = state[word >> 8 & 15]
            if not word & 0x4000:
                value = (CONST, value[1] + pc + 4 & 0xffffffff) if value and value[0] == CONST else None
            self.calls[pc] = value
            found = resolve(self, pc, value, call) if resolve else (
                [value[1]] if value and value[0] == CONST and self.holds(value[1]) else [])
            for target in found:
                if call:
                    self.targets.setdefault(target & ~self.alias, set()).add(pc)
            if call:
                return [(target & ~self.alias, (None,) * 16) for target in found] + self._within(
                    pc, self._resume(pc, found, slot_state, after))
            if not found:
                self.next[pc] = None  # It may end in a function that returns.
            return self._within(pc, [(target & ~self.alias, slot_state) for target in found])
        return self._within(pc, [(pc + 2, self._execute(pc, word, state))])

    def _within(self, pc, nexts):
        if nexts:
            self.next[pc] = [target for target, _ in nexts]
        return nexts

    def _execute(self, pc, word, state):
        """The registers after an instruction that is no branch."""
        n, m, top, low = word >> 8 & 15, word >> 4 & 15, word >> 12, word & 15
        out, value = None, None
        self._access(pc, word, state, n, m, top, low)
        if top == 0xd:
            address = (pc + 4 & ~3) + 4 * (word & 255)
            out = n
            if self.holds(address, 4):
                value = CONST, self.long(address)
                if self.holds(value[1], 1):
                    self.constants.setdefault(value[1] & ~self.alias, set()).add(pc)
        elif top == 0x9:
            address = pc + 4 + 2 * (word & 255)
            out = n
            if self.holds(address):
                value = CONST, signed(self.word(address), 16) & 0xffffffff
        elif word >> 8 == 0xc7:
            out, value = 0, (CONST, (pc + 4 & ~3) + 4 * (word & 255))
            if self.holds(value[1]):
                self.constants.setdefault(value[1], set()).add(pc)
        elif top == 0xe:
            out, value = n, (CONST, signed(word & 255, 8) & 0xffffffff)
        elif top == 0x7:
            out, value = n, state[n]
            if value and value[0] == CONST:
                value = CONST, value[1] + signed(word & 255, 8) & 0xffffffff
            elif value and value[0] != SOMEWHERE:
                value = None
        elif word & 0xf00f == 0x6003:
            out, value = n, state[m]
        elif word & 0xf00f == 0x300c:
            out, value = n, self._sum(state[n], state[m])
        elif word & 0xf00f == 0x6002 or top == 5:
            out, value = n, self._load(state[m], 4 * low if top == 5 else 0)
        elif word & 0xf00f == 0x000e:
            address = self._sum(state[0], state[m])
            out, value = n, self._load(address, 0)
        elif word & 0xf00f == 0x6006:
            state = self._put(state, m, self._sum(state[m], (CONST, 4)))
            out, value = n, self._load(state[m], -4) if n != m else None
        elif word & 0xf0ff == 0x402a:
            self.returns[pc] = state[n]
        elif top == 0 and low in (0xc, 0xd) or word & 0xf00e == 0x6000:
            address = self._sum(state[0], state[m]) if top == 0 else state[m]
            out = n
            if address and address[0] == SOMEWHERE:
                value = DISTANCE, address[1], 1 + (low & 1)
        elif top == 0x6 or word & 0xf0ff in (0x0029, 0x0002, 0x0012, 0x0022, 0x000a, 0x001a, 0x002a):
            if top == 0x6 and low in (4, 5):
                state = self._put(state, m, self._sum(state[m], (CONST, 1 << low - 4)))
            out = n
        elif (top == 3 and low in (4, 8, 0xa, 0xb, 0xe, 0xf)) or (top == 2 and low in (4, 5, 6, 9, 0xa, 0xb, 0xd)):
            out = n
        elif top == 4 and low != 0xf and word & 0xff not in (0x11, 0x15, 0x0e, 0x1e, 0x2e, 0x0a, 0x1a, 0x1b):
            out = n
        elif top == 4 and low == 0xf:
            state = self._put(state, m, None)
            out = n
        elif top == 0 and low == 0xf:
            state = self._put(state, m, None)
            out = n
        elif word >> 8 in (0x84, 0x85, 0xc4, 0xc5, 0xc6, 0xc9, 0xca, 0xcb):
            out = 0
        return state if out is None else self._put(state, out, value)

    def _access(self, pc, word, state, n, m, top, low):
        """Note the words an instruction reads or writes at a constant address."""
        size, register, offset = 0, m, 0
        if top == 6 and low < 7 and low != 3:
            size = 1 << low % 4
        elif top == 2 and low < 7 and low != 3:
            size, register = 1 << low % 4, n
            offset = -size if low > 3 else 0
        elif top == 5:
            size, offset = 4, 4 * low
        elif top == 1:
            size, register, offset = 4, n, 4 * low
        elif word >> 8 in (0x80, 0x81, 0x84, 0x85):
            size = 1 + (word >> 8 & 1)
            offset = size * low
        address = state[register] if size else None
        if address and address[0] == CONST:
            at = (address[1] + offset & 0xffffffff) & ~self.alias
            if at % size:
                return
            words = range(at & ~1, at + size, 2)
            if self.holds(at, size):
                self.data.update(words)
            if top in (1, 2) or word >> 8 in (0x80, 0x81):
                source = state[m if top in (1, 2) else 0]
                source = source[1] if source and source[0] == CONST and size > 1 else None
                for shift, address in zip((8 * size - 16, 0), words):
                    self.stores.setdefault(address, {})[pc] = None if source is None else source >> shift & 0xffff

    @staticmethod
    def _put(state, register, value):
        return state[:register] + (value,) + state[register + 1:]

    def _sum(self, a, b):
        if a and b and a[0] == b[0] == CONST:
            return CONST, a[1] + b[1] & 0xffffffff
        for base, other in ((a, b), (b, a)):
            if base and other and base[0] == CONST and other[0] == DISTANCE:
                return TABLE, base[1], other[1], other[2]
            # An unknown index into something at a constant address.
            if base and base[0] in (CONST, SOMEWHERE) and not (other and other[0] == CONST and self.holds(other[1], 1)) and self.holds(base[1], 1):
                shift = other[1] if other and other[0] == CONST else 0
                return SOMEWHERE, base[1] + signed(shift, 32) & 0xffffffff
        return None

    def _load(self, address, offset):
        if not address or address[0] not in (CONST, SOMEWHERE):
            return None
        return (LOADED if address[0] == CONST else ENTRY), address[1] + offset & 0xffffffff
