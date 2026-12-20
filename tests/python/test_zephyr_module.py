"""The Zephyr module's files agree with the core and with each other (roadmap 4.1).

The module's tests run in CI's Zephyr job; these checks need no Zephyr tree:

- the committed fixture is what zephyr/fixtures/make_fixture.py writes;
- every option in tinymldelta_config.h is mapped from Kconfig in
  zephyr/CMakeLists.txt, or listed there as not mapped;
- each mapping sets the macro the Kconfig option's prompt names, and the
  option's default equals the core's default for that macro;
- module.yml names files that exist;
- each board's partitions: two slots of equal size, page-aligned, not
  overlapping each other, the staging partition or the settings storage;
- native_sim's flash writes in blocks of more than one byte;
- each app's overlay includes a partition layout that exists.
"""

import os
import re
import subprocess
import sys

import pytest
from conftest import REPO_ROOT

ZEPHYR = os.path.join(REPO_ROOT, "zephyr")
CONFIG_H = os.path.join(REPO_ROOT, "runtime", "include", "tinymldelta_config.h")
PAGE = 4096  # erase page of both boards' flash (native_sim.dts, nrf52840.dtsi)

# The settings storage each layout must leave alone: (offset, size).
STORAGE = {
    "tmd_native_sim.dtsi": (0xFC000, 0x4000),
    "tmd_nrf52840dk_nrf52840.dtsi": (0xF8000, 0x8000),
}


def read(*parts):
    with open(os.path.join(ZEPHYR, *parts), encoding="utf-8") as f:
        return f.read()


def core_options():
    with open(CONFIG_H, encoding="utf-8") as f:
        return set(re.findall(r"^#ifndef (TMD_\w+)", f.read(), re.M))


def core_default(name):
    with open(CONFIG_H, encoding="utf-8") as f:
        text = f.read()
    m = re.search(rf"^#ifndef {name}\n#define {name} ([^/\n]+)", text, re.M)
    assert m, name
    value = m.group(1).strip().rstrip("u")
    assert re.fullmatch(r"[0-9a-fx()* ]+", value), (name, value)
    return eval(value, {})  # a literal or a product, "(64 * 1024)"


def cmake_mappings():
    """[(Kconfig option, core macro)], as zephyr/CMakeLists.txt maps them."""
    cmake = read("CMakeLists.txt")
    pairs = re.findall(r"tmd_bool\((TMD_\w+) CONFIG_(TINYMLDELTA\w+)\)", cmake)
    pairs += re.findall(r"\b(TMD_\w+)=\$\{CONFIG_(TINYMLDELTA\w+)\}", cmake)
    return sorted((option, macro) for macro, option in pairs)


def kconfig_prompts():
    """{name: prompt} for each option in zephyr/Kconfig that has one."""
    text = read("Kconfig")
    return dict(re.findall(r'^(?:menu)?config (\w+)\n\s*(?:bool|int|hex) "([^"]*)"', text, re.M))


def kconfig_options():
    """{name: default} for each option in zephyr/Kconfig."""
    options = {}
    for block in re.split(r"\n(?=(?:menu)?config )", read("Kconfig")):
        m = re.match(r"(?:menu)?config (\w+)", block)
        if m:
            d = re.search(r"^\s*default (\S+)", block, re.M)
            options[m.group(1)] = d.group(1) if d else None
    return options


def test_fixture_is_current():
    res = subprocess.run(
        [sys.executable, os.path.join(ZEPHYR, "fixtures", "make_fixture.py"), "--check"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stderr


def test_every_core_option_is_mapped_or_listed():
    cmake = read("CMakeLists.txt")
    mapped = set(re.findall(r"tmd_bool\((TMD_\w+)", cmake))
    mapped |= set(re.findall(r"\b(TMD_\w+)=\$\{CONFIG_", cmake))
    note = cmake[cmake.index("# Not mapped") :]
    listed = set(re.findall(r"\b(TMD_\w+)", note))
    options = core_options()
    assert not mapped & listed, "an option is both mapped and listed as not mapped"
    assert options - mapped - listed == set(), "options neither mapped nor listed"
    assert (mapped | listed) - options == set(), "names that are not core options"


def test_every_kconfig_option_is_used():
    cmake = read("CMakeLists.txt")
    used = set(re.findall(r"CONFIG_(TINYMLDELTA\w*)", cmake))
    port = read("src", "tmd_port_zephyr.c")
    defined = set(kconfig_options())
    assert used - defined == set(), "CMakeLists.txt uses options Kconfig lacks"
    # TINYMLDELTA_PORT selects the port source in CMakeLists.txt too.
    assert defined - used == set(), "Kconfig options nothing uses"
    assert "CONFIG_TINYMLDELTA" not in port, "the port reads the core's macros, not Kconfig"


def test_each_option_sets_the_macro_its_prompt_names():
    """A swapped mapping, TMD_FEAT_RLE from the COPY/ADD option say, fails here
    even when the two defaults agree."""
    pairs = cmake_mappings()
    assert len(pairs) == 17, pairs
    prompts = kconfig_prompts()
    for option, macro in pairs:
        assert prompts[option].endswith(f"({macro})"), (option, macro, prompts[option])


@pytest.mark.parametrize("option, macro", cmake_mappings())
def test_kconfig_default_is_the_core_default(option, macro):
    default = kconfig_options()[option]
    if default is None or default in ("y", "n"):
        value = 1 if default == "y" else 0  # a bool without a default is n
    else:
        value = int(default, 0)
    assert value == core_default(macro), (option, default)


def test_module_yml_names_files_that_exist():
    """Paths in module.yml are relative to the module root, the repository."""
    text = read("module.yml")
    paths = re.findall(r"^\s+(?:cmake|kconfig): (\S+)$|^\s+- (\S+)$", text, re.M)
    paths = [a or b for a, b in paths]
    assert {"zephyr", "zephyr/Kconfig", "zephyr/samples", "zephyr/tests"} <= set(paths)
    for path in paths:
        assert os.path.exists(os.path.join(REPO_ROOT, path)), path


def partitions(dtsi):
    """{label: (offset, size)} of the partitions a layout file defines."""
    text = read("dts", dtsi)
    found = re.findall(r"(\w+): partition@\w+ \{[^}]*reg = <(0x[0-9a-f]+) (0x[0-9a-f]+)>", text)
    return {label: (int(off, 16), int(size, 16)) for label, off, size in found}


@pytest.mark.parametrize("dtsi", sorted(STORAGE))
def test_partition_layout(dtsi):
    parts = partitions(dtsi)
    assert set(parts) == {"tmd_slot_a", "tmd_slot_b", "tmd_staging"}
    assert parts["tmd_slot_a"][1] == parts["tmd_slot_b"][1], "slots of equal size"
    regions = sorted(list(parts.values()) + [STORAGE[dtsi]])
    for off, size in regions:
        assert off % PAGE == 0 and size % PAGE == 0, (hex(off), hex(size))
    for (off, size), (next_off, _) in zip(regions, regions[1:]):
        assert off + size <= next_off, "regions overlap"


def test_native_sim_writes_in_blocks():
    """native_sim's simulated flash writes single bytes unless the layout says
    otherwise; a larger block makes the tests cover the padding of the last
    write and the port's alignment checks, as on real flash."""
    m = re.search(
        r"&flash0 \{[^}]*?write-block-size = <(\d+)>;", read("dts", "tmd_native_sim.dtsi")
    )
    assert m, "tmd_native_sim.dtsi sets no write-block-size on flash0"
    block = int(m.group(1))
    assert block > 1 and PAGE % block == 0, block


def test_each_app_overlay_includes_a_layout():
    apps = [os.path.join("tests", "apply"), os.path.join("samples", "apply_staged")]
    for app in apps:
        boards = os.path.join(ZEPHYR, app, "boards")
        overlays = [f for f in os.listdir(boards) if f.endswith(".overlay")]
        assert overlays, app
        for overlay in overlays:
            text = read(app, "boards", overlay)
            m = re.fullmatch(r'#include "\.\./\.\./\.\./dts/(\w+\.dtsi)"\n', text)
            assert m, (app, overlay)
            assert m.group(1) == f"tmd_{overlay[: -len('.overlay')]}.dtsi", (app, overlay)
