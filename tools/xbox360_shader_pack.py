#!/usr/bin/env python3
"""The shader pack (game:\\shader_pack.bin, port/xbox360/src/x360_shader_pack.h):
the compiled shaders the generator keeps (port/xbox360/shaders, one file each,
made by tools/xbox360_shader_cache.sh) in one file the console reads whole.

  tools/xbox360_shader_pack.py pack FOLDER OUT     the folder's *.vsh and *.psh in one pack
  tools/xbox360_shader_pack.py unpack PACK FOLDER  the pack's shaders as files again
  tools/xbox360_shader_pack.py count PACK          how many shaders, and their bytes
  tools/xbox360_shader_pack.py stamp FILE          the translator's stamp: x360_glsl.c's
                                                   hash, X360_GLSL_TRANSLATOR in x360_shader_key.h

A file is the console's cache file (x360_shader_cache.c): a header ('XSC1',
the size, a check) and the compiled shader; its name is its key in hex and
its kind (.vsh vertex, .psh pixel). A file that is not whole is left out,
and said so. The same folder always makes the same pack, byte for byte.

The folder's glsl_index.txt (port/xbox360/tests/shader_cache_test --index)
goes in the pack as its GLSL index: the compiled shader each GLSL text the
game draws with translates to, so the console finds its shaders without
translating them, when the index's identity line is the build's own
(X360_SHADER_GLSL_IDENTITY: the same translator and cache version). An
entry whose compiled shader the folder does not have is left out.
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
GLSL_ENTRY = 20
GLSL_INDEX = "glsl_index.txt"


def stamp(path: Path) -> str:
    """the translator's stamp: FNV-1a, 64 bits, of its text without carriage returns"""
    value = 14695981039346656037
    for byte in path.read_bytes().replace(b"\r", b""):
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return f"{value:016x}"


def read_index(path: Path) -> Tuple[str, Dict[Tuple[int, int], int]]:
    """glsl_index.txt: its identity and {(GLSL key, kind): key}"""
    identity = ""
    entries: Dict[Tuple[int, int], int] = {}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        if line.startswith("identity "):
            identity = line[len("identity "):]
            continue
        fields = line.split()
        if len(fields) != 3 or fields[1] not in ("vsh", "psh"):
            raise SystemExit(f"{path}:{number}: not an index line")
        entries[(int(fields[0], 16), 1 if fields[1] == "vsh" else 0)] = int(fields[2], 16)
    if not identity:
        raise SystemExit(f"{path}: no identity line")
    return identity, entries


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
    glsl = bytearray()
    glsl_at = 0
    glsl_note = ", no GLSL index"
    if (folder / GLSL_INDEX).is_file():
        identity, mapped = read_index(folder / GLSL_INDEX)
        kept = sorted(item for item in mapped.items() if (item[1], item[0][1]) in shaders)
        if len(kept) != len(mapped):
            print(f"{folder / GLSL_INDEX}: {len(mapped) - len(kept)} entries left out (no compiled shader)",
                  file=sys.stderr)
        text = identity.encode()
        glsl += struct.pack(">I", len(text)) + text + b"\0" * ((-len(text)) % 4) + struct.pack(">I", len(kept))
        for (glsl_key, kind), key in kept:
            glsl += struct.pack(">QIQ", glsl_key, kind, key)
        glsl_at = HEADER + len(index) + len(body)
        glsl_at += (-glsl_at) % 4
        body += b"\0" * (glsl_at - (HEADER + len(index) + len(body)))
        glsl_note = f", GLSL index of {len(kept)} ({identity})"
    total = HEADER + len(index) + len(body) + len(glsl)
    out.write_bytes(struct.pack(">IIII", PACK_MAGIC, len(entries), total, glsl_at) + bytes(index) + bytes(body)
                    + bytes(glsl))
    vertex = sum(1 for _, kind in entries if kind == 1)
    print(f"{out}: {len(entries)} shaders ({vertex} vertex, {len(entries) - vertex} pixel), {total // 1024} KB"
          f"{glsl_note}")
    return 0


def read_glsl(path: Path) -> Tuple[str, Dict[Tuple[int, int], int]]:
    """the pack's GLSL index: its identity and {(GLSL key, kind): key} ("" and none without one)"""
    data = path.read_bytes()
    at = struct.unpack_from(">I", data, 12)[0]
    if not at:
        return "", {}
    length = struct.unpack_from(">I", data, at)[0]
    identity = data[at + 4:at + 4 + length].decode()
    at += 4 + length + (-length) % 4
    count = struct.unpack_from(">I", data, at)[0]
    entries = {}
    for number in range(count):
        glsl_key, kind, key = struct.unpack_from(">QIQ", data, at + 4 + number * GLSL_ENTRY)
        entries[(glsl_key, kind)] = key
    return identity, entries


def write_index(path: Path, identity: str, entries: Dict[Tuple[int, int], int]) -> None:
    lines = [f"identity {identity}"]
    lines += [f"{glsl_key:016x} {'vsh' if kind else 'psh'} {key:016x}"
              for (glsl_key, kind), key in sorted(entries.items())]
    path.write_text("\n".join(lines) + "\n")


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
        identity, entries = read_glsl(Path(sys.argv[2]))
        if identity:
            write_index(folder / GLSL_INDEX, identity, entries)
        print(f"{folder}: {count} shaders{f', GLSL index of {len(entries)}' if identity else ''}")
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == "count":
        shaders = list(read_pack(Path(sys.argv[2])))
        vertex = sum(1 for _, kind, _ in shaders if kind)
        identity, entries = read_glsl(Path(sys.argv[2]))
        print(f"{len(shaders)} shaders ({vertex} vertex, {len(shaders) - vertex} pixel), "
              f"{sum(len(s) for _, _, s in shaders) // 1024} KB of code; "
              + (f"GLSL index of {len(entries)} ({identity})" if identity else "no GLSL index"))
        return 0
    if len(sys.argv) == 3 and sys.argv[1] == "stamp":
        print(stamp(Path(sys.argv[2])))
        return 0
    print(__doc__.strip(), file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
