"""The numbers README.md states, recomputed (roadmap 3.3 and 3.4).

Every number in the README comes from a committed script, named next to it.
These tests read the README's tables and run those scripts, so a change that
moves a number fails here until the README is updated:

- the patch-size table, from PatchGen on the committed `examples/modelgen/`
  models. Skipped without the `tflite` package, which derives the metadata
  the default patch carries.
- the footprint table, from `tests/size/measure_size.sh`, with the compiler
  the README names. Another compiler version gives other sizes, so the test
  skips, unless README_FOOTPRINT_REQUIRED=1 (set in CI's size job): then a
  different version fails, and the README needs measuring again. Skipped
  without arm-none-eabi-gcc (CROSS_CC overrides the compiler).
"""

import os
import re
import shlex
import shutil
import subprocess
import sys

import pytest
from conftest import PATCHGEN, REPO_ROOT

README = os.path.join(REPO_ROOT, "README.md")
MODELGEN = os.path.join(REPO_ROOT, "examples", "modelgen")
MEASURE_SIZE = os.path.join(REPO_ROOT, "tests", "size", "measure_size.sh")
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


def test_patch_size_table_matches_patchgen(tmp_path):
    pytest.importorskip("tflite")
    base = os.path.join(MODELGEN, "base.tflite")
    target = os.path.join(MODELGEN, "target.tflite")
    model_len = os.path.getsize(target)
    section = readme_section("### Patch size on a synthetic change")
    rows = markdown_table(section)
    assert len(rows) >= 4
    for row in rows:
        if row["PatchGen options"] == FULL_MODEL:
            size = model_len
        else:
            out = tmp_path / "patch.tmd"
            cmd = [sys.executable, PATCHGEN, base, target, str(out)]
            res = subprocess.run(
                cmd + patchgen_options(row["PatchGen options"]),
                capture_output=True,
                text=True,
                check=False,
            )
            assert res.returncode == 0, res.stdout + res.stderr
            size = out.stat().st_size
        assert size_bytes(row["Size"]) == size, row
        assert row["Share of the model"] == f"{100 * size / model_len:.2f}%", row
    # The prose names the model size the table divides by.
    assert f"{model_len:,} B" in section


def measured_sizes():
    res = subprocess.run([MEASURE_SIZE], capture_output=True, text=True, check=False)
    assert res.returncode == 0, res.stdout + res.stderr
    sizes = {}
    for row in markdown_table(res.stdout):
        sizes[row["Configuration"]] = {
            "Code": int(row["Code (.text)"]),
            "Read-only data": int(row["Read-only data (.rodata)"]),
            "Static RAM": int(row[".data"]) + int(row[".bss"]),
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
        for column in ("Code", "Read-only data", "Static RAM"):
            assert size_bytes(row[column]) == measured[row["Build"]][column], (
                row["Build"],
                column,
            )
