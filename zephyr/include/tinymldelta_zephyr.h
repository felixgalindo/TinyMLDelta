#ifndef TINYMLDELTA_ZEPHYR_H_
#define TINYMLDELTA_ZEPHYR_H_
/**
 * @file tinymldelta_zephyr.h
 * @brief TinyMLDelta on Zephyr: the port's setup, and applying a staged patch.
 *
 * The port (CONFIG_TINYMLDELTA_PORT) uses three devicetree fixed partitions
 * on one flash device:
 *   - tmd_slot_a, tmd_slot_b: the two model slots, of equal size, aligned to
 *     the flash's erase pages;
 *   - tmd_staging (optional): where a transport writes a patch before
 *     tmd_zephyr_apply_staged() applies it.
 * The active slot is stored with the settings subsystem under "tmd/slot";
 * settings_subsys_init() must have succeeded before tmd_zephyr_init().
 *
 * @author Felix Galindo
 * @license Apache-2.0
 */

#include <stdint.h>
#include <zephyr/storage/flash_map.h>

#include "tinymldelta.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Check the partitions and read the stored active slot.
 *
 * Call once, after settings_subsys_init() and before any apply. Fails when
 * the slot partitions cannot be opened, differ in size, sit on different
 * devices, or have a write-block size that does not divide
 * TMD_SCRATCH_SZ, or when the stored slot cannot be read or is not one byte
 * of 0 or 1 (-EINVAL). Without a stored slot, slot 0 is active.
 *
 * @return 0, or a negative errno.
 */
int tmd_zephyr_init(void);

/**
 * @brief Apply the first @p patch_len bytes of the tmd_staging partition.
 *
 * tmd_apply() with a source that reads the partition, so the patch is never
 * held in RAM. The transport that staged the patch knows its length.
 *
 * With CONFIG_TINYMLDELTA_VERIFY_SIG every staged patch is refused
 * (::TMD_STATUS_ERR_SIGNATURE): the signature check takes the patch in
 * memory, and tmd_apply() does not hold it there (roadmap 4.7).
 *
 * @return ::TMD_STATUS_ERR_PARAM without a tmd_staging partition or when
 *         @p patch_len exceeds it; otherwise what tmd_apply() returns.
 */
tmd_status_t tmd_zephyr_apply_staged(uint32_t patch_len);

/**
 * @brief The flash area of slot @p slot (0 = tmd_slot_a, 1 = tmd_slot_b), to
 *        read the model from; NULL before tmd_zephyr_init() or for another
 *        index.
 */
const struct flash_area* tmd_zephyr_slot_area(uint8_t slot);

#if TMD_FEAT_VERIFY_SIG
/**
 * @brief Patch authenticity check, defined by the application when
 *        CONFIG_TINYMLDELTA_VERIFY_SIG is set (tmd_ports_t.verify_patch).
 */
bool tmd_zephyr_verify_patch(const uint8_t* patch, size_t patch_len);
#endif

#if TMD_FEAT_OPSET_LIST
/**
 * @brief Whether the firmware runs TFLite builtin operator @p builtin_code at
 *        @p version, defined by the application when
 *        CONFIG_TINYMLDELTA_OPSET_LIST is set (tmd_ports_t.op_supported).
 */
bool tmd_zephyr_op_supported(uint16_t builtin_code, uint8_t version);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TINYMLDELTA_ZEPHYR_H_ */
