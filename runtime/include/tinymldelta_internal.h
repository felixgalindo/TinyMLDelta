#ifndef TINYMLDELTA_INTERNAL_H_
#define TINYMLDELTA_INTERNAL_H_
/**
 * @file tinymldelta_internal.h
 * @brief TinyMLDelta — Wire format (patch header, metadata TLVs, chunk records).
 *
 * This header defines the exact binary layout of a TinyMLDelta patch (.tmd):
 *
 *   • Patch header (`tmd_hdr_t`)
 *   • Metadata TLV block (`tmd_meta_tlv_t`)
 *   • Per-chunk descriptors (`tmd_chunk_hdr_t`)
 *
 * All fields are *little-endian*. The packed structs give the layout and
 * its size; the core (`tinymldelta_core.c`) reads each field byte by byte
 * through the patch source (tmd_patch_src_t), and never casts patch bytes to
 * these structs, so the patch needs no alignment and can stay in storage.
 *
 * Author:  Felix Galindo
 * License: Apache-2.0
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 *  Patch Header
 * --------------------------------------------------------------------------
 *
 * Each patch begins with a fixed-size header. It is followed by:
 *   1) metadata TLV block (meta_len bytes)
 *   2) chunk records (chunks_n entries)
 *
 * The header also contains:
 *   • CRC32 / SHA-256 / CMAC digests of base + target model images
 *   • Full model lengths (for safety + consistency checks)
 *   • Format version: 1
 *
 * docs/wire-format.md specifies each body layout.
 */

typedef struct __attribute__((packed)) {
  uint8_t v;          /**< Format version: TMD_VERSION. */

  uint8_t algo;       /**< Integrity algorithm:
                            0 = none
                            1 = CRC32
                            2 = SHA256
                            3 = CMAC+CRC   (reserved for future)
                        */

  uint16_t chunks_n;   /**< Number of diff chunks in this patch. */

  uint32_t base_len;   /**< Size of the base model in bytes, as observed by the
                            patch generator. Used to detect unexpected flashing. */

  uint32_t target_len; /**< Size of the target model in bytes. */

  uint8_t base_chk[32];   /**< Digest of base model (CRC padded to 32 bytes,
                                or SHA-256, or CMAC+CRC). */

  uint8_t target_chk[32]; /**< Digest of target model (same algorithm as above). */

  uint16_t meta_len;   /**< Total size in bytes of the metadata TLV block
                            immediately following this header. */

  uint16_t flags;      /**< TMD_FLAG_* bits. A COPY/ADD-format patch sets
                            exactly TMD_FLAG_COPYADD | TMD_FLAG_RECORDS; bit 2
                            (signature block after the trailer) and bit 3
                            (base-anchored patch) are reserved for it. */
} tmd_hdr_t;

/* --------------------------------------------------------------------------
 *  Chunk Record Header
 * --------------------------------------------------------------------------
 *
 * Each diff chunk describes a contiguous overwrite to be applied to the
 * inactive model slot. The payload data follows immediately after the
 * chunk header (plus optional CRC32).
 *
 * Layout:
 *    [tmd_chunk_hdr_t]
 *    [optional CRC32 (4 bytes)]
 *    [payload bytes...]
 *
 * Payload encoding may be:
 *    • RAW (verbatim bytes)
 *    • RLE (simple run-length encoding)
 *
 * The core validates chunk bounds before writing to flash.
 */

typedef struct __attribute__((packed)) {
  uint32_t off;      /**< Byte offset inside the model image where payload
                          should be written (relative to slot base). */

  uint16_t len;      /**< Length of encoded payload in bytes (RAW or RLE). */

  uint8_t enc;      /**< Encoding:
                          0 = RAW
                          1 = RLE
                          Future: LZ4Tiny, etc. */

  uint8_t has_crc;  /**< If 1, a CRC32 appears immediately before payload. */
} tmd_chunk_hdr_t;

/* --------------------------------------------------------------------------
 *  Metadata TLV (Type-Length-Value)
 * --------------------------------------------------------------------------
 *
 * The metadata section encodes safety guardrails and optional fields.
 *
 * Each TLV:
 *    tag  — identifying what the metadata entry represents
 *    len  — size of the value payload that follows
 *    value[len]
 *
 * Vendor-specific TLVs start at tag >= 0x80.
 */

typedef struct __attribute__((packed)) {
  uint8_t tag;   /**< Metadata tag ID. */
  uint8_t len;   /**< Length of the following value. */
} tmd_meta_tlv_t;

/* --------------------------------------------------------------------------
 *  Standard Metadata Tags
 * --------------------------------------------------------------------------
 *
 * The TinyMLDelta core recognizes these tags for guardrail enforcement:
 *
 *   TMD_META_REQ_ARENA_BYTES — minimum required tensor arena size
 *   TMD_META_TFLM_ABI        — TFLite schema version of the target model
 *   TMD_META_OPSET_HASH      — hash of builtin operator usage
 *   TMD_META_IO_HASH         — hash of the model’s tensor shapes + dtypes
 *   TMD_META_OPSET_LIST      — the operators the model uses, with versions
 *                              (interpreted with TMD_FEAT_OPSET_LIST only)
 *
 * Each must have exactly the value length below (OPSET_LIST: a multiple of
 * 3) and appear at most once, and the block must end at meta_len; otherwise
 * the core rejects the patch with TMD_STATUS_ERR_HDR. Other tags are
 * skipped. Firmware can require any tag from 1 to 31 (TMD_REQUIRE_META in
 * tinymldelta_config.h).
 *
 * Tags >= TMD_META_VENDOR_BEGIN are vendor/user-defined and ignored by core
 * unless a port specifically interprets them.
 */

enum {
  TMD_META_REQ_ARENA_BYTES = 0x01, /**< u32 — required arena size in bytes. */
  TMD_META_TFLM_ABI = 0x02, /**< u16 — required TFLM ABI/schema. */
  TMD_META_OPSET_HASH = 0x03, /**< u32 — builtin operator set hash. */
  TMD_META_IO_HASH = 0x04, /**< u32 — tensor I/O signature hash. */
  /** One [builtin code u16][version u8] entry per operator the model uses
   *  (TFLite BuiltinOperator and OperatorCode.version); PatchGen writes them
   *  in increasing code order. */
  TMD_META_OPSET_LIST = 0x07,

  /** Vendor or platform-specific TLVs begin here. */
  TMD_META_VENDOR_BEGIN = 0x80,
};

/** Bit for @p tag (1-31) in a tag mask such as TMD_REQUIRE_META. */
#define TMD_META_BIT(tag) ((uint32_t)1u << (tag))

/* Header `v` value. */
#define TMD_VERSION 1

/* Header `flags` bits. */
#define TMD_FLAG_COPYADD 0x0001  /**< body is COPY/ADD records */
#define TMD_FLAG_RECORDS 0x0002 /**< the COPY/ADD format: varint records, CRC trailer */

/** True for a COPY/ADD-format header: version 1 and TMD_FLAG_RECORDS. */
#define TMD_IS_RECORDS(h) ((h)->v == TMD_VERSION && ((h)->flags & TMD_FLAG_RECORDS))

/* A header with TMD_FLAG_COPYADD set and TMD_FLAG_RECORDS clear is the old
 * COPY/ADD layout, which the COPY/ADD format replaced; the core rejects it
 * with TMD_STATUS_ERR_UNSUPPORTED.
 *
 * The COPY/ADD format (v = 1, algo = 1, flags = TMD_FLAG_COPYADD |
 * TMD_FLAG_RECORDS):
 *   header, meta_len bytes of TLVs, chunks_n records, then a u32 trailer: the
 *   zlib CRC-32 of every byte before it. No per-record CRC.
 *   OP_ADD : [u8=0][enc u8][varint enc_len][data...]    decoded at the cursor
 *   OP_COPY: [u8=1][varint src_off][varint len]          copy from active slot
 *   A varint is unsigned LEB128: at most 5 bytes, value within 32 bits,
 *   shortest form. ADD payloads are RAW, RLE or LZ4 (one block whose decoded
 *   size is at most TMD_LZ4_WINDOW). COPY reads within base_len, no record
 *   takes the cursor past target_len, and the cursor ends at target_len. */
#define TMD_OP_ADD  0
#define TMD_OP_COPY 1

/* Payload encodings (positional chunks and ADD records). */
#define TMD_ENC_RAW 0
#define TMD_ENC_RLE 1
#define TMD_ENC_LZ4 2

/* Length of the trailer (whole-patch CRC-32). */
#define TMD_TRAILER_LEN 4u

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TINYMLDELTA_INTERNAL_H_ */
