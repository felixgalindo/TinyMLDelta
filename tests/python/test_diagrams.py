"""The diagrams in docs/diagrams/ (roadmap 3.5).

Each diagram is one `.drawio.svg` file: an SVG that GitHub shows, with the
draw.io diagram embedded so it opens for editing in draw.io. These tests
check that every diagram:

- embeds its draw.io source, uncompressed, so its labels can be searched
  and checked;
- draws its labels as SVG text: HTML labels make draw.io add a PNG copy of
  each label, which makes the file many times larger;
- has a white background, so it reads in a dark theme;
- is shown (as an image) in the README or a document;

and that the numbers the wire-format diagram states match the code, and the
apply-flow diagram gives the statuses the core returns.
"""

import html
import os
import re
import struct

import pytest
import tinymldelta_patchgen as pg
from conftest import REPO_ROOT

DIAGRAMS = os.path.join(REPO_ROOT, "docs", "diagrams")
INTERNAL_H = os.path.join(REPO_ROOT, "runtime", "include", "tinymldelta_internal.h")
CORE_C = os.path.join(REPO_ROOT, "runtime", "src", "tinymldelta_core.c")


def diagram_files():
    return sorted(f for f in os.listdir(DIAGRAMS) if f.endswith(".drawio.svg"))


def embedded_source(name):
    """The draw.io XML embedded in the SVG's content attribute."""
    with open(os.path.join(DIAGRAMS, name), encoding="utf-8") as f:
        svg = f.read()
    m = re.search(r'<svg[^>]*\scontent="([^"]*)"', svg)
    assert m, f"{name}: no embedded draw.io diagram (export with --embed-diagram)"
    return svg, html.unescape(m.group(1))


def labels(name):
    """Every cell's label in the diagram, with line breaks as spaces."""
    _, source = embedded_source(name)
    values = re.findall(r'<mxCell[^>]*\svalue="([^"]*)"', source)
    return [" ".join(html.unescape(v).split()) for v in values if v]


def cells(name):
    """{cell id: label} for the cells that have a label."""
    _, source = embedded_source(name)
    out = {}
    for cell in re.findall(r"<mxCell\s[^>]*>", source):
        cid = re.search(r'\sid="([^"]*)"', cell)
        value = re.search(r'\svalue="([^"]*)"', cell)
        if cid and value and value.group(1):
            out[cid.group(1)] = " ".join(html.unescape(value.group(1)).split())
    return out


def test_only_drawio_svg_files_in_the_folder():
    """One source per diagram: no `.drawio` beside its `.drawio.svg`."""
    others = [f for f in os.listdir(DIAGRAMS) if f != "README.md" and not f.endswith(".drawio.svg")]
    assert others == []
    assert len(diagram_files()) >= 8


@pytest.mark.parametrize("name", diagram_files())
def test_diagram_embeds_an_uncompressed_source(name):
    _, source = embedded_source(name)
    assert source.lstrip().startswith("<mxfile")
    assert "<mxGraphModel" in source, f"{name}: compressed (export with --uncompressed)"


@pytest.mark.parametrize("name", diagram_files())
def test_diagram_draws_plain_text_labels(name):
    svg, source = embedded_source(name)
    assert "<foreignObject" not in svg, f"{name}: HTML labels"
    assert "data:image/png" not in svg, f"{name}: PNG copies of labels"
    assert "html=1" not in source, f"{name}: a cell uses an HTML label"
    assert os.path.getsize(os.path.join(DIAGRAMS, name)) < 60_000


@pytest.mark.parametrize("name", diagram_files())
def test_diagram_has_a_white_background(name):
    _, source = embedded_source(name)
    assert re.search(r'<mxGraphModel[^>]*\sbackground="#(?i:ffffff)"', source), name


@pytest.mark.parametrize("name", diagram_files())
def test_diagram_is_shown_in_a_document(name):
    """Embedded as an image in README.md or a docs/*.md file."""
    docs = [os.path.join(REPO_ROOT, "README.md")]
    docs += [
        os.path.join(REPO_ROOT, "docs", f)
        for f in os.listdir(os.path.join(REPO_ROOT, "docs"))
        if f.endswith(".md")
    ]
    image = re.compile(r"!\[[^\]]+\]\([^)]*" + re.escape(name) + r"\)")
    shown_in = []
    for doc in docs:
        with open(doc, encoding="utf-8") as f:
            if image.search(f.read()):
                shown_in.append(doc)
    assert shown_in, f"{name} is not shown in the README or docs/"


def test_wire_format_diagram_matches_the_code():
    text = " | ".join(labels("wire-format.drawio.svg"))
    header_len = struct.calcsize(pg.HDR_FMT)
    with open(INTERNAL_H, encoding="utf-8") as f:
        trailer_len = int(re.search(r"#define TMD_TRAILER_LEN (\d+)u", f.read()).group(1))
    assert f"Header (tmd_hdr_t), {header_len} B" in text
    assert f"CRC-32 trailer, {trailer_len} B" in text
    assert f"COPY: op 0x{pg.OP_COPY:02x}" in text
    assert f"ADD: op 0x{pg.OP_ADD:02x}" in text
    assert f"{pg.ENC_RAW} RAW, {pg.ENC_RLE} RLE, {pg.ENC_LZ4} LZ4" in text
    # The header fields, in order, with the types HDR_FMT gives them.
    names = ("v", "algo", "chunks_n", "base_len", "target_len")
    names += ("base_chk", "target_chk", "meta_len", "flags")
    types = re.findall(r"\d*[BHIs]", pg.HDR_FMT.lstrip("<"))
    assert len(types) == len(names)
    spelled = {"B": "u8", "H": "u16", "I": "u32"}
    fields = " · ".join(
        f"{n}[{t[:-1]}]" if t.endswith("s") else f"{n} {spelled[t]}" for n, t in zip(names, types)
    )
    assert fields in text, fields


def test_apply_flow_diagram_gives_the_statuses_the_core_returns():
    """Every error status the core returns is in the diagram, and each step
    lists the ones it can return: either digest check reads flash, which can
    fail, and the build can meet an ADD encoding the build does not decode."""
    flow = cells("patch-apply-flow.drawio.svg")
    with open(CORE_C, encoding="utf-8") as f:
        returned = set(re.findall(r"return TMD_STATUS_(ERR_[A-Z]+)", f.read()))
    shown = set(re.findall(r"ERR_[A-Z]+", " ".join(flow.values())))
    assert returned <= shown, returned - shown
    assert {"ERR_INTEGRITY", "ERR_FLASH"} <= set(re.findall(r"ERR_[A-Z]+", flow["base_err"]))
    assert {"ERR_INTEGRITY", "ERR_FLASH"} <= set(re.findall(r"ERR_[A-Z]+", flow["target_err"]))
    build = set(re.findall(r"ERR_[A-Z]+", flow["build_err"]))
    assert {"ERR_HDR", "ERR_PARAM", "ERR_UNSUPPORTED", "ERR_FLASH"} <= build
