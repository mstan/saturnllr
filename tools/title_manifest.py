"""Read title data and generate the engine app's private build header."""
import argparse
import json
from pathlib import Path

def load(path):
    data = json.loads(Path(path).read_text(encoding='utf-8'))
    if data.get('schema') != 'saturn-title-1':
        raise ValueError('Unsupported Saturn title declaration')
    if data.get('kind', 'disc') not in ('disc', 'firmware'):
        raise ValueError('Unsupported Saturn title kind')
    if data.get('kind', 'disc') == 'disc' and 'disc' not in data:
        raise ValueError('A disc title must declare its supported edition')
    for key in ('id', 'executable', 'cover', 'sources'):
        values = data[key] if isinstance(data[key], list) else [data[key]]
        for value in values:
            p = Path(value)
            if not value or p.is_absolute() or '..' in p.parts or ':' in value or '\\' in value:
                raise ValueError('Title paths must stay in the title source directory')
    return data

def on_by_default(widescreen):
    return widescreen.get('default', True) if isinstance(widescreen, dict) else bool(widescreen)

def write_header(data, output):
    disc = data.get('disc', {})
    # One mode character per track. Preserve the original single-data-track default.
    count = disc.get('track_count', 0)
    layout = disc.get('track_layout', '1' + 'A' * (count - 1) if count else '')
    if len(layout) != count or (count and layout[0] != '1') or set(layout) - set('12A'):
        raise ValueError('Expected one track mode per track (1, 2, A), starting with Mode 1')
    values = [data['id'], data['name'], data.get('profile_namespace', data['id']), data['region'], disc.get('product',''), disc.get('revision',''),
              disc.get('region',''), disc.get('first_read_name',''), data['bios_sha256'],
              'assets/img/' + Path(data['cover']).name, data.get('bios_name','Sega Saturn'), layout]
    text = 'static const SaturnTitleData saturn_title = {\n    '
    text += ',\n    '.join(json.dumps(value, ensure_ascii=True) for value in values)
    text += ',\n    ' + ', '.join(str(int(disc.get(key,0))) for key in
                                 ('first_read_address', 'first_read_bytes', 'track_count'))
    text += ', ' + str(int(data['players'])) + ', ' + ('true' if on_by_default(data.get('widescreen')) else 'false')
    text += ', ' + ('true' if data.get('kind') == 'firmware' else 'false') + '\n};\n'
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.read_text(encoding='utf-8') != text:
        output.write_text(text, encoding='utf-8')

if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('manifest', type=Path)
    p.add_argument('output', type=Path)
    args = p.parse_args()
    write_header(load(args.manifest), args.output)
