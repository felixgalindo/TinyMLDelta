"""PatchGen's metadata TLVs (roadmap 1.7).

By default PatchGen derives the metadata from a TFLite target when the tflite
package is installed, and says why when it does not. --no-meta turns that off,
--auto-meta makes it mandatory, and explicit values win over derived ones.
"""

import importlib
import importlib.util
import os
import struct
import subprocess
import sys

import pytest
from conftest import CLI_DIR, PATCHGEN, REPO_ROOT

pg = importlib.import_module("tinymldelta_patchgen")

MODELS = os.path.join(REPO_ROOT, "examples", "posix")  # committed TFLite models
BASE = os.path.join(MODELS, "base.tflite")
TARGET = os.path.join(MODELS, "target.tflite")
ARENA, ABI, OPSET, IO = 0x01, 0x02, 0x03, 0x04

needs_tflite = pytest.mark.skipif(
    importlib.util.find_spec("tflite") is None, reason="tflite is not installed"
)

# Runs PatchGen with `import tflite` failing, as on a machine without the package.
WITHOUT_TFLITE = (
    "import runpy, sys; sys.modules['tflite'] = None; sys.path.insert(0, sys.argv[1]); "
    "sys.argv = sys.argv[2:]; runpy.run_path(sys.argv[0], run_name='__main__')"
)


def run(tmp_path, base, target, *opts, hide_tflite=False):
    out = tmp_path / "p.tmd"
    if hide_tflite:
        cmd = [sys.executable, "-c", WITHOUT_TFLITE, CLI_DIR, PATCHGEN]
    else:
        cmd = [sys.executable, PATCHGEN]
    res = subprocess.run(
        cmd + [str(base), str(target), str(out), *opts], capture_output=True, text=True
    )
    return res, out


def tlvs(patch: bytes) -> dict:
    """The patch's metadata as {tag: value}; a repeated tag fails the test."""
    hs = struct.calcsize(pg.HDR_FMT)
    meta_len = struct.unpack(pg.HDR_FMT, patch[:hs])[7]
    meta = patch[hs : hs + meta_len]
    out, i = {}, 0
    while i < len(meta):
        tag, ln = meta[i], meta[i + 1]
        assert tag not in out
        out[tag] = meta[i + 2 : i + 2 + ln]
        i += 2 + ln
    return out


@pytest.fixture
def plain_files(tmp_path):
    """A base and target that are not TFLite models."""
    base = tmp_path / "base.bin"
    target = tmp_path / "target.bin"
    base.write_bytes(bytes(range(256)) * 8)
    target.write_bytes(bytes(range(256)) * 7 + bytes(256))
    return base, target


@needs_tflite
def test_metadata_from_a_tflite_target_by_default(tmp_path):
    import tinymldelta_meta_compute as mc

    abi, opset, io_hash, arena = mc.compute_from_tflite(TARGET)
    res, out = run(tmp_path, BASE, TARGET)
    assert res.returncode == 0, res.stderr
    assert tlvs(out.read_bytes()) == {
        ARENA: struct.pack("<I", arena),
        ABI: struct.pack("<H", abi),
        OPSET: struct.pack("<I", opset),
        IO: struct.pack("<I", io_hash),
    }
    for name in ("REQ_ARENA_BYTES", "TFLM_ABI", "OPSET_HASH", "IO_HASH"):
        assert name in res.stdout


@needs_tflite
def test_metadata_in_positional_patches_too(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--format", "positional")
    assert res.returncode == 0, res.stderr
    assert set(tlvs(out.read_bytes())) == {ARENA, ABI, OPSET, IO}


@needs_tflite
def test_explicit_values_win(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--req-arena", "1234", "--tflm-abi", "2")
    assert res.returncode == 0, res.stderr
    t = tlvs(out.read_bytes())
    assert t[ARENA] == struct.pack("<I", 1234)
    assert t[ABI] == struct.pack("<H", 2)
    assert OPSET in t and IO in t


@needs_tflite
def test_arena_factor_zero_leaves_out_the_arena(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--arena-factor", "0")
    assert res.returncode == 0, res.stderr
    assert set(tlvs(out.read_bytes())) == {ABI, OPSET, IO}


def test_no_meta(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--no-meta")
    assert res.returncode == 0, res.stderr
    assert tlvs(out.read_bytes()) == {}
    assert "Metadata: none (--no-meta)" in res.stdout


def test_no_meta_keeps_explicit_values(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--no-meta", "--req-arena", "4096")
    assert res.returncode == 0, res.stderr
    assert tlvs(out.read_bytes()) == {ARENA: struct.pack("<I", 4096)}


def test_target_that_is_not_tflite(tmp_path, plain_files):
    res, out = run(tmp_path, *plain_files)
    assert res.returncode == 0, res.stderr
    assert tlvs(out.read_bytes()) == {}
    assert "Metadata: none (the target is not a TFLite model)" in res.stdout


def test_auto_meta_fails_when_the_target_is_not_tflite(tmp_path, plain_files):
    res, out = run(tmp_path, *plain_files, "--auto-meta")
    assert res.returncode != 0
    assert "not a TFLite model" in res.stderr
    assert not out.exists()


def test_auto_meta_and_no_meta_conflict(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--auto-meta", "--no-meta")
    assert res.returncode == 2
    assert not out.exists()


def test_tflite_target_without_the_parser(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, hide_tflite=True)
    assert res.returncode == 0, res.stderr
    assert tlvs(out.read_bytes()) == {}
    assert "Metadata: none (the tflite package is not installed" in res.stdout


def test_auto_meta_fails_without_the_parser(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--auto-meta", hide_tflite=True)
    assert res.returncode != 0
    assert "not installed" in res.stderr
    assert not out.exists()


def test_unreadable_tflite_model_stops_patchgen(tmp_path, monkeypatch):
    """A target that carries the TFLite identifier but cannot be read is an
    error, not a patch without metadata."""

    def unreadable(*_args, **_kwargs):
        raise ValueError("bad flatbuffer")

    monkeypatch.setattr(pg, "compute_from_tflite", unreadable)
    monkeypatch.setattr(pg, "tflite_available", lambda: True)
    out = tmp_path / "p.tmd"
    with pytest.raises(SystemExit) as exc:
        pg.main([BASE, TARGET, str(out)])
    assert exc.value.code not in (0, None)
    assert "bad flatbuffer" in str(exc.value.code) and "--no-meta" in str(exc.value.code)
    assert not out.exists()


def test_report_marks_explicit_values_as_given():
    """An explicit value is reported as given even when it equals the derived
    one, and an explicit 0 is written like any other value."""
    derived = {"req_arena": 100, "tflm_abi": 3, "opset_hash": 5}
    values = {"req_arena": 100, "tflm_abi": 3, "opset_hash": 0, "io_hash": None}
    lines = pg.describe_metadata(values, {"req_arena", "opset_hash"}, derived, "").splitlines()
    assert lines[0] == "Metadata (16 bytes):"
    assert "REQ_ARENA_BYTES" in lines[1] and lines[1].endswith("given")
    assert "TFLM_ABI" in lines[2] and lines[2].endswith("from the model")
    assert "OPSET_HASH" in lines[3] and "0x00000000" in lines[3] and lines[3].endswith("given")
    assert len(lines) == 4  # IO_HASH: neither given nor derived, not written


def test_explicit_zero_is_written(tmp_path):
    res, out = run(tmp_path, BASE, TARGET, "--no-meta", "--tflm-abi", "0", "--opset-hash", "0")
    assert res.returncode == 0, res.stderr
    assert tlvs(out.read_bytes()) == {ABI: bytes(2), OPSET: bytes(4)}


@pytest.mark.parametrize(
    "opt,value",
    [
        ("--tflm-abi", "65536"),
        ("--tflm-abi", "65539"),
        ("--req-arena", "4294967296"),
        ("--opset-hash", "0x100000000"),
        ("--io-hash", "-1"),
    ],
)
def test_value_that_does_not_fit_its_field_is_an_error(tmp_path, opt, value):
    """Not truncated: ABI 65539 would become 3, which passes a check it should fail."""
    res, out = run(tmp_path, BASE, TARGET, "--no-meta", opt, value)
    assert res.returncode == 2, res.stdout
    assert f"argument {opt}: {value} does not fit" in res.stderr
    assert not out.exists()


def test_encode_metadata_refuses_a_value_that_does_not_fit():
    with pytest.raises(ValueError, match="TFLM_ABI 65539 does not fit in 16 bits"):
        pg.encode_metadata(tflm_abi=65539)
