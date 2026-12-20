/**
 * @file tmd_conformance.c
 * @brief Port-conformance check (see tmd_conformance.h).
 *
 * Checks, in order (each reports PASS or FAIL with a reason):
 *   interface   tmd_ports() and tmd_layout() exist and the functions the core
 *               always calls are set
 *   layout      both slots the same, non-zero size, not overlapping, at least
 *               3 x TMD_SCRATCH_SZ; the write block divides TMD_SCRATCH_SZ and
 *               both slots' address and size
 *   active      get_active_slot() returns 0 or 1
 *   crc32       the port's CRC-32, if it has one, gives the standard check
 *               value; the hook is optional, and without it the check is
 *               reported as skipped and not counted
 *   erase       after writing its first and last block and erasing it, every
 *               byte of the inactive slot reads 0xFF
 *   program     whole, aligned write blocks in increasing address order, each
 *               once, read back exactly, including the slot's last block;
 *               reads at unaligned offsets and lengths
 *   flip        set_active_slot() to each slot is reported by get_active_slot()
 *   apply       a patch this file builds (COPY, RAW ADD, COPY) applies through
 *               the core, the new slot holds the target, the source slot is
 *               unchanged, and the same patch is then refused
 *
 * These run in one boot, so they cannot show that the flip survives a reset;
 * tmd_conformance_persist() checks that over three boots.
 *
 * Uses no heap and only string.h from the C library; two static buffers of
 * TMD_SCRATCH_SZ bytes and one for the patch.
 *
 * License: Apache-2.0
 */
#include "tmd_conformance.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "tinymldelta.h"
#include "tinymldelta_config.h"
#include "tinymldelta_internal.h"
#include "tinymldelta_ports.h"

#if !TMD_FEAT_CRC32 || !TMD_FEAT_COPYADD
#error "the conformance check needs a core with TMD_FEAT_CRC32 and TMD_FEAT_COPYADD"
#endif

#define CONF_BUF        ((uint32_t)TMD_SCRATCH_SZ) /* the write block divides it */
#define CONF_BASE_LEN   (2u * CONF_BUF)
#define CONF_ADD_LEN    (CONF_BUF / 2u + 13u) /* odd, so the last block is padded */
#define CONF_TARGET_LEN (CONF_BUF / 2u + CONF_ADD_LEN + CONF_BUF)
#define CONF_PATCH_MAX  (sizeof(tmd_hdr_t) + 32u + CONF_ADD_LEN + TMD_TRAILER_LEN)

static uint8_t g_buf[CONF_BUF];
static uint8_t g_cmp[CONF_BUF];
static uint8_t g_patch[CONF_PATCH_MAX];
static char g_line[96];
static tmd_conformance_report_fn g_report;
static const char* g_why;
static int g_checks;
static int g_failed;

/* ------------------------------------------------------------------------ */
/* Report                                                                    */
/* ------------------------------------------------------------------------ */

static void line_add(size_t* n, const char* s) {
  while (*s != '\0' && *n + 1u < sizeof(g_line)) g_line[(*n)++] = *s++;
  g_line[*n] = '\0';
}

static void line_add_uint(size_t* n, uint32_t v) {
  char digits[11];
  size_t k = 0;
  do {
    digits[k++] = (char)('0' + (char)(v % 10u));
    v /= 10u;
  } while (v != 0u);
  while (k > 0u && *n + 1u < sizeof(g_line)) g_line[(*n)++] = digits[--k];
  g_line[*n] = '\0';
}

static bool fail_because(const char* why) {
  g_why = why;
  return false;
}

static void record(const char* name, bool ok) {
  size_t n = 0;
  g_checks++;
  line_add(&n, ok ? "PASS " : "FAIL ");
  line_add(&n, name);
  if (!ok) {
    g_failed++;
    line_add(&n, ": ");
    line_add(&n, g_why != NULL ? g_why : "failed");
  }
  if (g_report != NULL) g_report(g_line);
  g_why = NULL;
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------ */

static const tmd_slot_t* slot_of(const tmd_layout_t* L, uint8_t idx) {
  return idx == 0u ? &L->slotA : &L->slotB;
}

static uint32_t block_of(const tmd_layout_t* L) {
  return L->write_block == 0u ? 1u : L->write_block;
}

/* Deterministic test bytes; `seed` picks the sequence. */
static uint8_t pattern(uint32_t i, uint32_t seed) {
  uint32_t x = (i + 1u) * 2654435761u ^ (seed * 0x9E3779B9u);
  x ^= x >> 15;
  x *= 0x2C1B3C6Du;
  x ^= x >> 12;
  return (uint8_t)x;
}

static uint8_t base_byte(uint32_t i) { return pattern(i, 1u); }

static uint8_t target_byte(uint32_t i) {
  if (i < CONF_BUF / 2u) return base_byte(i);
  if (i < CONF_BUF / 2u + CONF_ADD_LEN) return pattern(i, 2u);
  return base_byte(i - (CONF_BUF / 2u + CONF_ADD_LEN) + CONF_BUF);
}

/* CRC-32 (zlib), computed here so the check does not trust the port's. */
static uint32_t crc32_update(uint32_t crc, uint8_t byte) {
  crc ^= byte;
  for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  return crc;
}

static uint32_t crc32_of(uint8_t (*byte_at)(uint32_t), uint32_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < len; ++i) crc = crc32_update(crc, byte_at(i));
  return ~crc;
}

/* Read [addr, addr+len) back and compare it with byte_at(first + i). */
static bool read_matches(const tmd_ports_t* P, uint32_t addr, uint32_t len,
                         uint8_t (*byte_at)(uint32_t), uint32_t first) {
  for (uint32_t done = 0; done < len;) {
    uint32_t n = len - done < CONF_BUF ? len - done : CONF_BUF;
    if (!P->flash_read(addr + done, g_cmp, n)) return fail_because("flash_read failed");
    for (uint32_t i = 0; i < n; ++i) {
      if (g_cmp[i] != byte_at(first + done + i)) {
        return fail_because("read back bytes that differ from those written");
      }
    }
    done += n;
  }
  return true;
}

/* Write byte_at(0 .. len-1) at addr in CONF_BUF pieces; len is a multiple
 * of the write block. */
static bool write_from(const tmd_ports_t* P, uint32_t addr, uint32_t len,
                       uint8_t (*byte_at)(uint32_t)) {
  for (uint32_t done = 0; done < len;) {
    uint32_t n = len - done < CONF_BUF ? len - done : CONF_BUF;
    for (uint32_t i = 0; i < n; ++i) g_buf[i] = byte_at(done + i);
    if (!P->flash_write(addr + done, g_buf, n)) return fail_because("flash_write failed");
    done += n;
  }
  return true;
}

static uint8_t erased_byte(uint32_t i) {
  (void)i;
  return 0xFFu;
}

/* ------------------------------------------------------------------------ */
/* Checks                                                                    */
/* ------------------------------------------------------------------------ */

static bool check_interface(const tmd_ports_t* P, const tmd_layout_t* L) {
  if (P == NULL || L == NULL) return fail_because("tmd_ports() or tmd_layout() is NULL");
  if (P->flash_erase == NULL || P->flash_write == NULL || P->flash_read == NULL ||
      P->get_active_slot == NULL || P->set_active_slot == NULL) {
    return fail_because("a flash or slot function is NULL");
  }
  return true;
}

static bool check_layout(const tmd_layout_t* L) {
  const tmd_slot_t* a = &L->slotA;
  const tmd_slot_t* b = &L->slotB;
  uint32_t wb = block_of(L);
  if (a->size == 0u || a->size != b->size) {
    return fail_because("the slots are empty or differ in size");
  }
  if (a->addr > UINT32_MAX - a->size || b->addr > UINT32_MAX - b->size) {
    return fail_because("a slot runs past the 32-bit address space");
  }
  if (!(a->addr + a->size <= b->addr || b->addr + b->size <= a->addr)) {
    return fail_because("the slots overlap");
  }
  if (CONF_BUF % wb != 0u || a->addr % wb != 0u || b->addr % wb != 0u ||
      a->size % wb != 0u) {
    return fail_because("write_block does not divide TMD_SCRATCH_SZ or a slot");
  }
  if (a->size < 3u * CONF_BUF) {
    return fail_because("slots smaller than 3 x TMD_SCRATCH_SZ; too small to test");
  }
  return true;
}

static bool check_active(const tmd_ports_t* P) {
  uint8_t idx = P->get_active_slot();
  return idx <= 1u ? true : fail_because("get_active_slot() returned neither 0 nor 1");
}

static uint8_t check_value_byte(uint32_t i) { return (uint8_t)('1' + i); }

static bool check_crc32(const tmd_ports_t* P) {
  static const uint8_t kCheck[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  if (P->crc32(kCheck, sizeof(kCheck)) != 0xCBF43926u ||
      crc32_of(check_value_byte, 9u) != 0xCBF43926u) {
    return fail_because("crc32(\"123456789\") is not 0xCBF43926");
  }
  return true;
}

static uint8_t zero_byte(uint32_t i) {
  (void)i;
  return 0x00u;
}

/* Erase, program the first and last block, erase again: every byte 0xFF. */
static bool check_erase(const tmd_ports_t* P, const tmd_slot_t* s, uint32_t wb) {
  if (!P->flash_erase(s->addr, s->size)) return fail_because("flash_erase failed");
  if (!write_from(P, s->addr, wb, zero_byte) ||
      !write_from(P, s->addr + s->size - wb, wb, zero_byte)) {
    return false;
  }
  if (!P->flash_erase(s->addr, s->size)) return fail_because("flash_erase failed");
  return read_matches(P, s->addr, s->size, erased_byte, 0u) ||
         fail_because("bytes written before the erase are not 0xFF after it");
}

static uint8_t program_byte(uint32_t i) { return pattern(i, 3u); }

static uint32_t g_last_block_at;
static uint8_t last_block_byte(uint32_t i) { return program_byte(g_last_block_at + i); }

static bool check_program(const tmd_ports_t* P, const tmd_slot_t* s, uint32_t wb) {
  uint8_t three[3];
  /* After check_erase: the start of the slot, then its last block. */
  if (!write_from(P, s->addr, 2u * CONF_BUF, program_byte)) return false;
  g_last_block_at = s->size - wb;
  if (!write_from(P, s->addr + g_last_block_at, wb, last_block_byte)) return false;
  if (!read_matches(P, s->addr, 2u * CONF_BUF, program_byte, 0u)) return false;
  if (!read_matches(P, s->addr + g_last_block_at, wb, last_block_byte, 0u)) return false;
  if (!read_matches(P, s->addr + 2u * CONF_BUF, g_last_block_at - 2u * CONF_BUF,
                    erased_byte, 0u)) {
    return fail_because("a write changed bytes outside its range");
  }
  if (!P->flash_read(s->addr + 1u, three, 3u))
    return fail_because("unaligned read failed");
  for (uint32_t i = 0; i < 3u; ++i) {
    if (three[i] != program_byte(1u + i)) return fail_because("unaligned read is wrong");
  }
  return true;
}

static bool check_flip(const tmd_ports_t* P) {
  uint8_t was = P->get_active_slot();
  uint8_t other = (uint8_t)(was == 0u ? 1u : 0u);
  if (!P->set_active_slot(other)) return fail_because("set_active_slot() returned false");
  if (P->get_active_slot() != other) {
    return fail_because("get_active_slot() does not report the new slot");
  }
  if (!P->set_active_slot(was)) return fail_because("set_active_slot() returned false");
  if (P->get_active_slot() != was) {
    return fail_because("get_active_slot() does not report the slot set back");
  }
  return true;
}

static size_t put_varint(uint8_t* p, uint32_t v) {
  size_t n = 0;
  while (v >= 0x80u) {
    p[n++] = (uint8_t)(v | 0x80u);
    v >>= 7;
  }
  p[n++] = (uint8_t)v;
  return n;
}

static void put_u32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

/* Build a COPY/ADD patch (docs/wire-format.md) from the base to the target:
 * COPY the first half buffer, ADD the new bytes as RAW, COPY a buffer. */
static size_t build_patch(void) {
  uint8_t* p = g_patch;
  size_t n = sizeof(tmd_hdr_t);
  memset(p, 0, n);
  p[0] = TMD_VERSION;
  p[1] = 1u; /* algo: CRC-32 */
  p[2] = 3u; /* records */
  put_u32(p + 4, CONF_BASE_LEN);
  put_u32(p + 8, CONF_TARGET_LEN);
  put_u32(p + 12, crc32_of(base_byte, CONF_BASE_LEN));
  put_u32(p + 44, crc32_of(target_byte, CONF_TARGET_LEN));
  p[78] = (uint8_t)(TMD_FLAG_COPYADD | TMD_FLAG_RECORDS);

  p[n++] = TMD_OP_COPY;
  n += put_varint(p + n, 0u);
  n += put_varint(p + n, CONF_BUF / 2u);
  p[n++] = TMD_OP_ADD;
  p[n++] = TMD_ENC_RAW;
  n += put_varint(p + n, CONF_ADD_LEN);
  for (uint32_t i = 0; i < CONF_ADD_LEN; ++i) p[n++] = target_byte(CONF_BUF / 2u + i);
  p[n++] = TMD_OP_COPY;
  n += put_varint(p + n, CONF_BUF);
  n += put_varint(p + n, CONF_BUF);

  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) crc = crc32_update(crc, p[i]);
  put_u32(p + n, ~crc);
  return n + TMD_TRAILER_LEN;
}

static bool check_apply(const tmd_ports_t* P, const tmd_layout_t* L) {
  /* Put the base in the inactive slot and make it active. */
  uint8_t dst = P->get_active_slot();
  uint8_t src = (uint8_t)(dst == 0u ? 1u : 0u);
  const tmd_slot_t* s = slot_of(L, src);
  if (!P->flash_erase(s->addr, s->size)) return fail_because("flash_erase failed");
  if (!write_from(P, s->addr, CONF_BASE_LEN, base_byte)) return false;
  if (!P->set_active_slot(src) || P->get_active_slot() != src) {
    return fail_because("could not make the base slot active");
  }

  size_t len = build_patch();
  tmd_status_t st = tmd_apply_patch_from_memory(g_patch, len);
  if (st != TMD_STATUS_OK) return fail_because("the core did not apply the patch");
  if (P->get_active_slot() != dst) return fail_because("the target slot is not active");
  if (!read_matches(P, slot_of(L, dst)->addr, CONF_TARGET_LEN, target_byte, 0u)) {
    return fail_because("the new slot does not hold the target");
  }
  if (!read_matches(P, s->addr, CONF_BASE_LEN, base_byte, 0u)) {
    return fail_because("the source slot changed during the apply");
  }
#if TMD_FEAT_VERIFY_BASE
  /* The target is active now, so the patch's base no longer matches. */
  if (tmd_apply_patch_from_memory(g_patch, len) != TMD_STATUS_ERR_INTEGRITY ||
      P->get_active_slot() != dst) {
    return fail_because("the same patch was not refused on the target");
  }
#endif
  return true;
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                               */
/* ------------------------------------------------------------------------ */

int tmd_conformance_run(tmd_conformance_report_fn report) {
  const tmd_ports_t* P = tmd_ports();
  const tmd_layout_t* L = tmd_layout();
  g_report = report;
  g_checks = 0;
  g_failed = 0;

  bool ok = check_interface(P, L);
  record("interface", ok);
  if (ok) {
    ok = check_layout(L);
    record("layout", ok);
  }
  if (ok) {
    record("active", check_active(P));
    if (P->crc32 != NULL) {
      record("crc32", check_crc32(P));
    } else if (g_report != NULL) {
      g_report("SKIP crc32: not set (optional)");
    }
    const tmd_slot_t* inactive = slot_of(L, P->get_active_slot() == 0u ? 1u : 0u);
    bool erased = check_erase(P, inactive, block_of(L));
    record("erase", erased);
    if (erased) record("program", check_program(P, inactive, block_of(L)));
    record("flip", check_flip(P));
    record("apply", check_apply(P, L));
  }

  size_t n = 0;
  if (g_failed == 0) {
    line_add(&n, "conformance: all ");
    line_add_uint(&n, (uint32_t)g_checks);
    line_add(&n, " checks passed");
  } else {
    line_add(&n, "conformance: ");
    line_add_uint(&n, (uint32_t)g_failed);
    line_add(&n, " of ");
    line_add_uint(&n, (uint32_t)g_checks);
    line_add(&n, " checks failed");
  }
  if (g_report != NULL) g_report(g_line);
  return g_failed;
}

int tmd_conformance_persist(int stage, tmd_conformance_report_fn report) {
  const tmd_ports_t* P = tmd_ports();
  const char* line = NULL;
  bool ok = P != NULL && P->get_active_slot != NULL && P->set_active_slot != NULL;
  if (!ok) {
    line = "FAIL persist: tmd_ports() or a slot function is NULL";
  } else if (stage == 1) {
    ok = P->set_active_slot(1u) && P->get_active_slot() == 1u;
    line = ok ? "PASS persist 1: slot 1 set; reset the device, then run stage 2"
              : "FAIL persist 1: could not make slot 1 active";
  } else if (stage == 2) {
    ok = P->get_active_slot() == 1u;
    if (!ok) {
      line = "FAIL persist 2: after the reset the active slot is not 1";
    } else {
      ok = P->set_active_slot(0u) && P->get_active_slot() == 0u;
      line = ok ? "PASS persist 2: slot 1 kept; slot 0 set; reset, then run stage 3"
                : "FAIL persist 2: could not make slot 0 active";
    }
  } else if (stage == 3) {
    ok = P->get_active_slot() == 0u;
    line = ok ? "PASS persist 3: slot 0 kept; the flip survives a reset both ways"
              : "FAIL persist 3: after the reset the active slot is not 0";
  } else {
    ok = false;
    line = "FAIL persist: the stage must be 1, 2 or 3";
  }
  if (report != NULL) report(line);
  return ok ? 0 : 1;
}
