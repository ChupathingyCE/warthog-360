#!/usr/bin/env python3
"""The game's list of the shaders it drew with (shader_cache.bin, the game's
port/linux/src/xgpu_shader_cache.c) as the Xbox 360 writes it, big-endian:
a header, then records, a text ('S': its GL type, its hash, its length, the
text) or a pair ('P': the two texts' hashes).

  tools/xbox360_shader_list.py count LIST
  tools/xbox360_shader_list.py merge OUT LIST...

count says how many texts and pairs a list holds; merge writes every text
and pair of the lists once each, in the order first seen, so that the runs
of tools/xbox360_shader_cache.sh can go side by side and be joined. A list
cut short (a run stopped while writing) gives the records before the cut,
as the game reads it.
"""

import struct
import sys
from pathlib import Path
from typing import Dict, List, Tuple

HEADER = b"HXSC0001"
GL_VERTEX_SHADER = 0x8B31
GL_FRAGMENT_SHADER = 0x8B30


def text_hash(kind: int, text: bytes) -> int:
    """the game's FNV-1a of a text, its type mixed in"""
    value = 14695981039346656037 ^ kind
    for byte in text:
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return value


def read(path: Path) -> Tuple[Dict[int, Tuple[int, bytes]], List[Tuple[int, int]]]:
    data = path.read_bytes()
    if data[:8] != HEADER:
        raise SystemExit(f"{path}: not a shader list ({data[:8]!r})")
    texts: Dict[int, Tuple[int, bytes]] = {}
    pairs: List[Tuple[int, int]] = []
    at = 8
    while at < len(data):
        kind = data[at:at + 1]
        if kind == b"S" and at + 17 <= len(data):
            gl_type, value, length = struct.unpack_from(">IQI", data, at + 1)
            text = data[at + 17:at + 17 + length]
            if (gl_type not in (GL_VERTEX_SHADER, GL_FRAGMENT_SHADER) or len(text) != length
                    or text_hash(gl_type, text) != value):
                print(f"{path}: cut short at byte {at}", file=sys.stderr)
                break
            texts.setdefault(value, (gl_type, text))
            at += 17 + length
        elif kind == b"P" and at + 17 <= len(data):
            pairs.append(struct.unpack_from(">QQ", data, at + 1))
            at += 17
        else:
            print(f"{path}: cut short at byte {at}", file=sys.stderr)
            break
    return texts, pairs


def main() -> int:
    if len(sys.argv) >= 3 and sys.argv[1] == "count":
        texts, pairs = read(Path(sys.argv[2]))
        vertex = sum(1 for gl_type, _ in texts.values() if gl_type == GL_VERTEX_SHADER)
        print(f"{len(texts)} texts ({vertex} vertex, {len(texts) - vertex} pixel), {len(set(pairs))} pairs")
        return 0
    if len(sys.argv) >= 4 and sys.argv[1] == "merge":
        texts: Dict[int, Tuple[int, bytes]] = {}
        pairs: Dict[Tuple[int, int], None] = {}
        for name in sys.argv[3:]:
            more_texts, more_pairs = read(Path(name))
            for value, record in more_texts.items():
                texts.setdefault(value, record)
            for pair in more_pairs:
                pairs.setdefault(pair, None)
        out = bytearray(HEADER)
        for value, (gl_type, text) in texts.items():
            out += b"S" + struct.pack(">IQI", gl_type, value, len(text)) + text
        for vertex, fragment in pairs:
            out += b"P" + struct.pack(">QQ", vertex, fragment)
        Path(sys.argv[2]).write_bytes(bytes(out))
        print(f"{sys.argv[2]}: {len(texts)} texts, {len(pairs)} pairs")
        return 0
    print(__doc__.strip(), file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
