"""Unit tests for PatchGen internals (diff, RLE, chunk splitting)."""

import importlib
import struct

import pytest

pg = importlib.import_module("tinymldelta_patchgen")


# --- RLE -------------------------------------------------------------------- #


def _rle_decode(payload: bytes) -> bytes:
    out = bytearray()
    i = 0
    while i < len(payload):
        count = payload[i] or 256
        out += bytes([payload[i + 1]]) * count
        i += 2
    return bytes(out)


@pytest.mark.parametrize(
    "data",
    [
        b"\x00" * 100,
        b"\xab" * 256,  # run of exactly 256 (count encoded as 0)
        b"\xab" * 300,
        bytes(range(50)),  # no runs — RLE should be larger
        b"aaabbbcccd",
    ],
)
def test_rle_roundtrip(data):
    assert _rle_decode(pg.rle_encode(data)) == data


def test_rle_run_of_256():
    enc = pg.rle_encode(b"\x07" * 256)
    assert enc[0] == 0  # count 0 means 256
    assert _rle_decode(enc) == b"\x07" * 256


# --- find_diffs ------------------------------------------------------------- #


def test_find_diffs_identical():
    assert pg.find_diffs(b"abcdef", b"abcdef") == []


def test_find_diffs_single_region():
    base = b"AAAAAAAAAA"
    target = b"AAAXXXXAAA"
    diffs = pg.find_diffs(base, target, merge_gap=0)
    assert len(diffs) == 1
    off, data = diffs[0]
    assert off == 3 and data == b"XXXX"


def test_find_diffs_merge_gap():
    base = b"A" * 20
    target = bytearray(base)
    target[2] = ord("X")
    target[6] = ord("Y")  # 3 bytes apart
    one = pg.find_diffs(base, bytes(target), merge_gap=8)
    many = pg.find_diffs(base, bytes(target), merge_gap=0)
    assert len(one) == 1  # merged
    assert len(many) == 2  # not merged


def test_find_diffs_growth_tail():
    base = b"A" * 10
    target = b"A" * 10 + b"BBBB"
    diffs = pg.find_diffs(base, target)
    assert diffs[-1][0] == 10 and diffs[-1][1] == b"BBBB"


# --- uint16 chunk-length regression ---------------------------------------- #


def test_large_region_does_not_exceed_uint16(make_patch):
    """A >64 KB contiguous diff must be split, not crash (was a struct.error)."""
    base = bytes(200_000)
    target = bytearray(base)
    for i in range(5_000, 180_000):
        target[i] = 0xAB
    patch = make_patch(base, bytes(target))  # would raise if patchgen crashed
    assert len(patch) > 0


# --- atomic / validated write --------------------------------------------- #


def test_patch_file_self_consistent_and_no_temp_left(make_patch, tmp_path):
    """The written patch re-parses exactly, and no .tmp file is left behind."""
    base = bytes(3000)
    target = bytearray(base)
    for i in range(100, 2900):
        target[i] = 0xCD
    patch = make_patch(base, bytes(target))

    hs = struct.calcsize(pg.HDR_FMT)
    chunks_n = struct.unpack(pg.HDR_FMT, patch[:hs])[2]

    p = tmp_path / "verify.tmd"
    p.write_bytes(patch)
    pg.validate_patch_file(str(p), chunks_n)  # raises on any inconsistency

    assert not list(tmp_path.glob("*.tmp"))  # atomic replace cleaned up


def test_copyadd_patch_file_self_consistent(make_patch, tmp_path):
    """A COPY/ADD patch re-parses exactly: every op is complete, none is left over."""
    base = bytes(range(256)) * 20
    target = base[:1000] + b"\x11" * 50 + base[1000:]
    patch = make_patch(base, target, extra=["--copy-add"])

    hs = struct.calcsize(pg.HDR_FMT)
    ops_n = struct.unpack(pg.HDR_FMT, patch[:hs])[2]

    p = tmp_path / "verify.tmd"
    p.write_bytes(patch)
    pg.validate_copyadd_file(str(p), ops_n)  # raises on any inconsistency
    with pytest.raises(ValueError):
        pg.validate_copyadd_file(str(p), ops_n + 1)
    p.write_bytes(patch + b"\x00")
    with pytest.raises(ValueError, match="trailing"):
        pg.validate_copyadd_file(str(p), ops_n)


# --- metadata in COPY/ADD patches ------------------------------------------ #


def test_copyadd_patch_carries_metadata(make_patch):
    """Metadata options reach COPY/ADD patches too (they were silently dropped)."""
    base = bytes(range(256)) * 8
    target = bytearray(base)
    target[500:520] = b"\x77" * 20
    patch = make_patch(base, bytes(target), extra=["--copy-add", "--req-arena", "100000"])

    hs = struct.calcsize(pg.HDR_FMT)
    meta_len, flags = struct.unpack(pg.HDR_FMT, patch[:hs])[7:9]
    assert flags & pg.FLAG_COPYADD
    want = pg.tlv(pg.TMD_META_REQ_ARENA_BYTES, struct.pack("<I", 100000))
    assert meta_len == len(want)
    assert patch[hs : hs + meta_len] == want


def test_lz4_with_copyadd_is_refused(tmp_path):
    """--lz4 encodes positional chunks only; with --copy-add it was silently ignored."""
    import subprocess
    import sys

    from conftest import PATCHGEN

    (tmp_path / "b").write_bytes(bytes(100))
    (tmp_path / "t").write_bytes(bytes(99) + b"\x01")
    res = subprocess.run(
        [
            sys.executable,
            PATCHGEN,
            str(tmp_path / "b"),
            str(tmp_path / "t"),
            str(tmp_path / "p.tmd"),
            "--copy-add",
            "--lz4",
        ],
        capture_output=True,
        text=True,
    )
    assert res.returncode == 2
    assert "--lz4" in res.stderr
    assert not (tmp_path / "p.tmd").exists()
