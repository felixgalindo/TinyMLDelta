"""The size budget check (tests/size/measure_size.sh --check, roadmap 2.4, 3.4).

Each configuration measure_size.sh builds has a maximum code (.text) size and
a maximum peak stack in tests/size/budget.txt. --check fails when a
configuration is over either budget, lacks one, or the file names a
configuration the script does not build.
Skipped without arm-none-eabi-gcc (CROSS_CC overrides the compiler).
"""

import os
import shutil
import subprocess

import pytest
from conftest import REPO_ROOT

SCRIPT = os.path.join(REPO_ROOT, "tests", "size", "measure_size.sh")
BUDGET = os.path.join(REPO_ROOT, "tests", "size", "budget.txt")
CONFIGS = ("defaults", "lz4", "legacy", "lz4legacy", "posonly", "log", "ops")

pytestmark = pytest.mark.skipif(
    shutil.which(os.environ.get("CROSS_CC", "arm-none-eabi-gcc")) is None,
    reason="arm-none-eabi-gcc is not installed",
)


def measure(*args, budget=None, **extra_env):
    env = dict(os.environ, **extra_env)
    if budget is not None:
        env["BUDGET_FILE"] = str(budget)
    return subprocess.run([SCRIPT, *args], capture_output=True, text=True, env=env, check=False)


def budget_file(tmp_path, stacks=None, **sizes):
    """A budget file: each configuration's code budget from sizes, and its
    stack budget from stacks (default 100,000 B; None leaves it out)."""
    stacks = stacks or {}
    path = tmp_path / "budget.txt"
    lines = ["# test budget"]
    for name, size in sizes.items():
        stack = stacks.get(name, 100000)
        lines.append(f"{name} {size}" + ("" if stack is None else f" {stack}"))
    path.write_text("\n".join(lines) + "\n")
    return path


def test_every_configuration_is_within_the_committed_budget():
    res = measure("--check")
    assert res.returncode == 0, res.stdout + res.stderr
    for name in CONFIGS:
        assert f"| {name} |" in res.stdout
    assert "| Peak stack | Stack budget |" in res.stdout


def test_the_committed_budget_keeps_the_roadmap_targets():
    """The default build and the LZ4 build keep the targets the plan states."""
    entries = {}
    with open(BUDGET) as f:
        for line in f:
            if line.strip() and not line.startswith("#"):
                name, size, _stack = line.split()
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
        ("defaults 100 100", "defaults is listed 2 times"),
        ("defaults 1k 100", "'1k' is not a whole number of bytes"),
        ("defaults 100 1k", "'1k' is not a whole number of bytes"),
        ("defaults", "'defaults' needs a code budget and a stack budget"),
        ("defaults 100 100 100", "'defaults' needs a code budget and a stack budget"),
    ],
    ids=["repeated", "code-not-a-number", "stack-not-a-number", "no-budget", "extra-field"],
)
def test_malformed_budget_file_fails(tmp_path, extra, why):
    path = budget_file(tmp_path, **{name: 100000 for name in CONFIGS})
    path.write_text(path.read_text() + extra + "\n")
    res = measure("--check", budget=path)
    assert res.returncode == 2, res.stdout + res.stderr
    assert why in res.stderr


def test_over_the_stack_budget_fails(tmp_path):
    sizes = {name: 100000 for name in CONFIGS}
    res = measure("--check", budget=budget_file(tmp_path, stacks={"defaults": 100}, **sizes))
    assert res.returncode == 1
    assert "defaults peak stack is" in res.stderr
    assert "over its budget of 100 B" in res.stderr


def test_configuration_without_a_stack_budget_fails(tmp_path):
    sizes = {name: 100000 for name in CONFIGS}
    res = measure("--check", budget=budget_file(tmp_path, stacks={"lz4": None}, **sizes))
    assert res.returncode == 1
    assert "lz4 has no stack budget" in res.stderr


def test_peak_stack_is_measured_for_every_configuration():
    """Each build's peak holds at least the work buffer and the read buffer."""
    res = measure()
    assert res.returncode == 0, res.stderr
    rows = [line for line in res.stdout.splitlines() if line.startswith("| ")]
    header = [c.strip() for c in rows[0].strip("|").split("|")]
    for line in rows[2:]:
        row = dict(zip(header, (c.strip() for c in line.strip("|").split("|"))))
        assert int(row["Peak stack"]) > 1024 + 64, row


def test_a_stack_without_a_bound_fails():
    """stack_usage.py exits 1 on recursion or a frame that is not static; a
    command that always fails stands in for it."""
    res = measure("--check", PYTHON="false")
    assert res.returncode == 1
    assert "| defaults |" in res.stdout and "| unbounded |" in res.stdout
    assert "defaults has no stack bound" in res.stderr
