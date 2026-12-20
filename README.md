# TinyMLDelta

**Incremental model updates for TinyML and embedded AI devices.**

Instead of sending a whole TensorFlow Lite Micro model over the air,
TinyMLDelta sends a binary patch against the model the device already has. The
device builds the new model in its second model slot, checks it against the
patch's target digest, and switches to it only then. The C core runs in the
application firmware; PatchGen, in Python, makes the patches.

---

## Results

### Patch size on a synthetic change

The two models in `examples/modelgen/` are 67,664 B each: an untrained Conv1D
and Dense classifier, and a copy with noise added to the weights of its last
layer (`make_models.py`). Only that small layer changes, so this is close to a
best case. Patch sizes for real fine-tunes are roadmap 3.1
([docs/implementation-roadmap.md](docs/implementation-roadmap.md)).

| Patch | PatchGen options | Size | Share of the model |
|-------|------------------|-----:|-------------------:|
| The whole model, no patch | (full model) | 67,664 B | 100.00% |
| COPY/ADD with metadata (the default) | none | 504 B | 0.74% |
| COPY/ADD without metadata | `--no-meta` | 482 B | 0.71% |
| Positional chunks, without metadata | `--format positional --no-meta` | 475 B | 0.70% |

Made with `python3 cli/tinymldelta_patchgen.py examples/modelgen/base.tflite
examples/modelgen/target.tflite patch.tmd` and the options, with the `tflite`
package installed, which derives the 22 bytes of metadata.
`tests/python/test_readme_numbers.py` checks this table. The POSIX demo
(`examples/posix/run_demo.sh`) makes the default patch and applies it to a
simulated flash image:

```
[run_demo] Patch size       :      504 bytes
[run_demo] Base model size  :    67664 bytes
[run_demo] Target model size:    67664 bytes
...
[run_demo] Step 5: apply patch to flash.bin
Patch applied successfully.
[run_demo] Step 6: verify flash contents match target model
...
[verify_flash] SUCCESS: target model found at offset 131072 in flash image.
```

### Footprint

The core's code, static data and peak stack on Cortex-M4
(`-mcpu=cortex-m4 -mthumb -Os`), from `tests/size/measure_size.sh` with
arm-none-eabi-gcc 14.2.1, the compiler CI uses; other compilers give somewhat
different sizes. CI checks this table (`tests/python/test_readme_numbers.py`)
and fails any build over its budgets in `tests/size/budget.txt`.

| Build | Code | Read-only data | Static RAM | Peak stack | Build flags |
|-------|-----:|---------------:|-----------:|-----------:|-------------|
| defaults: COPY/ADD, RAW and RLE, CRC32, logging off | 1,904 B | 9 B | 0 B | 1,360 B | none |
| defaults + LZ4 | 2,296 B | 9 B | 4,096 B | 1,360 B | `-DTMD_FEAT_LZ4TINY=1` |
| COPY/ADD and positional chunks | 2,440 B | 9 B | 0 B | 1,360 B | `-DTMD_FEAT_LEGACY_CHUNKS=1` |
| LZ4 and positional chunks | 2,884 B | 9 B | 4,096 B | 1,480 B | `-DTMD_FEAT_LZ4TINY=1 -DTMD_FEAT_LEGACY_CHUNKS=1` |
| positional chunks only | 1,356 B | 9 B | 0 B | 1,296 B | `-DTMD_FEAT_COPYADD=0 -DTMD_FEAT_LEGACY_CHUNKS=1` |
| logging on | 2,920 B | 2,007 B | 0 B | 1,368 B | `-DTMD_FEAT_LOG=1` |
| defaults + the operator check | 2,032 B | 9 B | 0 B | 1,368 B | `-DTMD_FEAT_OPSET_LIST=1` |

The static RAM with LZ4 is the decoder's window. Peak stack is the deepest
call path from `tmd_apply()` or `tmd_apply_patch_from_memory()`, from gcc's
call graph (`-fcallgraph-info=su`, summed by `tests/size/stack_usage.py`).
Most of it is the `TMD_SCRATCH_SZ` work buffer (1,024 B by default) and the
`TMD_READ_SZ` patch read buffer (64 B by default). It does not count the
port's functions, the patch source's `read()` or `memcpy`/`memset`, which use
stack on top of it.

### Arduino UNO Q — live temperature anomaly demo

| Metric | Value |
|--------|-------|
| Board | Arduino UNO Q (STM32U585 + Qualcomm aarch64 Linux) |
| Sensor | Arduino Modulino Thermo (HS3003, Qwiic), read by a sketch on the STM32U585 |
| Where the patch is applied | On the Linux side, into RAM, through an in-memory port (`common/tmd_port_memory.h`); not into MCU flash |
| Patch transport | ADB push to the Linux side |
| Inference | TFLite C API or Edge Impulse SDK (two variants) |
| Anomaly method | TFLite autoencoder (z-score normalized) |

Recorded on the board in March 2026, with a positional patch, before the
COPY/ADD format:

```
[TRAIN] 200/200  25.15 C
[TRAIN] Baseline: mean=25.11 std=3.00 C
[UPDATE] Patch applied in 0.69 ms
TEMP 25.15 C  score=0.0166
TEMP 25.14 C  score=0.0166
TEMP 32.50 C  score=0.0600  *** ANOMALY ***
```

### Benchmarks

[`bench/`](bench/README.md) compares the ADD encodings (RAW, RLE, LZ4) with
bsdiff and gzip on synthetic 60 KB payloads, and one update across model
formats (TFLite, ONNX, a flat format); a snapshot is in
[`bench/sample_results.csv`](bench/sample_results.csv). The snapshot was
recorded before the COPY/ADD format and does not measure real model updates.
Re-running the benchmarks on trained models, with the COPY/ADD format, is
roadmap 3.1.

---

## What it solves, and what it does not

| Problem | TinyMLDelta's answer |
|---------|----------------------|
| Bandwidth and airtime | Send a patch, not the model. How much smaller it is depends on how much of the model changed. |
| A failed or interrupted update | The running model's slot is never written. The new model is built in the other slot and must match the target digest before the switch; an interrupted update is applied again from the start. |
| Incompatible models | Guardrails check the model's arena estimate, TFLite schema version, op set and I/O against the firmware before anything is written. |
| Bootloader changes | None: the core is a C library in the application firmware, and the application loads the model from the active slot. |

What it does not do:

- **Save flash wear.** Each update erases the inactive slot and programs the
  new model once, whatever the patch size, as a whole-model A/B update does:
  a patch saves transfer, not erase cycles. In every C integration case that
  runs on the NOR-flash test port, the port checks that no sector is erased
  twice, no write block is programmed twice, and the running model's sectors
  are never touched (`tests/c/run_core_tests.sh`).
- **Save storage.** The device needs two model slots, each as large as the
  largest model, the slot marker, and somewhere to keep the patch while it
  applies: RAM or memory-mapped flash for `tmd_apply_patch_from_memory()`, or
  any storage `tmd_apply()` can read through a callback, such as a flash
  partition or a file ([Applying a patch on the
  device](#applying-a-patch-on-the-device)).
- **Help when most of the model changes.** A patch is small only when most of
  the model's bytes stay the same. A retrain that changes most weights, or a
  new quantization, changes most bytes, and the patch approaches the model's
  size. Roadmap 3.1 measures where that happens.
- **Update the code that runs the model.** See
  [When to use a patch vs a full firmware update](#when-to-use-a-patch-vs-a-full-firmware-update).

![What an update needs in flash and RAM, and what it erases and writes](docs/diagrams/flash-layout.drawio.svg)

---

## Supported today

- TensorFlow Lite Micro models
- A POSIX (macOS, Linux) demo on a simulated flash image
- CRC-32 over the whole patch, checked before anything is written, plus base
  and target digests
- A/B slot atomic updates
- Applying a patch from RAM (`tmd_apply_patch_from_memory()`) or from storage
  the core reads through a callback, a `TMD_READ_SZ` buffer at a time
  (`tmd_apply()`). The C tests apply PatchGen's COPY/ADD cases (at write block
  8) and every crafted COPY/ADD rejection both ways, with the callback returning
  as little as one byte a read; other cases, including the fault-injection tests
  and the restarts after a flash failure, apply from memory only. The POSIX
  demo reads its patch from a file this way.
- Power-loss safety: the running model's slot is never written, the slot flips
  only after the new one passes the target digest check (skipped only by
  `TMD_NO_CHECK` builds and by patches with no digest), and an interrupted
  update is simply applied again
- Arduino UNO Q demo, applying patches on the board's Linux side, into RAM.
  Last run on the board in March 2026 with a positional patch (output above);
  not run since the COPY/ADD format, and not built in CI
- STM32L4 bare-metal port, run on a SensorTile (STM32L476JG) with positional
  patches, in
  [`examples/stm32l4_sensortile/`](examples/stm32l4_sensortile/README.md); its
  later changes have not been run on hardware yet
- Edge Impulse SDK variant of the UNO Q demo (external model loading); no
  recorded run, and not built in CI
- **COPY/ADD structure-aware patches** (the default format): COPY
  records reuse runs of the base, and ADD records carry new bytes as RAW, RLE or
  LZ4 (LZ4 via `--lz4`; device needs `TMD_FEAT_LZ4TINY`). They are robust to
  serialization offset shifts and model growth (architecture updates), and built
  with erase-first, whole-block writes, so they work on NOR flash. Code size:
  [Footprint](#footprint).
- Positional patches (`--format positional`) for RAM-like storage, in a core
  built with `TMD_FEAT_LEGACY_CHUNKS=1`; other builds reject them before writing
  anything
- Base-slot digest verification (`TMD_FEAT_VERIFY_BASE`, default on)
- Target digest check of the built slot before the flip
- Tested against corrupt patches and power loss on a NOR-flash simulator
  (`tests/c/run_fault_tests.sh`). Every single-bit flip and truncation of a set
  of COPY/ADD patches is rejected or builds exactly the target. Power lost
  during any erase, program or slot flip leaves the base or the target active,
  and applying the patch again completes the update. On a device, this also
  needs the port's flip to meet the contract in `tinymldelta_ports.h`. CI also
  fuzzes the apply entry point with libFuzzer (`tests/fuzz/`).
- A port-conformance program that checks a port on its target
  ([docs/porting-guide.md](docs/porting-guide.md))
- A Zephyr module and port (`zephyr/`): the slots are devicetree partitions,
  the active slot is a settings record, and a patch applies from a staging
  partition. CI runs its tests, the conformance program and a sample on
  `native_sim` (Zephyr v4.1.0) and builds them for the nRF52840 DK; they have
  not run on a board yet ([porting guide](docs/porting-guide.md#zephyr))
- Guardrails: PatchGen derives the target's arena estimate, TFLite schema
  version, op-set hash and I/O hash from a `.tflite` file (with the `tflite`
  package), and the core checks them against the firmware before writing
  anything. Firmware can require the tags (`TMD_REQUIRE_META`), so a patch
  without them is rejected. With `TMD_FEAT_OPSET_LIST` and PatchGen's
  `--opset-list`, the core asks the firmware about each operator and version
  the target uses, so a model that needs an operator the firmware does not run
  is refused before anything is written ([wire format](docs/wire-format.md)). `--slot-size` makes PatchGen refuse a model that
  does not fit the device's slot.
- **Opt-in patch authenticity** (`TMD_FEAT_VERIFY_SIG`) via a pluggable,
  crypto-agnostic `verify_patch()` port — see below

## Security

TinyMLDelta separates **integrity** (default: CRC32, base and target digest checks)
from **authenticity** (opt-in). CRC32 is integrity, *not* security — production
deployments over an untrusted channel should enable signing.

```c
// firmware build config (tinymldelta_config.h or -D flags)
#define TMD_FEAT_VERIFY_SIG 1   // require authenticity (fail-closed); 0 = off
```

When enabled, the core verifies the patch **before** apply via one platform hook
(`verify_patch()`) and rejects it if missing or invalid. The core stays
crypto-agnostic, so the same hook plugs in SHA-256 + Ed25519/ECDSA, a secure
element, or a **SUIT (RFC 9019) + COSE_Sign1 (RFC 9052)** verifier — forward-
compatible with the IETF standards track. See [docs/security.md](docs/security.md)
for the threat model and the recommended industry-standard stack.

## On the roadmap

Planned work, in order, is in
[docs/implementation-roadmap.md](docs/implementation-roadmap.md). Next:
staging patches over BLE and LoRaWAN, patch sizes for real fine-tunes, and a
reference signature verifier. The ESP32 port in
[`examples/esp32/`](examples/esp32/) is written against the ESP-IDF API but has
not been run on a device.

---

## When to use a patch vs a full firmware update

TinyMLDelta safely updates models **when the firmware remains compatible**.
Compatibility is checked on the device against metadata TLVs that PatchGen
derives from a TFLite target (with the `tflite` package installed). A patch
without them passes unless the firmware requires the tags
(`TMD_REQUIRE_META`), which production firmware should.

### ✔ Patch-friendly (no firmware update needed)

- Weight and bias updates
- Quantization parameter changes
- Re-training the same architecture on new data
- Minor graph edits with no operator changes
- Same opset, ABI, arena size, and I/O schema

### ✖ Requires a full firmware update

| Change | Why |
|--------|-----|
| New operators | Firmware must link the new kernels |
| Opset version change | Operator implementations differ |
| TFLM ABI change | Interpreter ABI mismatch |
| Larger arena requirement | Arena is fixed at compile time |
| Different I/O shapes or dtypes | Application code depends on these |

Firmware that requires the tags **rejects** incompatible patches, and patches
without the metadata, before writing anything.

---

## Architecture

![PatchGen makes a patch from two models off the device; on the device the core checks it, builds slot B and flips to it](docs/diagrams/system-architecture.drawio.svg)

The core applies a COPY/ADD patch in this order, and writes nothing until every
check before the build has passed:

![The apply steps, the status each check returns, and which steps write](docs/diagrams/patch-apply-flow.drawio.svg)

**PatchGen** is stateless and runs off-target (laptop, CI server).
**TinyMLDelta Core** is platform-agnostic C that lives in your firmware.

### Applying a patch on the device

The application gets the patch to the device, over any transport, and calls
one of two functions in `runtime/include/tinymldelta.h`:

```c
/* The patch is in RAM, or in memory-mapped flash. */
tmd_status_t st = tmd_apply_patch_from_memory(patch, patch_len);

/* The patch is anywhere a callback can read: a flash partition, external
 * flash, a file. The core reads it in pieces. */
tmd_patch_src_t src = {read_patch, ctx, patch_len};
tmd_status_t st = tmd_apply(&src);
```

`tmd_apply()` applies COPY/ADD patches; positional and signed patches need the
patch in memory. `examples/posix/demo_apply.c` reads its patch from a file
through `tmd_apply()`, and the porting guide describes the callback
([docs/porting-guide.md](docs/porting-guide.md#where-the-patch-comes-from)).

---

## Quickstart

### Option A — No hardware (POSIX simulation)

```bash
cd examples/posix
./setup.sh --run
```

Makes a patch from the committed models in `examples/modelgen/`, applies it to
a simulated flash image and checks the result, on macOS or Linux.
`./run_demo.sh --regen-models` makes new models first, in
`examples/posix/regen/` (needs TensorFlow).

### Option B — Arduino UNO Q + Modulino Thermo (HS3003)

```bash
cd examples/UnoQ_TinyMLDeltaDemo
./setup.sh                 # install deps, deploy, compile, flash
python3 run_demo.py        # train → update → infer
```

---

## Examples

| Example | Platform | What it shows |
|---------|----------|---------------|
| [`examples/posix/`](examples/posix/README.md) | macOS / Linux | Full update flow, no hardware: patch → simulated flash → verify. |
| [`examples/UnoQ_TinyMLDeltaDemo/`](examples/UnoQ_TinyMLDeltaDemo/README.md) | Arduino UNO Q | Live temperature anomaly demo, applying patches on the Linux side into RAM. Two variants: TFLite C API and Edge Impulse SDK. Train → patch → infer. |
| [`examples/stm32l4_sensortile/`](examples/stm32l4_sensortile/README.md) | STM32L4 (SensorTile) | Applies patches in the chip's own flash, using a RAM copy of one 2 KiB page and A/B slots. The host writes the patch over SWD and compares the result byte for byte. |
| [`examples/esp32/`](examples/esp32/README.md) | ESP32 (ESP-IDF) | A port against the ESP-IDF partition API, with the active slot in NVS. Not yet run on a device. |
| [`examples/modelgen/`](examples/modelgen/README.md) | PC | The POSIX demo's two models and the script that generated them. |

---

## Wire format

PatchGen writes the COPY/ADD format by default, and the device core applies it.

![A COPY/ADD patch: a header, metadata TLVs, COPY and ADD records, and a CRC-32 trailer](docs/diagrams/wire-format.drawio.svg)

[docs/wire-format.md](docs/wire-format.md) specifies it, together with
positional chunks (`--format positional`, applied only by a core built with
`TMD_FEAT_LEGACY_CHUNKS=1`).

### Patch header (`tmd_hdr_t`, packed, little-endian)

```c
typedef struct __attribute__((packed)) {
    uint8_t  v;               // format version: 1
    uint8_t  algo;            // 1=CRC32; 0=NONE, positional chunks only
    uint16_t chunks_n;        // number of records (positional: chunks)
    uint32_t base_len;        // expected base model size
    uint32_t target_len;      // expected target model size
    uint8_t  base_chk[32];    // integrity digest of base
    uint8_t  target_chk[32];  // integrity digest of target
    uint16_t meta_len;        // bytes of metadata TLVs that follow
    uint16_t flags;           // 0x0003: COPY/ADD records; 0: positional chunks
} tmd_hdr_t;
```

### Metadata TLVs (`[tag][len][value...]`)

| Tag | Name | Type | Purpose |
|-----|------|------|---------|
| `0x01` | `REQ_ARENA_BYTES` | u32 | Reject if larger than the firmware's arena (`TMD_FIRMWARE_ARENA_BYTES`). PatchGen's value is an estimate: the size of every non-constant tensor times `--arena-factor` (1.4). Measure the arena on the device and pass it with `--req-arena` |
| `0x02` | `TFLM_ABI` | u16 | The model's TFLite schema version; reject if newer than `TMD_FIRMWARE_TFLM_ABI` (default 3, the only version TFLM loads) |
| `0x03` | `OPSET_HASH` | u32 | Reject on op-set hash mismatch — **opt-in, off by default** |
| `0x04` | `IO_HASH` | u32 | Reject on I/O signature mismatch — **opt-in, off by default** |
| `≥0x80` | vendor | any | Ignored by core; application-defined |

Each check runs when the patch carries its tag, whatever the value. A patch
without a tag passes that check unless the firmware requires the tag:
`TMD_REQUIRE_META` is a mask with bit N for tag N, so `0x06` requires the arena
and ABI tags and `0x1E` all four. PatchGen prints the TLVs it wrote; `--no-meta`
writes none, and explicit `--req-arena`, `--tflm-abi`, `--opset-hash` and
`--io-hash` values replace derived ones. The parsing rules (exact lengths, each
standard tag at most once) are in [docs/wire-format.md](docs/wire-format.md).

> **`OPSET_HASH` / `IO_HASH` are opt-in.** They enforce only if the firmware sets
> `TMD_FIRMWARE_OPSET_HASH` / `TMD_ENFORCE_IO_HASH` (both default off). The current
> core check is strict equality (reject on any mismatch). The roadmap reframes this
> toward *accept within a declared capability envelope* (op-set ⊆ linked set, I/O
> compatible — reject only on overflow); see
> [docs/capability-envelope.md](docs/capability-envelope.md). That envelope-accept
> logic ships today in the reference example; moving it into the core guardrail is
> a roadmap item.

### COPY/ADD records

After the TLVs come `chunks_n` records, then a CRC-32 of every byte before it.
The core builds the target in order, from an erased slot:

| Record | Layout | Appends |
|--------|--------|---------|
| COPY | `0x01`, varint `src_off`, varint `len` | `len` bytes of the base, from `src_off` |
| ADD | `0x00`, `enc` u8, varint `enc_len`, `data` | `data` decoded as RAW (0), RLE (1) or LZ4 (2) |

A varint is unsigned LEB128, at most 5 bytes.

---

## Installation (CLI / PatchGen only)

```bash
cd cli/
./install.sh                    # creates .tinyenv, installs tflite and tensorflow
source .tinyenv/bin/activate
python3 tinymldelta_patchgen.py base.tflite target.tflite patch.tmd
```

PatchGen itself needs only the `tflite` package, to derive the guardrail
metadata; TensorFlow is for `examples/modelgen/make_models.py`.

---

## Directory layout

| Path | What |
|------|------|
| `cli/` | PatchGen and the TFLite metadata helper |
| `runtime/` | The C core: public headers in `include/` (`tinymldelta_ports.h` is the platform interface), the engine in `src/` |
| `examples/posix/` | No-hardware demo on a simulated flash image |
| `examples/modelgen/` | The demo's two models and the script that made them |
| `examples/UnoQ_TinyMLDeltaDemo/` | Arduino UNO Q demo |
| `examples/stm32l4_sensortile/` | STM32L4 bare-metal port and test firmware |
| `examples/esp32/` | ESP-IDF port, not yet run on a device |
| `examples/capability_envelope/`, `examples/io_schema/` | Reference code for two designs in `docs/` |
| `zephyr/` | Zephyr module: Kconfig, the port, a test suite, the `apply_staged` sample and partition layouts |
| `tests/` | Test suites, lint, code-size budget, fuzz target and port-conformance program ([tests/README.md](tests/README.md)) |
| `bench/` | Patch-size benchmarks |
| `docs/` | Wire format, porting guide, security, roadmap, design notes and diagrams |

---

## Contributing

Contributions welcome — see [CONTRIBUTING.md](CONTRIBUTING.md) for guidelines.

Areas of highest interest:
- New MCU ports: see [docs/porting-guide.md](docs/porting-guide.md)
- Running the Zephyr module on boards (4.1), and staging patches over BLE and
  LoRaWAN (4.3)
- Patch sizes for real fine-tunes (3.1), and update recipes that keep patches
  small (5.2)
- A reference signature verifier (4.7)
- Edge Impulse frontend

---

## License

Apache-2.0 © 2024–2026 Felix Galindo
