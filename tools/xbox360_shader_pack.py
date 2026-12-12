#!/usr/bin/env python3
"""The shader pack (game:\\shader_pack.bin, port/xbox360/src/x360_shader_pack.h):
the compiled shaders the generator keeps (port/xbox360/shaders, one file each,
made by tools/xbox360_shader_cache.sh) in one file the console reads whole.

  tools/xbox360_shader_pack.py pack FOLDER OUT     the folder's *.vsh and *.psh in one pack
  tools/xbox360_shader_pack.py unpack PACK FOLDER  the pack's shaders as files again
  tools/xbox360_shader_pack.py count PACK          how many shaders, and their bytes

A file is the console's cache file (x360_shader_cache.c): a header ('XSC1',
the size, a check) and the compiled shader; its name is its key in hex and
its kind (.vsh vertex, .psh pixel). A file that is not whole is left out,
and said so. The same folder always makes the same pack, byte for byte.
"""

import struct
import sys
from pathlib import Path
from typing import Dict, Tuple

PACK_MAGIC = 0x58535031  # 'XSP1'
FILE_MAGIC = 0x58534331  # 'XSC1'
HEADER = 16
ENTRY = 24
ALIGN = 16


def check(data: bytes) -> int:
    value = 2166136261
    for byte in data:
        value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
    return value


def read_file(path: Path) -> bytes:
    data = path.read_bytes()
    if len(data) < 12:
        raise ValueError("too short")
    magic, size, value = struct.unpack(">III", data[:12])
    shader = data[12:12 + size]
    if magic != FILE_MAGIC or not size or len(shader) != size or check(shader) != value:
        raise ValueError("not a whole compiled shader")
    return shader


def pack(folder: Path, out: Path) -> int:
    shaders: Dict[Tuple[int, int], bytes] = {}
    for path in sorted(folder.iterdir()):
        if path.suffix not in (".vsh", ".psh") or not path.is_file():
            continue
        try:
            key = int(path.stem, 16)
            shaders[(key, 1 if path.suffix == ".vsh" else 0)] = read_file(path)
        except ValueError as error:
            print(f"{path}: left out ({error})", file=sys.stderr)
    entries = sorted(shaders)
    offset = HEADER + ENTRY * len(entries)
    index = bytearray()
    body = bytearray()
    for key, kind in entries:
        offset += (-offset) % ALIGN
        start = offset
        data = shaders[(key, kind)]
        body += b"\0" * (start - (HEADER + ENTRY * len(entries) + len(body)))
        body += data
        offset = start + len(data)
        index += struct.pack(">QIIII", key, kind, start, len(data), check(data))
    total = HEADER + len(index) + len(body)
    out.write_bytes(struct.pack(">IIII", PACK_MAGIC, len(entries), total, 0) + bytes(index) + bytes(body))
    vertex = sum(1 for _, kind in entries if kind == 1)
    print(f"{out}: {len(entries)} shaders ({vertex} vertex, {len(entries) - vertex} pixel), {total // 1024} KB")
    return 0


def read_pack(path: Path):
    data = path.read_bytes()
    magic, count, total, _ = struct.unpack(">IIII", data[:HEADER])
    if magic != PACK_MAGIC or total != len(data):
        raise SystemExit(f"{path}: not a whole shader pack")
    for number in range(count):
        key, kind, start, size, value = struct.unpack_from(">QIIII", data, HEADER + number * ENTRY)
        shader = data[start:start + size]
        if len(shader) != size or check(shader) != value:
            raise SystemExit(f"{path}: shader {key:016x} does not match its check")
        yield key, kind, shader


def main() -> int:
    if len(sys.argv) == 4 and sys.argv[1] == "pack":
        return pack(Path(sys.argv[2]), Path(sys.argv[3]))
    if len(sys.argv) == 4 and sys.argv[1] == "unpack":
        folder = Path(sys.argv[3])
        folder.mkdir(parents=True, exist_ok=True)
        count = 0
        for key, kind, shader in read_pack(Path(sys.argv[2])):
            header = struct.pack(">III", FILE_MAGIC, len(shader), check(shader))
            (folder / f"{key:016x}.{'vsh' if kind else 'psh'}").write_bytes(header + shader)
            count += 1
        print(f"{folder}: {count} shaders")
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == "count":
        shaders = list(read_pack(Path(sys.argv[2])))
        vertex = sum(1 for _, kind, _ in shaders if kind)
        print(f"{len(shaders)} shaders ({vertex} vertex, {len(shaders) - vertex} pixel), "
              f"{sum(len(s) for _, _, s in shaders) // 1024} KB of code")
        return 0
    print(__doc__.strip(), file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
