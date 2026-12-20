"""The code-size budget check (tests/size/measure_size.sh --check, roadmap 2.4).

Each configuration measure_size.sh builds has a maximum code (.text) size in
tests/size/budget.txt. --check fails when a configuration is over its budget,
has none, or the file names a configuration the script does not build.
Skipped without arm-none-eabi-gcc (CROSS_CC overrides the compiler).
"""

import os
import shutil
import subprocess

import pytest
from conftest import REPO_ROOT

SCRIPT = os.path.join(REPO_ROOT, "tests", "size", "measure_size.sh")
BUDGET = os.path.join(REPO_ROOT, "tests", "size", "budget.txt")
CONFIGS = ("defaults", "lz4", "legacy", "posonly", "log")

pytestmark = pytest.mark.skipif(
    shutil.which(os.environ.get("CROSS_CC", "arm-none-eabi-gcc")) is None,
    reason="arm-none-eabi-gcc is not installed",
)


def measure(*args, budget=None):
    env = dict(os.environ)
    if budget is not None:
        env["BUDGET_FILE"] = str(budget)
    return subprocess.run([SCRIPT, *args], capture_output=True, text=True, env=env, check=False)


def budget_file(tmp_path, **sizes):
    path = tmp_path / "budget.txt"
    lines = ["# test budget"] + [f"{name} {size}" for name, size in sizes.items()]
    path.write_text("\n".join(lines) + "\n")
    return path


def test_every_configuration_is_within_the_committed_budget():
    res = measure("--check")
    assert res.returncode == 0, res.stdout + res.stderr
    for name in CONFIGS:
        assert f"| {name} |" in res.stdout


def test_the_committed_budget_keeps_the_roadmap_targets():
    """The default build and the LZ4 build keep the targets the plan states."""
    entries = {}
    with open(BUDGET) as f:
        for line in f:
            if line.strip() and not line.startswith("#"):
                name, size = line.split()
                entries[name] = int(size)
    assert set(entries) == set(CONFIGS)
    assert entries["defaults"] <= 2048
    assert entries["lz4"] <= 2560


def test_over_budget_fails(tmp_path):
    sizes = {name: 100000 for name in CONFIGS}
    sizes["defaults"] = 100
    res = measure("--check", budget=budget_file(tmp_path, **sizes))
    assert res.returncode == 1
    assert "defaults" in res.stderr and "over its budget of 100" in res.stderr


def test_configuration_without_a_budget_fails(tmp_path):
    sizes = {name: 100000 for name in CONFIGS if name != "log"}
    res = measure("--check", budget=budget_file(tmp_path, **sizes))
    assert res.returncode == 1
    assert "log has no budget" in res.stderr


def test_budget_for_an_unknown_configuration_fails(tmp_path):
    sizes = {name: 100000 for name in CONFIGS}
    sizes["retired"] = 100000
    res = measure("--check", budget=budget_file(tmp_path, **sizes))
    assert res.returncode == 1
    assert "retired" in res.stderr


def test_without_check_only_reports(tmp_path):
    sizes = {name: 1 for name in CONFIGS}
    res = measure(budget=budget_file(tmp_path, **sizes))
    assert res.returncode == 0, res.stderr
    assert "| defaults |" in res.stdout


def test_missing_size_tool_fails():
    """Without the size tool every size would read as 0 and pass the budget."""
    env = dict(os.environ, CROSS_SIZE="/nonexistent/arm-none-eabi-size")
    res = subprocess.run([SCRIPT, "--check"], capture_output=True, text=True, env=env, check=False)
    assert res.returncode == 2, res.stdout + res.stderr
    assert "/nonexistent/arm-none-eabi-size not found" in res.stderr


@pytest.mark.parametrize(
    "extra,why",
    [
        ("defaults 100", "defaults has 2 budgets"),
        ("defaults 1k", "'1k' is not a whole number of bytes"),
        ("defaults", "'defaults' needs one budget"),
    ],
    ids=["repeated", "not-a-number", "missing-number"],
)
def test_malformed_budget_file_fails(tmp_path, extra, why):
    path = budget_file(tmp_path, **{name: 100000 for name in CONFIGS})
    path.write_text(path.read_text() + extra + "\n")
    res = measure("--check", budget=path)
    assert res.returncode == 2, res.stdout + res.stderr
    assert why in res.stderr
