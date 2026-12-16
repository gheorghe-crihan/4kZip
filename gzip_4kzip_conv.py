#!/usr/bin/env python3
"""
Bidirectional converter between standard GZIP (.gz) / raw DEFLATE (RFC 1951)
and the 4kZIP (c) 95 pascal custom DEFLATE dialect (both standard and --lean stubs).

Usage:
  # Convert a standard .gz file into a 4kZIP raw stream (or self-extracting .COM):
  python3 gzip_4kzip_conv.py gz24k input.gz output.4kz [--stub STUB.COM] [--lean]

  # Convert a 4kZIP raw stream (or standard/lean packed .COM) into a standard .gz file:
  python3 gzip_4kzip_conv.py 4k2gz input.4kz output.gz
"""

import argparse
import gzip
import struct
import sys
import zlib
from typing import List, Tuple

CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]

LEN_BASE = [
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
]
LEN_EBITS = [
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
]

DIST_BASE = [
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577
]
DIST_EBITS = [
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
]


class BitReader:
    def __init__(self, data: bytes):
        self.data = data
        self.bit_pos = 0
        self.total_bits = len(data) * 8

    def read_bits(self, count: int) -> int:
        if count == 0:
            return 0
        if self.bit_pos + count > self.total_bits:
            raise EOFError("Unexpected end of bitstream")
        val = 0
        for i in range(count):
            b_idx = (self.bit_pos + i) >> 3
            bit = (self.data[b_idx] >> ((self.bit_pos + i) & 7)) & 1
            val |= bit << i
        self.bit_pos += count
        return val

    def read_huff(self, decode_tree) -> int:
        node = decode_tree
        while isinstance(node, list):
            bit = self.read_bits(1)
            node = node[bit]
        return node


class BitWriter:
    def __init__(self):
        self.buf = bytearray()
        self.cur_byte = 0
        self.bit_count = 0

    def put_bits(self, val: int, count: int):
        for i in range(count):
            bit = (val >> i) & 1
            self.cur_byte |= bit << self.bit_count
            self.bit_count += 1
            if self.bit_count == 8:
                self.buf.append(self.cur_byte)
                self.cur_byte = 0
                self.bit_count = 0

    def put_huff(self, code: int, length: int):
        for i in range(length - 1, -1, -1):
            self.put_bits((code >> i) & 1, 1)

    def flush(self) -> bytes:
        if self.bit_count > 0:
            self.buf.append(self.cur_byte)
            self.cur_byte = 0
            self.bit_count = 0
        while len(self.buf) < 4:
            self.buf.append(0)
        return bytes(self.buf)


def build_canonical_codes(code_lengths: List[int]) -> List[int]:
    max_bits = max(code_lengths) if code_lengths else 0
    bl_count = [0] * (max_bits + 1)
    for l in code_lengths:
        if l > 0:
            bl_count[l] += 1

    next_code = [0] * (max_bits + 1)
    code = 0
    for bits in range(1, max_bits + 1):
        code = (code + bl_count[bits - 1]) << 1
        next_code[bits] = code

    codes = [0] * len(code_lengths)
    for sym, l in enumerate(code_lengths):
        if l > 0:
            codes[sym] = next_code[l]
            next_code[l] += 1
    return codes


def build_huffman_decode_tree(code_lengths: List[int]):
    max_len = max(code_lengths) if code_lengths else 0
    if max_len == 0:
        raise ValueError("Empty Huffman code length table")

    codes = build_canonical_codes(code_lengths)
    root = [None, None]
    for sym, length in enumerate(code_lengths):
        if length == 0:
            continue
        code = codes[sym]
        node = root
        for step in range(length - 1, 0, -1):
            bit = (code >> step) & 1
            if node[bit] is None:
                node[bit] = [None, None]
            node = node[bit]
        node[code & 1] = sym
    return root


def strip_gzip_header(gz_data: bytes) -> Tuple[bytes, int, int]:
    if len(gz_data) < 18 or gz_data[0:2] != b"\x1f\x8b" or gz_data[2] != 8:
        raise ValueError("Not a valid GZIP (DEFLATE) file")

    flg = gz_data[3]
    pos = 10
    if flg & 0x04:
        xlen = struct.unpack_from("<H", gz_data, pos)[0]
        pos += 2 + xlen
    if flg & 0x08:
        pos = gz_data.index(b"\x00", pos) + 1
    if flg & 0x10:
        pos = gz_data.index(b"\x00", pos) + 1
    if flg & 0x02:
        pos += 2

    crc32, isize = struct.unpack_from("<II", gz_data, len(gz_data) - 8)
    return gz_data[pos:-8], crc32, isize


def extract_4kzip_stream(data: bytes) -> bytes:
    """Auto-detect standard (0x01BF) or --lean (0x01AF) 4kZIP .COM stubs."""
    if len(data) >= 0x01C3 and data[0x01AC:0x01AF] == b"\x08\xc3\x02" and data[0x01AF:0x01BF] == b"4kZIP(c)95pascal":
        return data[0x01BF:]
    if len(data) >= 0x01B3 and data[0x01AC:0x01AF] == b"\x08\xb3\x02":
        return data[0x01AF:]
    return data


def convert_gz_to_4kzip(gz_bytes: bytes) -> bytes:
    deflate_raw, _, _ = strip_gzip_header(gz_bytes)
    br = BitReader(deflate_raw)

    bfinal = br.read_bits(1)
    btype = br.read_bits(2)

    if bfinal == 1 and btype == 2:
        hlit = br.read_bits(5) + 257
        hdist = br.read_bits(5) + 1
        hclen = br.read_bits(4) + 4

        cl_lengths = [0] * 19
        for i in range(hclen):
            cl_lengths[CL_ORDER[i]] = br.read_bits(3)

        cl_tree = build_huffman_decode_tree(cl_lengths)

        total_codes = hlit + hdist
        unpacked_lengths: List[int] = []

        while len(unpacked_lengths) < total_codes:
            sym = br.read_huff(cl_tree)
            if sym <= 15:
                unpacked_lengths.append(sym)
            elif sym == 16:
                rep = br.read_bits(2) + 3
                unpacked_lengths.extend([unpacked_lengths[-1]] * rep)
            elif sym == 17:
                rep = br.read_bits(3) + 3
                unpacked_lengths.extend([0] * rep)
            elif sym == 18:
                rep = br.read_bits(7) + 11
                unpacked_lengths.extend([0] * rep)
            else:
                raise ValueError(f"Invalid code-length symbol: {sym}")

        bw = BitWriter()
        bw.put_bits(hlit - 257, 5)
        bw.put_bits(hdist - 1, 5)

        for length in cl_lengths:
            bw.put_bits(length, 3)

        while br.bit_pos < br.total_bits:
            bw.put_bits(br.read_bits(1), 1)

        return bw.flush()

    raw_uncompressed = gzip.decompress(gz_bytes)
    re_gz = gzip.compress(raw_uncompressed, compresslevel=9)
    deflate_try, _, _ = strip_gzip_header(re_gz)
    br_try = BitReader(deflate_try)
    if br_try.read_bits(1) == 1 and br_try.read_bits(2) == 2:
        return convert_gz_to_4kzip(re_gz)

    raise RuntimeError(
        "Payload is too small for zlib to emit a Dynamic Huffman block; "
        "use compress_4kzip.c for tiny (<256 byte) files."
    )


def convert_4kzip_to_gz(stream_4k: bytes) -> bytes:
    raw_4k = extract_4kzip_stream(stream_4k)
    br = BitReader(raw_4k)

    hlit = br.read_bits(5) + 257
    hdist = br.read_bits(5) + 1

    cl_lengths = [br.read_bits(3) for _ in range(19)]
    cl_tree = build_huffman_decode_tree(cl_lengths)

    start_rle_bit_pos = br.bit_pos
    total_codes = hlit + hdist
    code_lengths: List[int] = []

    while len(code_lengths) < total_codes:
        sym = br.read_huff(cl_tree)
        if sym <= 15:
            code_lengths.append(sym)
        elif sym == 16:
            rep = br.read_bits(2) + 3
            code_lengths.extend([code_lengths[-1]] * rep)
        elif sym == 17:
            rep = br.read_bits(3) + 3
            code_lengths.extend([0] * rep)
        elif sym == 18:
            rep = br.read_bits(7) + 11
            code_lengths.extend([0] * rep)
        else:
            raise ValueError(f"Invalid RLE symbol {sym}")

    lit_tree = build_huffman_decode_tree(code_lengths[:hlit])
    dist_tree = build_huffman_decode_tree(code_lengths[hlit:])

    out = bytearray()
    uses_prebuffer_zeros = False

    while True:
        sym = br.read_huff(lit_tree)
        if sym < 256:
            out.append(sym)
        elif sym == 256:
            break
        else:
            idx = sym - 257
            length = LEN_BASE[idx] + br.read_bits(LEN_EBITS[idx])
            dsym = br.read_huff(dist_tree)
            dist = DIST_BASE[dsym] + br.read_bits(DIST_EBITS[dsym])

            if dist > len(out):
                uses_prebuffer_zeros = True
            for _ in range(length):
                if dist > len(out):
                    out.append(0)
                else:
                    out.append(out[-dist])

    end_payload_bit_pos = br.bit_pos
    crc = zlib.crc32(out) & 0xFFFFFFFF
    isize = len(out) & 0xFFFFFFFF

    if uses_prebuffer_zeros:
        return gzip.compress(bytes(out), compresslevel=9)

    bw = BitWriter()
    bw.put_bits(1, 1)
    bw.put_bits(2, 2)
    bw.put_bits(hlit - 257, 5)
    bw.put_bits(hdist - 1, 5)
    bw.put_bits(19 - 4, 4)

    for i in range(19):
        bw.put_bits(cl_lengths[CL_ORDER[i]], 3)

    br.bit_pos = start_rle_bit_pos
    while br.bit_pos < end_payload_bit_pos:
        bw.put_bits(br.read_bits(1), 1)

    deflate_body = bw.flush()
    gz_header = b"\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03"
    gz_trailer = struct.pack("<II", crc, isize)
    return gz_header + deflate_body + gz_trailer


def main():
    parser = argparse.ArgumentParser(
        description="Convert between standard GZIP (.gz) and 4kZIP streams."
    )
    parser.add_argument("mode", choices=["gz24k", "4k2gz"], help="Conversion direction")
    parser.add_argument("input", help="Input file path")
    parser.add_argument("output", help="Output file path")
    parser.add_argument("--stub", help="Optional 4kZIP .COM stub template (for gz24k)", default=None)
    parser.add_argument("--lean", action="store_true", help="Strip 16-byte banner when using --stub")
    args = parser.parse_args()

    if args.lean and not args.stub:
        sys.exit("Error: --lean requires --stub <template_4kzip.com>.")

    with open(args.input, "rb") as f:
        in_data = f.read()

    if args.mode == "gz24k":
        out_data = convert_gz_to_4kzip(in_data)
        if args.stub:
            with open(args.stub, "rb") as sf:
                stub = bytearray(sf.read(0x01BF))
            if len(stub) < 0x01BF:
                sys.exit("Error: stub file is shorter than 0x01BF bytes.")
            stub[0x01AC] = 0x08
            if args.lean:
                stub[0x01AD] = 0xB3
                stub[0x01AE] = 0x02
                out_data = bytes(stub[:0x01AF]) + out_data
            else:
                stub[0x01AD] = 0xC3
                stub[0x01AE] = 0x02
                out_data = bytes(stub) + out_data
    else:
        out_data = convert_4kzip_to_gz(in_data)

    with open(args.output, "wb") as f:
        f.write(out_data)

    print(f"Converted {args.input} ({len(in_data)} B) -> {args.output} ({len(out_data)} B)")


if __name__ == "__main__":
    main()
