#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Make small installation media for the tests.

    mkimage.py wim out.wim directory [xpress] [parts=N] [NAME=VALUE...]
    mkimage.py udf out.iso directory [scattered]
    mkimage.py sample out.esd|out.wim
    mkimage.py dll out.dll [x64|x86|arm64|arm64x] [program] [wine] [NAME=VALUE...]
    mkimage.py font out.ttf name...

A directory becomes the only image of the .wim; the values, such as ARCH=9 or
EDITIONID=Professional, go to its description.  "images=Home,Pro" makes several
images with the same files.  "sample" writes an archive that was made with
wimlib from text and a small program: LZMS in a solid resource or LZX.

The values of a DLL are lists with commas: exports=a,b=other.c,#5,stub:d has two
functions, a forward to other.dll, a function without a name and a stub as in Wine;
imports=a.dll:f+#3,b.dll and delayed=... are what it needs; text=... makes files
different.  A font has only a name, or several of them for a collection.
"""
import base64
import hashlib
import os
import struct
import sys

SECTOR = 2048


def tree(directory):
    """name -> bytes, or a dictionary for a directory"""
    out = {}
    for entry in sorted(os.scandir(directory), key=lambda e: e.name):
        if entry.is_symlink():
            out[entry.name] = os.readlink(entry.path)
        elif entry.is_dir():
            out[entry.name] = tree(entry.path)
        else:
            with open(entry.path, "rb") as f:
                out[entry.name] = f.read()
    return out


# ---- WIM ----

def xpress_chunk(data):
    """LZ77 with a table that has the same length for all codes, so it's simple but not small"""
    # 512 codes of 9 bits: the table is 256 bytes 0x99
    codes, bits, extra = [], [], []
    at = 0
    last = {}
    while at < len(data):
        key = data[at:at + 4]
        old = last.get(key, -1) if len(key) == 4 else -1
        last[key] = at
        if old >= 0:
            length = 4
            while at + length < len(data) and data[old + length] == data[at + length] and length < 70000:
                length += 1
            offset = at - old
            high = offset.bit_length() - 1
            codes.append((256 + high * 16 + min(length - 3, 15), offset - (1 << high), high, length - 3))
            at += length
        else:
            codes.append((data[at], 0, 0, 0))
            at += 1
    # units of 16 bits, with the bytes of long lengths between them where the decoder is by then
    out = bytearray(b"\x99" * 256)
    slots = [len(out), len(out) + 2]
    out += b"\0" * 4
    value = count = 0
    used = 0

    def put(number, width):
        nonlocal value, count, used
        value = value << width | number
        count += width
        used += width
        while count >= 16:
            struct.pack_into("<H", out, slots.pop(0), value >> (count - 16) & 0xffff)
            count -= 16
            value &= (1 << count) - 1
        # the decoder has always 16 bits ahead
        while used + 16 > (len_units[0]) * 16:
            slots.append(len(out))
            out.extend(b"\0\0")
            len_units[0] += 1

    len_units = [2]
    for symbol, low, width, length in codes:
        put(symbol, 9)
        if symbol >= 256 and length >= 15:
            if length - 15 < 255:
                out.append(length - 15)
            elif length < 65536:
                out.extend(struct.pack("<BH", 255, length))
            else:
                out.extend(struct.pack("<BHI", 255, 0, length))
        if width:
            put(low, width)
    if count:
        struct.pack_into("<H", out, slots.pop(0), value << (16 - count) & 0xffff)
    return bytes(out)


def pack(data, xpress):
    if not xpress or not data:
        return data, 0
    chunks = [data[i:i + 32768] for i in range(0, len(data), 32768)]
    packed = []
    for chunk in chunks:
        small = xpress_chunk(chunk)
        packed.append(small if len(small) < len(chunk) else chunk)
    table, at = b"", 0
    for chunk in packed[:-1]:
        at += len(chunk)
        table += struct.pack("<I", at)
    return table + b"".join(packed), 4


def make_wim(files, xpress=False, parts=1, images=("Windows",), values=None):
    values = dict(values or {})
    streams = {}

    def entry(name, content, children):
        attributes, digest, tag = 0x20, bytes(20), 0
        if isinstance(content, dict):
            attributes = 0x10
        elif isinstance(content, str):
            attributes, tag = 0x400, 0xa000000c
            content = content.encode("utf-16le")
        if not isinstance(content, dict) and content:
            digest = hashlib.sha1(content).digest()
            streams[digest] = content
        text = name.encode("utf-16le")
        data = struct.pack("<QIiQQQQQQ20sIQHHH", 0, attributes, -1, children, 0, 0, 0, 0, 0, digest, tag, 0,
                           0, 0, len(text)) + text + b"\0\0"
        data = struct.pack("<Q", len(data)) + data[8:]
        return data + b"\0" * (-len(data) % 8)

    def directory(content, at):
        """the entries of a directory at this place, followed by its subdirectories"""
        size = sum(len(entry(n, c, 0)) for n, c in content.items()) + 8
        after, out, below = at + size, b"", b""
        for name, child in content.items():
            place = 0
            if isinstance(child, dict):
                place = after + len(below)
                below += directory(child, place)
            out += entry(name, child, place)
        return out + b"\0" * 8 + below

    names = struct.pack("<II", 8, 0)
    first = len(names) + len(entry("", {}, 0)) + 8
    names += entry("", {}, first) + b"\0" * 8 + directory(files, first)

    xml = "<WIM><TOTALBYTES>1</TOTALBYTES>"
    extra = values.pop("XML", "")
    for i, image in enumerate(images):
        v = {"ARCH": "9", "EDITIONID": image, "INSTALLATIONTYPE": "Client", "BUILD": "19045",
             "DEFAULT": "en-US", "NAME": "Windows " + image, **values}
        xml += ("<IMAGE INDEX=\"%d\"><WINDOWS><ARCH>%s</ARCH><EDITIONID>%s</EDITIONID>"
                "<INSTALLATIONTYPE>%s</INSTALLATIONTYPE><LANGUAGES><LANGUAGE>x</LANGUAGE><DEFAULT>%s</DEFAULT>"
                "</LANGUAGES><VERSION><MAJOR>10</MAJOR><BUILD>%s</BUILD></VERSION></WINDOWS><NAME>%s</NAME></IMAGE>"
                % (i + 1, v["ARCH"], v["EDITIONID"], v["INSTALLATIONTYPE"], v["DEFAULT"], v["BUILD"], v["NAME"]))
    xml = (extra + xml + "</WIM>").encode("utf-16")

    out = []
    todo = list(streams.items())
    for part in range(1, parts + 1):
        data, table = bytearray(208), b""
        mine = [(d, c, 0) for d, c in todo[(part - 1) * len(todo) // parts:part * len(todo) // parts]]
        if part == 1:
            mine += [(hashlib.sha1(names).digest(), names, 2)] * len(images)
        for digest, content, flags in mine:
            packed, compressed = pack(content, xpress)
            table += struct.pack("<QQQHI20s", len(packed) | (flags | compressed) << 56, len(data), len(content),
                                 part, 1, digest)
            data += packed
        table_at = len(data)
        data += table
        xml_at = len(data)
        data += xml
        struct.pack_into("<8sIIII16sHHIQQQQQQ", data, 0, b"MSWIM\0\0\0", 208, 0x10d00,
                         (0x20002 if xpress else 0) | (8 if parts > 1 else 0), 32768 if xpress else 0,
                         b"test of the tool", part, parts, len(images),
                         len(table), table_at, len(table), len(xml) | 2 << 56, xml_at, len(xml))
        out.append(bytes(data))
    return out


# ---- UDF ----

def tag(number, body, block):
    if number < 256:
        body += bytes(496 - len(body))
    crc = 0
    for byte in body:
        crc ^= byte << 8
        for _ in range(8):
            crc = (crc << 1 ^ (0x1021 if crc & 0x8000 else 0)) & 0xffff
    head = struct.pack("<HHBBHHHI", number, 2, 0, 0, 0, crc, len(body), block)
    head = head[:4] + bytes([sum(head) & 0xff]) + head[5:]
    return head + body


def make_udf(files, scattered=False):
    """Files are in one piece, or in pieces of one sector in reverse order with gaps between them."""
    start = 260
    blocks = {}
    free = [2]

    def allocate(count):
        at = free[0]
        free[0] += count
        return at

    def store(data):
        """[(block, length)]"""
        if not scattered:
            at = allocate(-(-len(data) // SECTOR))
            blocks[at] = data
            return [(at, len(data))]
        pieces = [data[i:i + SECTOR] for i in range(0, len(data), SECTOR)]
        at = allocate(2 * len(pieces))
        out = []
        for i, piece in enumerate(pieces):
            block = at + 2 * (len(pieces) - 1 - i)
            if piece.strip(b"\0"):
                blocks[block] = piece
                out.append((block, len(piece)))
            else:
                out.append((0, len(piece) | 1 << 31))	# not recorded: zeros
        return out

    def descriptor(kind, data):
        block = allocate(1)
        flags, more = 0, b""
        if len(data) < 500 and scattered:
            flags, addresses = 3, data
        elif scattered:
            flags = 1
            addresses = b"".join(struct.pack("<IIHHI", n, b, 0, 0, 0) for b, n in store(data))
            # what doesn't fit is in another descriptor
            if len(addresses) > 320:
                pieces = [addresses[i:i + 320] for i in range(0, len(addresses), 320)]
                chain = b""
                for piece in reversed(pieces[1:]):
                    piece += chain
                    where = allocate(1)
                    blocks[where] = tag(258, struct.pack("<II", 0, len(piece)) + piece, where)
                    chain = struct.pack("<IIHHI", SECTOR | 3 << 30, where, 0, 0, 0)
                addresses = pieces[0] + chain
        else:
            addresses = b"".join(struct.pack("<II", n, b) for b, n in store(data))
        body = struct.pack("<IHHHBB6sH", 0, 4, 0, 1, 0, kind, bytes(6), flags)
        body += bytes(56 - 16 - len(body)) + struct.pack("<Q", len(data))
        body += struct.pack("<Q", 0 if flags == 3 else -(-len(data) // SECTOR))
        body += bytes(168 - 16 - len(body)) + struct.pack("<II", 0, len(addresses)) + addresses
        blocks[block] = tag(261, body, block)
        return block

    def name_entry(name, flags, block):
        if name.isascii():
            text = b"\x08" + name.encode() if name else b""
        else:
            text = b"\x10" + name.encode("utf-16be")
        body = struct.pack("<HBBIIH6sH", 1, flags, len(text), SECTOR, block, 0, bytes(6), 0) + text
        data = tag(257, body, 0)
        return data + bytes(-len(data) % 4)

    def directory(content):
        data = name_entry("", 10, 1)
        data += name_entry("deleted", 4, descriptor(5, b"it is still there"))
        for name, child in content.items():
            block = directory(child) if isinstance(child, dict) else descriptor(5, child)
            data += name_entry(name, 2 if isinstance(child, dict) else 0, block)
        return descriptor(4, data)

    root = directory(files)
    blocks[0] = tag(256, bytes(384) + struct.pack("<IIHHI", SECTOR, root, 0, 0, 0), 0)
    size = start + free[0]
    image = bytearray(size * SECTOR)

    def put(sector, data):
        image[sector * SECTOR:sector * SECTOR + len(data)] = data

    for i, name in enumerate((b"BEA01", b"NSR02", b"TEA01")):
        put(16 + i, b"\0" + name + b"\1")
    volume = bytes(212 - 16) + struct.pack("<I32sIIHHIII", SECTOR, b"\0*OSTA UDF Compliant", SECTOR, 0, 0, 0, 0,
                                           6, 1)
    volume += bytes(440 - 16 - len(volume)) + struct.pack("<BBHH", 1, 6, 1, 0)
    partition = struct.pack("<IHH", 0, 1, 0) + bytes(184 - 24) + struct.pack("<III", 1, start, free[0])
    for at in (32, 48):
        put(at, tag(1, b"", at))
        put(at + 1, tag(5, partition, at + 1))
        put(at + 2, tag(6, volume, at + 2))
        put(at + 3, tag(8, b"", at + 3))
    put(256, tag(2, struct.pack("<IIII", 16 * SECTOR, 32, 16 * SECTOR, 48), 256))
    for block, data in blocks.items():
        put(start + block, data)
    return bytes(image)


# ---- DLLs and fonts ----

def make_dll(options):
    """One section with all: lists, names and functions that return 1"""
    values = dict(o.split("=", 1) for o in options if "=" in o)
    machine = {"x86": 0x14c, "arm64": 0xaa64}.get(next((o for o in options if o in ("x86", "arm64")), ""), 0x8664)
    wide = machine != 0x14c
    base, start = 0x10000000, 0x1000
    body = bytearray()

    def add(data, align=8):
        body.extend(bytes(-len(body) % align))
        body.extend(data)
        return start + len(body) - len(data)

    def text(value):
        return add(value.encode() + b"\0", 2)

    name = text(values.get("name", "test.dll"))
    text(values.get("text", ""))
    function = add(bytes.fromhex("b801000000c3" if wide else "b801000000c20c00"), 16)
    plain = add(bytes.fromhex("31c0c3"), 16)

    def stub(symbol):
        symbol = text(symbol)
        at = add(bytes(32), 16)
        if wide:
            code = bytes.fromhex("4883ec28488d0d") + struct.pack("<i", name - at - 11)
            code += bytes.fromhex("488d15") + struct.pack("<i", symbol - at - 18) + b"\xe8" + struct.pack("<i", plain - at - 23)
        else:
            code = bytes.fromhex("83ec0cc7442404") + struct.pack("<I", base + symbol)
            code += bytes.fromhex("c70424") + struct.pack("<I", base + name) + b"\xe8" + struct.pack("<i", plain - at - 23)
        body[at - start:at - start + len(code)] = code
        return at

    # exports: ordinals from 1 on, those without a name where they belong
    exports, names = {}, {}
    entries = [e for e in values.get("exports", "").split(",") if e]
    count = max([len(entries)] + [int(e[1:]) for e in entries if e[0] == "#"])
    free = 1
    for e in entries:
        if e[0] == "#":
            exports[int(e[1:])] = plain
            continue
        while "#%d" % free in entries:
            free += 1
        symbol, _, target = e.partition("=")
        symbol = symbol.replace("stub:", "")
        exports[free] = ("forward", target) if target else stub(symbol) if e.startswith("stub:") else plain
        names[symbol] = free
        free += 1
    count = max([0] + list(exports))
    directory = (0, 0)
    if exports:
        order = sorted(names, key=lambda n: n.encode())
        pointers = [text(n) for n in order]
        ordinals = add(b"".join(struct.pack("<H", names[n] - 1) for n in order))
        pointers = add(struct.pack("<%dI" % len(order), *pointers), 4)
        table = add(bytes(4 * count), 4)
        where = add(struct.pack("<IIHHIIIIIII", 0, 0, 0, 0, name, 1, count, len(order), table, pointers, ordinals), 4)
        for number, target in exports.items():
            if isinstance(target, tuple):
                target = text(target[1])
            body[table - start + 4 * number - 4:table - start + 4 * number] = struct.pack("<I", target)
        directory = (where, start + len(body) - where)

    def functions(symbols):
        out = []
        for f in symbols:
            if f[0] == "#":
                out.append((1 << (63 if wide else 31)) | int(f[1:]))
            else:
                out.append(add(struct.pack("<H", 0) + f.encode() + b"\0", 2))
        return struct.pack("<%d%s" % (len(out) + 1, "Q" if wide else "I"), *out, 0)

    lists = {}
    for kind in "imports", "delayed":
        entries = []
        for e in [e for e in values.get(kind, "").split(",") if e]:
            dll, _, symbols = e.partition(":")
            data = functions([f for f in symbols.split("+") if f])
            lookup, used, dll = add(data), add(data), text(dll)
            entries.append(struct.pack("<5I", lookup, 0, 0, dll, used) if kind == "imports" else
                           struct.pack("<8I", 1, dll, plain, used, lookup, 0, 0, 0))
        size = 20 if kind == "imports" else 32
        lists[kind] = (add(b"".join(entries) + bytes(size), 4), size * (len(entries) + 1)) if entries else (0, 0)
    config = (0, 0)
    if "arm64x" in options:
        config = (add(struct.pack("<I", 0x140) + bytes(196) + struct.pack("<Q", base + start) + bytes(0x70)), 0x140)

    raw = len(body) + -len(body) % 512
    directories = [(0, 0)] * 16
    directories[0], directories[1], directories[10], directories[13] = directory, lists["imports"], config, lists["delayed"]
    optional = struct.pack("<HBBIIIII", 0x20b if wide else 0x10b, 14, 0, raw, 0, 0,
                           0 if "program" in options else function, start)
    optional += struct.pack("<Q", base) if wide else struct.pack("<II", start, base)
    optional += struct.pack("<IIHHHHHHIIIIHH", 0x1000, 512, 6, 0, 0, 0, 6, 0, 0,
                            start + len(body) + -len(body) % 0x1000, 512, 0, 2, 0x100)
    optional += struct.pack("<4Q" if wide else "<4I", 0x100000, 0x1000, 0x100000, 0x1000)
    optional += struct.pack("<II", 0, 16) + b"".join(struct.pack("<II", *d) for d in directories)
    mark = b"Wine builtin DLL" if "wine" in options else bytes(16)
    out = b"MZ" + bytes(58) + struct.pack("<I", 128) + mark + bytes(48)
    out += b"PE\0\0" + struct.pack("<HHIIIHH", machine, 1, 0, 0, 0, len(optional),
                                   (2 if "program" in options else 0x2002) | (0x20 if wide else 0x100))
    out += optional + struct.pack("<8sIIIIIIHHI", b".all", len(body), start, raw, 512, 0, 0, 0, 0, 0xe0000060)
    return out + bytes(512 - len(out)) + body + bytes(raw - len(body))


def make_font(names):
    def face(name, at):
        name = name.encode("utf-16-be")
        table = struct.pack(">HHH6H", 0, 1, 18, 3, 1, 0x409, 4, len(name), 0) + name
        return struct.pack(">4s4H4s3I", b"\0\1\0\0", 1, 16, 0, 0, b"name", 0, at + 28, len(table)) + table
    if len(names) == 1:
        return face(names[0], 0)
    out, places = b"", []
    for name in names:
        places.append(12 + 4 * len(names) + len(out))
        out += face(name, places[-1])
    return struct.pack(">4sII%dI" % len(names), b"ttcf", 0x10000, len(names), *places) + out


def main():
    kind, output = sys.argv[1:3]
    if kind == "sample":
        name = "sample" + os.path.splitext(output)[1] + ".b64"
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), name)) as f:
            data = base64.b64decode(f.read())
        with open(output, "wb") as f:
            f.write(data)
        return
    if kind in ("dll", "font"):
        with open(output, "wb") as f:
            f.write(make_dll(sys.argv[3:]) if kind == "dll" else make_font(sys.argv[3:]))
        return
    files = tree(sys.argv[3])
    options = sys.argv[4:]
    if kind == "udf":
        with open(output, "wb") as f:
            f.write(make_udf(files, "scattered" in options))
        return
    values = dict(o.split("=", 1) for o in options if "=" in o)
    parts = int(values.pop("parts", 1))
    images = values.pop("images", "Professional").split(",")
    for i, data in enumerate(make_wim(files, "xpress" in options, parts, images, values)):
        name = output if not i else "%s%d%s" % (*os.path.splitext(output)[:1], i + 1, os.path.splitext(output)[1])
        with open(name, "wb") as f:
            f.write(data)


if __name__ == "__main__":
    main()
