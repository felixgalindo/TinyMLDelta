#ifndef TINYMLDELTA_CONFIG_H_
#define TINYMLDELTA_CONFIG_H_
/**
 * @file tinymldelta_config.h
 * @brief TinyMLDelta — Global build configuration and feature flags.
 *
 * This file centralizes *all* tunable build-time parameters for the
 * TinyMLDelta core:
 *
 *   • Integrity algorithms (CRC32, SHA-256, CMAC)
 *   • Compression options (RLE, optional LZ4Tiny)
 *   • Flash geometry (scratch buffer, alignments, sector size)
 *   • Logging and the reserved journal hooks
 *   • Firmware-side guardrail limits (arena size, ABI version, op-set hash)
 *
 * MCU ports may override any value below at compile time (e.g., via
 * -D flags in the board’s build system).
 *
 * Author:  Felix Galindo
 * License: Apache-2.0
 */

#include <stdint.h>

/* --------------------------------------------------------------------------
 *  Integrity Algorithms (pick exactly ONE)
 * --------------------------------------------------------------------------
 *
 * The patch header encodes a single integrity algorithm (algo field).
 * TinyMLDelta’s core enforces the chosen method and rejects mismatched patches.
 *
 * Options:
 *   TMD_NO_CHECK      — no integrity protection (testing only)
 *   TMD_USE_CRC32     — 32-bit integrity for chunks + header digests
 *   TMD_USE_CMAC_CRC  — AES-CMAC + CRC32 combo (reserved: not implemented)
 *   TMD_USE_SHA256    — SHA-256 digest (reserved: not implemented)
 *
 * Exactly *one* of these must be enabled. The two reserved options are an
 * #error until the core implements them: a build with one would check
 * nothing, since the whole-patch CRC and the digests need CRC32.
 */
#ifndef TMD_NO_CHECK
#define TMD_NO_CHECK 0
#endif
#ifndef TMD_USE_CRC32
#define TMD_USE_CRC32 1     /* Default: CRC32 is lightweight + MCU-friendly */
#endif
#ifndef TMD_USE_CMAC_CRC
#define TMD_USE_CMAC_CRC 0
#endif
#ifndef TMD_USE_SHA256
#define TMD_USE_SHA256 0
#endif

#if (TMD_NO_CHECK + TMD_USE_CRC32 + TMD_USE_CMAC_CRC + TMD_USE_SHA256) != 1
#error \
    "Pick exactly ONE of: TMD_NO_CHECK, TMD_USE_CRC32, TMD_USE_CMAC_CRC, TMD_USE_SHA256"
#endif
#if TMD_USE_SHA256 || TMD_USE_CMAC_CRC
#error "TMD_USE_SHA256 and TMD_USE_CMAC_CRC are not implemented yet: use TMD_USE_CRC32"
#endif

/* Optional COSE signatures (future OTA authenticity layer). */
#ifndef TMD_USE_COSE_SIG
#define TMD_USE_COSE_SIG 0
#endif

/* --------------------------------------------------------------------------
 *  Compression Options
 * --------------------------------------------------------------------------
 *
 * RLE: Simple run-length encoding for repetitive deltas.
 * LZ4Tiny: LZ4 block decoding (PatchGen --lz4).
 * Both decode ADD records and, with TMD_FEAT_LEGACY_CHUNKS,
 * positional chunks.
 */
#ifndef TMD_FEAT_RLE
#define TMD_FEAT_RLE 1
#endif
#ifndef TMD_FEAT_LZ4TINY
#define TMD_FEAT_LZ4TINY 0
#endif

/* COPY/ADD apply: the COPY/ADD format, PatchGen's default. Structure-aware:
 * handles serialization offset shifts and model growth. The core erases the
 * inactive slot and writes it once, in whole blocks, in order, so it works on
 * NOR flash. Without it, a COPY/ADD patch is rejected with
 * TMD_STATUS_ERR_UNSUPPORTED before anything is written. (Old COPY/ADD
 * patches, which the COPY/ADD format replaced, are always rejected the same
 * way.) */
#ifndef TMD_FEAT_COPYADD
#define TMD_FEAT_COPYADD 1
#endif

/* Positional chunk patches (PatchGen --format positional). The core copies the
 * active slot and writes the chunks over the copy, so they need storage that
 * rewrites bytes in place: RAM, a file, or a port that keeps a flash page in
 * RAM. Off by default: the core then rejects a positional patch with
 * TMD_STATUS_ERR_UNSUPPORTED before writing anything, and the positional path
 * is not compiled in. Turn it on only to apply positional patches made before
 * the COPY/ADD format. */
#ifndef TMD_FEAT_LEGACY_CHUNKS
#define TMD_FEAT_LEGACY_CHUNKS 0
#endif

#if !TMD_FEAT_COPYADD && !TMD_FEAT_LEGACY_CHUNKS
#error "No apply path: set TMD_FEAT_COPYADD or TMD_FEAT_LEGACY_CHUNKS to 1"
#endif

/* Verify the active slot matches the patch's base digest before applying, so a
 * patch built for a different base model is rejected (not silently misapplied).
 * Costs one extra read+CRC of the base slot per apply. */
#ifndef TMD_FEAT_VERIFY_BASE
#define TMD_FEAT_VERIFY_BASE 1
#endif

/* Cryptographic patch-authenticity verification (signature). When enabled, the
 * core REQUIRES the platform to provide a verify_patch() port and rejects the
 * patch if it is missing or verification fails (fail-closed). The core stays
 * crypto-agnostic: the platform implements the actual scheme (e.g. SHA-256 +
 * Ed25519/ECDSA, or a secure element / SUIT+COSE verifier). Opt-in: products
 * that need authenticity enable this; integrity-only builds leave it off. */
#ifndef TMD_FEAT_VERIFY_SIG
#define TMD_FEAT_VERIFY_SIG 0
#endif

/* --------------------------------------------------------------------------
 *  Flash & Buffer Geometry
 * --------------------------------------------------------------------------
 *
 * TMD_SCRATCH_SZ   — The apply's work buffer, on the stack: the slot writer
 *                    batches writes in it, and the digest checks and
 *                    positional chunks go through it, one step at a time.
 *                    The port's write-block size (tmd_layout_t.write_block)
 *                    must divide it.
 * TMD_SECTOR_SZ    — Typical MCU flash erase sector size (4 KiB default).
 */
#ifndef TMD_SCRATCH_SZ
#define TMD_SCRATCH_SZ 1024
#endif
/* Patch read buffer: the core reads the patch through tmd_patch_src_t.read()
 * into a buffer of this many bytes on the stack. Every patch byte passes
 * through it; a RAW ADD payload is then copied from it into the slot
 * writer's buffer. Larger means fewer read() calls; at least 1. */
#ifndef TMD_READ_SZ
#define TMD_READ_SZ 64
#endif
/* LZ4 (TMD_FEAT_LZ4TINY) decode window: max decoded bytes per LZ4 positional
 * chunk or ADD record, and the size of a static buffer. Each LZ4 payload is
 * an independent block whose decoded size fits this buffer, so back-references
 * stay in RAM (no flash reads). PatchGen splits to it with --lz4-window, and
 * the core rejects a block that decodes to more. */
#ifndef TMD_LZ4_WINDOW
#define TMD_LZ4_WINDOW 4096
#endif
#ifndef TMD_SECTOR_SZ
#define TMD_SECTOR_SZ 4096     /* Common value for most MCUs */
#endif

/* --------------------------------------------------------------------------
 *  Journal & Diagnostics
 * --------------------------------------------------------------------------
 *
 * Power-loss recovery needs no journal: the core never writes the active
 * slot, and flips to the new one only after the target digest check passes.
 * If power fails during a build, the active slot is intact and the same patch
 * can be applied again from the start.
 *
 * TMD_FEAT_JOURNAL adds the journal_* hooks to tmd_ports_t. The core does not
 * call them; they are reserved for resuming an apply from staged storage
 * (roadmap 4.2). Leave it 0.
 *
 * TMD_FEAT_LOG routes the core's diagnostics to the port's log hook. Off by
 * default: the log strings are larger than the rest of the core.
 */
#ifndef TMD_FEAT_JOURNAL
#define TMD_FEAT_JOURNAL 0
#endif
#ifndef TMD_FEAT_LOG
#define TMD_FEAT_LOG 0
#endif

/* --------------------------------------------------------------------------
 *  Derived features (do not modify manually)
 * --------------------------------------------------------------------------
 *
 * These map the chosen integrity algorithm to the actual features used by
 * tinymldelta_core.c.
 */
#if TMD_USE_CRC32 || TMD_USE_CMAC_CRC
#ifndef TMD_FEAT_CRC32
#define TMD_FEAT_CRC32 1
#endif
#else
#define TMD_FEAT_CRC32 0
#endif

#if TMD_USE_CMAC_CRC
#ifndef TMD_FEAT_AES_CMAC
#define TMD_FEAT_AES_CMAC 1
#endif
#else
#define TMD_FEAT_AES_CMAC 0
#endif

#if TMD_USE_SHA256
#ifndef TMD_FEAT_SHA256
#define TMD_FEAT_SHA256 1
#endif
#else
#define TMD_FEAT_SHA256 0
#endif

#if TMD_FEAT_AES_CMAC && TMD_FEAT_SHA256
#error "Enable either CMAC OR SHA256 (not both)."
#endif

/* --------------------------------------------------------------------------
 *  Firmware Guardrail Settings
 * --------------------------------------------------------------------------
 *
 * These constants represent *firmware capabilities* baked into the MCU.
 * Patches will be rejected if:
 *
 *   • A tag in TMD_REQUIRE_META is missing
 *   • Required tensor arena > TMD_FIRMWARE_ARENA_BYTES
 *   • Required ABI > TMD_FIRMWARE_TFLM_ABI
 *   • Opset hash mismatch (if enabled)
 *   • An operator the firmware does not run (TMD_FEAT_OPSET_LIST)
 *   • IO hash mismatch (if enabled)
 *
 * Each value check runs only when the patch carries its tag. These protect
 * devices from incompatible or dangerous model upgrades.
 */

/* Metadata tags a patch must carry. Bit N stands for tag N (1 to 31): 0x02
 * REQ_ARENA_BYTES, 0x04 TFLM_ABI, 0x08 OPSET_HASH, 0x10 IO_HASH, 0x1E all
 * four; 0x80 OPSET_LIST, which compiles only with TMD_FEAT_OPSET_LIST. A
 * patch without a required tag is rejected with TMD_STATUS_ERR_GUARDRAIL
 * before anything is written.
 *
 * The default, 0, requires none, so a patch without metadata passes every
 * guardrail. Production firmware should require the tags it checks: 0x06 for
 * the arena and ABI checks, plus 0x08 with TMD_FIRMWARE_OPSET_HASH, 0x10
 * with TMD_ENFORCE_IO_HASH and 0x80 with TMD_FEAT_OPSET_LIST. Give a plain
 * number; the preprocessor checks it. */
#ifndef TMD_REQUIRE_META
#define TMD_REQUIRE_META 0u
#endif
#if ((TMD_REQUIRE_META) & 1u) || ((TMD_REQUIRE_META) > 0xFFFFFFFFu)
#error "TMD_REQUIRE_META: only bits 1 to 31 stand for tags"
#endif

#ifndef TMD_FIRMWARE_ARENA_BYTES
#define TMD_FIRMWARE_ARENA_BYTES (64 * 1024)   /* Example: 64 KiB arena */
#endif

/* Newest TFLite schema version the firmware loads. PatchGen writes the
 * target model's schema version in TMD_META_TFLM_ABI; every current converter
 * writes 3, the only version TFLM loads (TFLITE_SCHEMA_VERSION). */
#ifndef TMD_FIRMWARE_TFLM_ABI
#define TMD_FIRMWARE_TFLM_ABI 3
#endif

#ifndef TMD_FIRMWARE_OPSET_HASH
#define TMD_FIRMWARE_OPSET_HASH 0u           /* 0 disables opset guardrail */
#endif

/* Operator check. With 1, a patch that carries an OPSET_LIST tag (0x07, which
 * PatchGen writes with --opset-list) is applied only if the port's
 * op_supported() accepts every operator and version in it, asked one at a
 * time before anything is written. The firmware's answer can come from the
 * resolver it links, so it cannot drift from the operators it really runs,
 * as TMD_FIRMWARE_OPSET_HASH can. A patch without the tag is not checked
 * unless TMD_REQUIRE_META includes 0x80. */
#ifndef TMD_FEAT_OPSET_LIST
#define TMD_FEAT_OPSET_LIST 0
#endif
/* Without the check the core skips the tag, so requiring it would pass a
 * patch whose operators nothing checked. */
#if ((TMD_REQUIRE_META) & 0x80u) && !TMD_FEAT_OPSET_LIST
#error \
    "TMD_REQUIRE_META bit 0x80 requires the OPSET_LIST tag: build with TMD_FEAT_OPSET_LIST=1"
#endif

#ifndef TMD_ENFORCE_IO_HASH
#define TMD_ENFORCE_IO_HASH 0            /* Enable if you need shape/type strictness */
#endif

#ifndef TMD_FIRMWARE_IO_HASH
#define TMD_FIRMWARE_IO_HASH 0u           /* 0 = disabled */
#endif

#endif /* TINYMLDELTA_CONFIG_H_ */
