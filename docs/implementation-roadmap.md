# TinyMLDelta — Implementation Roadmap

This roadmap covers the work needed to make TinyMLDelta correct on real flash,
honest about what it delivers, and easy to adopt. It replaces the earlier P0–P3
list; the items from that list which have not shipped are carried forward here.

Design principle, unchanged: **the on-device core stays small, is dormant outside
updates, and every capability beyond the basic apply path is opt-in.**

Priorities follow from where a small patch matters most: devices that pay for
every byte they receive, such as battery-powered sensors on BLE, LoRaWAN or
NB-IoT links, cellular devices on metered plans, and fleets that update several
models or per-device variants. Correctness on real flash comes first, then the
Zephyr port, apply from staged storage, and energy measurements.

## Where things stand

Shipped since the previous roadmap:

- PatchGen splits regions larger than 65,535 bytes and writes patches atomically
  through a temporary file; positional patches are also re-parsed and validated
  before the rename.
- The core verifies the active slot against the patch's base digest before apply.
- COPY/ADD patches: copy-matching differ in PatchGen, sequential build of the
  inactive slot in the core (`TMD_FEAT_COPYADD`).
- LZ4 backend (`TMD_FEAT_LZ4TINY`) and an opt-in authenticity hook
  (`TMD_FEAT_VERIFY_SIG`).
- Ports: an ESP32 reference port (`examples/esp32/`, ESP-IDF, not yet run on a
  device) and a contributed STM32L4 bare-metal port
  (`examples/stm32l4_sensortile/`, tested on hardware). The STM32L4 port keeps
  a flash page in RAM, which positional patches need on NOR flash (see below).
- COPY/ADD builds are correct on NOR flash: the core erases the inactive slot
  and writes only whole, aligned write blocks in order, using the block size
  the port reports (1.10). Every apply checks the built slot against the target
  digest before the flip (1.1), and no range check can wrap (1.5). A NOR-flash
  simulator test port runs every COPY/ADD case at write blocks 1, 4 and 8
  (2.1, first part).
- The per-chunk journal is gone (1.6). Recovery needs none: the active slot is
  never written, and an interrupted build is applied again from the start,
  which the simulator tests after failures part-way through a build.
  `tinymldelta_ports.h` states the flip contract, and the POSIX port flips by
  renaming a fully written temporary file (1.9). Logging defaults to off.
- The COPY/ADD format is the default (1.2–1.4, `docs/wire-format.md`): COPY/ADD
  records with RAW, RLE or LZ4 ADD payloads, and one CRC-32 over the whole
  patch, checked before any flash write. PatchGen writes it and the core
  applies it with its default features. Positional patches, which need
  RAM-like storage, are written with `--format positional` and applied only by a
  core built with `TMD_FEAT_LEGACY_CHUNKS=1`; they keep per-chunk CRCs. The old
  COPY/ADD layout is removed.
- Guardrails fail closed where the firmware asks (1.7): `TMD_REQUIRE_META`
  names the metadata tags a patch must carry, malformed metadata is rejected,
  and each check runs whenever its tag is present. PatchGen derives the
  metadata from a TFLite target by default (its extractor had never worked)
  and prints it. The default firmware still requires no tags. Slot capacity
  (1.8): the core rejects a model larger than the slot before any flash
  operation, and PatchGen refuses one with `--slot-size`.
- The corruption matrix (2.2) and power-fail injection (2.3) run in CI
  (`tests/c/run_fault_tests.sh`) and pass without core changes. CI also fuzzes
  the apply entry point (2.2), runs the C tests built 32-bit, and fails when
  the Cortex-M4 code size exceeds `tests/size/budget.txt` (2.4).

Known problems this roadmap fixes:

| Problem | Effect |
|---------|--------|
| The whole patch must be in memory | Unusable when the transport delivers fragments and RAM is small. |
| The headline patch size comes from a synthetic weight nudge | No committed results from trained, int8-quantized models. |
| A/B apply rewrites the whole inactive slot | The README's flash-wear claim is wrong for this mode. |

---

## M0 — Contributors first

| # | Task |
|---|------|
| 0.1 | The STM32L4 SensorTile port, the first port tested on real flash, is merged. Its pull-request CI run (2026-10-14) failed before any job started, which GitHub attributes to a workflow file issue; find out why, so pull requests from forks get CI. |
| 0.2 | Ask the port's author to run the port-conformance program (2.6) on the SensorTile, so the port is verified the same way as the others. |

## M1 — Correctness (the COPY/ADD format)

1.2, 1.3, 1.4 and 1.8 change the wire format, so they ship together as the
COPY/ADD format. The others can land on their own.

| # | Task | Where | Notes |
|---|------|-------|-------|
| 1.1 | **Verify the written slot against the target digest before the flip** | Core | Read back the inactive slot and compare. Reject and leave the active slot unchanged on mismatch. |
| 1.2 | **Integrity over the whole patch** | PatchGen + core | One CRC32 over header, metadata and all records, checked before any flash write. Staged apply (4.2) checks it the same way, in a first pass over the staged patch. |
| 1.3 | **Sequential build becomes the only default apply path** | PatchGen + core | PatchGen always emits COPY/ADD. Positional chunks move behind `TMD_FEAT_LEGACY_CHUNKS` (default off) or are removed; see open decisions. Done: positional chunks stay behind the flag, for RAM-like storage. The defaults switched with 1.4, because with RAW ADD payloads a compressible update grows to the size of the changed bytes: a run of zeroed or filled bytes that RLE turns into a few bytes becomes an ADD as long as the run. |
| 1.4 | **Compressed ADD payloads** | PatchGen + core | Allow RLE and LZ4 so making COPY/ADD the default does not make patches larger. Consider varint lengths for COPY records. |
| 1.5 | **Overflow-safe bounds checks** | Core | Use subtraction-form or 64-bit comparisons at every range check. |
| 1.6 | **Remove the per-chunk journal from the core** | Core + ports | Recovery model is: the active slot is never touched, and an interrupted build restarts. The journal port hooks stay optional, for resuming a staged apply (4.2). Affects the POSIX, ESP32 and STM32L4 ports. |
| 1.7 | **Fail-closed guardrails** | Core + PatchGen | Firmware declares which TLVs are mandatory (`TMD_REQUIRE_META`); a patch missing one is rejected. PatchGen emits metadata by default for `.tflite` inputs. Done; `TMD_REQUIRE_META` defaults to 0, so production firmware must set it. |
| 1.8 | **Slot-capacity check** | PatchGen TLV + core | Reject a target larger than the slot before transmit and again before apply. Done: PatchGen `--slot-size`, and the core's check before any flash operation. |
| 1.9 | **Document the flip contract for ports** | `tinymldelta_ports.h`, POSIX port | `set_active_slot` must be atomic under power loss. Fix the POSIX port to write a temp file and rename. |
| 1.10 | **Erase first, then write whole blocks in order** | Core + ports | The core erases the inactive slot before building it and writes through a small buffer that emits only aligned, whole write blocks in increasing address order, so every byte is programmed once into erased flash. The port reports its write-block size. Ports no longer need a page cache. |

## M2 — Tests and CI

Written alongside M1, tests first. The first version of the 2.1 simulator
found the COPY/ADD faults that 1.1 and 1.10 fixed; positional patches are still
rejected on it. M1 is done when COPY/ADD patches pass the simulator and the
2.2 matrix.

| # | Task | Notes |
|---|------|-------|
| 2.1 | **NOR-semantics flash simulator as the default test port** | Programming only clears bits, erase is per sector, writes honour alignment. Replaces the RAM-like port in the C tests. First version: `tests/c/ports/tmd_port_nor.h`, which runs every case as a COPY/ADD patch; positional patches, which need RAM-like storage, run on the RAM port. The Zephyr port (4.1) is also tested on `native_sim` against Zephyr's flash simulator with explicit erase enabled; its default 1-byte write block is set to 8 bytes in `zephyr/dts/tmd_native_sim.dtsi`, so alignment is tested. |
| 2.2 | **Corruption matrix and fuzz target** | Flip every bit of a set of valid patches; each result must be rejected or produce the exact target. Add a libFuzzer target on the apply entry point under ASan/UBSan. Matrix done: `tests/c/run_fault_tests.sh` flips every bit and truncates at every length for four COPY/ADD patches, as sent (all rejected before any write) and with the trailer CRC recomputed (rejected or exactly the target). Fuzz target done: `tests/fuzz/fuzz_apply.cpp`, 60 seconds per CI run from a seed corpus. |
| 2.3 | **Power-fail injection** | Abort at every flash operation in turn, restart, and assert the active slot is always exactly the base or exactly the target. Done: the NOR simulator cuts the power during each erase, program and flip call, with the call not done and torn, then the patch is applied again (`tests/c/run_fault_tests.sh`). A patch whose target starts with its base is applied a second time if power fails just after the flip, because the base digest still matches; the target ends up active either way. |
| 2.4 | **32-bit run and cross-compile** | Run the C tests on a 32-bit target (QEMU Cortex-M or `-m32`). Cross-compile with `arm-none-eabi-gcc` and fail CI if code size exceeds a per-config budget. Done: CI builds the C tests with `-m32`, and `tests/size/measure_size.sh --check` fails over `tests/size/budget.txt`. QEMU Cortex-M is not used. |
| 2.5 | **Trained int8 model fixture** | One pinned base/target pair from a real fine-tune, to catch patch-size regressions. No training in CI. |
| 2.6 | **Port-conformance suite** | A small test program any port can run on-target: erase/write/read semantics, flip atomicity, full apply. Done, except flip atomicity: `tests/conformance/tmd_conformance.c` checks the layout, erase, program and read, the CRC-32 (when the port has the optional hook), the flip, that the flip survives a reset (three stages, one per boot) and a full apply, and [porting-guide.md](porting-guide.md) explains it. CI runs it on the NOR test port and the POSIX port, and checks that it catches eight port defects and a lost marker. A flip under power loss needs the hardware; the guide describes the test. |

## M3 — Honest numbers and documentation

| # | Task | Notes |
|---|------|-------|
| 3.1 | **Re-run the S1–S4 scenarios with the fixed PatchGen and commit the results** | Trained ResNet-8, float32 and int8, with bsdiff and detools baselines. |
| 3.2 | **Replace the README headline** | Show best case (head-only), typical (fine-tune) and worst case (full re-quantization), and say when a delta does not pay off. |
| 3.3 | **Correct the README claims** | Flash wear in A/B mode; where the UNO Q demo applies the patch; the "On the roadmap" list, which this document replaces. Add the storage budget (two slots plus patch staging), which the README does not state. Done: the README says what a patch does not save (flash wear, storage, large changes), where the UNO Q demo applies the patch and what storage an update needs, and links here for planned work. Its patch-size table uses committed models, and `tests/python/test_readme_numbers.py` checks it and the footprint table against the scripts. |
| 3.4 | **Publish measured footprint** | Code size per config and peak stack, from a committed script. First measurement, from `tests/size/measure_size.sh`: code (`.text`) is 912 B with `-DTMD_FEAT_LOG=0`; 1,552 B plus a 4,096 B static window in `.bss` with `-DTMD_FEAT_LOG=0 -DTMD_FEAT_LZ4TINY=1 -DTMD_FEAT_COPYADD=1`; 2,340 B plus 2,623 B of log strings in `.rodata` with logging on, then the default. Logging now defaults to off: after 1.6 the defaults measure 988 B. With the COPY/ADD format as the default (1.3), 1,396 B, or 1,668 B plus the window with LZ4; with the 1.7 metadata checks, 1,480 B and 1,752 B; reading the patch through `tmd_patch_src_t` (4.2), 1,828 B and 2,180 B with arm-none-eabi-gcc 13.3. Code size is published in the README's footprint table, measured with CI's compiler and checked by CI. Peak stack: the same script sums gcc's `-fcallgraph-info=su` frames along the deepest path from `tmd_apply()` or `tmd_apply_patch_from_memory()` (`tests/size/stack_usage.py`), reported in the same table and held to a budget per build. The first measurement, on the 4.2 branch, found two 1 KiB buffers on the stack at once, because gcc had inlined the COPY/ADD build into the apply: 2,348 B for the defaults with arm-none-eabi-gcc 13.3. With one work buffer lent to each step, 1,352 B. Done. |
| 3.5 | **Diagrams** | See the diagram section below. Done for M1: every diagram is a `.drawio.svg` shown in the README or a document, checked by `tests/python/test_diagrams.py`; the items still open are marked there. |

## M4 — Zephyr reference on a constrained link

| # | Task | Where | Notes |
|---|------|-------|-------|
| 4.1 | **Zephyr module and port** | New module | `module.yml`, Kconfig for every `TMD_FEAT_*`, flash access through `flash_area`, slots as devicetree fixed partitions (internal or external flash), slot marker in settings/NVS. Twister tests on `native_sim`. This is also the first-party hardware validation. Done in `zephyr/`, except on hardware: the slots are fixed partitions on one flash device, read and written through its driver at their offsets, and the marker is a settings record; `tmd_zephyr_apply_staged()` applies from a `tmd_staging` partition. CI's `zephyr` job runs the ztest suite (eight cases and the conformance program) and the `apply_staged` sample with twister on `native_sim`, Zephyr v4.1.0, on the flash simulator with NOR semantics, and builds both for the nRF52840 DK. Still to do: run them on a board, which is the hardware validation. |
| 4.2 | **Apply from staged storage** | Core | The patch is read through a read-at-offset callback, so it can sit in a flash staging partition that is not memory-mapped. Add `begin` / `feed` / `finish` for transports that deliver in order. RAM use stays within the scratch buffer. Done: `tmd_apply()` reads the patch through `tmd_patch_src_t`, whose `read()` may return fewer bytes than asked, a `TMD_READ_SZ` buffer at a time; `tmd_apply_patch_from_memory()` is a wrapper. Not done: `begin` / `feed` / `finish`. Applying while the patch arrives would mean erasing the inactive slot before the whole-patch CRC is known, so a transport stages the patch first. Positional and signed patches still need the patch in memory (see 4.7). |
| 4.3 | **Carriers, not a new transport** | Sample | Stage the patch over MCUmgr/SMP on BLE and over the LoRaWAN fragmented data block transport, then apply. Neither works unchanged: Zephyr's fragment service writes only to `slot1_partition` and requests an MCUboot upgrade when a transfer completes, and MCUmgr's image upload rejects data without an MCUboot image header. Use a replacement flash backend for the fragment service, and MCUmgr's file-system group or a custom group. LoRaWAN on a development kit needs an add-on LoRa radio that Zephyr supports (SX126x or SX127x). |
| 4.4 | **Update lifecycle** | Core + ports | Model version TLV and anti-rollback; trial, confirm and revert calls so the application can test the new model before committing; status query. |
| 4.5 | **Several models on one device** | Core + ports | Model ID in the patch header and a registry of model slots, so one firmware image can hold and update more than one model. |
| 4.6 | **Base-anchored mode** | Core + PatchGen | Keep an immutable base model in one slot and build the site-specific model in the other; every patch diffs against the base. The server then needs the base version only, not each device's current state, and revert means "back to base". With two slots the device runs the base model while the next variant is built, so the active slot is still never written (1.6); a third slot removes that window. |
| 4.7 | **Reference signature verifier** | Zephyr port | A verifier on the PSA Crypto API, with PatchGen signing. ECDSA P-256 by default; Ed25519 as a build option where the PSA provider implements it (Nordic's nrf_security does, upstream Mbed TLS does not). COSE_Sign1 and SUIT wrapping after that. The verifier reads the patch through `tmd_patch_src_t`, so `tmd_apply()` can verify a staged patch; today it refuses every patch when `TMD_FEAT_VERIFY_SIG` is set. |
| 4.8 | **Capability envelope in the core** | Core + config | Carried forward: op-set subset check instead of hash equality, arena and model-size limits, declared by the firmware. This is what lets one firmware image accept a range of models. Done: with `TMD_FEAT_OPSET_LIST`, the port's `op_supported()` is asked about each operator and version in a patch's `OPSET_LIST` tag (PatchGen `--opset-list`) before anything is written; the arena limit (`TMD_FIRMWARE_ARENA_BYTES`) and the slot-size check were already there. |
| 4.9 | **Energy and airtime per update** | Bench | Measured on hardware: full model against patch, over BLE and over LoRaWAN, including the number of downlinks. Report joules and seconds, not only bytes. |

## M5 — Patch-aware training

This is what makes TinyMLDelta more than a binary diff tool: making real retrains
produce small patches.

| # | Task | Notes |
|---|------|-------|
| 5.1 | **`patchgen --explain`** | Report changed bytes per tensor and how much is quantization-parameter churn, so a user can see why a patch is large. |
| 5.2 | **Update recipes** | Reuse the base model's quantization parameters; head-only updates; sparse or top-k weight updates; deterministic conversion that keeps buffer sizes and offsets stable. |
| 5.2a | **Per-site variant recipe** | Shared backbone, per-site head, quantization parameters frozen to the base. Report patch size per site and how many fragments it costs on each link. |
| 5.3 | **Accuracy against patch size** | For each recipe, measure accuracy lost against bytes saved on the benchmark models, compared with prior work on partial updating. |
| 5.4 | **On-device cost** | Apply time and energy on real hardware for each backend. |

## M6 — Packaging and release

| # | Task |
|---|------|
| 6.1 | `pyproject.toml` and a `tinymldelta` command so PatchGen installs with pip. |
| 6.2 | ESP-IDF component manifest and Arduino `library.properties` (the Zephyr module is 4.1). |
| 6.3 | Tagged release with a changelog and a stated wire-format compatibility policy. |
| 6.4 | Repository hygiene: remove the stray `examples/posix/--size` file, regenerate or drop the committed demo models so they match the README, add issue and PR templates. |

## Deferred

- **In-place apply** (single slot, changed sectors only, rollback journal). This
  is the real flash-wear fix, at the cost of a harder atomicity story.
- **`SCHEMA_VERSION` TLV and the optional I/O schema helper module.**
- **Model formats beyond TFLite** in the metadata tooling.
- **Architecture-change benchmarks** (add a class, widen, prune, add a layer) on
  trained models, comparing COPY/ADD with positional byte diffs.
- **SHA-256 digests and AES-CMAC** as alternatives to CRC32 digests and to
  signatures; the header's 32-byte digest fields already allow SHA-256.
- **Payload encryption (COSE_Encrypt)**, listed as planned in `docs/security.md`.
- **Arduino UNO R4 WiFi and Tachyon ports**, listed in the README's earlier
  roadmap.

## What stays out of the core

Unchanged from the previous roadmap:

- The device never parses the model. Model-format knowledge (FlatBuffer and
  other parsers) lives in PatchGen only.
- I/O schema format, semantics and parsing belong to the application or an
  optional helper module beside the core.
- Operator kernels, arena size and I/O-flexible application code are the
  integrator's provisioning; the core only checks a patch against what the
  firmware declares.

---

## Diagrams

The six `.drawio` files in `docs/diagrams/` were not rendered anywhere a reader
saw them, and four no longer matched the code. Now each diagram is a
`.drawio.svg` shown where it is used; the status of each is in the table.

| Diagram | Action |
|---------|--------|
| `patch-apply-flow` | **Redraw after M1.** It shows a target-digest check, journal resume and an op-set subset check that the core does not perform today. Done: redrawn for the COPY/ADD format, with the status each check returns. |
| `wire-format` | **Redraw after M1** for the COPY/ADD format (whole-patch CRC, COPY/ADD records as the default). It also gives the header as 78 B (it is 80 B) and omits LZ4 chunks and the COPY/ADD flag. Done: redrawn for the COPY/ADD format; the test checks its header size, trailer size, opcodes, encodings and header fields against the code. |
| `system-architecture` | **Update after 4.2–4.3** to show the carrier, the patch staging partition and the apply step as separate stages. Replace its unsourced size label ("core ~2 KB · ~1 KB apply RAM") with the 3.4 numbers. The size label now points to the README's footprint table, and the patch box says the patch may be staged in flash (4.2); the carrier waits for 4.3. |
| `copy-add-format` | **Update after M1**: it labels positional overwrite "current" and COPY/ADD "proposed". Done: positional chunks against COPY/ADD records, the default. |
| `capability-envelope`, `io-schema-lifecycle` | Keep; check labels after M4. Converted to `.drawio.svg` with the same labels. |
| **New: update lifecycle** | State machine for 4.4: staged → built → trial → confirmed or reverted. First version: today's lifecycle, with trial, confirm and revert drawn as planned; redraw when 4.4 lands. |
| **New: flash layout and storage budget** | Slot A, slot B, patch staging, slot marker; what each update erases and writes. Done: the patch in RAM, or in a staging area that `tmd_apply()` reads (4.2), and the patch read buffer. |
| **New: patch size by update type** | A data chart generated from the 3.1 results, not drawn by hand. |

Format: save each diagram as `.drawio.svg`. It stays editable in draw.io and
renders directly on GitHub, so the source and the displayed image cannot drift.
Embed them in the README and the matching docs.

## Order

M0: 0.1 and 0.2 now (2.6 exists). M1 and M2 together, tests first. M3 as soon as M1 lands, since the
README is wrong today. Then the Zephyr port and staged apply (4.1–4.3), with the
per-site recipe (5.2a) and energy measurements (4.9) alongside, because those
three together answer whether a patch is worth it on a low-rate link. The rest of
M4 and M5 follow. M6 can start once M1 lands; its compatibility policy (6.3)
then governs later header changes such as the model ID in 4.5.

## Open decisions

1. **Legacy positional chunks:** remove from the core, or keep behind a flag for
   ports that cache pages in RAM? Recommended: keep behind a flag for one
   release, then remove.

Decided:

- **Reference platform for the Zephyr work:** an nRF52840 development kit,
  because Zephyr's BLE stack and flash drivers are mature there and the board
  is widely available, with an add-on LoRa radio for LoRaWAN. The STM32L4 and
  ESP32 ports cover bare metal and ESP-IDF.
- **Signature scheme:** written against the PSA Crypto API so the algorithm is a
  build option. ECDSA P-256 is the default, since both upstream Mbed TLS and
  Nordic's nrf_security implement it; Ed25519 is a build option where the
  provider supports it. Where the bootloader already verifies one of the two
  (MCUboot's default depends on the SoC family), use the same one so only one
  algorithm is linked.
