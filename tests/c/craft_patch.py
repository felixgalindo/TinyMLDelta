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

The COPY/ADD format cases (`ca-*`) have a correct whole-patch CRC unless the
case is about the CRC. Two are valid patches whose target is the base:

    ca-encodings        ADD records in RAW, RLE and LZ4, then a COPY
    ca-lz4-window       an LZ4 ADD that decodes to exactly 4,096 bytes
    ca-lz4-over-window  an LZ4 ADD that decodes to 4,097 bytes
    ca-patch-crc        the trailer CRC is wrong
    ca-short            the header alone, with no room for a trailer
    ca-reserved-flag    a reserved flag bit (bit 2) is set
    ca-algo             algo 2 (SHA-256, reserved)
    ca-meta-len         meta_len runs past the trailer
    ca-target-too-big   target_len larger than the slot
    ca-base-too-big     base_len larger than the slot, with a COPY past the slot
    ca-varint-overlong  a varint with a redundant 0x00 final byte
    ca-varint-overflow  a 5-byte varint over 32 bits
    ca-varint-truncated the records end inside a varint
    ca-missing-record   chunks_n is one more than the records present
    ca-trailing         a byte after the last record
    ca-unknown-op       a record with op 0x02
    ca-unknown-enc      an ADD with encoding 3
    ca-rle-odd          an RLE ADD with an odd payload length
    ca-add-past-end     an ADD whose length runs past the records
    ca-copy-past-base   a COPY that reads one byte past base_len
    ca-copy-wrap        a COPY whose source offset + length wraps past 2^32
    ca-past-target      records that write past target_len
    ca-raw-past-target  target_len is the slot size; a COPY of the base, then a
    ca-rle-past-target  RAW, RLE or LZ4 ADD (LZ4: several) that runs past it
    ca-lz4-past-target
    ca-lz4-match-wrap   an LZ4 ADD whose match length, added to the bytes
                        already decoded, wraps past 2^32 (a 16.8 MB patch)
    ca-lz4-lit-wrap     the same for a literal length
    ca-cursor-short     records that stop one byte before target_len
    ca-target-digest    a COPY of the base, with a wrong target digest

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


# --- the COPY/ADD format ---------------------------------------------------- #

FLAG_RECORDS = 0x0002
FLAG_SIGNED = 0x0004
LZ4_WINDOW = 4096  # the core's default TMD_LZ4_WINDOW


def varint(v: int) -> bytes:
    """Unsigned LEB128, shortest form."""
    out = bytearray()
    while v >= 0x80:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)
    return bytes(out)


def rec_copy(src: int, n: int) -> bytes:
    return bytes([OP_COPY]) + varint(src) + varint(n)


def rec_add(enc: int, payload: bytes) -> bytes:
    return bytes([OP_ADD, enc]) + varint(len(payload)) + payload


def rle_ones(data: bytes) -> bytes:
    """RLE with every run of length 1: valid for any input."""
    return b"".join(bytes([1, b]) for b in data)


def lz4_literals(data: bytes) -> bytes:
    """An LZ4 block holding only literals."""
    n = len(data)
    if n < 15:
        return bytes([n << 4]) + data
    ext, out = n - 15, bytearray([0xF0])
    while ext >= 255:
        out.append(255)
        ext -= 255
    out.append(ext)
    return bytes(out) + data


def lz4_run(k: int) -> bytes:
    """An LZ4 block of k >= 5 bytes: one literal, then a match of k - 1 bytes
    at offset 1."""
    return lz4_lengths(1, k - 1 - 4, b"\xa5")


def lz4_lengths(lit: int, match_extra: int, literals: bytes) -> bytes:
    """One LZ4 sequence: `lit` literals (only the first len(literals) are
    present, so a huge `lit` makes a block that claims more than it holds),
    then a match at offset 1 of match_extra + 4 bytes; match_extra < 0 means
    no match (a last, literals-only sequence)."""

    def ext(v: int) -> bytes:
        return b"\xff" * ((v - 15) // 255) + bytes([(v - 15) % 255])

    hi = min(lit, 15)
    lo = 0 if match_extra < 0 else min(match_extra, 15)
    out = bytes([hi << 4 | lo]) + (ext(lit) if lit >= 15 else b"") + literals
    if match_extra >= 0:
        out += b"\x01\x00" + (ext(match_extra) if match_extra >= 15 else b"")
    return out


def records_patch(
    base: bytes,
    records: bytes,
    n_records: int,
    target_len: int = -1,
    base_len: int = -1,
    algo: int = ALGO_CRC32,
    flags: int = FLAG_COPYADD | FLAG_RECORDS,
    meta_len: int = 0,
    bad_target_chk: bool = False,
    target: bytes = b"",
) -> bytes:
    """A COPY/ADD patch from `records`, sealed with the whole-patch CRC. The
    target digest is that of `target`, or of the base when `target` is empty."""
    target_chk = bytearray(digest(target or base))
    if bad_target_chk:
        target_chk[0] ^= 0x01
    hdr = struct.pack(
        HDR_FMT,
        1,
        algo,
        n_records,
        len(base) if base_len < 0 else base_len,
        len(target or base) if target_len < 0 else target_len,
        digest(base),
        bytes(target_chk),
        meta_len,
        flags,
    )
    body = hdr + records
    return body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def craft_records(case: str, base: bytes, slot: int) -> bytes:
    n = len(base)
    whole = rec_copy(0, n)
    if case == "ca-encodings":
        recs = (
            rec_add(ENC_RAW, base[:100])
            + rec_add(ENC_RLE, rle_ones(base[100:200]))
            + rec_add(ENC_LZ4, lz4_literals(base[200:300]))
            + rec_copy(300, n - 300)
        )
        return records_patch(base, recs, 4)
    if case in ("ca-lz4-window", "ca-lz4-over-window"):
        k = LZ4_WINDOW + (case == "ca-lz4-over-window")
        recs = rec_add(ENC_LZ4, lz4_literals(base[:k])) + rec_copy(k, n - k)
        return records_patch(base, recs, 2)
    if case == "ca-patch-crc":
        patch = bytearray(records_patch(base, whole, 1))
        patch[-1] ^= 0x01
        return bytes(patch)
    if case == "ca-short":
        return records_patch(base, b"", 0)[: struct.calcsize(HDR_FMT)]
    if case == "ca-reserved-flag":
        return records_patch(base, whole, 1, flags=FLAG_COPYADD | FLAG_RECORDS | FLAG_SIGNED)
    if case == "ca-algo":
        return records_patch(base, whole, 1, algo=2)
    if case == "ca-meta-len":
        return records_patch(base, whole, 1, meta_len=len(whole) + 1)
    if case == "ca-target-too-big":
        return records_patch(base, whole, 1, target_len=slot + 4)
    if case == "ca-base-too-big":
        return records_patch(base, rec_copy(slot, 16), 1, base_len=slot + 16, target=b"\xff" * 16)
    if case == "ca-varint-overlong":
        return records_patch(base, bytes([OP_COPY]) + b"\x80\x00" + varint(n), 1)
    if case == "ca-varint-overflow":
        return records_patch(base, bytes([OP_COPY, 0]) + b"\xff\xff\xff\xff\x1f", 1)
    if case == "ca-varint-truncated":
        return records_patch(base, bytes([OP_COPY, 0]) + b"\x80", 1)
    if case == "ca-missing-record":
        return records_patch(base, whole, 2)
    if case == "ca-trailing":
        return records_patch(base, whole + b"\x00", 1)
    if case == "ca-unknown-op":
        return records_patch(base, b"\x02" + whole[1:], 1)
    if case == "ca-unknown-enc":
        return records_patch(base, rec_add(3, base[:16]) + rec_copy(16, n - 16), 2)
    if case == "ca-rle-odd":
        return records_patch(base, rec_add(ENC_RLE, b"\x01\x00\x01") + rec_copy(1, n - 1), 2)
    if case == "ca-add-past-end":
        return records_patch(base, bytes([OP_ADD, ENC_RAW]) + varint(WRAP - 1) + base[:16], 1)
    if case == "ca-copy-past-base":
        return records_patch(base, rec_copy(1, n), 1)
    if case == "ca-copy-wrap":
        return records_patch(base, rec_copy(WRAP - 16, 32), 1)
    if case in ("ca-raw-past-target", "ca-rle-past-target", "ca-lz4-past-target"):
        left = slot - n + 16  # 16 bytes past target_len, which is the slot size
        recs = [rec_copy(0, n)]
        if case == "ca-raw-past-target":
            recs.append(rec_add(ENC_RAW, b"\xa5" * left))
        elif case == "ca-rle-past-target":
            runs, rest = divmod(left, 256)
            recs.append(rec_add(ENC_RLE, b"\x00\xa5" * runs + bytes([rest, 0xA5])))
        else:
            recs += [rec_add(ENC_LZ4, lz4_run(LZ4_WINDOW))] * -(-left // LZ4_WINDOW)
        return records_patch(base, b"".join(recs), len(recs), target_len=slot)
    if case == "ca-lz4-match-wrap":
        # 4 literals, then a match of 2^32 - 4 bytes: 4 + (2^32 - 4) wraps to 0.
        block = lz4_lengths(4, (1 << 32) - 4 - 4, b"\xa5" * 4)
        return records_patch(base, rec_add(ENC_LZ4, block), 1)
    if case == "ca-lz4-lit-wrap":
        # 4 literals and a match of 4 (8 bytes), then 2^32 - 8 literals.
        block = lz4_lengths(4, 0, b"\xa5" * 4) + lz4_lengths((1 << 32) - 8, -1, b"\xa5")
        return records_patch(base, rec_add(ENC_LZ4, block), 1)
    if case == "ca-past-target":
        return records_patch(base, whole, 1, target=base[:-1])
    if case == "ca-cursor-short":
        return records_patch(base, rec_copy(0, n - 1), 1)
    if case == "ca-target-digest":
        return records_patch(base, whole, 1, bad_target_chk=True)
    raise SystemExit(f"unknown case {case}")


def craft(case: str, base: bytes, slot: int) -> bytes:
    if case.startswith("ca-"):
        return craft_records(case, base, slot)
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
