"""Read original Primal assets for offline pack conversion."""

import struct
from functools import cache
from pathlib import Path
from typing import Callable


def _path_hash(path):
    value = 0
    for byte in path.replace("/", "\\").encode("utf-8").lower():
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0xD800000000000000 if value & 1 else 0)
    return value >> 32, value & 0xFFFFFFFF


def _unpack(data, size):
    # Same variant as merge.cpp: prefixed tokens, extended distances and
    # an implicit literal tail anchored to the end of the stored block.
    pos = 0
    out = bytearray()

    def byte():
        nonlocal pos
        if pos >= len(data):
            raise ValueError("truncated Primal block")
        pos += 1
        return data[pos - 1]

    def length(n):
        if n == 15:
            while True:
                extra = byte()
                n += extra
                if extra != 255:
                    break
        return n

    while byte() & 0x80:
        if pos >= 5:
            raise ValueError("invalid Primal block prefix")
    while len(data) - pos < size - len(out):
        token = byte()
        count = length(token >> 4)
        if count > min(len(data) - pos, size - len(out)):
            raise ValueError("invalid Primal literal length")
        out.extend(data[pos:pos + count])
        pos += count
        if len(data) - pos == size - len(out):
            break
        distance = byte() | (byte() << 8)
        if distance >= 0xE000:
            distance += byte() << 13
        count = 4 + length(token & 15)
        if not 0 < distance <= len(out) or count > size - len(out):
            raise ValueError("invalid Primal match")
        # An overlapping match repeats its own initial bytes.
        start = len(out) - distance
        chunk = out[start:start + count]
        if count > distance:
            chunk = (chunk * ((count + distance - 1) // distance))[:count]
        out.extend(chunk)
    # The last match may overlap the start of the raw tail. Skip the
    # already produced bytes instead of treating them as another token.
    out.extend(data[len(data) - (size - len(out)):])
    return bytes(out)


def _index(fat):
    data = fat.read_bytes()
    if len(data) < 32:
        raise ValueError(f"truncated index: {fat}")
    magic, version, flags, grouped, groups, count = struct.unpack_from("<6I", data)
    if (magic != 0x46415432 or version != 9 or flags not in (0, 0x401)
            or len(data) != 32 + 20 * (count + grouped) + 4 * groups):
        raise ValueError(f"invalid Primal FAT v9 index: {fat}")
    tables = [(24, count)]
    pos = 24 + 20 * count
    if data[pos:pos + 8] != bytes(8):
        raise ValueError(f"unsupported FAT extension: {fat}")
    pos += 8
    for _ in range(groups):
        count, = struct.unpack_from("<I", data, pos)
        if count > grouped:
            raise ValueError(f"invalid FAT group: {fat}")
        grouped -= count
        tables.append((pos + 4, count))
        pos += 4 + 20 * count
    if grouped:
        raise ValueError(f"incomplete FAT groups: {fat}")
    return data, tables


def reader(data_dir: Path) -> Callable[[str], bytes]:
    """Return a game-path lookup with patch precedence, without writing to the game."""
    archives = [data_dir / name for name in (
        "patch.fat", "common.fat", "worlds/primal_main/primal_main.fat",
        "worlds/multicommon/multicommon.fat", "installpkg.fat",
    )]
    indexes = [fat for fat in archives if fat.is_file()]
    index = cache(_index)

    def read(path: str) -> bytes:
        key = _path_hash(path)
        for fat in indexes:
            data, tables = index(fat)
            for base, count in tables:
                # Retail tables are sorted by the high then low CRC words.
                lo, hi = 0, count
                while lo < hi:
                    mid = (lo + hi) // 2
                    pos = base + mid * 20
                    current = struct.unpack_from("<II", data, pos)
                    if current < key:
                        lo = mid + 1
                    elif current > key:
                        hi = mid
                    else:
                        meta, location, packed = struct.unpack_from("<III", data, pos + 8)
                        offset = (location << 2) | (packed >> 30)
                        stored = packed & 0x3FFFFFFF
                        with fat.with_suffix(".dat").open("rb") as stream:
                            stream.seek(offset)
                            raw = stream.read(stored)
                        if len(raw) != stored:
                            raise ValueError(f"truncated asset: {path}")
                        if meta & 3 == 2:
                            return _unpack(raw, meta >> 2)
                        if meta & 3:
                            raise ValueError(f"unsupported compression: {path}")
                        return raw
        raise FileNotFoundError(path)

    return read
