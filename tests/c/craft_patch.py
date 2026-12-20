"""Craft malformed .tmd patches for the C core's rejection tests.

Each patch is valid for <base> (base and target digests, target_len and the
record framing are all correct, and the target equals the base) except for one
bad record or header field, named by the case:

    raw-wrap        positional RAW chunk whose offset + length wraps past 2^32
    rle-wrap        positional RLE chunk whose offset + decoded length wraps
    lz4-wrap        positional LZ4 chunk whose offset + decoded length wraps
    copy-wrap       COPY/ADD COPY whose source offset + length wraps
    add-wrap        COPY/ADD ADD whose length runs far past the end of the patch
    target-too-big  target_len larger than the slot
    copy-past-slot  COPY/ADD COPY records that run past the end of the slot
    add-past-slot   COPY/ADD COPY records up to 32 bytes short of the slot end,
                    then an ADD that runs 32 bytes past it
    target-digest   positional patch with no chunks and a wrong target digest
    target-digest-copyadd
                    COPY/ADD patch that copies the base, with a wrong target digest

Usage: craft_patch.py <case> <base.bin> <out.tmd> <slot_size>

License: Apache-2.0
"""

import struct
import sys
import zlib

HDR_FMT = "<BBHII32s32sHH"
CHUNK_FMT = "<IHBB"
ALGO_CRC32 = 1
FLAG_COPYADD = 0x0001
OP_ADD, OP_COPY = 0, 1
ENC_RAW, ENC_RLE, ENC_LZ4 = 0, 1, 2
WRAP = 1 << 32


def digest(data: bytes) -> bytes:
    return struct.pack("<I", zlib.crc32(data) & 0xFFFFFFFF) + b"\x00" * 28


def header(
    base: bytes, n_records: int, target_len: int, flags: int = 0, bad_target_chk: bool = False
) -> bytes:
    target_chk = bytearray(digest(base))
    if bad_target_chk:
        target_chk[0] ^= 0x01
    return struct.pack(
        HDR_FMT,
        1,
        ALGO_CRC32,
        n_records,
        len(base),
        target_len,
        digest(base),
        bytes(target_chk),
        0,
        flags,
    )


def chunk(off: int, enc: int, payload: bytes) -> bytes:
    crc = struct.pack("<I", zlib.crc32(payload) & 0xFFFFFFFF)
    return struct.pack(CHUNK_FMT, off, len(payload), enc, 1) + crc + payload


def craft(case: str, base: bytes, slot: int) -> bytes:
    if case == "raw-wrap":
        payload = b"\xa5" * 16
        return header(base, 1, len(base)) + chunk(WRAP - len(payload), ENC_RAW, payload)
    if case == "rle-wrap":
        payload = b"\x00\xa5"  # one run of 256 bytes
        return header(base, 1, len(base)) + chunk(WRAP - 256, ENC_RLE, payload)
    if case == "lz4-wrap":
        payload = b"\x80" + b"\xa5" * 8  # one sequence: 8 literals, no match
        return header(base, 1, len(base)) + chunk(WRAP - 8, ENC_LZ4, payload)
    if case == "copy-wrap":
        body = struct.pack("<BII", OP_COPY, WRAP - 16, 32)
        return header(base, 1, len(base), FLAG_COPYADD) + body
    if case == "add-wrap":
        data = b"\xa5" * 16
        crc = struct.pack("<I", zlib.crc32(data) & 0xFFFFFFFF)
        body = struct.pack("<BBI", OP_ADD, ENC_RAW, WRAP - 16) + crc + data
        return header(base, 1, len(base), FLAG_COPYADD) + body
    if case == "copy-past-slot":
        n = slot // len(base) + 1  # one COPY of the whole base more than fits
        body = struct.pack("<BII", OP_COPY, 0, len(base)) * n
        return header(base, n, len(base), FLAG_COPYADD) + body
    if case == "add-past-slot":
        records = []
        cursor = 0
        while cursor < slot - 32:
            n = min(len(base), slot - 32 - cursor)
            records.append(struct.pack("<BII", OP_COPY, 0, n))
            cursor += n
        data = b"\xa5" * 64
        crc = struct.pack("<I", zlib.crc32(data) & 0xFFFFFFFF)
        records.append(struct.pack("<BBI", OP_ADD, ENC_RAW, len(data)) + crc + data)
        return header(base, len(records), len(base), FLAG_COPYADD) + b"".join(records)
    if case == "target-too-big":
        return header(base, 0, slot + 4)
    if case == "target-digest":
        return header(base, 0, len(base), bad_target_chk=True)
    if case == "target-digest-copyadd":
        body = struct.pack("<BII", OP_COPY, 0, len(base))
        return header(base, 1, len(base), FLAG_COPYADD, bad_target_chk=True) + body
    raise SystemExit(f"unknown case {case}")


def main() -> None:
    if len(sys.argv) != 5:
        raise SystemExit(__doc__)
    case, base_path, out_path, slot = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
    with open(base_path, "rb") as f:
        base = f.read()
    with open(out_path, "wb") as f:
        f.write(craft(case, base, slot))


if __name__ == "__main__":
    main()
