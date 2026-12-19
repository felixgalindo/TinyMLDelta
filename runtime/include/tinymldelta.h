#ifndef TINYMLDELTA_H_
#define TINYMLDELTA_H_
/**
 * @file tinymldelta.h
 * @brief TinyMLDelta — Public C API for applying patches.
 * @author Felix Galindo
 * @license Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  TMD_STATUS_OK = 0,
  TMD_STATUS_ERR_PARAM,
  TMD_STATUS_ERR_HDR,
  TMD_STATUS_ERR_INTEGRITY,
  TMD_STATUS_ERR_GUARDRAIL,
  TMD_STATUS_ERR_FLASH, /**< a flash call, or a read of the patch source, failed */
  TMD_STATUS_ERR_UNSUPPORTED,
  TMD_STATUS_ERR_SIGNATURE, /**< authenticity check failed / no verifier */
  TMD_STATUS_ERR_INTERNAL
} tmd_status_t;

/**
 * @brief Where tmd_apply() reads a patch from: a flash staging partition, a
 *        file, or memory.
 *
 * The core asks for bytes within the patch only (@p off + @p len at most
 * @c len, @p len at least 1). It reads the patch about twice: once from the
 * start for the whole-patch CRC, then from the metadata on as it builds. The
 * patch must not change while it is applied.
 */
typedef struct {
  /**
   * Copy up to @p len bytes of the patch, from byte @p off on, to @p dst.
   * Return how many were copied, from 1 to @p len; the core asks again for
   * the rest. Return 0 if the read failed: the apply stops with
   * ::TMD_STATUS_ERR_FLASH.
   */
  uint32_t (*read)(void* ctx, uint32_t off, uint8_t* dst, uint32_t len);
  void* ctx; /**< passed to read() unchanged */
  uint32_t len; /**< patch length in bytes */
} tmd_patch_src_t;

/**
 * @brief Apply a patch, read through @p src, to the inactive slot, and make
 *        that slot active.
 *
 * Before writing anything the core checks the version, the whole-patch
 * CRC-32, the metadata and guardrails, the slot sizes and the base digest.
 * Then it erases the inactive slot, builds the target in it record by record,
 * compares the slot with the target digest, and flips the active slot
 * (docs/wire-format.md, "Apply order"). The active slot is never written:
 * after a failure or a power loss, apply the patch again.
 *
 * The patch goes through a buffer of TMD_READ_SZ bytes, so it need not fit in
 * RAM. tmd_apply() applies the COPY/ADD format. A positional patch returns
 * ::TMD_STATUS_ERR_UNSUPPORTED, and with TMD_FEAT_VERIFY_SIG every patch
 * returns ::TMD_STATUS_ERR_SIGNATURE, because the port's verify_patch() takes
 * the patch in memory; apply those with tmd_apply_patch_from_memory().
 *
 * The flash layout and functions come from the application, through
 * tmd_ports() and tmd_layout() (tinymldelta_ports.h).
 *
 * @param src The patch.
 * @return ::TMD_STATUS_OK on success, error code otherwise.
 */
tmd_status_t tmd_apply(const tmd_patch_src_t* src);

/**
 * @brief Apply a patch held in memory: tmd_apply() with a source that reads
 *        from @p patch.
 *
 * It also applies what tmd_apply() refuses: positional patches (with
 * TMD_FEAT_LEGACY_CHUNKS) and, with TMD_FEAT_VERIFY_SIG, signed patches,
 * which it hands to the port's verify_patch().
 *
 * @param patch     Pointer to patch bytes.
 * @param patch_len Length of patch buffer in bytes, at most 2^32 - 1.
 * @return ::TMD_STATUS_OK on success, error code otherwise.
 */
tmd_status_t tmd_apply_patch_from_memory(const uint8_t* patch, size_t patch_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TINYMLDELTA_H_ */
