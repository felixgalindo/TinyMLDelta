#ifndef TINYMLDELTA_PORTS_H_
#define TINYMLDELTA_PORTS_H_

/**
 * @file tinymldelta_ports.h
 * @brief TinyMLDelta — Platform abstraction layer.
 *
 * This header defines the interface that *all platforms must implement*
 * in order to support TinyMLDelta patch application on MCUs or simulated
 * environments (POSIX, Zephyr, Arduino, XBee, etc.).
 *
 * The port provides:
 *   - Flash read/erase/write primitives
 *   - Integrity functions (CRC32, SHA-256, CMAC) depending on config
 *   - A/B slot selection (active/inactive)
 *   - Optional logging
 *
 * This design keeps the TinyMLDelta core 100% platform-agnostic.
 *
 * Author: Felix Galindo
 * License: Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "tinymldelta_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * Slot definition
 * --------------------------------------------------------------------------
 * Models live in fixed flash regions known as "slots."
 * TinyMLDelta always maintains:
 *    slotA = one full model
 *    slotB = another full model
 *
 * During patching:
 *    active   = currently used model
 *    inactive = where the update builds the new model
 *
 * addr: byte offset into flash
 * size: length of slot in bytes (must match between A/B)
 */
typedef struct {
  uint32_t addr;   /**< Flash address (offset) of slot start */
  uint32_t size;   /**< Size of slot in bytes */
} tmd_slot_t;

/* --------------------------------------------------------------------------
 * Flash layout definition
 * --------------------------------------------------------------------------
 * Platforms define:
 *   - slotA: location + size
 *   - slotB: location + size
 *   - meta_addr/meta_size: a reserved region; the core does not use it
 *   - write_block: the flash's write-block size
 *
 * The core uses these values to find, erase and write the slots.
 */
typedef struct {
  tmd_slot_t slotA;     /**< Primary model slot */
  tmd_slot_t slotB;     /**< Secondary model slot */
  uint32_t meta_addr; /**< Reserved; not used by the core */
  uint32_t meta_size; /**< Reserved; not used by the core */
  uint32_t write_block; /**< Smallest unit the flash programs, in bytes: 1 for
                             byte-writable storage, 4 on nRF52, 8 on STM32L4.
                             0 means 1. It must divide TMD_SCRATCH_SZ and both
                             slots' address and size; COPY/ADD builds then
                             write only whole, aligned blocks. */
} tmd_layout_t;

/* --------------------------------------------------------------------------
 * Journal structure (reserved)
 * --------------------------------------------------------------------------
 * Used only by the journal_* hooks below, which the core does not call. They
 * are kept for resuming an apply from staged storage (roadmap 4.2).
 */
typedef struct {
  uint32_t magic;          /**< Identifies a valid journal */
  uint32_t patch_id;       /**< Optional patch identifier */
  uint32_t next_chunk_idx; /**< Next unapplied chunk index */
  uint8_t target_slot;    /**< Destination slot (0=A, 1=B) */
} tmd_journal_t;

/* --------------------------------------------------------------------------
 * Platform port interface
 * --------------------------------------------------------------------------
 * Each MCU/platform must implement this function table.
 *
 * The TinyMLDelta core ONLY communicates through these pointers.
 *
 * What the core asks of the flash functions:
 *   - erase: the core erases a whole slot (slot address and size), so slots
 *     must be sector-aligned.
 *   - write, COPY/ADD patches: after erasing the inactive slot the core writes
 *     it from the start in increasing address order, in whole, aligned write
 *     blocks (tmd_layout_t.write_block), each block once. This is safe on NOR
 *     flash; the port needs no page cache.
 *   - write, positional chunk patches: the core copies the active slot and then
 *     writes chunks over bytes it already wrote, at any offset and length. That
 *     needs storage that can rewrite bytes in place (RAM, a file, or a port
 *     with a page cache). On NOR flash the result fails the target digest check
 *     and is not activated.
 *   - read: plain reads at any offset and length.
 */
typedef struct {
  /* -------------------- Flash primitives -------------------- */
  bool (*flash_erase)(uint32_t addr, uint32_t len);
      /**< Erase len bytes starting at addr. Fills region with 0xFF. */

  bool (*flash_write)(uint32_t addr, const void* src, uint32_t len);
      /**< Write len bytes at addr; see the write rules above. */

  bool (*flash_read)(uint32_t addr, void* dst, uint32_t len);
      /**< Read len bytes from addr into dst. */

  /* -------------------- Integrity algorithms -------------------- */
#if TMD_FEAT_CRC32
  uint32_t (*crc32)(const void* buf, size_t len);
      /**< Optional: CRC32 checksum used for chunk-level integrity. */
#endif

#if TMD_FEAT_SHA256
  void (*sha256_init)(void* ctx);
  void (*sha256_update)(void* ctx, const void* p, size_t n);
  void (*sha256_final)(void* ctx, uint8_t out[32]);
      /**< Optional: SHA-256 support for signed patches. */
#endif

#if TMD_FEAT_AES_CMAC
  bool (*cmac_verify)(const uint8_t key16[16], const uint8_t* msg, size_t n,
                      const uint8_t tag16[16]);
      /**< Optional: AES-CMAC for secure model update signing. */
#endif

#if TMD_FEAT_VERIFY_SIG
  bool (*verify_patch)(const uint8_t* patch, size_t patch_len);
      /**< Verify patch AUTHENTICITY before apply. Returns true if the patch is
           from a trusted publisher. The core is crypto-agnostic: the platform
           implements the scheme — SHA-256 + Ed25519/ECDSA, a secure element, or
           a SUIT (RFC 9019) manifest + COSE_Sign1 (RFC 9052) verifier — and
           locates the signature/key itself (forward-compatible with the IETF
           SUIT/COSE standards track). Required when TMD_FEAT_VERIFY_SIG=1. */
#endif

#if TMD_FEAT_OPSET_LIST
  bool (*op_supported)(uint16_t builtin_code, uint8_t version);
      /**< True when the firmware runs TFLite builtin operator builtin_code
           (tflite::BuiltinOperator) at this version. The core asks once per
           entry of a patch's OPSET_LIST tag, before writing anything, and
           refuses the patch (TMD_STATUS_ERR_GUARDRAIL) at the first false.
           With TFLM, FindOp() on the application's op resolver answers the
           code; TFLM kernels do not check versions, so compare the version
           with the newest the firmware's TFLM release runs, or ignore it.
           Custom operators all share code 32 (CUSTOM). Required when the
           patch carries the tag: without it such patches are refused. */
#endif

  /* -------------------- Slot switching -------------------- */
  uint8_t (*get_active_slot)(void);
      /**< Return current active model slot: 0 = A, 1 = B. */

  bool (*set_active_slot)(uint8_t idx);
      /**< Make slot idx the active one. The core calls it once per apply, after
           the inactive slot is built and has passed the target digest check
           (which TMD_NO_CHECK builds and patches with no digest, algo 0,
           skip), so at that moment both slots hold a complete model. The
           core reads the slot back through flash_read() for that check, so a
           port that caches writes must make reads see flash. The core never
           writes the active slot.
           The flip contract:
             - A true return means the new value is stored durably.
             - If power fails during the call, get_active_slot() must still
               work at the next boot and return 0 or 1, without faulting.
               Either answer is safe, because both slots are complete.
             - On flash with ECC, a half-programmed word can raise an ECC
               error when it is read; get_active_slot() must avoid or catch
               that rather than fault.
           On a false return the core reports TMD_STATUS_ERR_FLASH; the
           application should then ask get_active_slot() which slot is active
           rather than assume the old one.
           Examples: rename a fully written temporary file over the marker
           (POSIX); write a sequence-numbered record to one of two marker
           sectors and pick the valid one with the higher number at boot; or
           let the bootloader's own swap or confirm mechanism do it. */

  /* -------------------- Journal (reserved) -------------------- */
#if TMD_FEAT_JOURNAL
  bool (*journal_read)(tmd_journal_t* out);
  bool (*journal_write)(const tmd_journal_t* in);
  bool (*journal_clear)(void);
      /**< Not called by the core; reserved for resuming a staged apply
           (roadmap 4.2). TMD_FEAT_JOURNAL defaults to 0. */
#endif

  /* -------------------- Optional logging -------------------- */
#if TMD_FEAT_LOG
  void (*log)(const char* fmt, ...);
      /**< Optional printf-like logger (stderr on POSIX). */
#endif

} tmd_ports_t;

/* --------------------------------------------------------------------------
 * Returns the platform’s port table.
 *
 * Must be implemented by the platform (POSIX, MCU, Zephyr, Arduino, etc.).
 * The TinyMLDelta core calls tmd_ports()->flash_*(), tmd_ports()->crc32(), etc.
 * -------------------------------------------------------------------------- */
const tmd_ports_t* tmd_ports(void);

/* --------------------------------------------------------------------------
 * Returns the flash layout: slot addresses and sizes, and the write-block size.
 *
 * Defined per platform so the core knows where the slots live and how the
 * flash is written.
 * -------------------------------------------------------------------------- */
const tmd_layout_t* tmd_layout(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TINYMLDELTA_PORTS_H_ */
