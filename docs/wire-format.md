# TinyMLDelta wire format

A `.tmd` patch turns a base model into a target model. All integers are
little-endian. Every patch has header version 1; the header's flag bits say
how its body is laid out:

| Body | `flags` | Written by PatchGen | Applied by the device core | Applied by the Python reference applier |
|---|---|---|---|---|
| COPY/ADD format | `0x0003` | by default | with `TMD_FEAT_COPYADD=1` (default) | yes |
| Positional chunks | `0x0000` | `--format positional` | with `TMD_FEAT_LEGACY_CHUNKS=1` (default 0) | yes |
| Old COPY/ADD | `0x0001` | no longer | no: rejected with `TMD_STATUS_ERR_UNSUPPORTED` | no |

The COPY/ADD format replaced the other two. It keeps their header and metadata
TLVs. Its body is always a sequential COPY/ADD build, ADD payloads can be
compressed, and one CRC-32 covers the whole patch. Flag bit 1 marks it, so a
core tells it from the old COPY/ADD layout, which sets bit 0 alone. A core
rejects a body it does not apply with `TMD_STATUS_ERR_UNSUPPORTED`, before any
flash write.

![A COPY/ADD patch: a header, metadata TLVs, COPY and ADD records, and a CRC-32 trailer](diagrams/wire-format.drawio.svg)

## Header

The 80-byte `tmd_hdr_t` from `runtime/include/tinymldelta_internal.h`:

| Offset | Field | Type | Meaning |
|---:|---|---|---|
| 0 | `v` | u8 | 1 |
| 1 | `algo` | u8 | digest algorithm: 1 CRC-32. 0 (none) is for positional chunks only, and only a core built without CRC-32 accepts it |
| 2 | `chunks_n` | u16 | number of records (positional: chunks) |
| 4 | `base_len` | u32 | length of the base model |
| 8 | `target_len` | u32 | length of the target model |
| 12 | `base_chk` | 32 bytes | digest of the base; CRC-32 in the first 4 bytes |
| 44 | `target_chk` | 32 bytes | digest of the target; CRC-32 in the first 4 bytes |
| 76 | `meta_len` | u16 | bytes of metadata TLVs after the header |
| 78 | `flags` | u16 | bit 0: COPY/ADD body; bit 1: in the COPY/ADD format's layout |

## Metadata

The metadata TLVs follow the header: `meta_len` bytes of
`[tag u8][len u8][value]`.

| Tag | Name | Value |
|---:|---|---|
| `0x01` | `REQ_ARENA_BYTES` | u32 |
| `0x02` | `TFLM_ABI` | u16 |
| `0x03` | `OPSET_HASH` | u32 |
| `0x04` | `IO_HASH` | u32 |
| `0x07` | `OPSET_LIST` | one `[builtin code u16][version u8]` entry per operator the model uses, in increasing code order: TFLite's `BuiltinOperator` and `OperatorCode.version` |
| `0x80`–`0xFF` | vendor | any length |

- The block is a whole number of entries; it may not end inside a TLV.
- Each tag in the table up to `0x04` has exactly the length shown and appears
  at most once.
- `OPSET_LIST` is a whole number of 3-byte entries (up to 85) and appears at
  most once. Only a core built with `TMD_FEAT_OPSET_LIST` reads it; it asks
  the port about each entry and refuses the patch with `ERR_GUARDRAIL` at the
  first it does not run. PatchGen writes it with `--opset-list`.
- Other tags are skipped, at any length and as often as they appear. Tags
  `0x05`, `0x06` and `0x08` to `0x7F` are reserved for this table.
- A core built with `TMD_REQUIRE_META` rejects a patch without a tag the mask
  names (bit N for tag N, tags 1 to 31) with `ERR_GUARDRAIL`.

A core rejects a block that breaks the first two rules with `ERR_HDR`, and
with `TMD_FEAT_OPSET_LIST` one that breaks the third. The
README describes the guardrail each tag feeds and the firmware setting it is
compared with.

## The COPY/ADD format

```
patch   := header meta records trailer
records := chunks_n of
             COPY: 0x01, varint src_off, varint len
             ADD : 0x00, enc u8, varint enc_len, data[enc_len]
trailer := u32 CRC-32 (zlib) of every byte before it
```

- **Header.** `v` = 1, `algo` = 1, `flags` = 0x0003: bit 0 (a COPY/ADD body)
  and bit 1 (this layout). Bit 2 is reserved for a signature block after the
  trailer and bit 3 for base-anchored patches. Until those are implemented, a
  patch with bit 1 set and any bit other than bits 0 and 1 is rejected.
- **Varints.** Unsigned LEB128, at most 5 bytes, value at most 2^32 − 1.
  Only the shortest encoding is valid: a final `0x00` byte after the first
  byte, a sixth byte, or a value over 32 bits is rejected.
- **ADD encodings.** `enc` 0 RAW, 1 RLE, 2 LZ4. An LZ4 payload is one raw
  block whose decoded size is at most the device's `TMD_LZ4_WINDOW` (4,096
  bytes by default); PatchGen splits literals to fit `--lz4-window`. An RLE
  payload is pairs of `[count][byte]`, count 0 meaning 256, so its length is
  even; it streams and has no size limit.
- **Build.** A cursor starts at 0 in the erased inactive slot. COPY must read
  within `base_len`; every record appends; no record may move the cursor past
  `target_len`, and after the last record the cursor must equal `target_len`.
- **No per-record CRC.** The trailer CRC covers the header, the metadata and
  every record, and the target digest covers the result.

### Apply order

The device core checks a COPY/ADD patch in this order. Nothing is written to
flash before step 8, and the active slot is never written.

| Step | Check | Status on failure |
|---:|---|---|
| 1 | Version, and room for the header and trailer | `ERR_HDR` (an unknown version or a short patch), `ERR_UNSUPPORTED` (a COPY/ADD-format patch in a core built without `TMD_FEAT_COPYADD`; old COPY/ADD; positional without `TMD_FEAT_LEGACY_CHUNKS`) |
| 2 | Whole-patch CRC | `ERR_INTEGRITY` |
| 3 | `algo` is 1 and `flags` is exactly bits 0 and 1 | `ERR_UNSUPPORTED` |
| 4 | Signature, with `TMD_FEAT_VERIFY_SIG` | `ERR_SIGNATURE` |
| 5 | `meta_len` within the patch and the metadata well formed; then the required tags and the guardrails | `ERR_HDR`; `ERR_GUARDRAIL` |
| 6 | `base_len` and `target_len` within the slot | `ERR_PARAM` |
| 7 | Base digest of the active slot | `ERR_INTEGRITY` |
| 8 | Erase the inactive slot, then build it record by record | `ERR_HDR` for a malformed record (truncated, bad varint, unknown op, odd-length RLE, an LZ4 block that is invalid or decodes past `TMD_LZ4_WINDOW`), bytes after the last record, or a cursor short of `target_len`; `ERR_UNSUPPORTED` for an ADD encoding that is unknown or not compiled in; `ERR_PARAM` for a COPY outside `base_len` or a record past `target_len`; `ERR_FLASH` |
| 9 | Read the inactive slot back and compare its digest with `target_chk` | `ERR_INTEGRITY` |
| 10 | Flip the active slot | `ERR_FLASH` |

Statuses are `TMD_STATUS_*`. The slot marker changes only at step 10. A core
built without CRC32 (`TMD_NO_CHECK`, for testing) skips the whole-patch CRC and
both digests.

`tmd_apply()` reads the patch through a callback instead of from memory. A
read that fails returns `ERR_FLASH` at whatever step it happens. It applies
COPY/ADD patches only, so a positional patch returns `ERR_UNSUPPORTED` at step
1, and in a build with `TMD_FEAT_VERIFY_SIG` step 4 returns `ERR_SIGNATURE`,
because the port's `verify_patch()` takes the patch in memory.

The Python reference applier (`tests/python/applier.py`) checks the patch in
the same order. It checks the metadata's framing as the core does, and leaves
out the signature, the guardrail comparisons and slot sizes, which belong to
the device.

### PatchGen

- **ADD encoding:** PatchGen picks the smallest of RAW, RLE and, with `--lz4`, LZ4 for each ADD.
- **Record count:** it keeps the count within the u16 field by folding short COPY runs into the literals.
- **Checks before writing:** it re-parses every patch, checking the trailer CRC, the metadata, the varints, the COPY ranges, the LZ4 window and the decoded length, before the patch replaces the output file.
- **Metadata:** it derives the four standard TLVs from a TFLite target when the `tflite` package is installed, unless given `--no-meta`.
- **Digests:** the COPY/ADD format needs `--algo crc32`, the default.

## Positional chunks and the old COPY/ADD layout

**Positional body** (`flags` bits 0 and 1 clear): `chunks_n` chunks, each
`[off u32][len u16][enc u8][has_crc u8][crc u32 if has_crc][payload]`. The
core copies the base into the inactive slot, then writes each decoded payload
at `off`. `enc` is 0 RAW, 1 RLE (pairs of `[count][byte]`, count 0 meaning
256) or 2 LZ4 (one raw block). Positional chunks rewrite bytes already
written, so they need RAM-like storage; see `TMD_FEAT_LEGACY_CHUNKS`.

**Old COPY/ADD body** (`flags` bit 0 set, bit 1 clear), no longer written or
applied: `chunks_n` records of COPY `[0x01][src_off u32][len u32]` and ADD
`[0x00][enc u8][len u32][crc u32 if algo is CRC-32][data]` with RAW data only.
The COPY/ADD format replaced it, because RAW ADD payloads made compressible
changes larger than positional chunks.
