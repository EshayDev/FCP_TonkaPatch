"""Add A3 localization sections to stock Primal Oasis tables at import time."""

import re
import struct
import zlib


def _literal_block(data):
    # LZO1X accepts a single literal run followed by the end marker. This
    # keeps small additions independent of the installer's compression DLL.
    if len(data) <= 238:
        prefix = bytes([17 + len(data)])
    else:
        zeros, remainder = divmod(len(data) - 19, 255)
        prefix = bytes(1 + zeros) + bytes([remainder + 1])
    return prefix + data + b"\x11\0\0"


def _section(node):
    if (node.tag != "section" or node.get("addnode") != "1"
            or set(node.attrib) != {"name", "addnode"} or not len(node)):
        raise ValueError("expected a new Oasis section")
    key = zlib.crc32(node.attrib["name"].encode())
    rows = []
    strings = {}
    for item in node:
        if (item.tag != "string" or len(item)
                or set(item.attrib) != {"id", "enum", "extra", "value"}):
            raise ValueError("unsupported Oasis string edit")
        ident = int(item.attrib["id"])
        if not 0 <= ident <= 0xffffffff:
            raise ValueError("invalid Oasis string ID")
        enum = zlib.crc32(item.attrib["enum"].encode())
        rows.append((ident, key, enum, zlib.crc32(item.attrib["extra"].encode())))
        strings[enum] = struct.pack("<I", ident) + item.attrib["value"].encode("utf-16le") + b"\0\0"
    ids = {row[0] for row in rows}
    if len(ids) != len(rows) or len(strings) != len(rows):
        raise ValueError("duplicate Oasis string ID or enum")

    # Metadata is ordered by ID, but block lookups use sorted enum hashes
    # and byte offsets relative to the first ID/text pair.
    table = bytearray(struct.pack("<II", key, len(rows)))
    for row in sorted(rows):
        table.extend(struct.pack("<4I", *row))
    block = bytearray(struct.pack("<I", len(rows)))
    values = bytearray()
    for enum in sorted(strings):
        block.extend(struct.pack("<I", enum))
    for enum in sorted(strings):
        block.extend(struct.pack("<I", len(values)))
        values.extend(strings[enum])
    block.extend(values)
    if len(block) > 16384:
        raise ValueError("Oasis addition requires multiple blocks")
    compressed = _literal_block(block)
    table.extend(struct.pack("<4I", 1, max(strings), len(compressed), len(block)))
    return key, ids, table + compressed


def _insert(data, key, ids, section):
    version, signature, count = struct.unpack_from("<3I", data)
    if (version, signature) != (1, 0x56DE5672):
        raise ValueError("unsupported Primal Oasis header")
    pos = 12
    insertion = None
    for _ in range(count):
        current, rows = struct.unpack_from("<II", data, pos)
        if current == key:
            raise ValueError("Oasis section already exists")
        if current > key and insertion is None:
            insertion = pos
        pos += 8
        for _ in range(rows):
            if struct.unpack_from("<I", data, pos)[0] in ids:
                raise ValueError("Oasis string ID already exists")
            pos += 16
        blocks, = struct.unpack_from("<I", data, pos)
        pos += 4
        for _ in range(blocks):
            size, = struct.unpack_from("<I", data, pos + 4)
            pos += 12 + size
    tail_count, = struct.unpack_from("<I", data, pos)
    if pos + 4 + tail_count * 4 != len(data):
        raise ValueError("invalid Primal Oasis trailer")
    if insertion is None:
        insertion = pos
    return data[:8] + struct.pack("<I", count + 1) + data[12:insertion] + section + data[insertion:]


def convert(root, stage, read_asset):
    """Convert normalized replacement XML and return the number of loose tables."""
    groups = root.findall("replaces")
    if len(groups) != 1 or groups[0].attrib or not len(groups[0]):
        raise ValueError("expected Oasis replacements")
    for node in groups[0].iter():
        if (node.text or "").strip() or (node.tail or "").strip():
            raise ValueError("unexpected text in Oasis replacements")
    written = 0
    for edit in groups[0]:
        if (edit.tag != "replace" or set(edit.attrib) != {"requiredfile"}
                or len(edit) != 1):
            raise ValueError("unsupported Oasis replacement")
        section = _section(edit[0])
        for target in edit.attrib["requiredfile"].split(","):
            path = target.strip().lower().replace("\\", "/")
            if not re.fullmatch(r"languages/[a-z]+/oasisstrings\.oasis\.bin", path):
                raise ValueError(f"invalid Oasis path: {path}")
            try:
                result = _insert(read_asset(path), *section)
            except struct.error as error:
                raise ValueError(f"truncated Oasis table: {path}") from error
            output = stage / path
            output.parent.mkdir(parents=True, exist_ok=True)
            with output.open("xb") as stream:
                stream.write(result)
            written += 1
    return written
