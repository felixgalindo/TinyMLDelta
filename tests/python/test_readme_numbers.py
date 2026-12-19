"""The numbers README.md states, recomputed (roadmap 3.3 and 3.4).

Every number in the README comes from a committed script, named next to it.
These tests read the README's tables and run those scripts, so a change that
moves a number fails here until the README is updated:

- the patch-size table, from PatchGen on the committed `examples/modelgen/`
  models, with the model size and the metadata size the prose gives, and the
  POSIX demo output the README shows. Skipped without the `tflite` package,
  which derives the metadata the default patch carries.
- the committed models themselves, from `examples/modelgen/make_models.py`
  with the TensorFlow version its README names. Skipped without TensorFlow,
  or with another version.
- the footprint table (code, data and peak stack), from
  `tests/size/measure_size.sh`, with the compiler the README names. Another
  compiler version gives other sizes, so the test skips, unless
  README_FOOTPRINT_REQUIRED=1 (set in CI's size job): then a different
  version fails, and the README needs measuring again. Skipped without
  arm-none-eabi-gcc (CROSS_CC overrides the compiler).
"""

import os
import re
import shlex
import shutil
import subprocess
import sys

import hashlib
import importlib.util

import pytest
from conftest import PATCHGEN, REPO_ROOT

README = os.path.join(REPO_ROOT, "README.md")
MODELGEN = os.path.join(REPO_ROOT, "examples", "modelgen")
MEASURE_SIZE = os.path.join(REPO_ROOT, "tests", "size", "measure_size.sh")
FLASH_LAYOUT = os.path.join(REPO_ROOT, "examples", "posix", "flash_layout.h")
CROSS_CC = os.environ.get("CROSS_CC", "arm-none-eabi-gcc")
FULL_MODEL = "(full model)"


def readme_section(heading):
    """The README text from `heading` (a whole line) to the next heading,
    not counting lines inside fenced code blocks."""
    with open(README, encoding="utf-8") as f:
        text = f.read()
    lines = text.splitlines()
    assert heading in lines, f"README has no line {heading!r}"
    start = lines.index(heading) + 1
    end = start
    in_code = False
    while end < len(lines):
        if lines[end].startswith("```"):
            in_code = not in_code
        elif not in_code and lines[end].startswith("#"):
            break
        end += 1
    return "\n".join(lines[start:end])


def markdown_table(section):
    """The first table in `section`, as a list of {header: cell} rows."""
    rows = [line for line in section.splitlines() if line.startswith("|")]
    assert len(rows) >= 3, "no table in the section"

    def cells(line):
        return [c.strip() for c in line.strip().strip("|").split("|")]

    header = cells(rows[0])
    return [dict(zip(header, cells(line))) for line in rows[2:]]


def size_bytes(cell):
    """'1,528 B' -> 1528."""
    m = re.fullmatch(r"([\d,]+) B", cell)
    assert m, f"not a size in bytes: {cell!r}"
    return int(m.group(1).replace(",", ""))


def patchgen_options(cell):
    """'`--no-meta`' -> ['--no-meta']; 'none' -> []."""
    if cell == "none":
        return []
    m = re.fullmatch(r"`([^`]*)`", cell)
    assert m, f"options must be 'none' or in backticks: {cell!r}"
    return shlex.split(m.group(1))


def prose(section):
    """`section` without its tables and fenced code blocks."""
    out, in_code = [], False
    for line in section.splitlines():
        if line.startswith("```"):
            in_code = not in_code
        elif not in_code and not line.startswith("|"):
            out.append(line)
    return " ".join(" ".join(out).split())


def patch_size(tmp_path, *options):
    """The size of the patch PatchGen makes from the committed models."""
    out = tmp_path / "patch.tmd"
    cmd = [sys.executable, PATCHGEN, os.path.join(MODELGEN, "base.tflite")]
    cmd += [os.path.join(MODELGEN, "target.tflite"), str(out), *options]
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stdout + res.stderr
    return out.stat().st_size


def test_patch_size_table_matches_patchgen(tmp_path):
    pytest.importorskip("tflite")
    model_len = os.path.getsize(os.path.join(MODELGEN, "target.tflite"))
    assert os.path.getsize(os.path.join(MODELGEN, "base.tflite")) == model_len
    section = readme_section("### Patch size on a synthetic change")
    rows = markdown_table(section)
    assert len(rows) >= 4
    for row in rows:
        if row["PatchGen options"] == FULL_MODEL:
            size = model_len
        else:
            size = patch_size(tmp_path, *patchgen_options(row["PatchGen options"]))
        assert size_bytes(row["Size"]) == size, row
        assert row["Share of the model"] == f"{100 * size / model_len:.2f}%", row
    # The prose (not the table, which has it too) names the model size the
    # table divides by, and the metadata the default patch carries.
    text = prose(section)
    assert f"are {model_len:,} B each" in text
    meta = patch_size(tmp_path) - patch_size(tmp_path, "--no-meta")
    assert f"derives the {meta} bytes of metadata" in text


def test_demo_output_in_readme_matches(tmp_path):
    """The POSIX demo output the README shows: the default patch, the model
    sizes, and slot B's offset in the flash image (flash_layout.h)."""
    pytest.importorskip("tflite")
    section = readme_section("### Patch size on a synthetic change")
    shown = dict(re.findall(r"\[run_demo\] (\w[\w ]*?)\s*:\s*(\d+) bytes", section))
    assert shown == {
        "Patch size": str(patch_size(tmp_path)),
        "Base model size": str(os.path.getsize(os.path.join(MODELGEN, "base.tflite"))),
        "Target model size": str(os.path.getsize(os.path.join(MODELGEN, "target.tflite"))),
    }
    with open(FLASH_LAYOUT, encoding="utf-8") as f:
        m = re.search(r"#define TMD_POSIX_SLOT_BYTES\s+\((\d+)u \* (\d+)u\)", f.read())
    assert m, "TMD_POSIX_SLOT_BYTES is not (N * M) in flash_layout.h"
    slot_b = int(m.group(1)) * int(m.group(2))
    assert f"target model found at offset {slot_b} in flash image" in section


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


@pytest.mark.skipif(
    importlib.util.find_spec("tensorflow") is None, reason="tensorflow is not installed"
)
def test_make_models_reproduces_the_committed_models(tmp_path):
    """make_models.py, with the seed and TensorFlow version
    examples/modelgen/README.md names, writes the committed models byte for
    byte, into --out-dir and nowhere else."""
    with open(os.path.join(MODELGEN, "README.md"), encoding="utf-8") as f:
        m = re.search(r"--seed (\d+)`\s+and\s+TensorFlow\s+(\d+\.\d+\.\d+)", f.read())
    assert m, "examples/modelgen/README.md must name the seed and the TensorFlow version"
    seed, tf_version = m.groups()
    script = os.path.join(MODELGEN, "make_models.py")
    committed = {n: sha256(os.path.join(MODELGEN, n)) for n in ("base.tflite", "target.tflite")}
    res = subprocess.run(
        [sys.executable, script, "--seed", seed, "--out-dir", str(tmp_path)],
        capture_output=True,
        text=True,
        check=False,
        cwd=MODELGEN,
    )
    assert res.returncode == 0, res.stdout + res.stderr
    assert {n: sha256(os.path.join(MODELGEN, n)) for n in committed} == committed
    if f"TensorFlow {tf_version}" not in res.stdout:
        pytest.skip(f"the committed models were made with TensorFlow {tf_version}")
    assert {n: sha256(tmp_path / n) for n in committed} == committed


def measured_sizes():
    res = subprocess.run([MEASURE_SIZE], capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stdout + res.stderr
    sizes = {}
    for row in markdown_table(res.stdout):
        sizes[row["Configuration"]] = {
            "Code": int(row["Code (.text)"]),
            "Read-only data": int(row["Read-only data (.rodata)"]),
            "Static RAM": int(row[".data"]) + int(row[".bss"]),
            "Peak stack": int(row["Peak stack"]),
        }
    return sizes


@pytest.mark.skipif(shutil.which(CROSS_CC) is None, reason=f"{CROSS_CC} is not installed")
def test_footprint_table_matches_measure_size():
    section = readme_section("### Footprint")
    m = re.search(r"arm-none-eabi-gcc (\d+\.\d+\.\d+)", section)
    assert m, "the footprint section must name the compiler version"
    version = subprocess.run(
        [CROSS_CC, "-dumpfullversion"], capture_output=True, text=True, check=True
    ).stdout.strip()
    if version != m.group(1):
        message = (
            f"README footprint was measured with arm-none-eabi-gcc {m.group(1)}; "
            f"this is {version}"
        )
        if os.environ.get("README_FOOTPRINT_REQUIRED") == "1":
            pytest.fail(message + ": run measure_size.sh and update the table")
        pytest.skip(message)
    measured = measured_sizes()
    rows = markdown_table(section)
    assert {row["Build"] for row in rows} == set(measured), "one row per configuration"
    for row in rows:
        for column in ("Code", "Read-only data", "Static RAM", "Peak stack"):
            assert size_bytes(row[column]) == measured[row["Build"]][column], (
                row["Build"],
                column,
            )
