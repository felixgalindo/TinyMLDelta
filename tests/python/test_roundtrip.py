"""Roundtrip property tests: apply(base, patch(base, target)) == target.

Covers weight-style updates (same length, scattered changes), growth, shrink,
highly-compressible (RLE) diffs, and the >64 KB region case, each in the
COPY/ADD format (PatchGen's default) and positional chunks
(`--format positional`).
"""

import random
import struct
import zlib

import pytest

from applier import apply_patch


def _rand(n, seed):
    rng = random.Random(seed)
    return bytes(rng.randrange(256) for _ in range(n))


@pytest.fixture(params=["copyadd", "positional"])
def make(make_patch, request):
    """make_patch in one wire format: COPY/ADD, or positional chunks."""

    def _make(base, target, extra=None):
        return make_patch(base, target, extra=["--format", request.param] + (extra or []))

    return _make


def test_roundtrip_identical(make):
    base = _rand(2000, 1)
    assert apply_patch(base, make(base, base)) == base


def test_roundtrip_scattered_changes(make):
    base = bytearray(_rand(8000, 2))
    target = bytearray(base)
    rng = random.Random(3)
    for _ in range(200):  # ~weight-update pattern
        target[rng.randrange(len(target))] ^= 0xFF
    target = bytes(target)
    assert apply_patch(bytes(base), make(bytes(base), target)) == target


def test_roundtrip_growth(make):
    base = _rand(4000, 4)
    target = base + _rand(1500, 5)  # model grew
    assert apply_patch(base, make(base, target)) == target


def test_roundtrip_shrink(make):
    base = _rand(4000, 6)
    target = base[:2500]  # model shrank
    assert apply_patch(base, make(base, target)) == target


def test_roundtrip_rle_region(make):
    base = _rand(6000, 7)
    target = bytearray(base)
    target[1000:3000] = b"\x00" * 2000  # large compressible run
    target = bytes(target)
    assert apply_patch(base, make(base, target)) == target


def test_roundtrip_large_region(make):
    base = bytes(200_000)
    target = bytearray(base)
    for i in range(5_000, 180_000):  # >64 KB contiguous (split path)
        target[i] = 0xAB
    target = bytes(target)
    assert apply_patch(base, make(base, target)) == target


def test_wrong_digests_rejected(make):
    """A patch whose base or target digest does not match is rejected."""
    base = _rand(3000, 11)
    target = bytearray(base)
    target[100:200] = b"\x5a" * 100
    patch = make(base, bytes(target))
    assert apply_patch(base, patch) == bytes(target)
    for field, what in ((12, "base"), (44, "target")):  # digest offsets in the header
        bad = bytearray(patch)
        bad[field] ^= 0x01
        if bad[78] & 0x02:  # COPY/ADD: reseal the whole-patch CRC so only the digest is wrong
            bad[-4:] = struct.pack("<I", zlib.crc32(bytes(bad[:-4])) & 0xFFFFFFFF)
        with pytest.raises(ValueError, match=f"{what} digest mismatch"):
            apply_patch(base, bytes(bad))


def test_roundtrip_lz4(make):
    """LZ4-encoded chunks reconstruct the target byte-exact."""
    pytest.importorskip("lz4")  # PatchGen needs lz4 to encode
    base = _rand(6000, 9)
    target = bytearray(base)
    target[1000:4500] = b"\x00" * 3500  # large compressible run (LZ4 matches)
    target[5000:5800] = (b"ABCD" * 200)[:800]
    target = bytes(target)
    patch = make(base, target, extra=["--lz4", "--lz4-window", "4096"])
    assert apply_patch(base, patch) == target


def test_roundtrip_with_metadata(make):
    """Records start after the TLVs, so a patch with metadata applies."""
    base = _rand(5000, 21)
    target = bytearray(base)
    target[2000:2100] = _rand(100, 22)
    target = bytes(target)
    patch = make(base, target, extra=["--req-arena", "4096", "--tflm-abi", "1"])
    assert apply_patch(base, patch) == target


def test_roundtrip_offset_shift(make_patch):
    """A mid-stream INSERT cascades offsets: positional chunks explode, but
    COPY/ADD records stay tiny (and still reconstruct byte-exact)."""
    base = _rand(20000, 11)
    target = base[:8000] + _rand(100, 12) + base[8000:]  # insert -> shift
    ca = make_patch(base, target)
    assert apply_patch(base, ca) == target
    positional = make_patch(base, target, extra=["--format", "positional"])
    assert len(ca) < len(positional) / 5  # structure-aware wins big


def test_roundtrip_many_sizes(make):
    for seed in range(8):
        n = 500 + seed * 1500
        base = _rand(n, 100 + seed)
        target = bytearray(base)
        rng = random.Random(200 + seed)
        for _ in range(n // 50):
            target[rng.randrange(n)] = rng.randrange(256)
        target = bytes(target)
        assert apply_patch(base, make(base, target)) == target
