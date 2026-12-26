"""Unpack the programs a title loads from its disc."""


def unpack_prs(data):
    """Sega's PRS: an LZ77 stream whose control bits are read from the low end of each control byte."""
    out, at, control, bits = bytearray(), 0, 0, 0

    def byte():
        nonlocal at
        if at == len(data):
            raise ValueError('Truncated PRS data')
        at += 1
        return data[at - 1]

    def bit():
        nonlocal control, bits
        if not bits:
            control, bits = byte(), 8
        bits -= 1
        value, control = control & 1, control >> 1
        return value

    while True:
        if bit():
            out.append(byte())
            continue
        if bit():
            word = byte() | byte() << 8
            if not word:
                return bytes(out)
            size, distance = word & 7, 0x2000 - (word >> 3)
            size = size + 2 if size else byte() + 1
        else:
            size = bit() << 1
            size = (size | bit()) + 2
            distance = 0x100 - byte()
        if distance > len(out):
            raise ValueError('Invalid PRS data')
        for _ in range(size):
            out.append(out[-distance])


PACKINGS = {'none': bytes, 'prs': unpack_prs}
