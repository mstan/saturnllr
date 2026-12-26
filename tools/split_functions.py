"""Divide a generated function module into translation units that a compiler can take in turn."""
import re

BODY = re.compile(r'^static (?=Sh2FunctionResult fn_[0-9a-f]{8}\(Sh2FunctionContext \*context\)\n\{)', re.M)


def write(path, text):
    """Leave an unchanged file alone, so that nothing is compiled again for it."""
    if not path.exists() or path.read_text(encoding='utf-8') != text:
        path.write_text(text, encoding='utf-8')


def split(source, symbol, limit):
    """The files to compile instead of source, each holding about limit characters of functions.

    The functions keep their order and text, but are no longer static: they call each other across files."""
    text = source.read_text(encoding='utf-8')
    header, parts = source.with_name(symbol + '_parts.h'), []
    if len(text) > limit:
        starts = [match.start() for match in BODY.finditer(text)]
        tables = min(at for at in (text.find(f'static const uint16_t {symbol}_live_'), text.find(f'static const Sh2Function {symbol}_index[]')) if at >= 0)
        entries = text.index(f'const Sh2FunctionEntry {symbol}[] = {{')
        lookup = f'#define {symbol}_lookup(context, pc)'
        if not starts or not tables < text.index(lookup) < starts[0] < starts[-1] < entries or \
                int(re.search(rf'const size_t {symbol}_count = (\d+);', text).group(1)) != len(starts):
            raise ValueError(f'Expected a generated function module in {source}')
        shared = text[:tables].replace('\nstatic Sh2FunctionResult fn_', '\nSh2FunctionResult fn_')
        line = text[text.index(lookup):].split('\n', 1)[0]
        write(header, f'{shared}\nextern const Sh2FunctionCode {symbol}_image;\n{line}\n')
        groups = [[text[tables:starts[0]].replace(line, ''), text[entries:]]]
        size = limit
        for first, last in zip(starts, [*starts[1:], entries]):
            if size >= limit:
                groups.append([])
                size = 0
            groups[-1].append(text[first + len('static '):last])
            size += last - first
        for number, group in enumerate(groups):
            parts.append(source.with_name(f'{symbol}_part{number:02}.c'))
            write(parts[-1], f'#include "{header.name}"\n\n' + ''.join(group))
    for path in source.parent.glob(symbol + '_part*'):
        if re.fullmatch(re.escape(symbol) + r'_part([0-9]+[.]c|s[.]h)', path.name) and path not in parts and not (parts and path == header):
            path.unlink()
    return parts or [source]
