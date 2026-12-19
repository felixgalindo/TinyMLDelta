#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file tinymldelta_patchgen.py
@brief TinyMLDelta — TFLite-first patch generator with optional metadata TLVs.
@author Felix Galindo
@license Apache-2.0

This tool computes a compact binary patch between a "base" and "target"
TFLite model (or any pair of binary blobs) and emits a TinyMLDelta patch
file with the following on-the-wire format:

  [header] [TLVs...] [chunk headers + data...]     (positional, the default)
  [header] [TLVs...] [COPY/ADD ops...]              (--copy-add)

Where:

  - The header (tmd_hdr_t) encodes version, digest algorithm, model lengths,
    and digests of base/target.

  - The optional TLV metadata block can include:
        * required tensor arena bytes
        * required TFLM ABI/schema version
        * opset hash
        * I/O hash

  - Each chunk describes a byte run to overwrite at a given offset, with
    optional RLE compression and per-chunk CRC32.

  - A COPY/ADD patch instead rebuilds the target in order: COPY takes a run
    of the base, ADD supplies new bytes (RAW, with a CRC32). It needs a
    device built with TMD_FEAT_COPYADD and is the one that works on NOR flash.

Usage (basic):
    python3 tinymldelta_patchgen.py base.tflite target.tflite patch.tmd

Usage (with auto-metadata from target TFLite):
    python3 tinymldelta_patchgen.py base.tflite target.tflite patch.tmd \\
        --auto-meta --arena-factor 1.4

Manual metadata overrides (take precedence over auto-meta):
    --req-arena BYTES
    --tflm-abi VERSION
    --opset-hash 0x1234abcd
    --io-hash 0xdeadbeef
"""

import argparse
import os
import struct
import zlib
from typing import Any, Callable, Dict, List, Optional, Tuple

# Try to import optional TFLite-aware metadata helper.
# If not available, we degrade gracefully and skip auto-meta.
try:
    from tinymldelta_meta_compute import compute_from_tflite
except Exception:
    compute_from_tflite = None  # type: ignore

# --------------------------------------------------------------------------- #
#                           Wire-format constants                             #
# --------------------------------------------------------------------------- #

#: Patch header layout (see tmd_hdr_t in C runtime; little-endian).
HDR_FMT = "<BBHII32s32sHH"

#: Chunk header layout (see tmd_chunk_hdr_t in C runtime; little-endian).
CHUNK_FMT = "<IHBb"  # off,len,enc,has_crc

# Digest algorithms (must match runtime enum)
ALGO_NONE = 0
ALGO_CRC32 = 1

# Chunk encoding types (must match runtime enum)
ENC_RAW = 0
ENC_RLE = 1  # [count][byte], count 0 => 256
ENC_LZ4 = 2  # raw LZ4 block (device needs TMD_FEAT_LZ4TINY)

# Header flag bit: the patch body is a COPY/ADD opcode stream (structure-aware,
# serialization-reshuffle-robust) instead of positional overwrite chunks.
FLAG_COPYADD = 0x0001
OP_ADD = 0  # [op u8=0][enc u8][len u32][crc u32?][data...]  -> write decoded at cursor
OP_COPY = 1  # [op u8=1][src_off u32][len u32]                -> copy from active slot

#: Max encoded payload per chunk. The chunk `len` field is uint16, so a single
#: chunk payload may not exceed this. Larger diff regions are split.
MAX_CHUNK_LEN = 0xFFFF  # 65535

#: The COPY/ADD format (docs/wire-format.md): COPY/ADD records with varint
#: fields, ADD payloads in RAW, RLE or LZ4, and a CRC-32 over the whole patch in
#: a 4-byte trailer instead of per-record CRCs.
FORMAT_VERSION = 1
#: Header flag bit 1, set with FLAG_COPYADD: the body is in this layout.
FLAG_RECORDS = 0x0002
#: The header's record count is a u16.
MAX_RECORDS = 0xFFFF

# Optional LZ4 block encoder (PatchGen side). The device decodes with its tiny
# LZ4 decoder when TMD_FEAT_LZ4TINY is enabled. Absent -> LZ4 simply unavailable.
lz4_compress: Optional[Callable[[bytes], bytes]]
try:
    import lz4.block as _lz4block

    def _lz4_block_compress(data: bytes) -> bytes:
        return _lz4block.compress(data, store_size=False)

    lz4_compress = _lz4_block_compress
except Exception:  # pragma: no cover - optional dependency
    lz4_compress = None

# Metadata TLV tags (must match tinymldelta_internal.h)
TMD_META_REQ_ARENA_BYTES = 0x01
TMD_META_TFLM_ABI = 0x02
TMD_META_OPSET_HASH = 0x03
TMD_META_IO_HASH = 0x04


# --------------------------------------------------------------------------- #
#                          RLE compression helpers                            #
# --------------------------------------------------------------------------- #


def rle_encode(data: bytes) -> bytes:
    """Encode a byte string using a simple RLE scheme.

    The format is a sequence of (count, value) pairs:
        [count][byte]

    Where:
        - count is in [1..255] encoded as uint8
        - count==0 means 256 (so we can represent runs up to 256 bytes)

    Args:
        data: Input bytes to encode.

    Returns:
        RLE-encoded bytes. May be longer than the input; the caller is
        responsible for choosing between raw vs RLE.
    """
    out = bytearray()
    i = 0
    n = len(data)
    while i < n:
        val = data[i]
        run = 1
        i += 1
        while i < n and data[i] == val and run < 256:
            run += 1
            i += 1
        out.append(run & 0xFF if run != 256 else 0)
        out.append(val)
    return bytes(out)


# --------------------------------------------------------------------------- #
#                          Diff / coalescing helpers                          #
# --------------------------------------------------------------------------- #


def find_diffs(base: bytes, target: bytes, merge_gap: int = 16):
    """Identify byte ranges where target differs from base.

    The algorithm scans both byte arrays and collects runs where
    base[i:i+len] != target[i:i+len]. Adjacent runs that are close
    (within merge_gap) are merged to reduce chunk count.

    Args:
        base:   Original byte array.
        target: Desired byte array.
        merge_gap: If two diff runs are separated by <= merge_gap bytes,
                   merge them into a single chunk.

    Returns:
        List of (offset, bytes) pairs describing the new data to write.
    """
    diffs: List[Tuple[int, bytearray]] = []
    i = 0
    n = min(len(base), len(target))
    while i < n:
        if base[i] != target[i]:
            start = i
            i += 1
            while i < n and base[i] != target[i]:
                i += 1
            diffs.append((start, bytearray(target[start:i])))
        else:
            i += 1

    # If target is longer, append the tail as a diff.
    if len(target) > n:
        diffs.append((n, bytearray(target[n:])))

    if not diffs:
        return []

    # Merge nearby diffs to reduce record count.
    merged = [diffs[0]]
    for off, data in diffs[1:]:
        prev_off, prev_data = merged[-1]
        prev_end = prev_off + len(prev_data)
        if off - prev_end <= merge_gap:
            # Fill any gap then append the new data.
            merged[-1][1].extend(target[prev_end:off])
            merged[-1][1].extend(data)
        else:
            merged.append((off, data))
    return [(off, bytes(data)) for off, data in merged]


def build_copyadd_ops(base: bytes, target: bytes, min_copy: int = 16, k: int = 8):
    """Greedy COPY/ADD edit script reconstructing `target` from `base`.

    Emits ("COPY", src_off, length) runs taken from `base` and ("ADD", bytes)
    literal runs. Robust to serialization offset shifts: a shifted-but-identical
    region becomes a single large COPY instead of a ~100% byte diff.
    """
    index: Dict[bytes, int] = {}
    for i in range(len(base) - k + 1):  # first position of each k-gram
        kg = base[i : i + k]
        if kg not in index:
            index[kg] = i

    # ("COPY", src_off, length) or ("ADD", literal_bytes)
    ops: List[Tuple[Any, ...]] = []
    lit = bytearray()
    i, n = 0, len(target)
    while i < n:
        m_off, m_len = -1, 0
        if i + k <= n:
            cand = index.get(target[i : i + k])
            if cand is not None:
                j = 0
                lim = min(n - i, len(base) - cand)
                while j < lim and target[i + j] == base[cand + j]:
                    j += 1
                if j >= min_copy:
                    m_off, m_len = cand, j
        if m_len >= min_copy:
            if lit:
                ops.append(("ADD", bytes(lit)))
                lit = bytearray()
            ops.append(("COPY", m_off, m_len))
            i += m_len
        else:
            lit.append(target[i])
            i += 1
    if lit:
        ops.append(("ADD", bytes(lit)))
    return ops


def write_copyadd_patch(
    out_path: str,
    base: bytes,
    target: bytes,
    algo: str,
    min_copy: int = 16,
    meta: bytes = b"",
):
    """Write a COPY/ADD opcode-stream patch atomically. Returns the op list.

    `meta` is the TLV metadata block; it goes between the header and the op
    stream, as in positional patches, so the device checks its guardrails
    before building anything. The file is re-parsed before it replaces
    `out_path`.
    """
    ops = build_copyadd_ops(base, target, min_copy=min_copy)
    if len(ops) > 0xFFFF:
        raise ValueError(f"too many ops ({len(ops)}); chunks_n is u16")
    if len(meta) > 0xFFFF:
        raise ValueError(f"metadata too large ({len(meta)} bytes); meta_len is u16")

    if algo == "crc32":
        algo_v, has_crc = ALGO_CRC32, 1
        base_chk = struct.pack("<I", zlib.crc32(base) & 0xFFFFFFFF) + b"\x00" * 28
        tgt_chk = struct.pack("<I", zlib.crc32(target) & 0xFFFFFFFF) + b"\x00" * 28
    else:
        algo_v, has_crc = ALGO_NONE, 0
        base_chk = tgt_chk = b"\x00" * 32

    tmp = out_path + ".tmp"
    try:
        with open(tmp, "wb") as f:
            f.write(
                struct.pack(
                    HDR_FMT,
                    1,
                    algo_v,
                    len(ops),
                    len(base),
                    len(target),
                    base_chk,
                    tgt_chk,
                    len(meta),
                    FLAG_COPYADD,
                )
            )
            f.write(meta)
            for op in ops:
                if op[0] == "COPY":
                    _, src, length = op
                    f.write(struct.pack("<BII", OP_COPY, src, length))
                else:
                    # ADD ships the genuinely-changed bytes verbatim (RAW). The
                    # COPY ops carry the compression; literals are usually
                    # high-entropy, so RAW keeps the device decoder trivial.
                    raw = op[1]
                    f.write(struct.pack("<BBI", OP_ADD, ENC_RAW, len(raw)))
                    if has_crc:
                        f.write(struct.pack("<I", zlib.crc32(raw) & 0xFFFFFFFF))
                    f.write(raw)
        validate_copyadd_file(tmp, expected_ops=len(ops))
        os.replace(tmp, out_path)
    except BaseException:
        if os.path.exists(tmp):
            os.remove(tmp)
        raise
    return ops


# --------------------------------------------------------------------------- #
#                           The COPY/ADD format                               #
# --------------------------------------------------------------------------- #


def encode_varint(value: int) -> bytes:
    """Unsigned LEB128, at most 5 bytes; the value must fit in 32 bits."""
    if not 0 <= value <= 0xFFFFFFFF:
        raise ValueError(f"varint value out of range: {value}")
    out = bytearray()
    while True:
        low = value & 0x7F
        value >>= 7
        if value:
            out.append(low | 0x80)
        else:
            out.append(low)
            return bytes(out)


def decode_varint(buf: bytes, pos: int, end: Optional[int] = None) -> Tuple[int, int]:
    """Decode the varint at buf[pos]; return (value, position after it).

    Rejects truncated input, encodings longer than 5 bytes, non-minimal
    encodings (a final 0x00 byte after the first), and values over 32 bits.
    """
    if end is None:
        end = len(buf)
    value = 0
    for i in range(5):
        if pos >= end:
            raise ValueError("truncated varint")
        b = buf[pos]
        pos += 1
        value |= (b & 0x7F) << (7 * i)
        if not b & 0x80:
            if i > 0 and b == 0:
                raise ValueError("over-long varint")
            if value > 0xFFFFFFFF:
                raise ValueError("varint overflows 32 bits")
            return value, pos
    raise ValueError("varint longer than 5 bytes")


def _encode_add(literal: bytes, use_lz4: bool) -> Tuple[int, bytes]:
    """Pick the smallest of RAW, RLE and (when enabled) LZ4 for one ADD payload."""
    enc, data = ENC_RAW, literal
    rle = rle_encode(literal)
    if len(rle) < len(data):
        enc, data = ENC_RLE, rle
    if use_lz4 and lz4_compress is not None:
        lz = lz4_compress(literal)
        if lz is not None and len(lz) < len(data):
            enc, data = ENC_LZ4, lz
    return enc, data


def build_records(
    base: bytes,
    target: bytes,
    use_lz4: bool = False,
    lz4_window: int = 4096,
    min_copy: int = 16,
) -> List[Tuple[Any, ...]]:
    """COPY/ADD records: ("COPY", src_off, length) or ("ADD", enc, payload).

    With LZ4 enabled, literals are split so that each ADD decodes to at most
    `lz4_window` bytes, the device's LZ4 buffer. If the records would not fit
    the header's u16 count, short COPY runs are folded into the literals
    (doubling the minimum COPY length) until they do.
    """
    if lz4_window < 1:
        raise ValueError("lz4_window must be at least 1")
    while True:
        records: List[Tuple[Any, ...]] = []
        for op in build_copyadd_ops(base, target, min_copy=min_copy):
            if op[0] == "COPY":
                records.append(op)
                continue
            literal = op[1]
            step = lz4_window if use_lz4 else len(literal)
            for s in range(0, len(literal), step):
                records.append(("ADD", *_encode_add(literal[s : s + step], use_lz4)))
        if len(records) <= MAX_RECORDS:
            return records
        if min_copy > len(target):
            raise ValueError("the target needs more than 65,535 records even without COPY")
        min_copy *= 2


def _rle_decoded_len(payload: bytes) -> int:
    if len(payload) % 2:
        raise ValueError("malformed RLE payload (odd length)")
    return sum(payload[i] or 256 for i in range(0, len(payload), 2))


def parse_records(buf: bytes, lz4_window: Optional[int] = None) -> List[Tuple[Any, ...]]:
    """Check a whole COPY/ADD patch and return its records.

    Records come back as ("COPY", None, (src_off, length)) or
    ("ADD", enc, payload). Checks the trailer CRC first, then the header
    (algo, flags), then every record: varints, COPY ranges against base_len,
    ADD encodings and lengths, and that the decoded output is exactly
    target_len. With `lz4_window`, also that every LZ4 ADD decodes to at most
    that many bytes. Raises ValueError on any problem.
    """
    hs = struct.calcsize(HDR_FMT)
    if len(buf) < hs + 4:
        raise ValueError("truncated: shorter than header and trailer")
    (v, algo, n, base_len, target_len, _bc, _tc, meta_len, flags) = struct.unpack(HDR_FMT, buf[:hs])
    if v != FORMAT_VERSION or not flags & FLAG_RECORDS:
        raise ValueError(f"not a COPY/ADD patch (v={v}, flags=0x{flags:04x})")
    (crc,) = struct.unpack("<I", buf[-4:])
    if zlib.crc32(buf[:-4]) & 0xFFFFFFFF != crc:
        raise ValueError("patch CRC mismatch")
    if algo != ALGO_CRC32:
        raise ValueError(f"the COPY/ADD format needs algo CRC32, got {algo}")
    if flags != FLAG_COPYADD | FLAG_RECORDS:
        raise ValueError(f"unsupported flags 0x{flags:04x}")
    end = len(buf) - 4
    pos = hs + meta_len
    if pos > end:
        raise ValueError("truncated: metadata runs past the records")

    records: List[Tuple[Any, ...]] = []
    produced = 0
    for i in range(n):
        if pos >= end:
            raise ValueError(f"truncated: record {i} missing")
        op = buf[pos]
        pos += 1
        if op == OP_COPY:
            src, pos = decode_varint(buf, pos, end)
            length, pos = decode_varint(buf, pos, end)
            if length > base_len or src > base_len - length:
                raise ValueError(f"COPY record {i} reads past the base")
            records.append(("COPY", None, (src, length)))
            produced += length
        elif op == OP_ADD:
            if pos >= end:
                raise ValueError(f"truncated: ADD record {i}")
            enc = buf[pos]
            pos += 1
            length, pos = decode_varint(buf, pos, end)
            if length > end - pos:
                raise ValueError(f"truncated: ADD record {i} payload")
            payload = bytes(buf[pos : pos + length])
            pos += length
            if enc == ENC_RAW:
                produced += length
            elif enc == ENC_RLE:
                produced += _rle_decoded_len(payload)
            elif enc == ENC_LZ4:
                produced += _lz4_decoded_len(payload, lz4_window)
            else:
                raise ValueError(f"unknown ADD encoding {enc} in record {i}")
            records.append(("ADD", enc, payload))
        else:
            raise ValueError(f"unknown op {op} in record {i}")
    if pos != end:
        raise ValueError(f"trailing bytes after the records ({end - pos})")
    if produced != target_len:
        raise ValueError(f"records produce {produced} bytes, target_len is {target_len}")
    return records


def _lz4_decoded_len(payload: bytes, window: Optional[int]) -> int:
    try:
        import lz4.block as lzb
    except Exception as e:  # pragma: no cover - optional dependency
        raise ValueError("the lz4 package is needed to check LZ4 records") from e
    try:
        out = lzb.decompress(payload, uncompressed_size=window or MAX_CHUNK_LEN)
    except Exception as e:
        raise ValueError(f"LZ4 record does not decode within the window: {e}") from e
    return len(out)


def write_records_patch(
    out_path: str,
    base: bytes,
    target: bytes,
    meta: bytes = b"",
    use_lz4: bool = False,
    lz4_window: int = 4096,
) -> List[Tuple[Any, ...]]:
    """Write a COPY/ADD patch atomically: built, re-parsed, then renamed into
    place."""
    records = build_records(base, target, use_lz4=use_lz4, lz4_window=lz4_window)
    if len(meta) > 0xFFFF:
        raise ValueError(f"metadata too large ({len(meta)} bytes); meta_len is u16")
    base_chk = struct.pack("<I", zlib.crc32(base) & 0xFFFFFFFF) + b"\x00" * 28
    tgt_chk = struct.pack("<I", zlib.crc32(target) & 0xFFFFFFFF) + b"\x00" * 28
    body = bytearray(
        struct.pack(
            HDR_FMT,
            FORMAT_VERSION,
            ALGO_CRC32,
            len(records),
            len(base),
            len(target),
            base_chk,
            tgt_chk,
            len(meta),
            FLAG_COPYADD | FLAG_RECORDS,
        )
    )
    body += meta
    for rec in records:
        if rec[0] == "COPY":
            body += bytes([OP_COPY]) + encode_varint(rec[1]) + encode_varint(rec[2])
        else:
            _, enc, payload = rec
            body += bytes([OP_ADD, enc]) + encode_varint(len(payload)) + payload
    body += struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)

    tmp = out_path + ".tmp"
    try:
        with open(tmp, "wb") as f:
            f.write(body)
        validate_patch_file(tmp, expected_chunks=len(records), lz4_window=lz4_window)
        os.replace(tmp, out_path)
    except BaseException:
        if os.path.exists(tmp):
            os.remove(tmp)
        raise
    return records


# --------------------------------------------------------------------------- #
#                             Metadata (TLV)                                  #
# --------------------------------------------------------------------------- #


def tlv(tag: int, payload: bytes) -> bytes:
    """Build a single TLV record.

    Layout:
        [tag: u8][len: u8][value: len bytes]

    Args:
        tag:     TLV tag (0..255).
        payload: Value bytes; must be <=255 bytes long.

    Returns:
        Encoded TLV record.

    Raises:
        ValueError: If payload is too large (>255 bytes).
    """
    if len(payload) > 255:
        raise ValueError("TLV payload too large (>255 bytes)")
    return struct.pack("<BB", tag & 0xFF, len(payload)) + payload


# --------------------------------------------------------------------------- #
#                         Debug / header inspection                           #
# --------------------------------------------------------------------------- #


def validate_patch_file(path: str, expected_chunks: int, lz4_window: Optional[int] = None) -> None:
    """Re-parse a written patch and confirm it is internally consistent.

    Handles every format PatchGen writes: COPY/ADD (see parse_records), old
    COPY/ADD (see validate_copyadd_file) and positional chunks, for which it
    walks the chunk records. Checks that the declared record count matches what
    is present and that the file is consumed exactly (no short or trailing
    bytes). Raises ValueError on any inconsistency.
    """
    with open(path, "rb") as f:
        buf = f.read()
    hs = struct.calcsize(HDR_FMT)
    if len(buf) < hs:
        raise ValueError("patch shorter than header")
    (v, algo, chunks_n, _bl, _tl, _bc, _tc, meta_len, flags) = struct.unpack(HDR_FMT, buf[:hs])
    if flags & FLAG_RECORDS:
        parse_records(buf, lz4_window=lz4_window)
        if chunks_n != expected_chunks:
            raise ValueError(f"header records={chunks_n} != written {expected_chunks}")
        return
    if flags & FLAG_COPYADD:
        validate_copyadd_file(path, expected_chunks)
        return
    if chunks_n != expected_chunks:
        raise ValueError(f"header chunks_n={chunks_n} != written {expected_chunks}")
    has_crc = 1 if algo == ALGO_CRC32 else 0
    pos = hs + meta_len
    cs = struct.calcsize(CHUNK_FMT)
    for i in range(chunks_n):
        if pos + cs > len(buf):
            raise ValueError(f"truncated chunk header at idx {i}")
        _off, ln, _enc, _hc = struct.unpack(CHUNK_FMT, buf[pos : pos + cs])
        pos += cs + (4 if has_crc else 0) + ln
        if pos > len(buf):
            raise ValueError(f"truncated chunk payload at idx {i}")
    if pos != len(buf):
        raise ValueError(f"trailing bytes after chunks ({len(buf) - pos})")


def validate_copyadd_file(path: str, expected_ops: int) -> None:
    """Re-parse a written COPY/ADD patch and confirm it is internally consistent.

    Checks the COPY/ADD flag, that the header's op count matches what is
    present, that every op is complete, and that the file is consumed exactly.
    Raises ValueError on any inconsistency.
    """
    with open(path, "rb") as f:
        buf = f.read()
    hs = struct.calcsize(HDR_FMT)
    if len(buf) < hs:
        raise ValueError("patch shorter than header")
    (_v, algo, ops_n, _bl, _tl, _bc, _tc, meta_len, flags) = struct.unpack(HDR_FMT, buf[:hs])
    if not flags & FLAG_COPYADD:
        raise ValueError("COPY/ADD flag not set")
    if ops_n != expected_ops:
        raise ValueError(f"header ops={ops_n} != written {expected_ops}")
    has_crc = algo == ALGO_CRC32
    pos = hs + meta_len
    for i in range(ops_n):
        if pos >= len(buf):
            raise ValueError(f"truncated op at idx {i}")
        if buf[pos] == OP_COPY:
            pos += 9  # op, src u32, len u32
        elif buf[pos] == OP_ADD:
            if pos + 6 > len(buf):
                raise ValueError(f"truncated ADD header at idx {i}")
            (ln,) = struct.unpack("<I", buf[pos + 2 : pos + 6])
            pos += 6 + (4 if has_crc else 0) + ln
        else:
            raise ValueError(f"unknown op {buf[pos]} at idx {i}")
        if pos > len(buf):
            raise ValueError(f"truncated op at idx {i}")
    if pos != len(buf):
        raise ValueError(f"trailing bytes after ops ({len(buf) - pos})")


def debug_print_patch_header(path: str) -> None:
    """Read and pretty-print the TinyMLDelta patch header.

    This is intended for debugging from the CLI and from the POSIX demo
    (via run_demo.sh / verify_flash.py).

    Args:
        path: Path to the .tmd patch file.
    """
    try:
        with open(path, "rb") as f:
            hdr_bytes = f.read(struct.calcsize(HDR_FMT))
    except OSError as e:
        print(f"[TinyMLDelta] Failed to open patch for header debug: {path} ({e})")
        return

    if len(hdr_bytes) < struct.calcsize(HDR_FMT):
        print(f"[TinyMLDelta] Patch too small to contain header: {path}")
        return

    v, algo, chunks_n, base_len, target_len, base_chk, tgt_chk, meta_len, flags = struct.unpack(
        HDR_FMT, hdr_bytes
    )

    # Print a short hex dump of the first 16 bytes
    first16 = " ".join(f"{b:02x}" for b in hdr_bytes[:16])

    print("[TinyMLDelta] Patch header debug:")
    print(f"  file       : {path}")
    print(f"  first16    : {first16}")
    print(f"  v          : {v}")
    print(f"  algo       : {algo}  (0=NONE, 1=CRC32)")
    print(f"  chunks_n   : {chunks_n}")
    print(f"  base_len   : {base_len}")
    print(f"  target_len : {target_len}")
    print(f"  meta_len   : {meta_len}")
    print(f"  flags      : 0x{flags:04x}")


# --------------------------------------------------------------------------- #
#                              Main entry point                               #
# --------------------------------------------------------------------------- #


def main() -> None:
    """CLI entry point for TinyMLDelta patch generator.

    It:
      1) Reads the base and target model bytes.
      2) Optionally derives TFLite metadata (arena, ABI, opset, I/O hash) and
         applies manual metadata overrides.
      3) With --copy-add, writes a COPY/ADD opcode stream; otherwise computes
         byte-level diffs (merging nearby runs) for a positional patch.
      4) Encodes everything into the TinyMLDelta patch wire format.
    """
    ap = argparse.ArgumentParser(description="TinyMLDelta patch generator (TFLite-first).")
    ap.add_argument("base", help="base .tflite path (or any binary)")
    ap.add_argument("target", help="target .tflite path (or any binary)")
    ap.add_argument("out", help="output patch file path")
    ap.add_argument(
        "--algo",
        choices=["none", "crc32"],
        default="crc32",
        help="header digest mode (default: crc32)",
    )
    ap.add_argument(
        "--merge-gap",
        type=int,
        default=16,
        help="merge diffs closer than this many bytes",
    )
    ap.add_argument(
        "--format",
        choices=["positional", "copyadd"],
        default="positional",
        help="patch format (default positional). copyadd is COPY/ADD records with varint fields, "
        "RAW/RLE/LZ4 ADD payloads and a whole-patch CRC; the device core does "
        "not apply it yet",
    )
    ap.add_argument(
        "--copy-add",
        action="store_true",
        help="emit a COPY/ADD opcode stream (structure-aware; handles offset "
        "shifts/growth; device needs TMD_FEAT_COPYADD)",
    )
    ap.add_argument(
        "--lz4",
        action="store_true",
        help="enable LZ4 chunk encoding (device needs TMD_FEAT_LZ4TINY)",
    )
    ap.add_argument(
        "--lz4-window",
        type=int,
        default=4096,
        help="max decoded bytes per LZ4 chunk (must be <= device TMD_LZ4_WINDOW)",
    )
    ap.add_argument(
        "--min-chunk",
        type=int,
        default=8,
        help="coalesce tiny diffs into their predecessor if nearby",
    )

    # Auto metadata from the target TFLite model
    ap.add_argument(
        "--auto-meta",
        action="store_true",
        help="derive TLVs from target .tflite using tinymldelta_meta_compute.py",
    )
    ap.add_argument(
        "--arena-factor",
        type=float,
        default=1.4,
        help="heuristic multiplier for arena estimate; 0=disable",
    )

    # Manual overrides (take precedence over auto-meta)
    ap.add_argument(
        "--req-arena",
        type=int,
        default=None,
        help="required tensor arena bytes for target model (u32)",
    )
    ap.add_argument(
        "--tflm-abi",
        type=int,
        default=None,
        help="required TFLM ABI/schema version (u16)",
    )
    ap.add_argument(
        "--opset-hash",
        type=lambda x: int(x, 0),
        default=None,
        help="required opset hash (u32, e.g. 0x1234abcd)",
    )
    ap.add_argument(
        "--io-hash",
        type=lambda x: int(x, 0),
        default=None,
        help="I/O shape/type hash (u32)",
    )

    args = ap.parse_args()
    if args.format == "copyadd" and args.algo != "crc32":
        ap.error("--format copyadd needs --algo crc32: its digests and trailer are CRC-32")
    if args.lz4_window < 1:
        ap.error("--lz4-window must be at least 1")
    if args.format == "positional" and args.copy_add and args.lz4:
        ap.error(
            "--lz4 encodes positional chunks; COPY/ADD patches carry RAW ADD "
            "payloads, so it cannot be combined with --copy-add"
        )

    # 1) Load models
    with open(args.base, "rb") as f:
        base = f.read()
    with open(args.target, "rb") as f:
        target = f.read()

    # 2) Metadata. Auto metadata (TFLite-aware), if requested
    auto_req_arena = auto_abi = auto_opset = auto_io = None
    if args.auto_meta:
        if compute_from_tflite is None:
            print(
                "[TinyMLDelta] Warning: auto-meta requested but "
                "tinymldelta_meta_compute.compute_from_tflite() is unavailable."
            )
        else:
            try:
                auto_abi, auto_opset, auto_io, auto_req_arena = compute_from_tflite(
                    args.target,
                    None
                    if args.arena_factor is None or args.arena_factor <= 0
                    else float(args.arena_factor),
                )
            except Exception as e:
                print(f"[TinyMLDelta] Auto-metadata unavailable: {e}")
                auto_req_arena = auto_abi = auto_opset = auto_io = None

    #    Manual overrides take precedence over auto-meta
    req_arena = args.req_arena if args.req_arena is not None else (auto_req_arena or 0)
    tflm_abi = args.tflm_abi if args.tflm_abi is not None else (auto_abi or 0)
    opset = args.opset_hash if args.opset_hash is not None else (auto_opset or 0)
    io_hash = args.io_hash if args.io_hash is not None else (auto_io or 0)

    #    Build the TLVs. Both patch formats carry them.
    meta = bytearray()
    if req_arena and req_arena > 0:
        meta += tlv(TMD_META_REQ_ARENA_BYTES, struct.pack("<I", int(req_arena)))
    if tflm_abi and tflm_abi > 0:
        meta += tlv(TMD_META_TFLM_ABI, struct.pack("<H", int(tflm_abi & 0xFFFF)))
    if opset and opset > 0:
        meta += tlv(TMD_META_OPSET_HASH, struct.pack("<I", int(opset & 0xFFFFFFFF)))
    if io_hash and io_hash > 0:
        meta += tlv(TMD_META_IO_HASH, struct.pack("<I", int(io_hash & 0xFFFFFFFF)))

    # 3) The COPY/ADD format: COPY/ADD records, compressed ADD payloads.
    if args.format == "copyadd":
        use_lz4 = args.lz4 and lz4_compress is not None
        if args.lz4 and not use_lz4:
            print(
                "[TinyMLDelta] Warning: --lz4 requested but the lz4 package is "
                "unavailable; ADD payloads use RAW/RLE."
            )
        records = write_records_patch(
            args.out,
            base,
            target,
            meta=bytes(meta),
            use_lz4=use_lz4,
            lz4_window=args.lz4_window,
        )
        n_copy = sum(1 for r in records if r[0] == "COPY")
        print(f"TinyMLDelta COPY/ADD patch written: {args.out}")
        print(
            f"Records: {len(records)}  (COPY={n_copy}, ADD={len(records) - n_copy})  "
            f"Meta: {len(meta)} bytes"
        )
        debug_print_patch_header(args.out)
        _print_auto_meta(args, req_arena, tflm_abi, opset, io_hash)
        return

    # 3b) Old COPY/ADD opcode-stream mode (structure-aware) is a separate write
    # path.
    if args.copy_add:
        ops = write_copyadd_patch(args.out, base, target, args.algo, meta=bytes(meta))
        n_copy = sum(1 for o in ops if o[0] == "COPY")
        n_add = len(ops) - n_copy
        print(f"TinyMLDelta COPY/ADD patch written: {args.out}")
        print(f"Ops: {len(ops)}  (COPY={n_copy}, ADD={n_add})  Meta: {len(meta)} bytes")
        debug_print_patch_header(args.out)
        _print_auto_meta(args, req_arena, tflm_abi, opset, io_hash)
        return

    # 4) Positional patch: compute raw diffs
    diffs = find_diffs(base, target, merge_gap=args.merge_gap)

    # 5) Coalesce very small diffs into their predecessor if close enough
    coalesced: List[Tuple[int, bytes]] = []
    for off, data in diffs:
        if (
            coalesced
            and (len(data) < args.min_chunk)
            and (off <= coalesced[-1][0] + len(coalesced[-1][1]) + args.merge_gap)
        ):
            prev_off, prev_data = coalesced[-1]
            gap = target[prev_off + len(prev_data) : off]
            coalesced[-1] = (prev_off, prev_data + gap + data)
        else:
            coalesced.append((off, data))
    diffs = coalesced

    # 6) Header digests
    if args.algo == "crc32":
        base_chk = struct.pack("<I", zlib.crc32(base) & 0xFFFFFFFF) + b"\x00" * 28
        tgt_chk = struct.pack("<I", zlib.crc32(target) & 0xFFFFFFFF) + b"\x00" * 28
        algo = ALGO_CRC32
        chunk_has_crc = 1
    else:
        base_chk = b"\x00" * 32
        tgt_chk = b"\x00" * 32
        algo = ALGO_NONE
        chunk_has_crc = 0

    v = 1
    meta_len = len(meta)
    flags = 0

    # 7) Encode chunks with optional RLE.
    #    The chunk `len` field is uint16, so a single encoded payload may not
    #    exceed 65535 bytes. Split large diff regions into <=64 KB sub-chunks
    #    (each written contiguously at off + sub-offset) before encoding.
    use_lz4 = args.lz4 and lz4_compress is not None
    if args.lz4 and lz4_compress is None:
        print(
            "[TinyMLDelta] Warning: --lz4 requested but the lz4 package is "
            "unavailable; falling back to RAW/RLE."
        )
    # When LZ4 is on, split to the LZ4 window so each block fits the device's
    # decode buffer; otherwise split to the uint16 chunk-length cap.
    split_win = min(args.lz4_window, MAX_CHUNK_LEN) if use_lz4 else MAX_CHUNK_LEN

    chunks = []
    for off, raw in diffs:
        for s in range(0, len(raw), split_win):
            seg = raw[s : s + split_win]
            enc, data = ENC_RAW, seg  # candidate: raw
            rle = rle_encode(seg)
            if len(rle) < len(data):  # candidate: RLE
                enc, data = ENC_RLE, rle
            if use_lz4 and lz4_compress is not None:  # candidate: LZ4
                lz = lz4_compress(seg)
                if lz is not None and len(lz) < len(data) and len(lz) <= MAX_CHUNK_LEN:
                    enc, data = ENC_LZ4, lz
            chunks.append((off + s, enc, data))

    # 8) Write final patch atomically: build into a temp file, validate it
    #    re-parses cleanly, then os.replace() onto the destination. A crash or
    #    encoding error never leaves a truncated/corrupt patch at args.out.
    tmp_out = args.out + ".tmp"
    try:
        with open(tmp_out, "wb") as out:
            hdr = struct.pack(
                HDR_FMT,
                v,
                algo,
                len(chunks),
                len(base),
                len(target),
                base_chk,
                tgt_chk,
                meta_len,
                flags,
            )
            out.write(hdr)
            if meta_len:
                out.write(meta)
            for off, enc, data in chunks:
                if len(data) > MAX_CHUNK_LEN:
                    raise ValueError(f"chunk payload {len(data)} exceeds {MAX_CHUNK_LEN}")
                chdr = struct.pack(CHUNK_FMT, off, len(data), enc, chunk_has_crc)
                out.write(chdr)
                if chunk_has_crc:
                    out.write(struct.pack("<I", zlib.crc32(data) & 0xFFFFFFFF))
                out.write(data)
        validate_patch_file(tmp_out, expected_chunks=len(chunks))
        os.replace(tmp_out, args.out)
    except BaseException:
        if os.path.exists(tmp_out):
            os.remove(tmp_out)
        raise

    print(f"TinyMLDelta patch written: {args.out}")
    print(
        f"Chunks: {len(chunks)}  "
        f"Encoded bytes: {sum(len(d) for _, _, d in chunks)}  "
        f"Meta: {meta_len} bytes"
    )

    # 9) Debug header dump (so you can see what runtime will parse)
    debug_print_patch_header(args.out)

    _print_auto_meta(args, req_arena, tflm_abi, opset, io_hash)


def _print_auto_meta(args: Any, req_arena: int, tflm_abi: int, opset: int, io_hash: int) -> None:
    """Report the metadata values --auto-meta resolved to."""
    if args.auto_meta:
        print(
            f"Auto-meta (resolved): req_arena={req_arena} bytes, "
            f"tflm_abi={tflm_abi}, opset_hash=0x{opset:08x}, io_hash=0x{io_hash:08x}"
        )


if __name__ == "__main__":
    main()
