"""The peak-stack measurement (tests/size/stack_usage.py, roadmap 3.4).

stack_usage.py reads the call graph gcc writes with -fcallgraph-info=su and
sums the frames along the deepest path from each entry point. These tests
give it small graphs in gcc's format, one rule each, then run it on the core
built for Cortex-M4 (skipped without arm-none-eabi-gcc; CROSS_CC overrides).
"""

import os
import shutil
import subprocess
import sys

import pytest
from conftest import REPO_ROOT

SCRIPT = os.path.join(REPO_ROOT, "tests", "size", "stack_usage.py")
CROSS_CC = os.environ.get("CROSS_CC", "arm-none-eabi-gcc")
ENTRIES = ("tmd_apply", "tmd_apply_patch_from_memory")


def node(name, size=None, qualifier="static"):
    """A node line as gcc writes it; no size for an external function."""
    if size is None:
        return f'node: {{ title: "{name}" label: "{name}\\nlib.h:1:1" shape : ellipse }}'
    return f'node: {{ title: "c.c:{name}" label: "{name}\\nc.c:1:1\\n{size} bytes ({qualifier})" }}'


def edge(source, target):
    def title(name):
        return name if name in ("__indirect_call", "memcpy", "tmd_ports") else f"c.c:{name}"

    return (
        f'edge: {{ sourcename: "{title(source)}" targetname: "{title(target)}" label: "c.c:2:2" }}'
    )


def run(tmp_path, lines, *entries):
    graph = tmp_path / "c.ci"
    graph.write_text('graph: { title: "c.c"\n' + "\n".join(lines) + "\n}\n")
    return subprocess.run(
        [sys.executable, SCRIPT, str(graph), *entries], capture_output=True, text=True, check=False
    )


def test_the_deepest_path_is_summed(tmp_path):
    lines = [
        node("entry", 16),
        node("shallow", 100),
        node("deep", 40),
        node("deeper", 80),
        edge("entry", "shallow"),
        edge("entry", "deep"),
        edge("deep", "deeper"),
    ]
    res = run(tmp_path, lines, "entry")
    assert res.returncode == 0, res.stderr
    assert res.stdout == "entry 136 B: entry 16 > deep 40 > deeper 80\n"


def test_calls_outside_the_object_are_not_counted(tmp_path):
    lines = [
        node("entry", 16),
        'node: { title: "__indirect_call" label: "Indirect Call Placeholder" shape : ellipse }',
        'node: { title: "memcpy" label: "__builtin_memcpy\\n<built-in>" shape : ellipse }',
        node("tmd_ports"),
        edge("entry", "__indirect_call"),
        edge("entry", "memcpy"),
        edge("entry", "tmd_ports"),
    ]
    res = run(tmp_path, lines, "entry")
    assert res.returncode == 0, res.stderr
    assert res.stdout == "entry 16 B: entry 16\n"


def test_each_entry_is_reported(tmp_path):
    lines = [
        node("a", 8),
        node("b", 24),
        node("shared", 4),
        edge("a", "shared"),
        edge("b", "shared"),
    ]
    res = run(tmp_path, lines, "a", "b")
    assert res.returncode == 0, res.stderr
    assert res.stdout.splitlines() == ["a 12 B: a 8 > shared 4", "b 28 B: b 24 > shared 4"]


def test_recursion_fails(tmp_path):
    lines = [node("entry", 8), node("f", 8), node("g", 8), edge("entry", "f"), edge("f", "g")]
    lines.append(edge("g", "f"))
    res = run(tmp_path, lines, "entry")
    assert res.returncode == 1
    assert res.stderr == "stack_usage: recursion through f: no bound\n"


def test_a_dynamic_frame_fails(tmp_path):
    for qualifier in ("dynamic", "dynamic,bounded"):
        lines = [node("entry", 8), node("vla", 32, qualifier), edge("entry", "vla")]
        res = run(tmp_path, lines, "entry")
        assert res.returncode == 1, qualifier
        assert f"vla has a {qualifier} frame" in res.stderr


def test_a_function_without_a_frame_size_fails(tmp_path):
    """A function defined in the object always has a frame size; one whose
    size cannot be read is not counted as 0 bytes."""
    unreadable = 'node: { title: "c.c:mid" label: "mid\\nc.c:1:1\\n24 bytes" }'
    lines = [node("entry", 16), unreadable, node("leaf", 8)]
    lines += [edge("entry", "mid"), edge("mid", "leaf")]
    res = run(tmp_path, lines, "entry")
    assert res.returncode == 1, res.stdout
    assert "no frame size for mid" in res.stderr


def test_a_missing_entry_fails(tmp_path):
    res = run(tmp_path, [node("other", 8)], "entry")
    assert res.returncode == 1
    assert "entry point entry not found" in res.stderr


@pytest.mark.skipif(shutil.which(CROSS_CC) is None, reason=f"{CROSS_CC} is not installed")
def test_the_core_has_a_bounded_peak(tmp_path):
    """The default build: both entry points measured, every frame static and
    no recursion."""
    subprocess.run(
        [
            CROSS_CC,
            *"-mcpu=cortex-m4 -mthumb -Os -std=c99 -fcallgraph-info=su".split(),
            "-I",
            os.path.join(REPO_ROOT, "runtime", "include"),
            "-c",
            os.path.join(REPO_ROOT, "runtime", "src", "tinymldelta_core.c"),
            "-o",
            str(tmp_path / "core.o"),
        ],
        check=True,
    )
    res = subprocess.run(
        [sys.executable, SCRIPT, str(tmp_path / "core.ci"), *ENTRIES],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stderr
    lines = res.stdout.splitlines()
    assert [line.split()[0] for line in lines] == list(ENTRIES)
    for line in lines:
        total = int(line.split()[1])
        # At least the work buffer and the read buffer, which the apply holds.
        assert total > 1024 + 64, line
