"""Read a title's preparation workload, and check and name what its run recorded."""
import hashlib
import json
from pathlib import Path
import re
import subprocess

from disc_program import PACKINGS

PADS = 'poll,field,ports,pad1_connected,pad1_buttons,pad2_connected,pad2_buttons'
SYMBOL = re.compile(r'[_a-zA-Z][_a-zA-Z0-9]*')
MAX_WINDOWS = 64  # Together with the static spans, which the run records the same way.
PATCHED_WORDS = 64


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def read_pads(path):
    lines = Path(path).read_text(encoding='ascii').splitlines()
    if not lines or lines[0] != PADS:
        raise ValueError(f'Expected recorded pad polls in {path}')
    rows = []
    for number, line in enumerate(lines[1:]):
        cells = line.split(',')
        if len(cells) != 7 or cells[0] != str(number):
            raise ValueError(f'Expected poll {number} in {path}')
        rows.append((int(cells[1]), tuple(cells[2:4] + [cells[4].lower()] + cells[5:6] + [cells[6].lower()])))
    return rows


def title_file(name, title_root, what):
    relative = Path(name) if isinstance(name, str) else None
    if not name or relative is None or relative.is_absolute() or '..' in relative.parts or ':' in name or '\\' in name:
        raise ValueError(f'The {what} must be a file in the title source directory')
    return Path(title_root) / relative


def pad_inputs(preparation, title_root):
    """The pulses, or the replay file, that drive a run."""
    # Controller pulses use the runner's field:duration:hex-mask syntax.
    pulses = preparation.get('pad', [])
    if not isinstance(pulses, list) or any(not isinstance(p, str) or not re.fullmatch(
            r'[0-9]+:[0-9]+:[0-9a-fA-F]+', p) for p in pulses):
        raise ValueError('Expected a list of pad pulses in field:duration:hex-mask form')
    name = preparation.get('pad_replay')
    if name is None:
        return pulses, None
    replay = title_file(name, title_root, 'pad replay')
    if pulses:
        raise ValueError('Choose a pad replay or pad pulses to drive the preparation')
    if not read_pads(replay):
        raise ValueError(f'The pad replay has no polls: {replay}')
    return pulses, replay


FIRST_ROUTE = 'first'
SESSION_TAIL = 600  # Another time base loads faster or slower, and the whole replay must be read.


def engine_sources(engine):
    """The digest of what runs the game: the engine's own sources as they are now, and its submodules."""
    result = hashlib.sha256()
    for part in ('engine', 'include', 'runner'):
        for path in sorted((engine / part).rglob('*'), key=lambda path: path.as_posix()):
            if path.is_file():
                result.update(f'{path.relative_to(engine).as_posix()}\0{digest(path)}\n'.encode())
    git = lambda *command: subprocess.check_output(['git', '-C', str(engine), *command])
    for line in git('submodule', 'status', '--', 'external').decode().splitlines():
        name = line[1:].split()[1]
        result.update(line[1:].split()[0].encode() + name.encode() + git('-C', name, 'diff', 'HEAD') + b'\n')
    return result.hexdigest()


def routes(preparation, title_root, sessions=()):
    """The runs that record what the title executes, each from power-on, in the order they are merged.

    A route starts from the backup RAM that an earlier one left (after), from a file (battery), or from
    none. sessions are diagnostic folders of the title's own launcher: what a player did, once more."""
    rows = []
    for item in [{'name': FIRST_ROUTE, **{key: preparation[key] for key in ('frames', 'pad', 'pad_replay') if key in preparation}},
                 *preparation.get('routes', [])]:
        unknown = set(item) - {'name', 'frames', 'pad', 'pad_replay', 'after', 'battery', 'reason'}
        name, frames = item.get('name'), item.get('frames')
        if unknown or not isinstance(name, str) or not re.fullmatch(r'[a-z0-9][a-z0-9-]*', name) or any(row['name'] == name for row in rows):
            raise ValueError(f'Expected a preparation route with a name of its own, not {item!r}')
        if isinstance(frames, bool) or not isinstance(frames, int) or frames < 1:
            raise ValueError(f'The preparation route {name} needs a positive number of frames')
        if 'after' in item and ('battery' in item or all(row['name'] != item['after'] for row in rows)):
            raise ValueError(f'The preparation route {name} continues an earlier route or a file, not both')
        pulses, replay = pad_inputs(item, title_root)
        battery = title_file(item['battery'], title_root, 'backup RAM') if 'battery' in item else None
        rows.append({'name': name, 'frames': frames, 'pulses': pulses, 'replay': replay, 'after': item.get('after'), 'battery': battery})
    for folder in map(Path, sessions):
        name = 'session-' + digest(folder / 'input.csv')[:12]
        polls = read_pads(folder / 'input.csv')
        if any(row['name'] == name for row in rows):
            continue
        if not polls:
            raise ValueError(f'The session has no pad polls: {folder}')
        battery = folder / 'boot.battery'
        rows.append({'name': name, 'frames': polls[-1][0] + SESSION_TAIL, 'pulses': [], 'replay': folder / 'input.csv', 'after': None,
                     'battery': battery if battery.exists() else None})
    return rows


MISSES = 'saturn-native-misses-1'
ENTERED = ('start', 'call', 'jump', 'interrupt')  # Arrivals that name an entry. The others tell only of lost frames.


def read_misses(path):
    """The arrivals at code without native code that a build recorded."""
    text = json.loads(Path(path).read_text(encoding='utf-8'))
    if text.get('format') != MISSES:
        raise ValueError(f'Expected recorded native misses in {path}')
    rows = []
    for row in text['rows']:
        code = bytes.fromhex(row['code'])
        if row['entry'] not in (*ENTERED, 'resume', 'return', 'loop') or len(code) not in (0, 16):
            raise ValueError(f'Invalid native miss in {path}: {row!r}')
        rows.append({'target': int(row['target'], 16) & ~0x20000000, 'entry': row['entry'], 'compiled': row['compiled'], 'code': code})
    return rows


def miss_entries(rows, image, base, live):
    """The entries of this program that recorded arrivals show to be missing, and the arrivals used.

    The words at the target tell which program was there. A return or a loop needs an entry only where
    the module had the code: elsewhere its own function is what is missing."""
    found, used = set(), set()
    for number, row in enumerate(rows):
        at = row['target'] - base
        if row['target'] & 1 or not 0 <= at < len(image) or not row['code']:
            continue
        if row['entry'] not in ENTERED and not (row['entry'] in ('return', 'loop') and row['compiled']):
            continue
        held = image[at:at + len(row['code'])]
        if all(held[i:i + 2] == row['code'][i:i + 2] or (row['target'] + i in live and
               int.from_bytes(row['code'][i:i + 2], 'big') in live[row['target'] + i][1]) for i in range(0, len(held), 2)):
            found.add(row['target'])
            used.add(number)
    return found, used


def check_replay(replay, record):
    """The run must have read the whole replay. Report how far its fields drifted."""
    wanted, read = read_pads(replay), read_pads(record)
    if len(read) < len(wanted):
        raise ValueError(f'The preparation read {len(read)} of {len(wanted)} replayed pad polls; '
                         'its route is incomplete, so allow it more frames or record it again')
    for poll, ((_, pads), (_, seen)) in enumerate(zip(wanted, read)):
        if pads != seen:
            raise ValueError(f'The preparation left its pad replay at poll {poll}')
    drift = [seen - field for (field, _), (seen, _) in zip(wanted, read)]
    return {'polls': len(wanted), 'polls_after_replay': len(read) - len(wanted), 'least_field_drift': min(drift),
            'most_field_drift': max(drift), 'last_field_drift': drift[-1]}


def code_windows(preparation):
    """The declared spans whose programs the run records, in the order it numbers them."""
    windows, symbols = [], [item['symbol'] for item in preparation['function_modules']]
    if len(set(symbols)) != len(symbols):
        raise ValueError('Native module symbols must be unique')
    for item in preparation['function_modules']:
        if item['source'] != 'window':
            continue
        symbol, base, size = item['symbol'], item['base'], item['size']
        start = 0x06000000 if base >= 0x06000000 else 0x00200000
        if not SYMBOL.fullmatch(symbol) or (base | size) & 1 or size <= 0 or not start <= base <= start + 0x100000 - size:
            raise ValueError(f'Invalid code window: {symbol}')
        unknown = set(item) - {'symbol', 'source', 'base', 'size', 'programs', 'follow_static', 'reason', 'live_words',
                               'disc_programs', 'discover'}
        if unknown:
            raise ValueError(f'A code window takes its entries from its own execution: {symbol} {sorted(unknown)}')
        if 'programs' in item and (not isinstance(item['programs'], int) or item['programs'] < 1):
            raise ValueError(f'Expected the number of programs in {symbol}')
        if any(re.fullmatch(re.escape(symbol) + r'_v[0-9]+', other) for other in symbols):
            raise ValueError(f'Reserved native module symbol in {symbol}')
        for program in item.get('disc_programs', []):
            if not SYMBOL.fullmatch(program.get('symbol', '')) or program['symbol'] in symbols or \
                    re.fullmatch(re.escape(symbol) + r'_v[0-9]+', program['symbol']):
                raise ValueError(f'A program of {symbol} needs a symbol of its own: {program!r}')
            symbols.append(program['symbol'])
            unknown = set(program) - {'symbol', 'file', 'packing', 'base', 'roots', 'live_words'}
            if unknown or not re.fullmatch(r'[A-Z0-9_]+(\.[A-Z0-9_]+)?', program.get('file', '')) or \
                    program.get('packing', 'none') not in PACKINGS or not base <= program['base'] < base + size or program['base'] & 1:
                raise ValueError(f"Expected a program file of the disc and its address in {symbol}: {program['symbol']}")
        windows.append(item)
    if len(windows) > MAX_WINDOWS:
        raise ValueError(f'Declare at most {MAX_WINDOWS} code windows')
    return windows


def static_spans(preparation, sizes):
    """The work-RAM spans of the other modules, recorded like windows to see what is written to their code.

    sizes gives the bytes of the inputs that exist before the run, by source."""
    spans = []
    for item in preparation['function_modules']:
        if item['source'] in ('window', 'bios'):
            continue
        size = item['size'] if 'size' in item else sizes.get(item['source'])
        if size:
            spans.append({'symbol': item['symbol'], 'base': item['base'], 'size': size})
    return spans


def number(value):
    """An integer, or a string of hexadecimal digits."""
    if isinstance(value, int) and not isinstance(value, bool) and value >= 0:
        return value
    if isinstance(value, str) and re.fullmatch(r'(0x)?[0-9a-fA-F]{1,8}', value):
        return int(value, 16)
    raise ValueError(f'Expected an address or a value, not {value!r}')


def live_words(module):
    """The code words a module's program rewrites while it runs, as (address, bytes, values) rows."""
    rows, symbol, bytes_seen = [], module['symbol'], set()
    for item in module.get('live_words', []):
        if set(item) != {'addresses', 'bytes', 'values', 'reason'} or not str(item['reason']).strip():
            raise ValueError(f'A live code word of {symbol} needs its addresses, bytes, values and reason')
        size, values = item['bytes'], sorted(number(value) for value in item['values'])
        if size not in (1, 2) or not values or len(set(values)) != len(values) or values[-1] >= 1 << 8 * size:
            raise ValueError(f'Declare one or two bytes and their distinct values for the live code words of {symbol}')
        for address in map(number, item['addresses']):
            taken = {address, address + size - 1}
            if address % size or taken & bytes_seen:
                raise ValueError(f'Misaligned or repeated live code word in {symbol}: {address:08x}')
            bytes_seen |= taken
            rows.append((address, size, values))
    return rows


def live_rows(module, image, required=True):
    """Each live word's changing bits and every word it may be: {address: (mask, words)}.

    A declaration that does not fit the image is an error, or, for one of a window's programs,
    means another program."""
    base, parts, rows = module['base'], {}, {}
    for address, size, values in live_words(module):
        held = image[address - base:address - base + size] if address >= base else b''
        if len(held) == size and int.from_bytes(held, 'big') in values:
            parts.setdefault(address & ~1, []).append((address, size, values))
        elif required:
            raise ValueError(f"{module['symbol']} holds {held.hex() or 'nothing'} at the live code word {address:08x}")
    for pc, found in parts.items():
        if found[0][1] == 2:
            rows[pc] = (0xffff, found[0][2])
            continue
        halves, mask = [[byte] for byte in image[pc - base:pc - base + 2]], 0
        for address, _, values in found:
            halves[address & 1] = values
            mask |= 0xff00 >> 8 * (address & 1)
        rows[pc] = (mask, sorted(high << 8 | low for high in halves[0] for low in halves[1]))
    return rows


def write_live_rows(rows, path):
    path.write_text(''.join(f'{pc:08x} {mask:04x} ' + ' '.join(f'{word:04x}' for word in words) + '\n'
                            for pc, (mask, words) in sorted(rows.items())), encoding='ascii')


class CodeWrites:
    """What the run wrote over one module's executed code, against what is declared."""
    def __init__(self, symbol):
        self.symbol, self.values, self.stores, self.notes, self.changed = symbol, {}, [], [], set()

    def add(self, evidence, image, base, static):
        def held(pc):
            return int.from_bytes(image[pc - base:pc - base + 2], 'big')
        words = {int(pc, 16): int(word, 16) for pc, word in evidence['ram_words']}
        written = {int(row['address'], 16): {int(value, 16) for value in row['values']} for row in evidence['written']}
        # Also a value that nobody executed: storing it takes the module away.
        for row in evidence['writes']:
            if row['before'] != row['after']:
                written.setdefault(int(row['address'], 16), set()).update((int(row['before'], 16), int(row['after'], 16)))
        if static:
            # The words that differ from the file belong to another program, unless they are few.
            different = {pc for pc, word in words.items() if pc not in written and word != held(pc)}
            patched = len(different) + len(written)
            if patched > PATCHED_WORDS or 16 * patched > len(words):
                self.notes.append(f'{self.symbol}: another program ran in its span in fields '
                                  f"{evidence['image']['first_field']}-{evidence['image']['last_field']}; {len(different)} of its "
                                  f'{len(words)} words differ')
                return False
            written.update({pc: {words[pc]} for pc in different})
        if evidence['written_truncated']:
            raise ValueError(f'{self.symbol} changes its code in more ways than the run could record')
        for pc, values in written.items():
            self.values.setdefault(pc, {held(pc)}).update(values)
        self.stores += evidence['writes']
        if evidence['writes_lost']:
            self.notes.append(f"{self.symbol}: {evidence['writes_lost']} further stores over its code were not kept")
        for first, last in evidence['image']['changed_ranges_end_exclusive']:
            self.changed.update(range(int(first, 16), int(last, 16), 2))
        return True

    def writers(self, pc):
        found = sorted({(row['pc'] or '', row['writer']) for row in self.stores if int(row['address'], 16) == pc})
        return ', '.join(f'{writer} {at}'.strip() for at, writer in found) or 'unknown writer'

    def undeclared(self, rows):
        """Written words with a value the module could not execute, each with a declaration to consider."""
        groups = {}
        for pc, values in sorted(self.values.items()):
            if values <= set(rows.get(pc, (0, ()))[1]):
                continue
            values = values | set(rows.get(pc, (0, ()))[1])
            if len({value & 0xff for value in values}) == 1:
                key = pc, 1, tuple(sorted(value >> 8 for value in values)) # Another operation on the same operands.
            else:
                key = pc, 2, tuple(sorted(values))
            groups.setdefault((key[1:], self.writers(pc)), []).append(key[0])
        return [({'addresses': [f'{pc:08x}' for pc in addresses], 'bytes': size,
                  'values': [f'{value:0{2 * size}x}' for value in values], 'reason': ''}, writers)
                for ((size, values), writers), addresses in groups.items()]

    def latent(self, rows):
        """Undeclared executed words that some instruction stored to without changing them."""
        found = {}
        for row in self.stores:
            pc = int(row['address'], 16)
            if row['before'] == row['after'] and row['pc'] and pc not in rows and pc not in self.values:
                found.setdefault((row['pc'], row['writer']), set()).add(pc)
        return [f"{self.symbol}: {writer} {pc} stores what is there to " + ' '.join(f'{at:08x}' for at in sorted(words))
                for (pc, writer), words in sorted(found.items())]


def static_writes(symbol, stores, image, base):
    """Constant stores to code as declarations to consider, like CodeWrites.undeclared."""
    rows = []
    for pc, writers in stores.items():
        values = sorted({held(image, base, pc), *(value for value in writers.values() if value is not None)})
        rows.append((symbol, {'addresses': [f'{pc:08x}'], 'bytes': 2, 'values': [f'{value:04x}' for value in values], 'reason': ''},
                     'never seen, code at ' + ', '.join(f'{at:08x}' + ('' if value is not None else ' with an unknown value')
                                                        for at, value in sorted(writers.items()))))
    return rows


def observed_entries(maps, image, base, live):
    """What recorded runs executed of this program, where they entered it, and where jumps inside it went.

    An entry is the target of a call, an interrupt, or a jump or return from elsewhere."""
    words, targets = set(), []
    for evidence in maps:
        words |= {int(pc, 16) for pc, word in evidence['ram_words'] if held(image, base, int(pc, 16)) is not None and int(word, 16) in
                  (live.get(int(pc, 16)) or (held(image, base, int(pc, 16)),))}
        targets += evidence['targets']
    returns = {(int(row['pc'], 16) & ~0x20000000) + 4 for row in targets if row['kind'] in ('call', 'indirect_call')}
    entries, labels = set(), set()
    for row in targets:
        source, target = int(row['pc'], 16) & ~0x20000000, int(row['target'], 16) & ~0x20000000
        outside = not base <= source < base + len(image)
        if target in words and (row['kind'] in ('call', 'indirect_call', 'interrupt') or row['kind'] == 'indirect_jump' and outside or
                                row['kind'] == 'return' and outside and target not in returns and int(row.get('word', '0'), 16) == 0x000b):
            entries.add(target)
        elif target in words and row['kind'] == 'indirect_jump':
            labels.add(target)
    return words, entries, labels


def check_code_writes(problems):
    """Undeclared written code fails the build: such a module would leave native code at every write."""
    if not problems:
        return
    lines = ['The title rewrites code that is not declared live. Add to the module in title.json, with the reason '
             'and any further value its writers can store:']
    for symbol, item, writers in problems:
        lines.append(f'  {symbol} ({writers}): {json.dumps(item)}')
    raise ValueError('\n'.join(lines))


def window_arguments(windows, folder):
    return [value for item in windows for value in
            ('--code-window', f"{item['base']:#x}:{item['size']:#x}:{(folder / item['symbol']).as_posix()}_v")]


def collect_programs(windows, folder):
    """List each window's recorded programs."""
    result = {}
    for item in windows:
        rows = []
        while (image := folder / f"{item['symbol']}_v{len(rows)}.bin").exists():
            evidence = image.with_suffix('.json')
            header = json.loads(evidence.read_text(encoding='utf-8'))['image']
            if int(header['base'], 16) != item['base'] or header['size'] != item['size'] or image.stat().st_size != item['size']:
                raise ValueError(f'Recorded program differs from its window: {image}')
            rows.append({'symbol': image.stem, 'image': digest(image), 'evidence': digest(evidence),
                         **{key: header[key] for key in ('first_field', 'last_field', 'samples', 'executed_words')},
                         'patched': header['patched']})
        result[item['symbol']] = rows
    return result


def joined(first, second):
    """Whether two recordings of one window are the same program, and its image with the code that both ran.

    Every word that either ran must be in the other's image, except the words that one of them changes."""
    images, words, changing = [], [], set()
    for image, evidence in (first, second):
        images.append(image)
        words.append({int(pc, 16): int(word, 16) for pc, word in evidence['ram_words']})
        changing |= {int(row['address'], 16) for row in evidence['written']}
    base = int(first[1]['image']['base'], 16)
    for ran, other in ((words[0], images[1]), (words[1], images[0])):
        if any(int.from_bytes(other[pc - base:pc - base + 2], 'big') != word for pc, word in ran.items() if pc not in changing):
            return None
    image = bytearray(images[0])
    for pc, word in words[1].items():
        if pc not in words[0]:
            image[pc - base:pc - base + 2] = word.to_bytes(2, 'big')
    return bytes(image)


class Program:
    """One program to compile, with everything recorded of it.

    maps are the recordings that ran it. A disc program can have none: then nothing but its file is known."""
    def __init__(self, module, image, maps=(), file=None):
        self.module, self.image, self.maps, self.file = module, image, list(maps), file

    @property
    def symbol(self):
        return self.module['symbol']

    def add(self, evidence, folder):
        self.maps.append(folder / f'{self.symbol}-{len(self.maps)}.json')
        self.maps[-1].write_text(json.dumps(evidence), encoding='utf-8')

    def evidence(self):
        return [json.loads(path.read_text(encoding='utf-8')) for path in self.maps]


def merge_programs(recordings):
    return {**recordings[0], **{key: [row for evidence in recordings for row in evidence[key]] for key in ('ram_words', 'written')}}


def held(image, base, pc):
    """The word at pc, or None outside the image."""
    return int.from_bytes(image[pc - base:pc - base + 2], 'big') if base <= pc < base + len(image) else None


def restrict(evidence, words):
    """The part of a recording that these executed words belong to."""
    inside = {f'{pc:08x}' for pc in words}
    return {**evidence, 'ram_words': [row for row in evidence['ram_words'] if row[0] in inside],
            'targets': [row for row in evidence['targets'] if row['pc'] in inside or row['target'] in inside],
            'executed_ranges_end_exclusive': {bank: [] for bank in evidence['executed_ranges_end_exclusive']},
            **{key: [row for row in evidence[key] if row['address'] in inside] for key in ('written', 'writes')}}


def assign_programs(evidence, known):
    """Which of the known programs ran in one recording: {number: its executed words}, and the words of none.

    known lists (image, base). One recording can hold several that lie side by side, and the tail of one
    under the next, so take the clearest first and look for the others in what it leaves."""
    left = {int(pc, 16): int(word, 16) for pc, word in evidence['ram_words']}
    written, found = {int(row['address'], 16) for row in evidence['written']}, {}
    while left:
        best = None
        for number, (image, base) in enumerate(known):
            inside = {pc for pc in left if held(image, base, pc) is not None}
            other = {pc for pc in inside if left[pc] != held(image, base, pc) and pc not in written}
            if number not in found and inside and len(other) <= PATCHED_WORDS and 16 * len(other) <= len(inside) and (
                    best is None or len(inside) > len(best[1])):
                best = number, inside
        if best is None:
            break
        found[best[0]] = best[1]
        left = {pc: word for pc, word in left.items() if pc not in best[1]}
    return found, set(left)


def gather_programs(windows, recorded, files, folder):
    """The programs of each window: those of its disc files, then every other one that some route ran.

    recorded lists (folder, programs) for each route. files holds the unpacked disc programs by symbol.
    folder takes the recordings, divided by program."""
    result = {}
    for item in windows:
        inherited = {key: item[key] for key in ('follow_static', 'reason', 'discover') if key in item}
        known = []
        for program in item.get('disc_programs', []):
            image = files[program['symbol']]
            if program['base'] + len(image) > item['base'] + item['size']:
                raise ValueError(f"{program['file']} is larger than {item['symbol']}")
            words = program.get('live_words', [])
            known.append(Program({**inherited, **({'live_words': words} if words else {}), 'symbol': program['symbol'], 'source': 'disc',
                                  'base': program['base'], 'roots': program.get('roots', [])}, image, file=program['file']))
        if item.get('live_words'):
            inherited['live_words'] = item['live_words']
        others = []
        for route, programs in recorded:
            for row in programs[item['symbol']]:
                path = route / (row['symbol'] + '.json')
                image, evidence = path.with_suffix('.bin').read_bytes(), json.loads(path.read_text(encoding='utf-8'))
                found, left = assign_programs(evidence, [(program.image, program.module['base']) for program in known])
                for number, words in sorted(found.items()):
                    part = restrict(evidence, words)
                    # The file is the program: what the recording saw change around it came before or after.
                    part['image'] = {**evidence['image'], 'unsettled_ranges_end_exclusive': [], 'changed_ranges_end_exclusive': []}
                    known[number].add(part, folder)
                if not left:
                    continue
                if found:
                    evidence = restrict(evidence, left)
                match = None
                for match in others:
                    merged = joined((match.image, merge_programs(match.evidence())), (image, evidence))
                    if merged is not None:
                        match.image = merged
                        break
                else:
                    match = Program({**inherited, 'symbol': f"{item['symbol']}_v{len(others)}", 'source': 'window', 'base': item['base']}, image)
                    others.append(match)
                match.add(evidence, folder)
        result[item['symbol']] = known + others
    return result


def check_programs(windows, programs):
    """A window that does not hold what it declares fails, naming every such window."""
    problems = []
    for item in windows:
        captured = [program for program in programs[item['symbol']] if not program.file]
        if not programs[item['symbol']]:
            problems.append(f"{item['symbol']} ran no code; remove the window or extend the route")
        elif item.get('programs', len(captured)) != len(captured):
            problems.append(f"{item['symbol']} ran {len(captured)} programs instead of {item['programs']}")
    if problems:
        raise ValueError('The preparation did not follow the declared route: ' + '; '.join(problems))


def uncovered_code(evidence, spans):
    """Executed ranges, joined over gaps below 256 bytes, outside every (base, end) native span."""
    result = []
    for ranges in evidence['executed_ranges_end_exclusive'].values():
        for first, last in sorted((int(first, 16), int(last, 16)) for first, last in ranges):
            for base, end in sorted(spans):
                if first < end and base < last:
                    if first < base:
                        result.append([first, base])
                    first = end
            if first < last:
                result.append([first, last])
    joined = []
    for first, last in sorted(result):
        if joined and first - joined[-1][1] < 256:
            joined[-1][1] = last
        else:
            joined.append([first, last])
    return joined


def programs_complete(windows, folder, manifest, modules_folder=None):
    """Whether every program a finished run listed is still what it recorded."""
    try:
        recorded = json.loads(manifest.read_text(encoding='utf-8'))
        saved, modules = recorded['programs'], recorded['modules'] if modules_folder else {}
        return set(saved) == {item['symbol'] for item in windows} and all(
            digest(place / (row['symbol'] + '.bin')) == row['image'] and
            digest(place / (row['symbol'] + '.json')) == row['evidence']
            for place, group in ((folder, saved), (modules_folder, modules)) for rows in group.values() for row in rows)
    except (OSError, ValueError, KeyError, TypeError):
        return False


def merge_executions(maps):
    """What several runs executed, as one record."""
    result = {'schema': 2, 'executed_ranges_end_exclusive': {}, 'variants_truncated': False, 'targets_truncated': False}
    words, targets, ranges = set(), {}, {}
    for evidence in maps:
        if evidence.get('schema') != 2 or evidence.get('variants_truncated') or evidence.get('targets_truncated'):
            raise ValueError('Incomplete code preparation; native catalogs cannot be produced')
        words |= {tuple(row) for row in evidence['ram_words']}
        targets.update({(row['pc'], row['target'], row['kind'], row.get('word', '')): row for row in evidence.get('targets', [])})
        for bank, spans in evidence['executed_ranges_end_exclusive'].items():
            ranges.setdefault(bank, []).extend((int(first, 16), int(last, 16)) for first, last in spans)
    for bank, spans in ranges.items():
        whole = []
        for first, last in sorted(spans):
            if whole and first <= whole[-1][1]:
                whole[-1][1] = max(whole[-1][1], last)
            else:
                whole.append([first, last])
        result['executed_ranges_end_exclusive'][bank] = [[f'{first:08x}', f'{last:08x}'] for first, last in whole]
    return {**result, 'ram_words': [list(row) for row in sorted(words)], 'targets': [targets[key] for key in sorted(targets)]}


def expand_transfers(preparation, programs):
    """The loader declarations, with a window's symbol replaced by each program that ran the source."""
    executed = {program.symbol: {int(pc, 16) for evidence in program.evidence() for pc, _ in evidence['ram_words']}
                for group in programs.values() for program in group}
    transfers = {}
    for kind in ('handoffs', 'restarts', 'reloads'):
        transfers[kind] = []
        for item in preparation.get(kind, []):
            if item['module'] not in programs:
                transfers[kind].append(item)
                continue
            source = item['addresses'][0] & ~0x20000000
            matches = [program.symbol for program in programs[item['module']] if source in executed[program.symbol]]
            if not matches:
                raise ValueError(f"No program of {item['module']} ran the {kind[:-1]} at {source:#010x}")
            transfers[kind] += [{**item, 'module': symbol} for symbol in matches]
    return transfers
