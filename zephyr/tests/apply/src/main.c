/*
 * The TinyMLDelta Zephyr port: patches applied from the tmd_staging partition
 * and from memory, on flash with NOR semantics (native_sim's flash simulator
 * with explicit erase, no double writes and 8-byte write blocks).
 *
 * Each test starts from the same device: the fixture's base model in
 * tmd_slot_a, tmd_slot_b and tmd_staging erased, slot 0 active.
 *
 * License: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>
#include <zephyr/ztest.h>

#include "tinymldelta.h"
#include "tinymldelta_ports.h"
#include "tinymldelta_zephyr.h"
#include "tmd_conformance.h"
#include "tmd_fixture.h"

#define PATCH_MAX      1024
#define MODEL_LEN      sizeof(tmd_fixture_base)
#define TARGET_CHK_OFF 44 /* v, algo, chunks_n, base_len, target_len, base_chk */

static uint8_t g_buf[MODEL_LEN];   /* reads back an area */
static uint8_t g_model[MODEL_LEN]; /* a model built by a test */

static const struct flash_area* open_area(uint8_t id) {
  const struct flash_area* fa = NULL;
  zassert_ok(flash_area_open(id, &fa));
  return fa;
}

static void erase_area(uint8_t id) {
  const struct flash_area* fa = open_area(id);
  zassert_ok(flash_area_flatten(fa, 0, fa->fa_size));
  flash_area_close(fa);
}

/* Erase the area, then write data padded with the erase value to a whole
 * number of write blocks. */
static void flash_area_put(uint8_t id, const uint8_t* data, size_t len) {
  static uint8_t padded[PATCH_MAX > MODEL_LEN ? PATCH_MAX : MODEL_LEN];
  erase_area(id);
  const struct flash_area* fa = open_area(id);
  const size_t block = flash_area_align(fa);
  const size_t whole = (len + block - 1) / block * block;
  zassert_true(whole <= sizeof(padded));
  memset(padded, 0xFF, whole);
  memcpy(padded, data, len);
  zassert_ok(flash_area_write(fa, 0, padded, whole));
  flash_area_close(fa);
}

static bool area_holds(uint8_t id, const uint8_t* data, size_t len) {
  const struct flash_area* fa = open_area(id);
  zassert_ok(flash_area_read(fa, 0, g_buf, len));
  flash_area_close(fa);
  return memcmp(g_buf, data, len) == 0;
}

static bool area_erased(uint8_t id) {
  const struct flash_area* fa = open_area(id);
  zassert_ok(flash_area_read(fa, 0, g_buf, sizeof(g_buf)));
  flash_area_close(fa);
  for (size_t i = 0; i < sizeof(g_buf); ++i) {
    if (g_buf[i] != 0xFF) return false;
  }
  return true;
}

static uint8_t active_slot(void) {
  /* Read back through a fresh init, as the next boot would. */
  zassert_ok(tmd_zephyr_init());
  return tmd_ports()->get_active_slot();
}

static void reset_device(void* fixture) {
  ARG_UNUSED(fixture);
  uint8_t zero = 0;
  zassert_ok(settings_save_one("tmd/slot", &zero, sizeof(zero)));
  flash_area_put(FIXED_PARTITION_ID(tmd_slot_a), tmd_fixture_base, MODEL_LEN);
  erase_area(FIXED_PARTITION_ID(tmd_slot_b));
  erase_area(FIXED_PARTITION_ID(tmd_staging));
  zassert_ok(tmd_zephyr_init());
}

static void* setup_suite(void) {
  zassert_ok(settings_subsys_init());
  return NULL;
}

static void stage(const uint8_t* patch, size_t len) {
  flash_area_put(FIXED_PARTITION_ID(tmd_staging), patch, len);
}

ZTEST(tinymldelta_apply, test_staged_patch_builds_the_target) {
  stage(tmd_fixture_patch, sizeof(tmd_fixture_patch));
  zassert_equal(tmd_zephyr_apply_staged(sizeof(tmd_fixture_patch)), TMD_STATUS_OK);
  zassert_equal(active_slot(), 1);
  zassert_true(area_holds(FIXED_PARTITION_ID(tmd_slot_b), tmd_fixture_target, MODEL_LEN));
  zassert_true(area_holds(FIXED_PARTITION_ID(tmd_slot_a), tmd_fixture_base, MODEL_LEN),
               "the active slot is never written");
}

ZTEST(tinymldelta_apply, test_patch_back_restores_the_base) {
  stage(tmd_fixture_patch, sizeof(tmd_fixture_patch));
  zassert_equal(tmd_zephyr_apply_staged(sizeof(tmd_fixture_patch)), TMD_STATUS_OK);
  /* Slot A still holds the base, so the second apply must erase it first. */
  stage(tmd_fixture_patch_back, sizeof(tmd_fixture_patch_back));
  zassert_equal(tmd_zephyr_apply_staged(sizeof(tmd_fixture_patch_back)), TMD_STATUS_OK);
  zassert_equal(active_slot(), 0);
  zassert_true(area_holds(FIXED_PARTITION_ID(tmd_slot_a), tmd_fixture_base, MODEL_LEN));
}

ZTEST(tinymldelta_apply, test_wrong_base_is_refused_before_any_write) {
  memcpy(g_model, tmd_fixture_base, MODEL_LEN);
  g_model[100] ^= 0x01;
  flash_area_put(FIXED_PARTITION_ID(tmd_slot_a), g_model, MODEL_LEN);
  stage(tmd_fixture_patch, sizeof(tmd_fixture_patch));
  zassert_equal(tmd_zephyr_apply_staged(sizeof(tmd_fixture_patch)),
                TMD_STATUS_ERR_INTEGRITY);
  zassert_equal(active_slot(), 0);
  zassert_true(area_erased(FIXED_PARTITION_ID(tmd_slot_b)));
}

ZTEST(tinymldelta_apply, test_corrupt_patch_is_refused_before_any_write) {
  uint8_t bad[sizeof(tmd_fixture_patch)];
  memcpy(bad, tmd_fixture_patch, sizeof(bad));
  bad[sizeof(bad) / 2] ^= 0x10; /* in the records: the whole-patch CRC fails */
  stage(bad, sizeof(bad));
  zassert_equal(tmd_zephyr_apply_staged(sizeof(bad)), TMD_STATUS_ERR_INTEGRITY);
  zassert_equal(active_slot(), 0);
  zassert_true(area_erased(FIXED_PARTITION_ID(tmd_slot_b)));
}

ZTEST(tinymldelta_apply, test_wrong_target_digest_is_not_activated) {
  /* A well-formed patch whose records do not build its stated target: the
   * whole-patch CRC is recomputed, so only the target digest check fails. */
  uint8_t bad[sizeof(tmd_fixture_patch)];
  memcpy(bad, tmd_fixture_patch, sizeof(bad));
  bad[TARGET_CHK_OFF] ^= 0x01;
  const uint32_t crc = crc32_ieee(bad, sizeof(bad) - 4);
  sys_put_le32(crc, &bad[sizeof(bad) - 4]);
  stage(bad, sizeof(bad));
  zassert_equal(tmd_zephyr_apply_staged(sizeof(bad)), TMD_STATUS_ERR_INTEGRITY);
  zassert_equal(active_slot(), 0);
}

ZTEST(tinymldelta_apply, test_patch_in_memory) {
  zassert_equal(tmd_apply_patch_from_memory(tmd_fixture_patch, sizeof(tmd_fixture_patch)),
                TMD_STATUS_OK);
  zassert_equal(active_slot(), 1);
  zassert_true(area_holds(FIXED_PARTITION_ID(tmd_slot_b), tmd_fixture_target, MODEL_LEN));
}

ZTEST(tinymldelta_apply, test_staged_length_past_the_partition) {
  const struct flash_area* fa = open_area(FIXED_PARTITION_ID(tmd_staging));
  const uint32_t too_long = (uint32_t)fa->fa_size + 1u;
  flash_area_close(fa);
  zassert_equal(tmd_zephyr_apply_staged(too_long), TMD_STATUS_ERR_PARAM);
  zassert_equal(active_slot(), 0);
}

ZTEST(tinymldelta_apply, test_layout_comes_from_the_devicetree) {
  const tmd_layout_t* L = tmd_layout();
  zassert_not_null(L);
  zassert_equal(L->slotA.addr, FIXED_PARTITION_OFFSET(tmd_slot_a));
  zassert_equal(L->slotB.addr, FIXED_PARTITION_OFFSET(tmd_slot_b));
  zassert_equal(L->slotA.size, FIXED_PARTITION_SIZE(tmd_slot_a));
  zassert_equal(L->write_block, flash_area_align(tmd_zephyr_slot_area(0)));
  /* 8 on native_sim (zephyr/dts/tmd_native_sim.dtsi), 4 on the nRF52840: the
   * tests above write whole blocks, padded, as the core must. */
  zassert_true(L->write_block > 1u,
               "the flash writes single bytes: alignment is untested");
}

#if TMD_FEAT_OPSET_LIST
/* The application's answer, as the port asks it: CONV_2D (3) up to version
 * g_conv_max, FULLY_CONNECTED (9) up to version 12. The fixture's patch lists
 * CONV_2D at version 5 and FULLY_CONNECTED at 12. */
static uint8_t g_conv_max;
bool tmd_zephyr_op_supported(uint16_t builtin_code, uint8_t version) {
  return (builtin_code == 3u && version <= g_conv_max) ||
         (builtin_code == 9u && version <= 12u);
}

ZTEST(tinymldelta_apply, test_operator_list_is_checked) {
  stage(tmd_fixture_patch_ops, sizeof(tmd_fixture_patch_ops));
  g_conv_max = 4;
  zassert_equal(tmd_zephyr_apply_staged(sizeof(tmd_fixture_patch_ops)),
                TMD_STATUS_ERR_GUARDRAIL);
  zassert_equal(active_slot(), 0);
  zassert_true(area_erased(FIXED_PARTITION_ID(tmd_slot_b)), "refused before any write");
  g_conv_max = 5;
  zassert_equal(tmd_zephyr_apply_staged(sizeof(tmd_fixture_patch_ops)), TMD_STATUS_OK);
  zassert_equal(active_slot(), 1);
  zassert_true(area_holds(FIXED_PARTITION_ID(tmd_slot_b), tmd_fixture_target, MODEL_LEN));
}
#endif

static void report(const char* line) { printk("  %s\n", line); }

/* A stored slot that is not one byte of 0 or 1 is an error, not slot 0:
 * settings_load_subtree_direct() returns 0 whatever its callback finds, so
 * the port must carry the error out itself. */
ZTEST(tinymldelta_apply, test_stored_slot_that_cannot_be_read_fails_init) {
  const uint8_t two = 2;
  zassert_ok(settings_save_one("tmd/slot", &two, sizeof(two)));
  zassert_equal(tmd_zephyr_init(), -EINVAL, "slot 2 was read as a slot");
  zassert_is_null(tmd_ports(), "the port is ready after a failed init");
  const uint8_t pair[2] = {1, 1};
  zassert_ok(settings_save_one("tmd/slot", pair, sizeof(pair)));
  zassert_equal(tmd_zephyr_init(), -EINVAL, "a 2-byte record was read as a slot");
}

/* The flip is stored, not just remembered: each stage after the first reads
 * the slot through a fresh tmd_zephyr_init(), as the next boot would. */
ZTEST(tinymldelta_apply, test_flip_survives_a_reset) {
  zassert_equal(tmd_conformance_persist(1, report), 0);
  zassert_ok(tmd_zephyr_init());
  zassert_equal(tmd_conformance_persist(2, report), 0);
  zassert_ok(tmd_zephyr_init());
  zassert_equal(tmd_conformance_persist(3, report), 0);
}

/* The checks every port must pass, through this one: the flash, the CRC, the
 * flip and an apply. It erases and overwrites both slots, which the next
 * test's reset puts back. */
ZTEST(tinymldelta_apply, test_port_passes_the_conformance_program) {
  zassert_equal(tmd_conformance_run(report), 0,
                "a check failed: see the FAIL line above");
}

ZTEST_SUITE(tinymldelta_apply, NULL, setup_suite, reset_device, NULL, NULL);
