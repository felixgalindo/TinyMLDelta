"""PatchGen's OPSET_LIST metadata tag (roadmap 4.8).

With --opset-list PatchGen writes tag 0x07: one [builtin code u16][version u8]
entry per operator, in increasing code order. Without a value it derives the
list from the TFLite target; with CODE:VERSION pairs it writes those. A device
built with TMD_FEAT_OPSET_LIST asks its port about each entry before writing.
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

OPSET_LIST = 0x07
POSIX_TARGET = os.path.join(REPO_ROOT, "examples", "posix", "target.tflite")

needs_tflite = pytest.mark.skipif(
    importlib.util.find_spec("tflite") is None, reason="tflite is not installed"
)

# Runs PatchGen with `import tflite` failing, as on a machine without the package.
WITHOUT_TFLITE = (
    "import runpy, sys; sys.modules['tflite'] = None; sys.path.insert(0, sys.argv[1]); "
    "sys.argv = sys.argv[2:]; runpy.run_path(sys.argv[0], run_name='__main__')"
)


def run(tmp_path, target, *opts, hide_tflite=False):
    out = tmp_path / "p.tmd"
    if hide_tflite:
        cmd = [sys.executable, "-c", WITHOUT_TFLITE, CLI_DIR, PATCHGEN]
    else:
        cmd = [sys.executable, PATCHGEN]
    res = subprocess.run(
        cmd + [str(target), str(target), str(out), *opts], capture_output=True, text=True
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


def entries(value: bytes) -> list:
    assert len(value) % 3 == 0
    return [struct.unpack_from("<HB", value, i) for i in range(0, len(value), 3)]


def tiny_tflite(ops) -> bytes:
    """A TFLite model with one empty subgraph and these operator codes, each
    (deprecated_builtin_code, builtin_code, version), in this order."""
    import flatbuffers

    oc = importlib.import_module("tflite.OperatorCode")
    model = importlib.import_module("tflite.Model")
    subgraph = importlib.import_module("tflite.SubGraph")
    b = flatbuffers.Builder(256)
    subgraph.SubGraphStart(b)
    sg = subgraph.SubGraphEnd(b)
    codes = []
    for deprecated, builtin, version in ops:
        oc.OperatorCodeStart(b)
        oc.OperatorCodeAddDeprecatedBuiltinCode(b, deprecated)
        oc.OperatorCodeAddBuiltinCode(b, builtin)
        oc.OperatorCodeAddVersion(b, version)
        codes.append(oc.OperatorCodeEnd(b))
    model.ModelStartOperatorCodesVector(b, len(codes))
    for c in reversed(codes):
        b.PrependUOffsetTRelative(c)
    code_vec = b.EndVector()
    model.ModelStartSubgraphsVector(b, 1)
    b.PrependUOffsetTRelative(sg)
    sg_vec = b.EndVector()
    model.ModelStart(b)
    model.ModelAddVersion(b, 3)
    model.ModelAddOperatorCodes(b, code_vec)
    model.ModelAddSubgraphs(b, sg_vec)
    b.Finish(model.ModelEnd(b), file_identifier=b"TFL3")
    return bytes(b.Output())


def test_explicit_list_is_written_in_code_order(tmp_path):
    target = tmp_path / "t.bin"
    target.write_bytes(bytes(range(64)))
    res, out = run(tmp_path, target, "--opset-list", "9:12,3:5,0x102:1")
    assert res.returncode == 0, res.stderr
    assert tlvs(out.read_bytes())[OPSET_LIST] == bytes([3, 0, 5, 9, 0, 12, 2, 1, 1])
    assert "OPSET_LIST" in res.stdout and "3 operators" in res.stdout


@needs_tflite
def test_derived_list_one_entry_per_code_at_its_newest_version(tmp_path):
    """Codes as TFLite reads them: below 127 an old converter sets only the
    deprecated field; from 127 the deprecated field holds 127 and the code is
    in builtin_code. A code that appears twice keeps its newest version."""
    target = tmp_path / "t.tflite"
    target.write_bytes(tiny_tflite([(9, 9, 3), (127, 150, 1), (3, 0, 2), (3, 3, 5)]))
    res, out = run(tmp_path, target, "--opset-list")
    assert res.returncode == 0, res.stderr
    assert entries(tlvs(out.read_bytes())[OPSET_LIST]) == [(3, 5), (9, 3), (150, 1)]


@needs_tflite
def test_derived_list_reads_a_code_set_only_in_builtin_code(tmp_path):
    """TFLite reads the larger of builtin_code and the deprecated field, so a
    writer that sets only builtin_code below 127 means that code, not 0."""
    target = tmp_path / "t.tflite"
    target.write_bytes(tiny_tflite([(0, 3, 4), (9, 9, 1)]))
    res, out = run(tmp_path, target, "--opset-list")
    assert res.returncode == 0, res.stderr
    assert entries(tlvs(out.read_bytes())[OPSET_LIST]) == [(3, 4), (9, 1)]


@needs_tflite
def test_operator_hash_reads_codes_as_the_list_does(tmp_path):
    """OPSET_HASH and OPSET_LIST name the same operators: a code set in
    builtin_code only, in the deprecated field only, or in both hashes the
    same."""
    mc = importlib.import_module("tinymldelta_meta_compute")
    hashes = set()
    for fields in [(3, 3, 1), (0, 3, 1), (3, 0, 1)]:
        path = tmp_path / f"m{len(hashes)}.tflite"
        path.write_bytes(tiny_tflite([fields]))
        hashes.add(mc.compute_from_tflite(str(path))[1])
    assert len(hashes) == 1, hashes


@needs_tflite
def test_derived_list_of_a_converted_model(tmp_path):
    res, out = run(tmp_path, POSIX_TARGET, "--opset-list")
    assert res.returncode == 0, res.stderr
    assert entries(tlvs(out.read_bytes())[OPSET_LIST]) == [(9, 1)]  # FULLY_CONNECTED


@needs_tflite
def test_list_is_written_with_no_meta(tmp_path):
    """--opset-list asks for the list, so --no-meta leaves only that tag."""
    res, out = run(tmp_path, POSIX_TARGET, "--no-meta", "--opset-list")
    assert res.returncode == 0, res.stderr
    assert set(tlvs(out.read_bytes())) == {OPSET_LIST}


@needs_tflite
def test_no_list_by_default(tmp_path):
    res, out = run(tmp_path, POSIX_TARGET)
    assert res.returncode == 0, res.stderr
    assert OPSET_LIST not in tlvs(out.read_bytes())


def test_derive_from_a_target_that_is_not_tflite_fails(tmp_path):
    target = tmp_path / "t.bin"
    target.write_bytes(bytes(64))
    res, out = run(tmp_path, target, "--opset-list")
    assert res.returncode != 0
    assert "--opset-list" in res.stderr and "TFLite" in res.stderr
    assert not out.exists()


def test_derive_without_the_tflite_package_fails(tmp_path):
    res, out = run(tmp_path, POSIX_TARGET, "--opset-list", hide_tflite=True)
    assert res.returncode != 0
    assert "--opset-list" in res.stderr and "tflite" in res.stderr
    assert not out.exists()


@pytest.mark.parametrize(
    "value, why",
    [
        pytest.param("3", "CODE:VERSION", id="no-version"),
        pytest.param("3:5,x:1", "CODE:VERSION", id="not-a-number"),
        pytest.param("3:5,3:6", "operator 3 twice", id="twice"),
        pytest.param("65536:1", "code 65536", id="code-too-big"),
        pytest.param("-1:1", "code -1", id="code-negative"),
        pytest.param("3:256", "version 256", id="version-too-big"),
        pytest.param("3:-1", "version -1", id="version-negative"),
        pytest.param(",".join(f"{c}:1" for c in range(86)), "at most 85", id="86-operators"),
    ],
)
def test_bad_explicit_list_fails(tmp_path, value, why):
    target = tmp_path / "t.bin"
    target.write_bytes(bytes(64))
    res, out = run(tmp_path, target, f"--opset-list={value}")
    assert res.returncode != 0
    assert why in res.stderr
    assert not out.exists()


def test_largest_list_fits_one_tag(tmp_path):
    target = tmp_path / "t.bin"
    target.write_bytes(bytes(64))
    value = ",".join(f"{c}:1" for c in range(85))
    res, out = run(tmp_path, target, f"--opset-list={value}")
    assert res.returncode == 0, res.stderr
    assert len(tlvs(out.read_bytes())[OPSET_LIST]) == 255


def test_same_inputs_same_patch(tmp_path):
    target = tmp_path / "t.bin"
    target.write_bytes(bytes(range(64)))
    res, out = run(tmp_path, target, "--opset-list", "9:12,3:5")
    assert res.returncode == 0, res.stderr
    first = out.read_bytes()
    res, out = run(tmp_path, target, "--opset-list", "3:5,9:12")
    assert res.returncode == 0, res.stderr
    assert out.read_bytes() == first


def test_parse_metadata_applies_the_core_rules():
    """parse_metadata mirrors the core: a whole number of entries, once."""
    one = pg.tlv(OPSET_LIST, bytes([3, 0, 5]))
    assert pg.parse_metadata(one) == {OPSET_LIST: bytes([3, 0, 5])}
    assert pg.parse_metadata(pg.tlv(OPSET_LIST, b"")) == {OPSET_LIST: b""}
    with pytest.raises(ValueError, match="multiple of 3"):
        pg.parse_metadata(pg.tlv(OPSET_LIST, bytes(4)))
    with pytest.raises(ValueError, match="repeated"):
        pg.parse_metadata(one + one)
