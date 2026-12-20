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
    """A >64 KB contiguous diff must be split into positional chunks with u16
    lengths, not crash (was a struct.error)."""
    base = bytes(200_000)
    target = bytearray(base)
    for i in range(5_000, 180_000):
        target[i] = 0xAB
    patch = make_patch(base, bytes(target), extra=["--format", "positional"])  # raised before
    assert len(patch) > 0


# --- atomic / validated write --------------------------------------------- #


@pytest.mark.parametrize("fmt", ["copyadd", "positional"])
def test_patch_file_self_consistent_and_no_temp_left(make_patch, tmp_path, fmt):
    """The written patch re-parses exactly, and no .tmp file is left behind."""
    base = bytes(3000)
    target = bytearray(base)
    for i in range(100, 2900):
        target[i] = 0xCD
    patch = make_patch(base, bytes(target), extra=["--format", fmt])

    hs = struct.calcsize(pg.HDR_FMT)
    chunks_n = struct.unpack(pg.HDR_FMT, patch[:hs])[2]

    p = tmp_path / "verify.tmd"
    p.write_bytes(patch)
    pg.validate_patch_file(str(p), chunks_n)  # raises on any inconsistency

    assert not list(tmp_path.glob("*.tmp"))  # atomic replace cleaned up


def test_copy_add_option_removed(tmp_path):
    """The old COPY/ADD layout is gone: --copy-add exits with a usage error that
    points to the COPY/ADD format, PatchGen's default."""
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
        ],
        capture_output=True,
        text=True,
    )
    assert res.returncode == 2
    assert "--copy-add" in res.stderr and "COPY/ADD format" in res.stderr
    assert not (tmp_path / "p.tmd").exists()


# --- slot capacity --------------------------------------------------------- #


def _run(tmp_path, base: bytes, target: bytes, *opts):
    import subprocess
    import sys

    from conftest import PATCHGEN

    (tmp_path / "b").write_bytes(base)
    (tmp_path / "t").write_bytes(target)
    out = tmp_path / "p.tmd"
    res = subprocess.run(
        [sys.executable, PATCHGEN, str(tmp_path / "b"), str(tmp_path / "t"), str(out), *opts],
        capture_output=True,
        text=True,
    )
    return res, out


@pytest.mark.parametrize("fmt", ["copyadd", "positional"])
def test_slot_size_refuses_a_target_that_does_not_fit(tmp_path, fmt):
    """The device rejects a target_len larger than its slot; PatchGen refuses to
    write such a patch, so it is never sent."""
    res, out = _run(tmp_path, bytes(1000), bytes(1051), "--slot-size", "1050", "--format", fmt)
    assert res.returncode == 1
    assert "target" in res.stderr and "1051" in res.stderr and "1050" in res.stderr
    assert not out.exists()


def test_slot_size_refuses_a_base_that_does_not_fit(tmp_path):
    res, out = _run(tmp_path, bytes(1051), bytes(1000), "--slot-size", "1050")
    assert res.returncode == 1
    assert "base" in res.stderr and "1051" in res.stderr
    assert not out.exists()


@pytest.mark.parametrize("slot", ["1050", "0x41a"])
def test_slot_size_exact_fit(tmp_path, slot):
    res, out = _run(tmp_path, bytes(1000), bytes(1050), "--slot-size", slot)
    assert res.returncode == 0, res.stderr
    assert out.exists()


@pytest.mark.parametrize("slot", ["0", "-1"])
def test_slot_size_must_be_positive(tmp_path, slot):
    res, out = _run(tmp_path, bytes(10), bytes(10), "--slot-size", slot)
    assert res.returncode == 2
    assert not out.exists()
