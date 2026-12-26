"""Turn title.json's widescreen object into the engine's scene table and one site table per native program.

"widescreen": {
  "scenes": [{"name", "wide": true, "layers": ["nbg0", "rbg0", {"layer", "side": "map" | "mirror" | "edge"}], "sprites"?: "edge",
              "line_windows"?: "exact", "hud"?: {"layer", "parts": [{"side": "left" | "right", "box": [left, top, right, bottom]}]},
              "when": [{"address", "bytes", "mask"?, "values"}]}],
  "anchors": [{"side": "left" | "middle" | "right", "keys": []}],
  "sites": [{"symbol", "kind", "side"?, "addresses": [], "words": [], "slope"?, "shift"?, "limit"?, "key"?, "list"?,
             "reach"?, "extra"?, "call"?, "holds"?, "about"?}]
}
Addresses and values are hexadecimal text.

Scenes. A layer's map goes on beside the picture. For art that ends with the picture, mirror reflects it there and edge
repeats its last column. "sprites": "edge" does the same for upright sprites at least half as wide as the picture, and all
else that VDP1 draws ends at its sides. "line_windows": "exact" says that the sites make the game fill its line windows out
to the margins. "hud" names parts of one background layer that move out with a side of the picture, in dots of the original
picture; right and bottom are the first dots past the part.

Sites. words holds the instruction expected at each address; code that differs when it first runs keeps the original width.
shift is how far a screen dot is shifted left in that register, and limit is the register a comparison has its limit in.
extra makes a slope grow by so many percent more than the picture does. A signed site keeps the sign of a position's high
word. A reach site has how far off the game wakes what comes near: it grows with the picture, and "extra" percent more, up
to "most" of {"most", "extra"?}. A room site counts free entries itself, or gives the next entry's address in a list that
must stay below {"end", "entry"}: an address and the bytes of one entry. A call site hands the value to the C function "call"
of the title's sources, a SaturnTitleCall, and goes on with what that returns. "holds" is the number of a register whose
value the function gets too."""
import argparse
import re
from pathlib import Path

LAYERS = {name: 1 << bit for bit, name in enumerate(('nbg0', 'nbg1', 'nbg2', 'nbg3', 'rbg0'))}
BESIDE = {'map': 0, 'mirror': 8, 'edge': 16}  # SATURN_WIDE_MIRROR and SATURN_WIDE_EDGE.
LINE_WINDOWS = 1 << 24
SIDES = {'left': -1, 'middle': 0, 'right': 1}
MAX_SITES = 255
COMPARES = (0x3003, 0x3007)
# MOV and ADD immediate, loads by PC, by GBR, with a displacement and plain, MOV, ADD, SUB, NEG, EXTS, SHLR16 and STS: what
# wide_bindings.h can change.
VALUES = ((0xff00, 0xc400), (0xff00, 0xc500), (0xff00, 0xc600), (0xf000, 0x5000), (0xf00f, 0x6000), (0xf00f, 0x6001),
          (0xf00f, 0x6002), (0xf000, 0xe000), (0xf000, 0x7000), (0xf000, 0xd000), (0xf000, 0x9000), (0xf00f, 0x6003), (0xf00f, 0x300c),
          (0xf00f, 0x3008), (0xf00f, 0x600b), (0xf00f, 0x600e), (0xf00f, 0x600f), (0xf0ff, 0x4029), (0xf0ff, 0x000a),
          (0xf0ff, 0x001a))


def number(text):
    if not isinstance(text, str):
        raise ValueError('Widescreen addresses and values are hexadecimal text')
    return int(text, 16)


def only(item, allowed, what):
    unknown = set(item) - set(allowed)
    if unknown:
        raise ValueError('Unknown ' + what + ' field: ' + ', '.join(sorted(unknown)))


def condition(item):
    only(item, ('address', 'bytes', 'mask', 'values'), 'scene condition')
    size = item['bytes']
    if size not in (1, 2, 4):
        raise ValueError('A scene condition reads 1, 2 or 4 bytes')
    full = (1 << 8 * size) - 1
    mask, values = number(item.get('mask', '%x' % full)), [number(v) for v in item['values']]
    if not 1 <= len(values) <= 32 or any(v & ~mask or v > full for v in values):
        raise ValueError('A scene condition needs 1 to 32 values inside its mask')
    return '{0x%xu, 0x%xu, {%s}, %d, %d}' % (number(item['address']), mask, ', '.join('0x%xu' % v for v in values),
                                            size, len(values))


def hud(item):
    only(item, ('layer', 'parts'), 'scene hud')
    regions = []
    for part in item['parts']:
        only(part, ('side', 'box'), 'hud part')
        left, top, right, bottom = part['box']
        if not (0 <= left < right <= 704 and 0 <= top < bottom <= 240) or part['side'] == 'middle':
            raise ValueError('A hud part is a box inside the picture that moves left or right')
        regions.append('{%d, %d, %d, %d, %d}' % (left, top, right, bottom, SIDES[part['side']]))
    if not 1 <= len(regions) <= 8:
        raise ValueError('A scene hud has 1 to 8 parts')
    return '{%d, %d, {%s}}' % (list(LAYERS).index(item['layer']), len(regions), ', '.join(regions))


def title_calls(wide):
    calls = sorted({group['call'] for group in wide.get('sites', []) if group['kind'] == 'call'})
    if not all(re.fullmatch(r'[A-Za-z_]\w*', name) for name in calls):
        raise ValueError('"call" names a C function')
    return calls


def title_table(wide, programs):
    sites = [row for _, row in sorted((a, row) for rows in programs.values() for a, row in rows.items())]
    if len(sites) > MAX_SITES:
        raise ValueError('A title has at most %d widescreen sites' % MAX_SITES)
    scenes = []
    for scene in wide.get('scenes', []):
        only(scene, ('name', 'wide', 'layers', 'sprites', 'line_windows', 'hud', 'when'), 'scene')
        layers = 0
        for layer in scene.get('layers', LAYERS):
            item = layer if isinstance(layer, dict) else {'layer': layer}
            only(item, ('layer', 'side'), 'scene layer')
            layers |= LAYERS[item['layer']] | LAYERS[item['layer']] << BESIDE[item.get('side', 'map')]
        if scene.get('sprites', 'edge') != 'edge':
            raise ValueError('"sprites" can only be "edge"')
        if 'line_windows' in scene:
            if scene['line_windows'] != 'exact':
                raise ValueError('"line_windows" can only be "exact"')
            layers |= LINE_WINDOWS
        when = [condition(c) for c in scene.get('when', [])]
        if len(when) > 4:
            raise ValueError('A scene has at most 4 conditions')
        if '"' in scene['name'] or '\\' in scene['name']:
            raise ValueError('Plain scene names only')
        scenes.append('    {"%s", %s, %s, 0x%x, %d, {%s}, %s}' % (scene['name'], 'true' if scene.get('wide', True) else 'false',
                                                             'true' if 'sprites' in scene else 'false', layers, len(when), ', '.join(when) or '{0}',
                                                                 hud(scene['hud']) if 'hud' in scene else '{0}'))
    calls = title_calls(wide)
    if not scenes:
        raise ValueError('Name at least one widescreen scene')
    anchors, seen = [], set()
    for group in wide.get('anchors', []):
        only(group, ('side', 'keys'), 'anchor')
        for key in map(number, group['keys']):
            if key in seen:
                raise ValueError('Two sides for the object %08x' % key)
            seen.add(key)
            anchors.append('    {0x%xu, %d}' % (key, SIDES[group['side']]))
    return ('#include "saturnllr/machine.h"\n#include "saturnllr/wide_sites.h"\n#include <stddef.h>\n'
            'static const SaturnWideScene saturn_wide_scenes[] = {\n%s\n};\n'
            'static const SaturnWideAnchor saturn_wide_anchors[] = {\n%s\n};\n'
            'static const SaturnWideSite saturn_wide_title_sites[] = {\n%s\n};\n'
            '%sstatic SaturnTitleCall *const saturn_wide_calls[] = {%s};\n'
            'static const SaturnWideTitle saturn_wide_title = {saturn_wide_scenes, %d, saturn_wide_anchors, %d,\n'
            '                                                  saturn_wide_title_sites, %d, saturn_wide_calls, %d};\n'
            % (',\n'.join(scenes), ',\n'.join(anchors) or '    {0, 0}', ',\n'.join(sites) or '    {0}',
               ''.join('SaturnTitleCall %s;\n' % name for name in calls), ', '.join(calls) or 'NULL',
               len(scenes), len(anchors), len(sites), len(calls)))


def live_words(data):
    """The instruction words each program declares as patched by the game itself."""
    live = {}
    for module in data.get('prepare', {}).get('function_modules', []):
        for group in module.get('live_words', []):
            live.setdefault(module['symbol'], set()).update(number(a) & ~1 for a in group['addresses'])
    return live


def site_rows(wide, live):
    programs = {}
    for group in wide.get('sites', []):
        only(group, ('symbol', 'kind', 'side', 'addresses', 'words', 'slope', 'shift', 'key', 'limit', 'list',
                     'reach', 'extra', 'call', 'holds', 'about'), 'site')
        kind, side = group['kind'], SIDES[group.get('side', 'middle')]
        units, key_register, key_offset = 1 << group.get('shift', 0), 0, 0
        if len(group['addresses']) != len(group['words']):
            raise ValueError('Give one expected word for each widescreen site')
        if kind in ('limit', 'position'):
            if not side:
                raise ValueError('A %s site needs a left or right side' % kind)
        elif kind in ('slope', 'radius'):
            units = round(float(group['slope']) * 65536)
            if units <= 0:
                raise ValueError('A slope is the half width over the depth')
            key_offset = group.get('extra', 0)
            if not 0 <= key_offset < 256 or (key_offset and kind != 'slope'):
                raise ValueError('A slope can grow by 0 to 255 percent extra')
        elif kind == 'signed':
            units = 0
        elif kind == 'reach':
            only(group['reach'], ('most', 'extra'), 'reach')
            units, key_offset = group['reach']['most'], group['reach'].get('extra', 0)
            if not (0 < units < 1 << 31 and 0 <= key_offset < 256):
                raise ValueError('A reach grows up to a positive distance, by 0 to 255 percent extra')
        elif kind == 'call':
            units = title_calls(wide).index(group['call'])
            key_register = group.get('holds', 0)
            if not 0 <= key_register < 16:
                raise ValueError('A call site can also hand over R0 to R15')
        elif kind == 'room':
            units = 0
            if 'list' in group:
                only(group['list'], ('end', 'entry'), 'list')
                units, key_offset = number(group['list']['end']) & 0x1fffffff, group['list']['entry']
                if not 0 < key_offset < 256:
                    raise ValueError('A list entry has 1 to 255 bytes')
        elif kind == 'anchor':
            only(group['key'], ('register', 'offset'), 'anchor key')
            key_register, key_offset = group['key']['register'], group['key']['offset']
            if not (0 <= key_register < 16 and 0 <= key_offset < 256):
                raise ValueError('An anchor key is a long word up to 255 bytes into the object at R0..R15')
        else:
            raise ValueError('Unknown widescreen site kind: ' + kind)
        for address, word in zip(map(number, group['addresses']), map(number, group['words'])):
            c_kind = 'SATURN_WIDE_' + kind.upper()
            if kind == 'limit':
                if word & 0xf0ff == 0x4011:
                    c_kind += '_RM'
                elif word & 0xf00f in COMPARES and group.get('limit') in (word >> 4 & 15, word >> 8 & 15):
                    c_kind += '_RM' if group['limit'] == (word >> 4 & 15) else '_RN'
                else:
                    raise ValueError('%08x: a limit is CMP/PZ, or CMP/GE or CMP/GT with the limit register' % address)
            elif not any(word & mask == code for mask, code in VALUES):
                raise ValueError('%08x: no widescreen value can come from the instruction %04x' % (address, word))
            rows = programs.setdefault(group['symbol'], {})
            if address & 1 or address in rows:
                raise ValueError('Bad or repeated widescreen site %08x' % address)
            rows[address] = '    {0x%xu, 0x%04x, %s, %d, %d, %d, %d, %d, 0}' % (
                address, word, c_kind, side, units, key_register, key_offset, address in live.get(group['symbol'], ()))
    return programs


def site_header(rows):
    if len(rows) > MAX_SITES:
        raise ValueError('A program has at most %d widescreen sites' % MAX_SITES)
    addresses = sorted(rows)
    # A table, because this is expanded once for nearly every instruction. The compiler reads it while compiling.
    lookup = ', '.join('[0x%x] = %d' % ((a - addresses[0]) // 2, i + 1) for i, a in enumerate(addresses))
    keys = ', '.join('[0x%x] = %s' % ((a - addresses[0]) // 2, rows[a].split(', ')[5]) for a in addresses)
    return ('/* Generated from title.json by tools/title_widescreen.py. */\n#include "saturnllr/wide_sites.h"\n'
            'static SaturnWideSite saturn_wide_sites[] = {\n    {0},\n%s\n};\nstatic const uint8_t saturn_wide_site[] = {%s};\n'
            'static const uint8_t saturn_wide_key[] = {%s};\n'
            '#define SATURN_WIDE_SITE(pc) \\\n    ((uint32_t)((pc) - 0x%xu) / 2 < sizeof(saturn_wide_site) ? '
            'saturn_wide_site[(uint32_t)((pc) - 0x%xu) / 2] : 0)\n'
            '#define SATURN_WIDE_KEY(pc) \\\n    ((uint32_t)((pc) - 0x%xu) / 2 < sizeof(saturn_wide_key) ? '
            'saturn_wide_key[(uint32_t)((pc) - 0x%xu) / 2] : 0)\n#include "saturnllr/wide_bindings.h"\n'
            % (',\n'.join(rows[a] for a in addresses), lookup, keys, *[addresses[0]] * 4))


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_text(encoding='utf-8') != text:
        path.write_text(text, encoding='utf-8')


def generate(data, output):
    """Write the headers and return the symbols of the programs that have sites."""
    wide = data.get('widescreen')
    if not isinstance(wide, dict):
        return []
    only(wide, ('scenes', 'anchors', 'sites', 'default'), 'widescreen')
    programs = site_rows(wide, live_words(data))
    write(output / 'saturn_wide_title.h', title_table(wide, programs))
    for symbol, rows in programs.items():
        write(output / ('saturn_wide_%s.h' % symbol), site_header(rows))
    return sorted(programs)


if __name__ == '__main__':
    from title_manifest import load
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('manifest', type=Path)
    p.add_argument('output', type=Path)
    args = p.parse_args()
    print(';'.join(generate(load(args.manifest), args.output)), end='')
