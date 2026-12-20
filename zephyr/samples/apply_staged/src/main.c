/*
 * apply_staged: apply a TinyMLDelta patch from the tmd_staging partition.
 *
 * A real device receives the patch from a transport (BLE, LoRaWAN, a serial
 * link) that writes it into tmd_staging and records its length. Here, on a
 * device whose active slot is blank, the sample writes the fixture's base
 * model into the active slot and its patch into tmd_staging itself, standing
 * in for the factory image and the transport. Then it applies the staged
 * patch and checks the model in the new active slot.
 *
 * License: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include "tinymldelta.h"
#include "tinymldelta_ports.h"
#include "tinymldelta_zephyr.h"
#include "tmd_fixture.h"

#define MODEL_LEN sizeof(tmd_fixture_base)

static uint8_t g_buf[256];

/* CRC-32 of the first len bytes of fa; false if a read fails. */
static bool area_crc32(const struct flash_area* fa, size_t len, uint32_t* crc) {
  uint32_t c = 0;
  for (size_t off = 0; off < len; off += sizeof(g_buf)) {
    size_t n = MIN(sizeof(g_buf), len - off);
    if (flash_area_read(fa, (off_t)off, g_buf, n) != 0) return false;
    c = crc32_ieee_update(c, g_buf, n);
  }
  *crc = c;
  return true;
}

static bool area_blank(const struct flash_area* fa) {
  if (flash_area_read(fa, 0, g_buf, sizeof(g_buf)) != 0) return false;
  for (size_t i = 0; i < sizeof(g_buf); ++i) {
    if (g_buf[i] != 0xFF) return false;
  }
  return true;
}

/* Erase the area and write data, padded to a whole number of write blocks. */
static int area_put(const struct flash_area* fa, const uint8_t* data, size_t len) {
  const size_t block = flash_area_align(fa);
  int rc = flash_area_flatten(fa, 0, fa->fa_size);
  size_t whole = len / block * block;
  if (rc == 0 && whole > 0) rc = flash_area_write(fa, 0, data, whole);
  if (rc == 0 && whole < len) {
    uint8_t tail[16];
    if (block > sizeof(tail)) return -EINVAL;
    memset(tail, 0xFF, block);
    memcpy(tail, data + whole, len - whole);
    rc = flash_area_write(fa, (off_t)whole, tail, block);
  }
  return rc;
}

/* Stand in for the factory image and the transport: see the file comment. */
static int stage_fixture(uint8_t active) {
  const struct flash_area* staging = NULL;
  int rc = flash_area_open(FIXED_PARTITION_ID(tmd_staging), &staging);
  if (rc == 0) rc = area_put(tmd_zephyr_slot_area(active), tmd_fixture_base, MODEL_LEN);
  if (rc == 0) rc = area_put(staging, tmd_fixture_patch, sizeof(tmd_fixture_patch));
  if (staging != NULL) flash_area_close(staging);
  return rc;
}

int main(void) {
  int rc = settings_subsys_init();
  if (rc == 0) rc = tmd_zephyr_init();
  if (rc != 0) {
    printk("apply_staged: setup failed (%d)\n", rc);
    return 0;
  }
  const uint8_t before = tmd_ports()->get_active_slot();
  if (area_blank(tmd_zephyr_slot_area(before))) {
    rc = stage_fixture(before);
    if (rc != 0) {
      printk("apply_staged: writing the fixture failed (%d)\n", rc);
      return 0;
    }
    printk(
        "apply_staged: wrote the base model to slot %u and a %u B patch to tmd_staging\n",
        before, (unsigned)sizeof(tmd_fixture_patch));
  }

  const tmd_status_t st = tmd_zephyr_apply_staged(sizeof(tmd_fixture_patch));
  const uint8_t after = tmd_ports()->get_active_slot();
  printk("apply_staged: status %d, active slot %u -> %u\n", (int)st, before, after);
  if (st == TMD_STATUS_ERR_INTEGRITY) {
    printk("apply_staged: the staged patch is not for the model in slot %u\n", before);
    return 0;
  }
  if (st != TMD_STATUS_OK) return 0;

  uint32_t crc = 0;
  if (area_crc32(tmd_zephyr_slot_area(after), MODEL_LEN, &crc) &&
      crc == crc32_ieee(tmd_fixture_target, MODEL_LEN)) {
    printk("apply_staged: OK, slot %u holds the target model (CRC-32 0x%08x)\n", after,
           crc);
  } else {
    printk("apply_staged: slot %u does not hold the target model\n", after);
  }
  return 0;
}
