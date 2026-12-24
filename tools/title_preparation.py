"""Read a title's preparation workload, and check and name what its run recorded."""
import hashlib
import json
from pathlib import Path
import re

PADS = 'poll,field,ports,pad1_connected,pad1_buttons,pad2_connected,pad2_buttons'
SYMBOL = re.compile(r'[_a-zA-Z][_a-zA-Z0-9]*')
MAX_WINDOWS = 32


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
        unknown = set(item) - {'symbol', 'source', 'base', 'size', 'programs', 'follow_static', 'reason'}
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


def programs_complete(windows, folder, manifest):
    """Whether every program a finished run listed is still what it recorded."""
    try:
        saved = json.loads(manifest.read_text(encoding='utf-8'))['programs']
        return set(saved) == {item['symbol'] for item in windows} and all(
            digest(folder / (row['symbol'] + '.bin')) == row['image'] and
            digest(folder / (row['symbol'] + '.json')) == row['evidence']
            for rows in saved.values() for row in rows)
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
            module = {key: item[key] for key in ('follow_static', 'reason') if key in item}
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
