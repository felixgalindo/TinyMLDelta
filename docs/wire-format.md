# TinyMLDelta wire format

A `.tmd` patch turns a base model into a target model. All integers are
little-endian. Every patch has header version 1; the header's flag bits say
how its body is laid out:

| Body | `flags` | Written by PatchGen | Applied by the device core | Applied by the Python reference applier |
|---|---|---|---|---|
| Positional chunks | `0x0000` | default | yes | yes |
| Old COPY/ADD | `0x0001` | `--copy-add` | yes | yes |
| COPY/ADD format | `0x0003` | `--format copyadd` | not yet (rejected for its unknown flag bit, before any flash write) | yes |

The COPY/ADD format is meant to replace the other two as the default. It keeps
their header and metadata TLVs. Its body is always a sequential COPY/ADD build,
ADD payloads can be compressed, and one CRC-32 covers the whole patch. Flag
bit 1 marks it, so a core tells it from the old COPY/ADD layout, which sets
bit 0 alone.

## Header

The 80-byte `tmd_hdr_t` from `runtime/include/tinymldelta_internal.h`:

| Offset | Field | Type | Meaning |
|---:|---|---|---|
| 0 | `v` | u8 | 1 |
| 1 | `algo` | u8 | digest algorithm: 1 CRC-32. 0 (none) is for positional chunks only, and only a core built without CRC-32 accepts it |
| 2 | `chunks_n` | u16 | number of chunks (positional) or records |
| 4 | `base_len` | u32 | length of the base model |
| 8 | `target_len` | u32 | length of the target model |
| 12 | `base_chk` | 32 bytes | digest of the base; CRC-32 in the first 4 bytes |
| 44 | `target_chk` | 32 bytes | digest of the target; CRC-32 in the first 4 bytes |
| 76 | `meta_len` | u16 | bytes of metadata TLVs after the header |
| 78 | `flags` | u16 | bit 0: COPY/ADD body; bit 1: in the COPY/ADD format's layout |

The metadata TLVs follow the header: `meta_len` bytes of
`[tag u8][len u8][value]`. The tags are listed in the README.

## Positional chunks and the old COPY/ADD layout

**Positional body** (`flags` bits 0 and 1 clear): `chunks_n` chunks, each
`[off u32][len u16][enc u8][has_crc u8][crc u32 if has_crc][payload]`. The
core copies the base into the inactive slot, then writes each decoded payload
at `off`. `enc` is 0 RAW, 1 RLE (pairs of `[count][byte]`, count 0 meaning
256) or 2 LZ4 (one raw block). Positional chunks rewrite bytes already
written, so they need RAM-like storage; see `TMD_FEAT_LEGACY_CHUNKS`.

**Old COPY/ADD body** (`flags` bit 0 set, bit 1 clear): `chunks_n` records,
built in order into the erased inactive slot:

- COPY: `[0x01][src_off u32][len u32]` copies `len` bytes of the base.
- ADD: `[0x00][enc u8][len u32][crc u32 if algo is CRC-32][data]` appends
  `data`. Only `enc` 0 (RAW) is accepted.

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
  bytes by default); PatchGen splits literals to fit `--lz4-window`. RLE
  payloads stream and have no size limit.
- **Build.** A cursor starts at 0 in the erased inactive slot. COPY must read
  within `base_len`; every record appends; no record may move the cursor past
  `target_len`, and after the last record the cursor must equal `target_len`.
- **No per-record CRC.** The trailer CRC covers the header, the metadata and
  every record, and the target digest covers the result.

### Apply order

The device core will check a COPY/ADD patch in this order. The Python reference
applier (`tests/python/applier.py`) follows it now, except for the signature,
the metadata (it skips the TLVs without parsing them) and slot sizes, which
belong to the device.

1. Header sanity: version, lengths, minimum patch length.
2. The whole-patch CRC. Nothing is written to flash before it passes.
3. The signature, when the firmware requires one.
4. Metadata and guardrails.
5. The base digest of the active slot.
6. Erase the inactive slot, then build it record by record.
7. Read the inactive slot back and compare its digest with `target_chk`.
8. Flip the active slot.

### PatchGen

- **ADD encoding:** PatchGen picks the smallest of RAW, RLE and, with `--lz4`, LZ4 for each ADD.
- **Record count:** it keeps the count within the u16 field by folding short COPY runs into the literals.
- **Checks before writing:** it re-parses every patch, checking the trailer CRC, the varints, the COPY ranges, the LZ4 window and the decoded length, before the patch replaces the output file.
- **Digests:** `--format copyadd` needs `--algo crc32`.
