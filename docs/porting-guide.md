# Porting guide

A port connects the TinyMLDelta core to one device: its flash, its model
slots and the marker that says which slot is active. The core calls nothing
else. This guide lists what each part of a port must do, then shows how to
check a port with the conformance program before you ship it.

The interface is `runtime/include/tinymldelta_ports.h`; its comments are the
reference, and this guide does not repeat every detail. Ports to start from:
`examples/posix/` (a file as flash), which CI builds and runs;
`examples/esp32/` (ESP-IDF partitions), which has not been run on a device;
and `examples/stm32l4_sensortile/` (internal flash, 8-byte write blocks),
which a contributor ran on a board as first contributed, before later
changes (its README lists what was tested). Neither device port has been
through the conformance program yet.

## What a port provides

Two functions, which the core calls at the start of every apply:

- `const tmd_ports_t* tmd_ports(void)`: the function table below.
- `const tmd_layout_t* tmd_layout(void)`: where the two model slots are, and
  the flash's write-block size.

### Layout (`tmd_layout_t`)

![Flash holds two model slots and the slot marker; RAM holds the patch and a scratch buffer during an apply](diagrams/flash-layout.drawio.svg)

| Field | Rule |
|---|---|
| `slotA`, `slotB` | Same size, not overlapping, each starting and ending on a sector boundary (the core erases a whole slot). Each must hold the largest model you will ship. |
| `write_block` | The smallest unit the flash programs: 1 for byte-writable storage, 4 on nRF52, 8 on STM32L4, 16 on an encrypted ESP32 partition. 0 means 1. It must divide `TMD_SCRATCH_SZ` (default 1,024) and both slots' address and size. |
| `meta_addr`, `meta_size` | Reserved; the core does not use them. |

### Flash functions

| Function | What the core expects |
|---|---|
| `flash_erase(addr, len)` | Erase a whole slot; afterwards every byte reads 0xFF. Return false on failure. |
| `flash_write(addr, src, len)` | Program `len` bytes. For COPY/ADD patches the core erases the inactive slot first, then writes it from the start, in increasing address order, in whole aligned write blocks, each block once. No page cache is needed. Return false on failure. |
| `flash_read(addr, dst, len)` | Read any number of bytes at any offset. |
| `crc32(buf, len)` | Optional (NULL is allowed). CRC-32 as zlib computes it (`crc32("123456789")` is `0xCBF43926`); a hardware CRC unit works if it matches. The core uses it only for the per-chunk CRCs of positional patches (`TMD_FEAT_LEGACY_CHUNKS`), and skips those CRCs without it; the whole-patch CRC and the digests use the core's own CRC-32. |

The core never writes the active slot, and checks every return value. A
false return from a flash function stops the apply with
`TMD_STATUS_ERR_FLASH` and leaves the active slot as it was.

### Slot marker

`get_active_slot()` returns 0 or 1. `set_active_slot(idx)` makes a slot
active; the core calls it once per apply, after the new slot has passed the
target digest check, so both slots then hold a complete model. The flip
contract, in short:

- A true return means the new value is stored durably.
- If power fails during the call, `get_active_slot()` must still return 0 or
  1 at the next boot, without faulting (for example on an ECC error from a
  half-programmed word). Either answer is safe.
- A false return also makes the apply report `TMD_STATUS_ERR_FLASH`, but the
  marker may have changed before the call failed. The application should then
  call `get_active_slot()` to learn which slot is active, not assume the old
  one.

![An update's lifecycle: checked, built, flipped; on any failure slot A stays active](diagrams/update-lifecycle.drawio.svg)

Ways to meet it: rename a fully written temporary file over the marker
(POSIX); write a sequence-numbered record to one of two marker sectors and
pick the valid one with the higher number at boot; or use the bootloader's
own swap or confirm mechanism.

### Optional functions

Set only those your build enables: `verify_patch` with
`TMD_FEAT_VERIFY_SIG` (see [security.md](security.md)), the SHA-256 and CMAC
hooks with their features, and `log` with `TMD_FEAT_LOG`. The `journal_*`
hooks are reserved and not called.

## Build settings that concern a port

| Setting | Default | When to change it |
|---|---|---|
| `TMD_FEAT_LZ4TINY` | 0 | 1 to apply LZ4 payloads (PatchGen `--lz4`); costs a 4 KiB static window. |
| `TMD_FEAT_LEGACY_CHUNKS` | 0 | 1 only on RAM-like storage that can rewrite bytes in place, to apply positional patches. |
| `TMD_SCRATCH_SZ` | 1024 | The write block must divide it. |
| `TMD_REQUIRE_META` | 0 | Name the metadata tags a patch must carry, so the guardrails cannot be skipped. |
| `TMD_FIRMWARE_ARENA_BYTES`, `TMD_FIRMWARE_TFLM_ABI` | see `tinymldelta_config.h` | Your application's tensor arena and TFLite schema version. |

## Checking a port: the conformance program

`tests/conformance/tmd_conformance.c` checks what the core relies on, through
your `tmd_ports()` and `tmd_layout()`, and then applies a patch it builds
itself. It is plain C99 and uses no heap; from the C library it needs only
`string.h`.

> It **erases and overwrites both model slots** and flips the active slot.
> Run it on a development board, not on a device whose models you need.

On the target, add `tests/conformance/tmd_conformance.c` and the core to the
build, with `tests/conformance/` on the include path, and call it once:

```c
#include "tmd_conformance.h"

static void print_line(const char* line) { printf("%s\n", line); }

int failed = tmd_conformance_run(print_line);   /* 0: the port conforms */
```

It returns the number of failed checks. Each check prints `PASS <check>` or
`FAIL <check>: <reason>`:

| Check | What it shows |
|---|---|
| `interface` | `tmd_ports()` and `tmd_layout()` exist, and the flash and slot functions are set |
| `layout` | both slots the same non-zero size, not overlapping, at least 3 x `TMD_SCRATCH_SZ`; the write block divides `TMD_SCRATCH_SZ` and both slots' address and size. It cannot see the sector size, so check sector alignment yourself |
| `active` | `get_active_slot()` returns 0 or 1 |
| `crc32` | the port's CRC-32 gives the standard check value. Without the hook the report says `SKIP crc32: not set (optional)` and the check is not counted |
| `erase` | after its first and last block are written, erasing the inactive slot leaves every byte 0xFF |
| `program` | block-aligned writes in increasing order read back exactly, including the slot's last block, without changing other bytes; reads at unaligned offsets |
| `flip` | `get_active_slot()` reports each slot `set_active_slot()` sets |
| `apply` | a patch applies through the core, the new slot holds the target and the old slot is unchanged; with `TMD_FEAT_VERIFY_BASE` (the default), the same patch is then refused |

Paste the report into the port's pull request.

### Does the flip survive a reset?

`flip` runs within one boot, so a marker that only reaches RAM passes it.
`tmd_conformance_persist()` checks across resets, in three stages; power the
board off and on between them, so nothing in RAM survives:

```c
int failed = tmd_conformance_persist(stage, print_line);   /* stage 1, 2, then 3 */
```

Stage 1 makes slot 1 active. Stage 2 expects slot 1 and makes slot 0 active.
Stage 3 expects slot 0. Each prints `PASS persist <stage>` or `FAIL persist
<stage>: <reason>`. The stages do not touch the model slots. Paste the three
lines into the pull request too.

### What it does not test

It does not test the flip contract under power loss, which needs the
hardware: cut the power while `set_active_slot()` runs, many times, and check
that the device always boots with slot 0 or 1. On the host, the NOR-flash
simulator tests the core's side of power loss (`tests/c/run_fault_tests.sh`).

On a computer, `tests/conformance/run_conformance.sh` runs the program on the
NOR-flash test port, with and without the `crc32` hook, and on the POSIX
example port, where it also runs the three stages as three processes and
checks that a lost marker fails stage 2. Then it checks that the program
catches eight port defects, one at a time.
