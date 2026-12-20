#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file tinymldelta_patchgen.py
@brief TinyMLDelta — TFLite-first patch generator with optional metadata TLVs.
@author Felix Galindo
@license Apache-2.0

This tool computes a compact binary patch between a "base" and "target"
TFLite model (or any pair of binary blobs) and emits a TinyMLDelta patch
file in one of two wire formats (docs/wire-format.md):

  [header] [TLVs...] [COPY/ADD records...] [CRC-32]  (COPY/ADD, the default)
  [header] [TLVs...] [chunk headers + data...]       (--format positional)

Where:

  - The header (tmd_hdr_t) encodes version, digest algorithm, model lengths,
    and digests of base/target.

  - The TLV metadata block lets the device check the target against the
    firmware (guardrails):
        * required tensor arena bytes (an estimate)
        * TFLite schema version
        * opset hash
        * I/O hash
    PatchGen derives them from a TFLite target when the tflite package is
    installed, and prints what it wrote.

  - A COPY/ADD patch rebuilds the target in order: COPY takes a run of the base,
    ADD supplies new bytes (RAW, RLE or LZ4). One CRC-32 covers the whole
    patch. The device needs TMD_FEAT_COPYADD (the default), and it works on
    NOR flash.

  - A positional chunk describes a byte run to overwrite at a given
    offset, with optional RLE or LZ4 compression and a per-chunk CRC32. It
    needs RAM-like storage and a device built with TMD_FEAT_LEGACY_CHUNKS.

Usage (basic):
    python3 tinymldelta_patchgen.py base.tflite target.tflite patch.tmd

Capacity:
    --slot-size BYTES      refuse a base or target larger than the device's slot

Metadata:
    --no-meta              do not derive metadata from the target
    --auto-meta            fail unless metadata can be derived
    --arena-factor F       scale the arena estimate (0 leaves it out)

Explicit values (take precedence over derived ones, also with --no-meta):
    --req-arena BYTES
    --tflm-abi VERSION
    --opset-hash 0x1234abcd
    --io-hash 0xdeadbeef

Operator list (written only when asked, also with --no-meta):
    --opset-list           the target's operators and versions, from TFLite
    --opset-list 3:5,9:12  these builtin codes and versions
"""

import argparse
import os
import struct
import sys
import zlib
from typing import AbstractSet, Any, Callable, Dict, List, Optional, Sequence, Tuple

# The TFLite metadata extractor sits beside this file. Without it, or without
# the tflite package it needs, PatchGen writes no derived metadata and says so.
try:
    from tinymldelta_meta_compute import (
        compute_from_tflite,
        opset_list_from_tflite,
        tflite_available,
    )
except ImportError:  # pragma: no cover - only when the file is copied alone
    compute_from_tflite = None  # type: ignore[assignment]
    opset_list_from_tflite = None  # type: ignore[assignment]

    def tflite_available() -> bool:
        return False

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

# Header flag bit 0: the body is COPY/ADD records (set in every COPY/ADD patch)
# instead of positional overwrite chunks.
FLAG_COPYADD = 0x0001
OP_ADD = 0  # ADD: new bytes at the cursor
OP_COPY = 1  # COPY: a run of the base at the cursor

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
TMD_META_OPSET_LIST = 0x07

#: Entries of OPSET_LIST that fit one TLV: 255 value bytes, 3 bytes each.
OPSET_LIST_MAX = 85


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
    parse_metadata(buf[hs:pos])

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


#: The FlatBuffers file identifier of a TFLite model, at bytes 4 to 7.
TFLITE_FILE_ID = b"TFL3"

#: Metadata values by name: (name, TLV tag, TLV name, printed in hex).
META_FIELDS = (
    ("req_arena", TMD_META_REQ_ARENA_BYTES, "REQ_ARENA_BYTES", False),
    ("tflm_abi", TMD_META_TFLM_ABI, "TFLM_ABI", False),
    ("opset_hash", TMD_META_OPSET_HASH, "OPSET_HASH", True),
    ("io_hash", TMD_META_IO_HASH, "IO_HASH", True),
)


class MetadataUnavailable(Exception):
    """No metadata can be derived from the target; the message says why."""


def is_tflite(data: bytes) -> bool:
    """True when data carries the TFLite FlatBuffers file identifier."""
    return len(data) >= 8 and data[4:8] == TFLITE_FILE_ID


def derive_metadata(
    target_path: str, target: bytes, arena_factor: Optional[float] = 1.4
) -> Dict[str, int]:
    """Metadata values read from a TFLite target, by name (see META_FIELDS).

    req_arena is an estimate: the size of every non-constant tensor times
    arena_factor, or 0 when the factor is None or 0. Raises MetadataUnavailable
    when the target is not a TFLite model or the tflite package is missing; a
    TFLite model the parser cannot read raises the parser's own error.
    """
    if not is_tflite(target):
        raise MetadataUnavailable("the target is not a TFLite model")
    if compute_from_tflite is None or not tflite_available():
        raise MetadataUnavailable("the tflite package is not installed: pip install tflite")
    factor = float(arena_factor) if arena_factor and arena_factor > 0 else None
    abi, opset, io_hash, arena = compute_from_tflite(target_path, factor)
    return {"req_arena": arena, "tflm_abi": abi, "opset_hash": opset, "io_hash": io_hash}


def derive_opset_list(target_path: str, target: bytes) -> List[Tuple[int, int]]:
    """The (builtin code, version) list for OPSET_LIST, from a TFLite target.

    Raises MetadataUnavailable when the target is not a TFLite model or the
    tflite package is missing.
    """
    if not is_tflite(target):
        raise MetadataUnavailable("the target is not a TFLite model")
    if opset_list_from_tflite is None or not tflite_available():
        raise MetadataUnavailable("the tflite package is not installed: pip install tflite")
    ops: List[Tuple[int, int]] = opset_list_from_tflite(target_path)
    return ops


def parse_opset_list(text: str) -> List[Tuple[int, int]]:
    """Comma-separated CODE:VERSION pairs (decimal, or 0x hex) as (code,
    version) in increasing code order. Raises ValueError on a malformed pair,
    a code twice, or a value outside the wire field."""
    out: Dict[int, int] = {}
    for item in text.split(","):
        parts = item.split(":")
        try:
            if len(parts) != 2:
                raise ValueError
            code, version = int(parts[0], 0), int(parts[1], 0)
        except ValueError:
            raise ValueError(f"'{item}' is not CODE:VERSION") from None
        if code in out:
            raise ValueError(f"operator {code} twice")
        out[code] = version
    return sorted(out.items())


def encode_opset_list(ops: Sequence[Tuple[int, int]]) -> bytes:
    """The OPSET_LIST TLV: one [code u16][version u8] entry per operator, in
    increasing code order. Raises ValueError when a value does not fit its
    field or the list does not fit one TLV."""
    if len(ops) > OPSET_LIST_MAX:
        raise ValueError(f"at most {OPSET_LIST_MAX} operators fit one tag ({len(ops)} given)")
    value = bytearray()
    for code, version in sorted(ops):
        if not 0 <= code <= 0xFFFF:
            raise ValueError(f"builtin code {code} is outside 0 to 65535")
        if not 0 <= version <= 0xFF:
            raise ValueError(f"version {version} of operator {code} is outside 0 to 255")
        value += struct.pack("<HB", code, version)
    return tlv(TMD_META_OPSET_LIST, bytes(value))


def describe_metadata(
    values: Dict[str, Any],
    explicit: AbstractSet[str],
    derived: Dict[str, int],
    why_none: str,
) -> str:
    """What encode_metadata(**values) writes, one TLV per line, and where each
    value came from: given on the command line (the names in `explicit`) or
    derived from the model. `why_none` says why nothing was derived."""
    lines = []
    for name, _tag, label, as_hex in META_FIELDS:
        v = values[name]
        if v is None:
            continue
        shown = f"0x{v:08x}" if as_hex else str(v)
        if name in explicit:
            source = "given"
        elif name == "req_arena":
            source = "estimated from the model; --req-arena sets it"
        else:
            source = "from the model"
        lines.append(f"  {label:<15} = {shown:<10}  {source}")
    ops = values.get("opset_list")
    if ops is not None:
        source = "given" if "opset_list" in explicit else "from the model"
        lines.append(f"  {'OPSET_LIST':<15} = {len(ops)} operators  {source}")
    if not lines:
        return f"Metadata: none ({why_none})"
    size = len(encode_metadata(**values))
    head = f"Metadata ({size} bytes):"
    if not derived:
        lines.append(f"  nothing derived: {why_none}")
    return "\n".join([head] + lines)


#: Value length of each tag the device core interprets.
META_VALUE_LEN = {
    TMD_META_REQ_ARENA_BYTES: 4,
    TMD_META_TFLM_ABI: 2,
    TMD_META_OPSET_HASH: 4,
    TMD_META_IO_HASH: 4,
}


def parse_metadata(meta: bytes) -> Dict[int, bytes]:
    """The standard TLVs of a metadata block, as {tag: value}.

    Applies the device core's rules (docs/wire-format.md): the block is a whole
    number of [tag][len][value] entries, and each standard tag (1-4) has its
    exact length and appears at most once; OPSET_LIST (7) is a whole number
    of 3-byte entries, at most once. Other tags are skipped. Raises
    ValueError where the core would reject the patch.
    """
    out: Dict[int, bytes] = {}
    i = 0
    while i < len(meta):
        if len(meta) - i < 2:
            raise ValueError("metadata truncated inside a TLV header")
        tag, ln = meta[i], meta[i + 1]
        i += 2
        if ln > len(meta) - i:
            raise ValueError(f"metadata truncated: TLV tag {tag} runs past meta_len")
        value = meta[i : i + ln]
        i += ln
        if tag == TMD_META_OPSET_LIST:
            if ln % 3:
                raise ValueError(f"metadata TLV tag {tag} is not a multiple of 3 bytes ({ln})")
            if tag in out:
                raise ValueError(f"metadata TLV tag {tag} repeated")
            out[tag] = value
            continue
        want = META_VALUE_LEN.get(tag)
        if want is None:
            continue
        if ln != want:
            raise ValueError(f"metadata TLV tag {tag} has the wrong length ({ln}, not {want})")
        if tag in out:
            raise ValueError(f"metadata TLV tag {tag} repeated")
        out[tag] = value
    return out


def encode_metadata(
    req_arena: Optional[int] = None,
    tflm_abi: Optional[int] = None,
    opset_hash: Optional[int] = None,
    io_hash: Optional[int] = None,
    opset_list: Optional[Sequence[Tuple[int, int]]] = None,
) -> bytes:
    """The metadata TLVs for these values; None leaves a TLV out, and 0 is
    written like any other value. Raises ValueError for a value that does not
    fit its field, rather than truncate it, and for a list encode_opset_list()
    refuses."""
    values = {
        "req_arena": req_arena,
        "tflm_abi": tflm_abi,
        "opset_hash": opset_hash,
        "io_hash": io_hash,
    }
    meta = bytearray()
    for name, tag, label, _as_hex in META_FIELDS:
        v = values[name]
        if v is None:
            continue
        width = META_VALUE_LEN[tag]
        if not 0 <= v < 1 << (8 * width):
            raise ValueError(f"{label} {v} does not fit in {8 * width} bits")
        meta += tlv(tag, int(v).to_bytes(width, "little"))
    if opset_list is not None:
        meta += encode_opset_list(opset_list)
    return bytes(meta)


def _uint_arg(bits: int) -> Callable[[str], int]:
    """An argparse type: an integer (decimal, or 0x hex) that fits in `bits`."""

    def parse(text: str) -> int:
        try:
            v = int(text, 0)
        except ValueError:
            raise argparse.ArgumentTypeError(f"{text!r} is not an integer") from None
        if not 0 <= v < 1 << bits:
            raise argparse.ArgumentTypeError(f"{text} does not fit in {bits} bits")
        return v

    return parse


# --------------------------------------------------------------------------- #
#                             Positional writer                               #
# --------------------------------------------------------------------------- #


def build_positional_chunks(
    base: bytes,
    target: bytes,
    use_lz4: bool,
    lz4_window: int,
    merge_gap: int = 16,
    min_chunk: int = 8,
) -> List[Tuple[int, int, bytes]]:
    """The positional chunks (offset, encoding, payload) that turn base into target.

    Nearby diffs are merged, very small ones are folded into their predecessor,
    and each region is split to fit the u16 chunk length (or the LZ4 window when
    LZ4 is on). Each piece takes the smallest of RAW, RLE and (with use_lz4) LZ4.
    """
    diffs = find_diffs(base, target, merge_gap=merge_gap)

    # Coalesce very small diffs into their predecessor if close enough
    coalesced: List[Tuple[int, bytes]] = []
    for off, data in diffs:
        if (
            coalesced
            and (len(data) < min_chunk)
            and (off <= coalesced[-1][0] + len(coalesced[-1][1]) + merge_gap)
        ):
            prev_off, prev_data = coalesced[-1]
            gap = target[prev_off + len(prev_data) : off]
            coalesced[-1] = (prev_off, prev_data + gap + data)
        else:
            coalesced.append((off, data))

    # The chunk `len` field is uint16, so a single encoded payload may not
    # exceed 65535 bytes. Split large diff regions into <=64 KB sub-chunks
    # (each written contiguously at off + sub-offset) before encoding. When LZ4
    # is on, split to the LZ4 window so each block fits the device's decode
    # buffer.
    split_win = min(lz4_window, MAX_CHUNK_LEN) if use_lz4 else MAX_CHUNK_LEN

    chunks = []
    for off, raw in coalesced:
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
    return chunks


def write_positional_patch(
    out_path: str,
    base: bytes,
    target: bytes,
    chunks: List[Tuple[int, int, bytes]],
    meta: bytes = b"",
    algo: int = ALGO_CRC32,
) -> None:
    """Write a positional patch atomically.

    The patch is built in a temporary file, re-parsed (validate_patch_file),
    then renamed onto out_path, so a crash or encoding error never leaves a
    truncated or corrupt patch there. With ALGO_CRC32 the header carries CRC-32
    digests and each chunk a CRC of its payload.
    """
    if algo == ALGO_CRC32:
        base_chk = struct.pack("<I", zlib.crc32(base) & 0xFFFFFFFF) + b"\x00" * 28
        tgt_chk = struct.pack("<I", zlib.crc32(target) & 0xFFFFFFFF) + b"\x00" * 28
        chunk_has_crc = 1
    else:
        base_chk = b"\x00" * 32
        tgt_chk = b"\x00" * 32
        chunk_has_crc = 0

    tmp_out = out_path + ".tmp"
    try:
        with open(tmp_out, "wb") as out:
            hdr = struct.pack(
                HDR_FMT,
                1,
                algo,
                len(chunks),
                len(base),
                len(target),
                base_chk,
                tgt_chk,
                len(meta),
                0,
            )
            out.write(hdr)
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
        os.replace(tmp_out, out_path)
    except BaseException:
        if os.path.exists(tmp_out):
            os.remove(tmp_out)
        raise


# --------------------------------------------------------------------------- #
#                         Debug / header inspection                           #
# --------------------------------------------------------------------------- #


def validate_patch_file(path: str, expected_chunks: int, lz4_window: Optional[int] = None) -> None:
    """Re-parse a written patch and confirm it is internally consistent.

    Handles both formats PatchGen writes: COPY/ADD (see parse_records) and
    positional chunks, for which it walks the chunk records. Checks that the
    declared record count matches what is present and that the file is
    consumed exactly (no short or trailing bytes). An old COPY/ADD patch, which
    the COPY/ADD format replaced, is rejected. Raises ValueError on any
    inconsistency.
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
        raise ValueError(
            "old COPY/ADD patches are no longer supported; the COPY/ADD format replaced them"
        )
    if chunks_n != expected_chunks:
        raise ValueError(f"header chunks_n={chunks_n} != written {expected_chunks}")
    has_crc = 1 if algo == ALGO_CRC32 else 0
    pos = hs + meta_len
    if pos > len(buf):
        raise ValueError("truncated: metadata runs past the patch")
    parse_metadata(buf[hs:pos])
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


def check_slot_capacity(base_len: int, target_len: int, slot_size: int) -> None:
    """Exit with an error when the base or target does not fit the device's slot.

    The device rejects such a patch before writing anything (base_len and
    target_len are checked against the slot), so PatchGen refuses to write it.
    """
    for name, size in (("base", base_len), ("target", target_len)):
        if size > slot_size:
            sys.exit(
                f"tinymldelta_patchgen: error: the {name} model is {size} bytes, larger "
                f"than the {slot_size}-byte slot; the device would reject the patch"
            )


# --------------------------------------------------------------------------- #
#                              Main entry point                               #
# --------------------------------------------------------------------------- #


def _build_parser() -> argparse.ArgumentParser:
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
        "--format",
        choices=["positional", "copyadd"],
        default="copyadd",
        help="patch format (default copyadd): COPY/ADD records with RAW/RLE/LZ4 ADD "
        "payloads and a whole-patch CRC (device needs TMD_FEAT_COPYADD, the "
        "default). 'positional' writes chunks in place, which need RAM-like storage "
        "and TMD_FEAT_LEGACY_CHUNKS",
    )
    # The old COPY/ADD layout was replaced; the option stays only to say so.
    ap.add_argument("--copy-add", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument(
        "--lz4",
        action="store_true",
        help="also try LZ4 for ADD payloads or positional chunks (needs the lz4 package; "
        "device needs TMD_FEAT_LZ4TINY)",
    )
    ap.add_argument(
        "--lz4-window",
        type=int,
        default=4096,
        help="max decoded bytes per LZ4 block (must be <= device TMD_LZ4_WINDOW)",
    )
    ap.add_argument(
        "--merge-gap",
        type=int,
        default=16,
        help="positional: merge diffs closer than this many bytes",
    )
    ap.add_argument(
        "--min-chunk",
        type=int,
        default=8,
        help="positional: coalesce tiny diffs into their predecessor if nearby",
    )

    ap.add_argument(
        "--slot-size",
        type=lambda x: int(x, 0),
        default=None,
        metavar="BYTES",
        help="size of the device's model slot (e.g. 0x40000); PatchGen refuses a "
        "base or target that does not fit, which the device would reject",
    )

    # Metadata derived from a TFLite target (by default, when possible)
    ap.add_argument(
        "--no-meta",
        action="store_true",
        help="do not derive metadata from the target; explicit --req-arena, "
        "--tflm-abi, --opset-hash and --io-hash values are still written",
    )
    ap.add_argument(
        "--auto-meta",
        action="store_true",
        help="fail unless metadata can be derived from the target (by default it "
        "is derived when the target is a TFLite model and the tflite package is "
        "installed)",
    )
    ap.add_argument(
        "--arena-factor",
        type=float,
        default=1.4,
        help="REQ_ARENA_BYTES estimate: the size of every non-constant tensor "
        "times this (default 1.4); 0 leaves it out. Measure the arena on the "
        "device and pass --req-arena for a real figure",
    )

    # Explicit values (take precedence over derived ones)
    ap.add_argument(
        "--req-arena",
        type=_uint_arg(32),
        default=None,
        help="required tensor arena bytes for target model (u32)",
    )
    ap.add_argument(
        "--tflm-abi",
        type=_uint_arg(16),
        default=None,
        help="TFLite schema version of the target model (u16)",
    )
    ap.add_argument(
        "--opset-hash",
        type=_uint_arg(32),
        default=None,
        help="required opset hash (u32, e.g. 0x1234abcd)",
    )
    ap.add_argument(
        "--io-hash",
        type=_uint_arg(32),
        default=None,
        help="I/O shape/type hash (u32)",
    )
    ap.add_argument(
        "--opset-list",
        nargs="?",
        const="",
        default=None,
        metavar="CODE:VERSION,...",
        help="write the OPSET_LIST tag: the operators the target uses, with their "
        "versions, read from a TFLite target, or the given builtin codes and "
        "versions. A device built with TMD_FEAT_OPSET_LIST asks its port about "
        "each before writing. Written with --no-meta too",
    )
    return ap


def main(argv: Optional[List[str]] = None) -> None:
    """CLI entry point for TinyMLDelta patch generator.

    It:
      1) Reads the base and target model bytes.
      2) Optionally derives TFLite metadata (arena, ABI, opset, I/O hash) and
         applies manual metadata overrides.
      3) Writes COPY/ADD records, or, with --format positional, positional
         chunks (write_positional_patch).
    """
    ap = _build_parser()
    args = ap.parse_args(argv)
    if args.copy_add:
        ap.error(
            "--copy-add was removed: the COPY/ADD format, the default, has "
            "compressed ADD payloads; drop the option"
        )
    if args.lz4 and lz4_compress is None:
        ap.error("--lz4 needs the lz4 package (pip install lz4)")
    if args.format == "copyadd" and args.algo != "crc32":
        ap.error("--format copyadd needs --algo crc32: its digests and trailer are CRC-32")
    if args.lz4_window < 1:
        ap.error("--lz4-window must be at least 1")
    if args.auto_meta and args.no_meta:
        ap.error("--auto-meta and --no-meta contradict each other")
    if args.slot_size is not None and args.slot_size < 1:
        ap.error("--slot-size must be at least 1")

    # 1) Load models
    with open(args.base, "rb") as f:
        base = f.read()
    with open(args.target, "rb") as f:
        target = f.read()
    if args.slot_size is not None:
        check_slot_capacity(len(base), len(target), args.slot_size)

    # 2) Metadata: derived from a TFLite target unless --no-meta; explicit
    #    values take precedence.
    derived: Dict[str, int] = {}
    why_none = "--no-meta"
    if not args.no_meta:
        try:
            derived = derive_metadata(args.target, target, args.arena_factor)
        except MetadataUnavailable as e:
            if args.auto_meta:
                sys.exit(f"tinymldelta_patchgen: error: --auto-meta: {e}")
            why_none = str(e)
        except Exception as e:  # any failure to read a file that claims to be TFLite
            sys.exit(
                f"tinymldelta_patchgen: error: cannot read metadata from {args.target} "
                f"({e}); pass --no-meta to write the patch without it"
            )
    given = {
        "req_arena": args.req_arena,
        "tflm_abi": args.tflm_abi,
        "opset_hash": args.opset_hash,
        "io_hash": args.io_hash,
    }
    # A derived 0 means the model did not give a value; an explicit 0 is written.
    values: Dict[str, Any] = {
        k: v if v is not None else (derived.get(k) or None) for k, v in given.items()
    }
    explicit = {k for k, v in given.items() if v is not None}
    try:
        if args.opset_list:
            values["opset_list"] = parse_opset_list(args.opset_list)
            explicit.add("opset_list")
        elif args.opset_list is not None:
            values["opset_list"] = derive_opset_list(args.target, target)
        meta = encode_metadata(**values)  # only the list's checks raise these
    except (ValueError, MetadataUnavailable) as e:
        sys.exit(f"tinymldelta_patchgen: error: --opset-list: {e}")

    # 3) The COPY/ADD format: COPY/ADD records, compressed ADD payloads.
    if args.format == "copyadd":
        use_lz4 = bool(args.lz4)
        records = write_records_patch(
            args.out,
            base,
            target,
            meta=meta,
            use_lz4=use_lz4,
            lz4_window=args.lz4_window,
        )
        n_copy = sum(1 for r in records if r[0] == "COPY")
        print(f"TinyMLDelta COPY/ADD patch written: {args.out}")
        print(f"Records: {len(records)}  (COPY={n_copy}, ADD={len(records) - n_copy})")
        print(describe_metadata(values, explicit, derived, why_none))
        debug_print_patch_header(args.out)
        return

    # 4) Positional patch
    use_lz4 = bool(args.lz4)
    chunks = build_positional_chunks(
        base,
        target,
        use_lz4=use_lz4,
        lz4_window=args.lz4_window,
        merge_gap=args.merge_gap,
        min_chunk=args.min_chunk,
    )
    write_positional_patch(
        args.out,
        base,
        target,
        chunks,
        meta=meta,
        algo=ALGO_CRC32 if args.algo == "crc32" else ALGO_NONE,
    )

    print(f"TinyMLDelta patch written: {args.out}")
    print(f"Chunks: {len(chunks)}  Encoded bytes: {sum(len(d) for _, _, d in chunks)}")
    print(describe_metadata(values, explicit, derived, why_none))

    # Debug header dump (so you can see what runtime will parse)
    debug_print_patch_header(args.out)


if __name__ == "__main__":
    main()
