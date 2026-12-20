# Quickstart: Run the TinyMLDelta POSIX Demo

The POSIX demo simulates the **full MCU update flow** end-to-end:

- Patch generation, from the models in `examples/modelgen/`
- Flash image creation
- Patch installation (A/B atomic swap)
- Flash verification

This allows you to validate TinyMLDelta end-to-end **without hardware**.

---

## 1. Install the TinyMLDelta CLI

From the repo root:

```bash
cd cli
./install.sh
source .tinyenv/bin/activate
```

This installs, in a self-contained `.tinyenv` Python virtual environment:

- `tflite`, which PatchGen uses to derive the guardrail metadata
- TensorFlow, needed only to generate new models (`--regen-models`)

`./setup.sh` in this folder installs `tflite` and builds the demo instead.

---

## 2. Run the POSIX Demo

```bash
cd ../examples/posix
./run_demo.sh                 # the committed models in examples/modelgen/
./run_demo.sh --regen-models  # generate new ones first, with TensorFlow
```

---

## What `run_demo.sh` Does

`run_demo.sh` performs an MCU-style OTA update sequence:

1. Detects repo, model, and demo directories
2. Uses the committed `base.tflite` and `target.tflite` in `examples/modelgen/`,
   or with `--regen-models` generates new ones with TensorFlow in
   `examples/posix/regen/` and uses those (with TensorFlow 2.21.0 they are
   the committed pair again; another version may give other sizes)
3. Runs `tinymldelta_patchgen.py` to create `patch.tmd`
4. Builds the POSIX demo app (`demo_apply`) using Clang
5. Creates a simulated flash image (`flash.bin`) with the base model in both
   slots, and removes `active_slot.txt`, so slot A is active
6. Applies the patch to the inactive slot, slot B, and flips to it;
   `demo_apply` reads `patch.tmd` through `tmd_apply()`, in pieces, rather
   than loading it into RAM
7. Verifies that Slot B matches the exact target model

---

## Example Session

Recorded with the committed models and the default build, which has no core
logging (build with `-DTMD_FEAT_LOG=1` to see the core's `TinyMLDelta:` lines).
Paths are shortened and the header dumps left out.

```text
[run_demo] Step 1: use the committed models (--regen-models makes new ones)
[run_demo] Step 2: generate TinyMLDelta patch (patch.tmd)
TinyMLDelta COPY/ADD patch written: .../examples/posix/patch.tmd
Records: 3  (COPY=2, ADD=1)
Metadata (22 bytes):
  REQ_ARENA_BYTES = 49688       estimated from the model; --req-arena sets it
  TFLM_ABI        = 3           from the model
  OPSET_HASH      = 0x1f512097  from the model
  IO_HASH         = 0x613b075e  from the model
[run_demo] Patch size       :      504 bytes
[run_demo] Base model size  :    67664 bytes
[run_demo] Target model size:    67664 bytes
[run_demo] Step 3: build POSIX demo
clang ... -o demo_apply ...
[run_demo] Step 4: create simulated flash image
[make_flash] Created flash: .../examples/posix/flash.bin (262144 bytes)
[make_flash] Slot size: 131072 bytes
[make_flash] Base model: 67664 bytes written to A and B
[run_demo] Step 5: apply patch to flash.bin
Patch applied successfully.
[run_demo] Step 6: verify flash contents match target model
[verify_flash] SUCCESS: target model found at offset 131072 in flash image.
```

The target is found at offset 131072, the start of slot B: the full
differential update flow executed successfully.

---

## Manual Patch Generation (PC / CI)

If you want to use PatchGen directly, outside the POSIX demo:

```bash
cd cli
source .tinyenv/bin/activate

python3 tinymldelta_patchgen.py ../examples/modelgen/base.tflite \
    ../examples/modelgen/target.tflite ../examples/posix/patch.tmd
```

Typical output:

```text
TinyMLDelta COPY/ADD patch written: .../examples/posix/patch.tmd
Records: 3  (COPY=2, ADD=1)
Metadata (22 bytes):
  REQ_ARENA_BYTES = 49688       estimated from the model; --req-arena sets it
  TFLM_ABI        = 3           from the model
  OPSET_HASH      = 0x1f512097  from the model
  IO_HASH         = 0x613b075e  from the model
```

The metadata lets the device check the model against its firmware before
applying it. Without the `tflite` package, or with `--no-meta`, PatchGen writes
none and prints why.

Patch size depends on how many bytes changed between base and target.

## The models in this folder

`base.tflite` and `target.tflite` here are small fixtures (1,028 B each) for
the C tests (`tests/c/run_core_tests.sh`, `tests/c/run_fault_tests.sh`), the
port-conformance run and the STM32L4 port's test 7. The demo does not use
them; it uses `examples/modelgen/`.

---

## POSIX Flash Layout

The demo simulates MCU flash using `flash.bin`.

```c
static const tmd_layout_t g_layout = {
    .slotA       = { .addr = 0u,          .size = 128u * 1024u },
    .slotB       = { .addr = 128u*1024u,  .size = 128u * 1024u },
    .meta_addr   = 256u * 1024u,   /* reserved, unused */
    .meta_size   = 0u,
    .write_block = 1u,             /* a file is byte-writable */
};
```

### Meaning of regions:

- **Slot A** — Active model
- **Slot B** — Inactive model
- **`active_slot.txt`** — which slot is active; replaced atomically: the port
  syncs `flash.bin`, writes and syncs a temporary file, renames it over the
  marker, and syncs the directory

### Update flow:

1. Base digest and guardrails checked (ABI, opset hash, arena limits, I/O schema)
2. Slot B erased and built from the patch's COPY/ADD records
3. Slot B read back and checked against the target digest
4. Slot B activated (`active_slot.txt` replaced atomically)

If power fails before step 4, Slot A is still active and untouched; applying
the same patch again starts over.

This models how real MCUs perform OTA model updates safely.

---

## End of Quickstart

You are now ready to generate and apply incremental ML model updates using TinyMLDelta — entirely offline, with full reproducibility, and no embedded hardware required.
