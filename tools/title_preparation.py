"""Read a title's preparation workload, and check and name what its run recorded."""
import hashlib
import json
from pathlib import Path
import re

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


def pad_inputs(preparation, title_root):
    """The pulses, or the replay file, that drive the run."""
    # Controller pulses use the runner's field:duration:hex-mask syntax.
    pulses = preparation.get('pad', [])
    if not isinstance(pulses, list) or any(not isinstance(p, str) or not re.fullmatch(
            r'[0-9]+:[0-9]+:[0-9a-fA-F]+', p) for p in pulses):
        raise ValueError('Expected a list of pad pulses in field:duration:hex-mask form')
    name = preparation.get('pad_replay')
    if name is None:
        return pulses, None
    relative = Path(name) if isinstance(name, str) else None
    if not name or relative is None or relative.is_absolute() or '..' in relative.parts or ':' in name or '\\' in name:
        raise ValueError('The pad replay must be a file in the title source directory')
    if pulses:
        raise ValueError('Choose a pad replay or pad pulses to drive the preparation')
    replay = Path(title_root) / relative
    if not read_pads(replay):
        raise ValueError(f'The pad replay has no polls: {replay}')
    return pulses, replay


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
        unknown = set(item) - {'symbol', 'source', 'base', 'size', 'programs', 'follow_static', 'reason', 'live_words'}
        if unknown:
            raise ValueError(f'A code window takes its entries from its own execution: {symbol} {sorted(unknown)}')
        if 'programs' in item and (not isinstance(item['programs'], int) or item['programs'] < 1):
            raise ValueError(f'Expected the number of programs in {symbol}')
        if any(re.fullmatch(re.escape(symbol) + r'_v[0-9]+', other) for other in symbols):
            raise ValueError(f'Reserved native module symbol in {symbol}')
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


def check_programs(windows, programs):
    """A window that does not hold what it declares fails, naming every such window."""
    problems = []
    for item in windows:
        count = len(programs[item['symbol']])
        if not count:
            problems.append(f"{item['symbol']} ran no code; remove the window or extend the route")
        elif item.get('programs', count) != count:
            problems.append(f"{item['symbol']} ran {count} programs instead of {item['programs']}")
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


def expand_modules(preparation, programs, folder):
    """One native module for each static declaration and each recorded program.

    Returns (module, image, evidence) with None for the shared inputs, and the loader
    declarations with a window's symbol replaced by each program that ran the source."""
    modules, executed = [], {}
    for item in preparation['function_modules']:
        if item['source'] != 'window':
            modules.append((item, None, None))
            continue
        for row in programs[item['symbol']]:
            evidence = folder / (row['symbol'] + '.json')
            words = json.loads(evidence.read_text(encoding='utf-8'))['ram_words']
            executed[row['symbol']] = {int(pc, 16) for pc, _ in words}
            module = {key: item[key] for key in ('follow_static', 'reason', 'live_words') if key in item}
            modules.append(({'symbol': row['symbol'], 'source': 'window', 'base': item['base'], **module},
                            folder / (row['symbol'] + '.bin'), evidence))
    transfers = {}
    for kind in ('handoffs', 'restarts', 'reloads'):
        transfers[kind] = []
        for item in preparation.get(kind, []):
            if item['module'] not in programs:
                transfers[kind].append(item)
                continue
            source = item['addresses'][0] & ~0x20000000
            matches = [row['symbol'] for row in programs[item['module']] if source in executed[row['symbol']]]
            if not matches:
                raise ValueError(f"No program of {item['module']} ran the {kind[:-1]} at {source:#010x}")
            transfers[kind] += [{**item, 'module': symbol} for symbol in matches]
    return modules, transfers
