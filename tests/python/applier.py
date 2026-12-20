"""Pure-Python reference applier for .tmd patches (test oracle).

The COPY/ADD format (docs/wire-format.md) is written independently of PatchGen's
parser, from the format description, in the order the core uses: header
sanity, whole-patch CRC, header fields, base digest, sequential build, cursor
equal to target_len, target digest.

Mirrors the C runtime semantics for positional chunks: check the base
digest, copy base, grow/shrink to target_len, then apply each chunk (verifying
CRC, decoding RLE or LZ4) at its offset, and check the result against the
target digest. Old COPY/ADD patches, which the COPY/ADD format replaced, are
rejected, as the core rejects them.

Used by the roundtrip tests to assert patch(base, target) reconstructs target
byte-exactly.

License: Apache-2.0
"""

import struct
import zlib

HDR_FMT = "<BBHII32s32sHH"
CHUNK_FMT = "<IHBb"
_HS = struct.calcsize(HDR_FMT)
_CS = struct.calcsize(CHUNK_FMT)


def _lz4_block_decode(src: bytes, limit: int = 1 << 30) -> bytes:
    """Decode a raw LZ4 block (mirrors the C runtime's tmd_lz4_block_decode).

    Raises ValueError on a malformed block or one that decodes past `limit`.
    """
    out = bytearray()
    sp, n = 0, len(src)
    try:
        while sp < n:
            token = src[sp]
            sp += 1
            litlen = token >> 4
            if litlen == 15:
                while True:
                    b = src[sp]
                    sp += 1
                    litlen += b
                    if b != 255 or litlen > limit:
                        break
            if sp + litlen > n:
                raise ValueError("LZ4 literals run past the block")
            if len(out) + litlen > limit:
                raise ValueError("LZ4 record decodes past the window")
            out += src[sp : sp + litlen]
            sp += litlen
            if sp >= n:
                break
            offset = src[sp] | (src[sp + 1] << 8)
            sp += 2
            matchlen = token & 0x0F
            if matchlen == 15:
                while True:
                    b = src[sp]
                    sp += 1
                    matchlen += b
                    if b != 255 or matchlen > limit:
                        break
            matchlen += 4
            if offset == 0 or offset > len(out):
                raise ValueError("LZ4 match offset out of range")
            # Checked before copying, so a huge match length fails at once.
            if len(out) + matchlen > limit:
                raise ValueError("LZ4 record decodes past the window")
            mp = len(out) - offset
            for _ in range(matchlen):
                out.append(out[mp])
                mp += 1
    except IndexError as e:
        raise ValueError("truncated LZ4 block") from e
    if len(out) > limit:
        raise ValueError("LZ4 record decodes past the window")
    return bytes(out)


def _rle_decode(payload: bytes) -> bytes:
    """RLE: a sequence of [count][byte], count 0 meaning 256."""
    if len(payload) % 2:
        raise ValueError("malformed RLE payload (odd length)")
    dec = bytearray()
    for i in range(0, len(payload), 2):
        dec += bytes([payload[i + 1]]) * (payload[i] or 256)
    return bytes(dec)


def read_varint(buf: bytes, p: int, end: int):
    """Unsigned LEB128 at buf[p]: at most 5 bytes, minimal, fits 32 bits.

    Returns (value, position after it); raises ValueError otherwise.
    """
    value = 0
    for i in range(5):
        if p >= end:
            raise ValueError("truncated varint")
        b = buf[p]
        p += 1
        value |= (b & 0x7F) << (7 * i)
        if b < 0x80:
            if i and b == 0:
                raise ValueError("over-long varint")
            if value > 0xFFFFFFFF:
                raise ValueError("varint overflows 32 bits")
            return value, p
    raise ValueError("varint longer than 5 bytes")


def _crc_digest(data: bytes) -> bytes:
    """CRC-32 digest as stored in the header's first four digest bytes."""
    return struct.pack("<I", zlib.crc32(data) & 0xFFFFFFFF)


def apply_patch(base: bytes, patch: bytes, lz4_window: int = 4096) -> bytes:
    """Apply a .tmd patch to `base` and return the reconstructed target bytes.

    `lz4_window` is the device's LZ4 buffer (TMD_LZ4_WINDOW); an LZ4 ADD
    record that decodes to more is rejected.
    """
    if len(patch) < _HS:
        raise ValueError("patch shorter than header")
    v, algo, nch, blen, tlen, bchk, tchk, mlen, flags = struct.unpack(HDR_FMT, patch[:_HS])
    if v == 1 and flags & 0x0002:  # FLAG_RECORDS: the COPY/ADD format
        return _apply_records(base, patch, lz4_window)
    if v != 1:
        raise ValueError(f"unsupported version {v}")
    if flags & 0x0001:  # FLAG_COPYADD alone: the old COPY/ADD layout
        raise ValueError("old COPY/ADD patches are no longer supported")
    if _HS + mlen > len(patch):
        raise ValueError("metadata runs past the patch")
    _check_meta(patch[_HS : _HS + mlen])
    if len(base) != blen:
        raise ValueError(f"base length {len(base)} != header base_len {blen}")
    if algo == 1 and _crc_digest(base) != bchk[:4]:
        raise ValueError("base digest mismatch")

    out = _apply_chunks(base, patch, nch, tlen, mlen)
    if algo == 1 and _crc_digest(out) != tchk[:4]:
        raise ValueError("target digest mismatch")
    return out


# Value length of each metadata tag the core interprets.
_META_LEN = {1: 4, 2: 2, 3: 4, 4: 4}
_OPSET_LIST = 7


def _check_meta(meta: bytes) -> None:
    """Reject a metadata block the core rejects (tmd_parse_meta): it must be
    whole [tag][len][value] entries, and a standard tag (1-4) has its exact
    length and appears at most once. OPSET_LIST (7) is a whole number of
    3-byte entries and appears at most once, as a core built with
    TMD_FEAT_OPSET_LIST requires (one without it skips the tag). Other tags
    are skipped."""
    seen = set()
    i = 0
    while i < len(meta):
        if len(meta) - i < 2:
            raise ValueError("metadata truncated inside a TLV header")
        tag, ln = meta[i], meta[i + 1]
        i += 2
        if ln > len(meta) - i:
            raise ValueError(f"metadata truncated: TLV tag {tag} runs past meta_len")
        i += ln
        if tag == _OPSET_LIST and ln % 3:
            raise ValueError(f"metadata TLV tag {tag} is not a multiple of 3 bytes ({ln})")
        if tag not in _META_LEN and tag != _OPSET_LIST:
            continue
        if tag in _META_LEN and ln != _META_LEN[tag]:
            raise ValueError(f"metadata TLV tag {tag} has the wrong length ({ln})")
        if tag in seen:
            raise ValueError(f"metadata TLV tag {tag} repeated")
        seen.add(tag)


def _apply_records(base: bytes, patch: bytes, lz4_window: int) -> bytes:
    """Apply a COPY/ADD patch: records with varints and a whole-patch CRC."""
    v, algo, nch, blen, tlen, bchk, tchk, mlen, flags = struct.unpack(HDR_FMT, patch[:_HS])
    # 1. Header sanity, then 2. the whole-patch CRC before anything else is used.
    if len(patch) < _HS + 4:
        raise ValueError("patch shorter than header and trailer")
    end = len(patch) - 4
    if (zlib.crc32(patch[:end]) & 0xFFFFFFFF) != struct.unpack("<I", patch[end:])[0]:
        raise ValueError("patch CRC mismatch")
    if algo != 1:
        raise ValueError(f"the COPY/ADD format needs algo 1 (CRC32), got {algo}")
    if flags != 0x0003:
        raise ValueError(f"unsupported flags 0x{flags:04x}")
    if mlen > end - _HS:
        raise ValueError("metadata runs past the records")
    # 4. Metadata TLVs well formed; the guardrails are the device's business.
    _check_meta(patch[_HS : _HS + mlen])
    # 5. Base digest.
    if len(base) != blen:
        raise ValueError(f"base length {len(base)} != header base_len {blen}")
    if _crc_digest(base) != bchk[:4]:
        raise ValueError("base digest mismatch")
    # 6. Sequential build.
    out = bytearray()
    p = _HS + mlen
    for i in range(nch):
        if p >= end:
            raise ValueError(f"record {i} missing")
        op = patch[p]
        p += 1
        if op == 1:  # COPY varint src_off, varint len
            src, p = read_varint(patch, p, end)
            length, p = read_varint(patch, p, end)
            if src + length > len(base):
                raise ValueError(f"COPY record {i} reads past the base")
            out += base[src : src + length]
        elif op == 0:  # ADD enc u8, varint enc_len, data
            if p >= end:
                raise ValueError(f"ADD record {i} truncated")
            enc = patch[p]
            p += 1
            length, p = read_varint(patch, p, end)
            if length > end - p:
                raise ValueError(f"ADD record {i} payload truncated")
            data = patch[p : p + length]
            p += length
            if enc == 0:
                out += data
            elif enc == 1:
                out += _rle_decode(data)
            elif enc == 2:
                out += _lz4_block_decode(data, limit=lz4_window)
            else:
                raise ValueError(f"unknown ADD encoding {enc}")
        else:
            raise ValueError(f"unknown op {op} in record {i}")
        if len(out) > tlen:
            raise ValueError(f"records write past target_len {tlen}")
    if p != end:
        raise ValueError(f"trailing bytes after the records ({end - p})")
    if len(out) != tlen:
        raise ValueError(f"records produced {len(out)} bytes, target_len is {tlen}")
    # 7. Target digest.
    if _crc_digest(bytes(out)) != tchk[:4]:
        raise ValueError("target digest mismatch")
    return bytes(out)


def _apply_chunks(base, patch, nch, tlen, mlen) -> bytes:
    """Apply a positional chunk patch (mirrors the C runtime)."""
    out = bytearray(base)
    if tlen > len(out):
        out.extend(b"\x00" * (tlen - len(out)))
    else:
        del out[tlen:]

    p = _HS + mlen
    for _ in range(nch):
        off, ln, enc, has_crc = struct.unpack(CHUNK_FMT, patch[p : p + _CS])
        p += _CS
        crc = None
        if has_crc:
            crc = struct.unpack("<I", patch[p : p + 4])[0]
            p += 4
        payload = patch[p : p + ln]
        p += ln
        if crc is not None and (zlib.crc32(payload) & 0xFFFFFFFF) != crc:
            raise ValueError(f"CRC mismatch at offset {off}")
        if enc == 1:  # RLE: sequence of [count][byte], count 0 => 256
            payload = _rle_decode(payload)
        elif enc == 2:  # LZ4 raw block (mirrors the C decoder)
            payload = _lz4_block_decode(payload)
        out[off : off + len(payload)] = payload

    return bytes(out)
