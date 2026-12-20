/**
 * @file tmd_port_zephyr.c
 * @brief TinyMLDelta port for Zephyr: slots in devicetree partitions, the
 *        active slot in the settings subsystem.
 *
 * The core addresses the slots by offset on one flash device: tmd_layout()
 * gives the offsets of the tmd_slot_a and tmd_slot_b partitions, and the
 * flash functions below call the device's driver at those offsets. A patch
 * staged in tmd_staging is read through flash_area_read(), so the staging
 * partition may be on another device, external flash for example.
 *
 * @author Felix Galindo
 * @license Apache-2.0
 */

#include <errno.h>
#include <stdarg.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>

#include "tinymldelta.h"
#include "tinymldelta_ports.h"
#include "tinymldelta_zephyr.h"

#if !FIXED_PARTITION_EXISTS(tmd_slot_a) || !FIXED_PARTITION_EXISTS(tmd_slot_b)
#error \
    "TinyMLDelta: the devicetree needs fixed partitions labelled tmd_slot_a and tmd_slot_b"
#endif
BUILD_ASSERT(FIXED_PARTITION_SIZE(tmd_slot_a) == FIXED_PARTITION_SIZE(tmd_slot_b),
             "TinyMLDelta: tmd_slot_a and tmd_slot_b must be the same size");

#define TMD_SLOT_KEY "tmd/slot"

static const struct device* g_dev;        /* the slots' flash device */
static const struct flash_area* g_slot[2]; /* tmd_slot_a, tmd_slot_b */
static tmd_layout_t g_layout;
static uint8_t g_active;
static bool g_ready;

/* -------------------- Flash -------------------- */

static bool port_erase(uint32_t addr, uint32_t len) {
  /* flash_flatten() erases on flash with an erase operation and writes the
   * erase value elsewhere, so the slot reads as erased either way. */
  return flash_flatten(g_dev, (off_t)addr, len) == 0;
}

static bool port_write(uint32_t addr, const void* src, uint32_t len) {
  return flash_write(g_dev, (off_t)addr, src, len) == 0;
}

static bool port_read(uint32_t addr, void* dst, uint32_t len) {
  return flash_read(g_dev, (off_t)addr, dst, len) == 0;
}

#if TMD_FEAT_CRC32
static uint32_t port_crc32(const void* buf, size_t len) {
  return crc32_ieee((const uint8_t*)buf, len); /* the zlib CRC-32 the core uses */
}
#endif

/* -------------------- Active slot -------------------- */

/* The stored slot, or why it could not be read. */
typedef struct {
  uint8_t slot;
  int err;
} slot_record_t;

/* Reads the stored slot into the slot_record_t at param. A missing key leaves
 * it as it was. settings_load_subtree_direct() returns 0 whatever this
 * returns, so an unreadable record is reported through err instead. */
static int slot_loaded(const char* key, size_t len, settings_read_cb read_cb,
                       void* cb_arg, void* param) {
  ARG_UNUSED(key);
  slot_record_t* rec = param;
  uint8_t v = 0;
  if (len != sizeof(v)) {
    rec->err = -EINVAL;
    return 0;
  }
  const ssize_t n = read_cb(cb_arg, &v, sizeof(v));
  if (n < 0) {
    rec->err = (int)n;
  } else if (n != (ssize_t)sizeof(v) || v > 1u) {
    rec->err = -EINVAL;
  } else {
    rec->slot = v;
    rec->err = 0;
  }
  return 0;
}

/* The slot the next boot reads: 0 without a record, an error for a record
 * that is not one byte of 0 or 1 or cannot be read. */
static int load_active(uint8_t* out) {
  slot_record_t rec = {0u, 0};
  int rc = settings_load_subtree_direct(TMD_SLOT_KEY, slot_loaded, &rec);
  if (rc == 0) rc = rec.err;
  if (rc == 0) *out = rec.slot;
  return rc;
}

static uint8_t port_get_active_slot(void) { return g_active; }

/* settings_save_one() returns once the new record is stored. NVS writes a
 * record's data first and the entry that indexes it last; ZMS keeps a record
 * this small inside its entry. Both ignore an entry whose CRC fails, so after
 * a power loss the next boot reads the old value or the new one; both slots
 * then hold a complete model (the flip contract in tinymldelta_ports.h). */
static bool port_set_active_slot(uint8_t idx) {
  if (idx > 1u) return false;
  if (settings_save_one(TMD_SLOT_KEY, &idx, sizeof(idx)) == 0) {
    g_active = idx;
    return true;
  }
  /* The save failed, but it may have stored the record first. Read back what
   * the next boot will read, so get_active_slot() reports it; if that read
   * fails too, the old value stays. */
  (void)load_active(&g_active);
  return false;
}

#if TMD_FEAT_LOG
static void port_log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintk(fmt, ap);
  va_end(ap);
}
#endif

static const tmd_ports_t g_ports = {
    .flash_erase = port_erase,
    .flash_write = port_write,
    .flash_read = port_read,
#if TMD_FEAT_CRC32
    .crc32 = port_crc32,
#endif
#if TMD_FEAT_VERIFY_SIG
    .verify_patch = tmd_zephyr_verify_patch,
#endif
#if TMD_FEAT_OPSET_LIST
    .op_supported = tmd_zephyr_op_supported,
#endif
    .get_active_slot = port_get_active_slot,
    .set_active_slot = port_set_active_slot,
#if TMD_FEAT_LOG
    .log = port_log,
#endif
};

const tmd_ports_t* tmd_ports(void) { return g_ready ? &g_ports : NULL; }

const tmd_layout_t* tmd_layout(void) { return g_ready ? &g_layout : NULL; }

/* -------------------- Setup -------------------- */

/* True when the area starts and ends on erase-page boundaries. */
static bool page_aligned(const struct flash_area* fa) {
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
  struct flash_pages_info first;
  struct flash_pages_info last;
  if (flash_get_page_info_by_offs(g_dev, fa->fa_off, &first) != 0 ||
      flash_get_page_info_by_offs(g_dev, fa->fa_off + (off_t)fa->fa_size - 1, &last) !=
          0) {
    return false;
  }
  return first.start_offset == fa->fa_off &&
         last.start_offset + (off_t)last.size == fa->fa_off + (off_t)fa->fa_size;
#else
  ARG_UNUSED(fa);
  return true; /* the driver cannot tell; the devicetree must get it right */
#endif
}

int tmd_zephyr_init(void) {
  g_ready = false;
  if (flash_area_open(FIXED_PARTITION_ID(tmd_slot_a), &g_slot[0]) != 0 ||
      flash_area_open(FIXED_PARTITION_ID(tmd_slot_b), &g_slot[1]) != 0) {
    return -ENODEV;
  }
  g_dev = flash_area_get_device(g_slot[0]);
  if (g_dev == NULL || !device_is_ready(g_dev) ||
      flash_area_get_device(g_slot[1]) != g_dev) {
    return -ENODEV;
  }
  const size_t block = flash_get_write_block_size(g_dev);
  for (int i = 0; i < 2; ++i) {
    const struct flash_area* fa = g_slot[i];
    if (block == 0u || TMD_SCRATCH_SZ % block != 0u || fa->fa_off % (off_t)block != 0 ||
        fa->fa_size % block != 0u || !page_aligned(fa)) {
      return -EINVAL;
    }
  }
  g_layout.slotA.addr = (uint32_t)g_slot[0]->fa_off;
  g_layout.slotA.size = (uint32_t)g_slot[0]->fa_size;
  g_layout.slotB.addr = (uint32_t)g_slot[1]->fa_off;
  g_layout.slotB.size = (uint32_t)g_slot[1]->fa_size;
  g_layout.write_block = (uint32_t)block;

  uint8_t active = 0;
  int rc = load_active(&active);
  if (rc != 0) return rc;
  g_active = active;
  g_ready = true;
  return 0;
}

const struct flash_area* tmd_zephyr_slot_area(uint8_t slot) {
  return (g_ready && slot <= 1u) ? g_slot[slot] : NULL;
}

/* -------------------- Staged patches -------------------- */

#if FIXED_PARTITION_EXISTS(tmd_staging)
typedef struct {
  const struct flash_area* fa;
} staged_t;

static uint32_t staged_read(void* ctx, uint32_t off, uint8_t* dst, uint32_t len) {
  const staged_t* s = ctx;
  return flash_area_read(s->fa, (off_t)off, dst, len) == 0 ? len : 0u;
}
#endif

tmd_status_t tmd_zephyr_apply_staged(uint32_t patch_len) {
#if FIXED_PARTITION_EXISTS(tmd_staging)
  staged_t s;
  if (flash_area_open(FIXED_PARTITION_ID(tmd_staging), &s.fa) != 0) {
    return TMD_STATUS_ERR_PARAM;
  }
  tmd_status_t st = TMD_STATUS_ERR_PARAM;
  if (patch_len <= s.fa->fa_size) {
    const tmd_patch_src_t src = {staged_read, &s, patch_len};
    st = tmd_apply(&src);
  }
  flash_area_close(s.fa);
  return st;
#else
  ARG_UNUSED(patch_len);
  return TMD_STATUS_ERR_PARAM;
#endif
}
