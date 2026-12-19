"""Write the seed corpus for tests/fuzz/fuzz_apply.cpp.

Each seed is [options u8][base_len u16 LE][base][patch] (see fuzz_apply.cpp):

- valid patches from PatchGen: edits with metadata, growth, shrink, LZ4 (with
  the lz4 package), and the committed TFLite models in examples/posix/, each
  with the trailer CRC recomputed at write blocks 1 and 8, on lenient flash,
  staged in pieces (each seed a different piece size), and once as sent;
- every COPY/ADD case of tests/c/craft_patch.py, valid and malformed, also staged in
  pieces of 7 bytes.

Seeds are deterministic: the same files on every run.

Usage: make_corpus.py <out_dir>

License: Apache-2.0
"""

import importlib.util
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
from typing import Iterator, List, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
PATCHGEN = os.path.join(ROOT, "cli", "tinymldelta_patchgen.py")
sys.path.insert(0, os.path.join(ROOT, "tests", "c"))
import craft_patch  # noqa: E402

SLOT = 16384  # fuzz_apply.cpp's slot size
RECRC, WB8, LENIENT, STAGED = 0x01, 0x02, 0x04, 0x08


def piece(index: int) -> int:
    """Option bits 4-5: the staged source's piece size, 1, 7, 64 or 1025 bytes."""
    return (index % 4) << 4


def rnd(n: int, rng_seed: int) -> bytes:
    r = random.Random(rng_seed)
    return bytes(r.randrange(256) for _ in range(n))


def pairs() -> Iterator[Tuple[str, bytes, bytes, List[str]]]:
    """(name, base, target, PatchGen options) for the valid seeds."""
    base = rnd(3000, 51)
    edits = bytearray(base)
    r = random.Random(52)
    for _ in range(12):
        edits[r.randrange(len(edits))] ^= 0x5A
    edits[2000:2300] = bytes(300)
    target = bytes(edits[:1000]) + rnd(40, 53) + bytes(edits[1000:])
    yield "edits", base, target, ["--req-arena", "4096", "--tflm-abi", "3"]
    yield "growth", base, base + rnd(500, 54), []
    yield "shrink", base, base[:1800], []
    if importlib.util.find_spec("lz4") is not None:  # PatchGen refuses --lz4 without it
        lz4 = bytearray(base)
        lz4[500:2100] = (b"weights:" + bytes(range(24))) * 50
        yield "lz4", base, bytes(lz4), ["--lz4", "--lz4-window", "4096"]
    models = os.path.join(ROOT, "examples", "posix")
    with open(os.path.join(models, "base.tflite"), "rb") as f:
        model_base = f.read()
    with open(os.path.join(models, "target.tflite"), "rb") as f:
        model_target = f.read()
    yield "tflite", model_base, model_target, []


def patchgen(base: bytes, target: bytes, options: List[str]) -> bytes:
    with tempfile.TemporaryDirectory() as tmp:
        paths = [os.path.join(tmp, n) for n in ("base.bin", "target.bin", "patch.tmd")]
        for path, data in zip(paths, (base, target)):
            with open(path, "wb") as f:
                f.write(data)
        cmd = [sys.executable, PATCHGEN, *paths, "--algo", "crc32", *options]
        subprocess.run(cmd, check=True, capture_output=True)
        with open(paths[2], "rb") as f:
            return f.read()


def seed(options: int, base: bytes, patch: bytes) -> bytes:
    assert len(base) <= min(SLOT, 0xFFFF)
    return struct.pack("<BH", options, len(base)) + base + patch


#: The largest crafted patch used as a seed. Larger ones (the 16.8 MB LZ4
#: length-wrap patches) would make libFuzzer read and mutate megabytes per run.
MAX_SEED = 64 * 1024


def crafted_cases() -> List[str]:
    """The COPY/ADD-format cases craft_patch.py documents."""
    return re.findall(r"^\s+(ca-[a-z0-9-]+)\s", craft_patch.__doc__ or "", re.M)


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    count = 0
    for i, (name, base, target, options) in enumerate(pairs()):
        patch = patchgen(base, target, options)
        for opts in (RECRC, RECRC | WB8, RECRC | LENIENT, RECRC | STAGED | piece(i), 0):
            with open(os.path.join(out, f"{name}-{opts:02x}"), "wb") as f:
                f.write(seed(opts, base, patch))
            count += 1
    base = rnd(8000, 61)
    for case in crafted_cases():
        patch = craft_patch.craft(case, base, SLOT)
        if len(patch) > MAX_SEED:
            continue  # run_core_tests.sh applies it; as a seed it slows every run
        opts = (0 if case == "ca-patch-crc" else RECRC) | STAGED | piece(1)
        with open(os.path.join(out, case), "wb") as f:
            f.write(seed(opts, base, patch))
        count += 1
    print(f"make_corpus: {count} seeds in {out}")


if __name__ == "__main__":
    main()
