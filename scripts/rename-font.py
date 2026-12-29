#!/usr/bin/env python3
"""Write a copy of a TrueType font that has another name.

usage: rename-font.py in.ttf out.ttf family [style]

Programs look for the fonts of Windows by name, or open their files.  The
licence of the Liberation fonts (the SIL Open Font License) asks for modified
versions to have another name, that of the icons (the Apache License) for a note
of the change; the unique name of the copy says what it is made from.
"""
import struct
import sys

COPYRIGHT, FAMILY, STYLE, UNIQUE, FULL, VERSION, POSTSCRIPT = range(7)
LICENSE, LICENSE_URL = 13, 14


def checksum(data):
    data += b'\0' * (-len(data) % 4)
    return sum(struct.unpack('>%dI' % (len(data) // 4), data)) & 0xffffffff


def read_tables(font):
    count, = struct.unpack_from('>H', font, 4)
    tables = {}
    for i in range(count):
        tag, _, offset, length = struct.unpack_from('>4sIII', font, 12 + i * 16)
        tables[tag] = font[offset:offset + length]
    return tables


def read_names(table):
    """The English names for Windows."""
    count, strings = struct.unpack_from('>HH', table, 2)
    names = {}
    for i in range(count):
        platform, encoding, language, name, length, offset = \
            struct.unpack_from('>6H', table, 6 + i * 12)
        if (platform, encoding, language) == (3, 1, 0x409):
            names[name] = table[strings + offset:strings + offset + length].decode('utf-16-be')
    return names


def write_names(names):
    records, strings = b'', b''
    for platform, encoding, language, codec in (1, 0, 0, 'mac-roman'), (3, 1, 0x409, 'utf-16-be'):
        for name, text in sorted(names.items()):
            text = text.encode(codec, 'replace')
            records += struct.pack('>6H', platform, encoding, language, name, len(text), len(strings))
            strings += text
    return struct.pack('>3H', 0, len(names) * 2, 6 + len(records)) + records + strings


def write_font(version, tables):
    count = len(tables)
    power = count.bit_length() - 1
    header = version + struct.pack('>4H', count, 16 << power, power, (count - (1 << power)) * 16)
    offset = len(header) + count * 16
    directory, data = b'', b''
    for tag, table in sorted(tables.items()):
        directory += struct.pack('>4s3I', tag, checksum(table), offset + len(data), len(table))
        data += table + b'\0' * (-len(table) % 4)
    return header + directory + data


def main():
    source, target, family = sys.argv[1:4]
    style = sys.argv[4] if len(sys.argv) > 4 else 'Regular'
    with open(source, 'rb') as f:
        font = f.read()
    tables = read_tables(font)
    tables.pop(b'DSIG', None)

    old = read_names(tables[b'name'])
    names = {i: old[i] for i in (COPYRIGHT, VERSION, LICENSE, LICENSE_URL) if i in old}
    full = family if style == 'Regular' else family + ' ' + style
    names[FAMILY] = family
    names[STYLE] = style
    names[FULL] = full
    names[UNIQUE] = full + ' made from ' + old[FULL]
    names[POSTSCRIPT] = (family.replace(' ', '') if style == 'Regular' else
                         family.replace(' ', '') + '-' + style.replace(' ', ''))
    tables[b'name'] = write_names(names)

    # the checksum of the file is part of the header
    head = tables[b'head']
    tables[b'head'] = head[:8] + bytes(4) + head[12:]
    total = (0xb1b0afba - checksum(write_font(font[:4], tables))) & 0xffffffff
    # the directory has the checksum of the header without that field
    out = bytearray(write_font(font[:4], tables))
    for i in range(len(tables)):
        tag, _, offset, _ = struct.unpack_from('>4sIII', out, 12 + i * 16)
        if tag == b'head':
            struct.pack_into('>I', out, offset + 8, total)
    with open(target, 'wb') as f:
        f.write(out)


main()
