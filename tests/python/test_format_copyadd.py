"""COPY/ADD format: PatchGen's writer and validator, and the reference applier.

The format (docs/wire-format.md) is a COPY/ADD record stream with varint fields,
ADD payloads in RAW, RLE or LZ4, no per-record CRC, and a CRC-32 over the whole
patch in a 4-byte trailer.
"""

import importlib
import random
import struct
import subprocess
import sys
import zlib

import pytest
from applier import apply_patch, read_varint
from conftest import PATCHGEN

pg = importlib.import_module("tinymldelta_patchgen")

CA = ["--format", "copyadd"]
HS = struct.calcsize(pg.HDR_FMT)


def _rand(n: int, seed: int) -> bytes:
    r = random.Random(seed)
    return bytes(r.randrange(256) for _ in range(n))


def _seal(body: bytes) -> bytes:
    """Append the trailer CRC to a patch body."""
    return body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def _reseal(patch: bytes) -> bytes:
    """Recompute the trailer CRC after editing a patch, so the edit is what fails."""
    return _seal(patch[:-4])


def _records_start(patch: bytes) -> int:
    meta_len = struct.unpack(pg.HDR_FMT, patch[:HS])[7]
    return HS + meta_len


# --- varints ---------------------------------------------------------------- #

BOUNDARIES = [0, 1, 127, 128, 16383, 16384, 2**21 - 1, 2**21, 2**28 - 1, 2**28, 2**32 - 1]


@pytest.mark.parametrize("value", BOUNDARIES)
def test_varint_roundtrip(value):
    enc = pg.encode_varint(value)
    assert 1 <= len(enc) <= 5
    assert pg.decode_varint(enc, 0) == (value, len(enc))
    assert read_varint(enc, 0, len(enc)) == (value, len(enc))


def test_varint_lengths():
    assert [len(pg.encode_varint(v)) for v in BOUNDARIES] == [1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5]


def test_varint_encode_rejects_out_of_range():
    for bad in (-1, 2**32):
        with pytest.raises(ValueError):
            pg.encode_varint(bad)


@pytest.mark.parametrize(
    "raw, why",
    [
        (b"\x80\x00", "over-long"),  # 0 written in two bytes
        (b"\xff\x80\x00", "over-long"),
        (b"\x80\x80\x80\x80\x80\x01", "longer than 5"),
        (b"\xff\xff\xff\xff\x10", "32 bits"),  # 2**32
        (b"\x80", "truncated"),
        (b"", "truncated"),
    ],
)
def test_varint_decode_rejects_malformed(raw, why):
    with pytest.raises(ValueError, match=why):
        pg.decode_varint(raw, 0)
    with pytest.raises(ValueError, match=why):
        read_varint(raw, 0, len(raw))


# --- round trips ------------------------------------------------------------ #


def _cases():
    base = bytearray(_rand(8000, 2))
    scattered = bytearray(base)
    rng = random.Random(5)
    for _ in range(150):
        scattered[rng.randrange(len(scattered))] ^= 0xFF
    zero_base = _rand(6000, 6)
    zeroed = bytearray(zero_base)
    zeroed[1000:3000] = b"\x00" * 2000
    shift_base = _rand(20000, 9)
    return {
        "identical": (bytes(base), bytes(base)),
        "scattered": (bytes(base), bytes(scattered)),
        "growth": (bytes(base), bytes(base) + _rand(1200, 4)),
        "shrink": (bytes(base), bytes(base[:2500])),
        "zeroed region": (zero_base, bytes(zeroed)),
        "large fill": (bytes(200_000), bytes(5000) + b"\xab" * 175_000 + bytes(20_000)),
        "insertion": (shift_base, shift_base[:8000] + _rand(100, 10) + shift_base[8000:]),
        "empty target": (bytes(base), b""),
        "from empty base": (b"", _rand(300, 7)),
    }


@pytest.mark.parametrize("name", list(_cases()))
def test_copyadd_roundtrip(make_patch, name):
    base, target = _cases()[name]
    patch = make_patch(base, target, extra=CA)
    v, _algo, _n, blen, tlen, _b, _t, _m, flags = struct.unpack(pg.HDR_FMT, patch[:HS])
    assert (v, flags, blen, tlen) == (1, pg.FLAG_COPYADD | pg.FLAG_RECORDS, len(base), len(target))
    assert apply_patch(base, patch) == target


@pytest.mark.parametrize("name", ["zeroed region", "large fill", "scattered"])
def test_copyadd_roundtrip_lz4(make_patch, name):
    pytest.importorskip("lz4")
    base, target = _cases()[name]
    patch = make_patch(base, target, extra=CA + ["--lz4", "--lz4-window", "4096"])
    assert apply_patch(base, patch) == target


def test_copyadd_add_uses_each_encoding(make_patch):
    """RAW for noise, RLE for runs, LZ4 for repeated patterns, each where smallest."""
    pytest.importorskip("lz4")
    base = _rand(4000, 30)
    # Three literals kept apart by COPY runs from the base: noise (RAW wins), a
    # short zero run (RLE: 2 bytes), a repeated pattern (LZ4 wins).
    target = (
        _rand(300, 31)
        + base[0:100]
        + b"\x00" * 200
        + base[100:200]
        + b"0123456789abcdef" * 64
        + base[200:]
    )
    patch = make_patch(base, target, extra=CA + ["--lz4"])
    encs = {enc for kind, enc, _data in pg.parse_records(patch) if kind == "ADD"}
    assert encs == {pg.ENC_RAW, pg.ENC_RLE, pg.ENC_LZ4}
    assert apply_patch(base, patch) == target


def test_copyadd_carries_metadata(make_patch):
    base = _rand(3000, 40)
    target = base[:1000] + _rand(50, 41) + base[1050:]
    patch = make_patch(base, target, extra=CA + ["--req-arena", "4096"])
    want = pg.tlv(pg.TMD_META_REQ_ARENA_BYTES, struct.pack("<I", 4096))
    assert patch[HS : HS + len(want)] == want
    assert apply_patch(base, patch) == target


def test_copyadd_lz4_records_fit_the_window(make_patch):
    """Every LZ4 ADD decodes to at most the window, so the device buffer holds it."""
    pytest.importorskip("lz4")
    base = bytes(1000)
    target = bytes(1000) + (b"abcdefgh" * 4000)  # 32 KB of LZ4-friendly literal
    patch = make_patch(base, target, extra=CA + ["--lz4", "--lz4-window", "1024"])
    lz4_adds = [d for kind, enc, d in pg.parse_records(patch) if enc == pg.ENC_LZ4]
    assert lz4_adds
    from applier import _lz4_block_decode

    assert all(len(_lz4_block_decode(d)) <= 1024 for d in lz4_adds)
    assert apply_patch(base, patch, lz4_window=1024) == target


def test_copyadd_record_count_stays_within_u16(make_patch):
    """A diff that would need more than 65,535 records still yields an applicable patch."""
    periods = 33_000  # each: a 16-byte COPY then a 1-byte ADD = 66,000 records
    base = _rand(periods * 17, 50)
    noise = _rand(periods, 51)
    target = b"".join(base[i * 17 : i * 17 + 16] + noise[i : i + 1] for i in range(periods))
    patch = make_patch(base, target, extra=CA)
    assert struct.unpack(pg.HDR_FMT, patch[:HS])[2] <= 0xFFFF
    assert apply_patch(base, patch) == target


# --- size against positional chunks ----------------------------------------- #


def test_copyadd_not_larger_than_positional(make_patch):
    """For the C suite's scattered and copyadd_shift (insertion) cases, COPY/ADD
    is no larger than positional chunks."""
    for name in ("scattered", "insertion"):
        base, target = _cases()[name]
        pos = make_patch(base, target, extra=["--format", "positional"])
        ca = make_patch(base, target, extra=CA)
        assert len(ca) <= len(pos), (name, len(ca), len(pos))


# --- validation and rejection ----------------------------------------------- #


def _records_patch(make_patch):
    base = _rand(5000, 60)
    target = bytearray(base)
    target[100:140] = b"\x00" * 40
    target[3000:3010] = _rand(10, 61)
    return base, bytes(target), make_patch(base, bytes(target), extra=CA)


def test_copyadd_validator(make_patch, tmp_path):
    _base, _target, patch = _records_patch(make_patch)
    n = struct.unpack(pg.HDR_FMT, patch[:HS])[2]
    p = tmp_path / "ca.tmd"
    p.write_bytes(patch)
    pg.validate_patch_file(str(p), n)
    with pytest.raises(ValueError):
        pg.validate_patch_file(str(p), n + 1)
    for bad, why in (
        (patch[:-5], "CRC"),  # truncated
        (patch + b"\x00", "CRC"),  # trailing byte
        (_seal(patch[:-4] + b"\x00"), "trailing"),  # a byte after the records
        (_seal(patch[:-5]), "truncated"),  # the last record cut short
    ):
        p.write_bytes(bad)
        with pytest.raises(ValueError, match=why):
            pg.validate_patch_file(str(p), n)


def test_copyadd_applier_checks_the_whole_patch_crc_first(make_patch):
    base, _target, patch = _records_patch(make_patch)
    for i in (HS - 1, _records_start(patch) + 1, len(patch) - 1):
        bad = bytearray(patch)
        bad[i] ^= 0x01
        with pytest.raises(ValueError, match="patch CRC mismatch"):
            apply_patch(base, bytes(bad))
    with pytest.raises(ValueError, match="patch CRC mismatch"):
        apply_patch(base, patch[:-1])


def test_copyadd_applier_rejects_malformed_records(make_patch):
    base, _target, patch = _records_patch(make_patch)
    start = _records_start(patch)
    # Unknown flag bits, then a wrong algo: both resealed so only that is wrong.
    hdr = bytearray(patch)
    hdr[HS - 2] |= 0x08
    with pytest.raises(ValueError, match="flags"):
        apply_patch(base, _reseal(bytes(hdr)))
    hdr = bytearray(patch)
    hdr[1] = 0
    with pytest.raises(ValueError, match="algo"):
        apply_patch(base, _reseal(bytes(hdr)))
    # target_len one larger than the records produce: the cursor check fails.
    # (The digest still matches the real target, so only the length is wrong.)
    hdr = bytearray(patch)
    struct.pack_into("<I", hdr, 8, struct.unpack_from("<I", hdr, 8)[0] + 1)
    with pytest.raises(ValueError, match="target_len"):
        apply_patch(base, _reseal(bytes(hdr)))
    # Unknown op.
    bad = bytearray(patch)
    bad[start] = 0x07
    with pytest.raises(ValueError, match="unknown op"):
        apply_patch(base, _reseal(bytes(bad)))
    # Over-long varint in the first record's first field.
    bad = patch[: start + 1] + b"\x80" + patch[start + 1 :]
    with pytest.raises(ValueError, match="varint"):
        apply_patch(base, _reseal(bad))


def test_copyadd_applier_rejects_lz4_over_the_window(make_patch):
    pytest.importorskip("lz4")
    base = bytes(100)
    target = bytes(100) + b"xyz" * 3000
    patch = make_patch(base, target, extra=CA + ["--lz4", "--lz4-window", "4096"])
    assert apply_patch(base, patch, lz4_window=4096) == target
    with pytest.raises(ValueError, match="window"):
        apply_patch(base, patch, lz4_window=64)


def test_copyadd_needs_crc32(tmp_path):
    (tmp_path / "b").write_bytes(bytes(100))
    (tmp_path / "t").write_bytes(bytes(99) + b"\x01")
    res = subprocess.run(
        [
            sys.executable,
            PATCHGEN,
            str(tmp_path / "b"),
            str(tmp_path / "t"),
            str(tmp_path / "p.tmd"),
            "--format",
            "copyadd",
            "--algo",
            "none",
        ],
        capture_output=True,
        text=True,
    )
    assert res.returncode == 2
    assert "--algo" in res.stderr
    assert not (tmp_path / "p.tmd").exists()


# Runs PatchGen with the lz4 package hidden, as on a machine without it.
_NO_LZ4 = (
    "import runpy, sys; sys.modules['lz4'] = None; sys.modules['lz4.block'] = None; "
    "sys.argv = sys.argv[1:]; runpy.run_path(sys.argv[0], run_name='__main__')"
)


@pytest.mark.parametrize("fmt", ["positional", "copyadd"])
def test_lz4_without_the_package_is_an_error(tmp_path, fmt):
    (tmp_path / "b").write_bytes(bytes(100))
    (tmp_path / "t").write_bytes(bytes(99) + b"\x01")
    out = tmp_path / "p.tmd"
    res = subprocess.run(
        [sys.executable, "-c", _NO_LZ4, PATCHGEN, str(tmp_path / "b"), str(tmp_path / "t")]
        + [str(out), "--format", fmt, "--lz4"],
        capture_output=True,
        text=True,
    )
    assert res.returncode == 2, res.stdout + res.stderr
    assert "--lz4 needs the lz4 package" in res.stderr
    assert not out.exists()


def test_format_copyadd_is_the_default(make_patch):
    """No `--format` writes the same bytes as `--format copyadd`;
    `--format positional` writes positional chunks."""
    base, target = _cases()["scattered"]
    default = make_patch(base, target)
    assert (default[0], default[78]) == (1, pg.FLAG_COPYADD | pg.FLAG_RECORDS)
    assert make_patch(base, target, extra=CA) == default
    pos = make_patch(base, target, extra=["--format", "positional"])
    v, _algo, _n, _bl, _tl, _bc, _tc, _ml, flags = struct.unpack(pg.HDR_FMT, pos[:HS])
    assert (v, flags) == (1, 0)
    assert apply_patch(base, pos) == target


def _old_copyadd_patch(base: bytes) -> bytes:
    """An old COPY/ADD patch that copies the base: the layout the COPY/ADD
    format replaced."""
    digest = struct.pack("<I", zlib.crc32(base) & 0xFFFFFFFF) + bytes(28)
    hdr = struct.pack(pg.HDR_FMT, 1, 1, 1, len(base), len(base), digest, digest, 0, 0x0001)
    return hdr + struct.pack("<BII", 1, 0, len(base))


def test_old_copyadd_is_rejected(tmp_path):
    """The old COPY/ADD layout was dropped from the core; the validator and the
    reference applier reject it too."""
    base = _rand(64, 70)
    patch = _old_copyadd_patch(base)
    p = tmp_path / "oldca.tmd"
    p.write_bytes(patch)
    with pytest.raises(ValueError, match="old COPY/ADD"):
        pg.validate_patch_file(str(p), 1)
    with pytest.raises(ValueError, match="old COPY/ADD"):
        apply_patch(base, patch)


# --- metadata TLVs ---------------------------------------------------------- #

# Each is rejected by the core with TMD_STATUS_ERR_HDR (tmd_parse_meta); the
# OPSET_LIST cases by a core built with TMD_FEAT_OPSET_LIST, the one that
# reads the list.
BAD_META = [
    (b"\x01\x02\x00\x10", "wrong length"),  # REQ_ARENA_BYTES is u32, not 2 bytes
    (b"\x02\x03\x03\x00\x00", "wrong length"),  # TFLM_ABI is u16, not 3 bytes
    (b"\x02\x02\x03\x00" * 2, "repeated"),  # TFLM_ABI twice
    (b"\x02\x02\x03\x00\x05", "truncated"),  # ends inside a TLV header
    (b"\x05\x04\x01\x02", "truncated"),  # a value that runs past meta_len
    (b"\x07\x04\x03\x00\x05\x09", "multiple of 3"),  # OPSET_LIST: 3-byte entries
    (b"\x07\x03\x03\x00\x05" * 2, "repeated"),  # OPSET_LIST twice
]
# Tags the core does not interpret are skipped, at any length, repeated or not.
SKIPPED_META = b"\x05\x03abc" + b"\x05\x01z" + b"\x1f\x00" + b"\x80\x06vendor"


def _with_meta(patch: bytes, meta: bytes) -> bytes:
    """The patch with `meta` in place of its metadata (a COPY/ADD patch is
    resealed)."""
    hdr = bytearray(patch[:HS])
    old_len = struct.unpack(pg.HDR_FMT, patch[:HS])[7]
    struct.pack_into("<H", hdr, HS - 4, len(meta))  # meta_len, before flags
    if patch[78] & pg.FLAG_RECORDS:
        return _seal(bytes(hdr) + meta + patch[HS + old_len : -4])
    return bytes(hdr) + meta + patch[HS + old_len :]


def _positional_patch(make_patch):
    base, target, _ = _records_patch(make_patch)
    return base, target, make_patch(base, target, extra=["--format", "positional"])


@pytest.mark.parametrize("meta,why", BAD_META)
@pytest.mark.parametrize("fmt", ["copyadd", "positional"])
def test_malformed_metadata_rejected(make_patch, tmp_path, fmt, meta, why):
    """The reference applier and PatchGen's validator reject what the core
    rejects."""
    base, _target, patch = (_records_patch if fmt == "copyadd" else _positional_patch)(make_patch)
    bad = _with_meta(patch, meta)
    with pytest.raises(ValueError, match=why):
        apply_patch(base, bad)
    p = tmp_path / "bad.tmd"
    p.write_bytes(bad)
    with pytest.raises(ValueError, match=why):
        pg.validate_patch_file(str(p), struct.unpack(pg.HDR_FMT, bad[:HS])[2])


@pytest.mark.parametrize("fmt", ["copyadd", "positional"])
def test_unknown_and_vendor_tags_skipped(make_patch, tmp_path, fmt):
    base, target, patch = (_records_patch if fmt == "copyadd" else _positional_patch)(make_patch)
    ok = _with_meta(patch, SKIPPED_META)
    assert apply_patch(base, ok) == target
    p = tmp_path / "ok.tmd"
    p.write_bytes(ok)
    pg.validate_patch_file(str(p), struct.unpack(pg.HDR_FMT, ok[:HS])[2])


def test_patchgen_metadata_parser():
    assert pg.parse_metadata(b"") == {}
    assert pg.parse_metadata(pg.encode_metadata(4096, 3, 0x1234ABCD, 0x5678)) == {
        0x01: struct.pack("<I", 4096),
        0x02: struct.pack("<H", 3),
        0x03: struct.pack("<I", 0x1234ABCD),
        0x04: struct.pack("<I", 0x5678),
    }
    assert pg.parse_metadata(SKIPPED_META) == {}
    for meta, why in BAD_META:
        with pytest.raises(ValueError, match=why):
            pg.parse_metadata(meta)


def test_patchgen_refuses_to_write_malformed_metadata(tmp_path):
    out = tmp_path / "p.tmd"
    with pytest.raises(ValueError, match="wrong length"):
        pg.write_records_patch(str(out), bytes(100), bytes(99) + b"\x01", meta=BAD_META[0][0])
    assert not out.exists() and not list(tmp_path.glob("*.tmp"))
