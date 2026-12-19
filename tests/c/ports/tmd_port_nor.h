/*
 * tmd_port_nor.h — NOR-flash simulator port for the host C tests.
 *
 * Implements tmd_ports_t / tmd_layout_t over a simulated flash device with two
 * model slots. Unlike tmd_port_ram.h it enforces the rules of real NOR flash,
 * so a core that relies on RAM-like writes fails here:
 *
 *   - Erase works on whole sectors and sets them to 0xFF.
 *   - A write must start and end on a write-block boundary.
 *   - Strict mode (the default): each write block can be programmed once
 *     between erases, as on internal MCU flash with ECC or a write-count limit.
 *     A write that breaks a rule fails and changes nothing.
 *   - Lenient mode: programming ANDs the new bits into the old ones and a block
 *     can be programmed again, as on SPI NOR. Data written over old data is
 *     silently corrupted, which the core's target digest check must catch.
 *
 * The simulator counts erases and program calls per sector, and can make the
 * Nth erase or program call fail (fault injection).
 *
 * The journal hooks are backed by RAM, not by simulated flash, because the
 * journal is being removed from the core (roadmap 1.6).
 *
 * Usage:
 *   #include "tmd_port_nor.h"
 *   tmd_nor_config cfg;  cfg.slot_size = ...;  cfg.write_block = 8;
 *   tmd_nor_setup(cfg, base, base_len, old, old_len);
 *   tmd_apply_patch_from_memory(patch, patch_len);
 *   const uint8_t* slot = tmd_nor_slot(tmd_nor_active());
 *
 * License: Apache-2.0
 */

#ifndef TMD_PORT_NOR_H_
#define TMD_PORT_NOR_H_

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "tinymldelta.h"
#include "tinymldelta_config.h"
#include "tinymldelta_ports.h"

struct tmd_nor_config {
  uint32_t slot_size = 0;     /* bytes per slot; a multiple of sector_size */
  uint32_t sector_size = 4096;
  uint32_t write_block = 1;   /* reported to the core in tmd_layout_t */
  bool lenient = false;       /* AND-program and allow re-programming */
  uint32_t fail_op = 0;       /* 1-based erase/program call that fails; 0 = none */
};

struct tmd_nor_stats {
  std::vector<uint32_t> erases;    /* erase calls that covered each sector */
  std::vector<uint32_t> programs;  /* program calls that touched each sector */
  uint64_t bytes_programmed = 0;
  uint32_t ops = 0;                /* erase + program calls, including failed ones */
  uint32_t rejected = 0;           /* calls refused for breaking a rule */
};

// =============================================================================
// Simulated device
//
//   [0            .. slot_size-1]   Slot A  (holds the base model at setup)
//   [slot_size    .. 2*slot_size-1] Slot B
// =============================================================================

static tmd_nor_config g_nor_cfg;
static tmd_nor_stats g_nor_stats;
static std::vector<uint8_t> g_nor_mem;
static std::vector<uint8_t> g_nor_programmed; /* one flag per write block */
static uint8_t g_nor_active = 0;
static tmd_layout_t g_nor_layout = {};
#if TMD_FEAT_JOURNAL
static tmd_journal_t g_nor_journal;
#endif

static uint32_t tmd_nor_device_size() { return 2u * g_nor_cfg.slot_size; }

static bool tmd_nor_in_range(uint32_t addr, uint32_t len) {
  return addr <= tmd_nor_device_size() && len <= tmd_nor_device_size() - addr;
}

/* Program bytes into erased flash without counting or checking; setup only. */
static void tmd_nor_preprogram(uint32_t addr, const uint8_t* data, size_t len) {
  uint32_t wb = g_nor_cfg.write_block;
  for (size_t i = 0; i < len; ++i) g_nor_mem[addr + i] &= data[i];
  if (len > 0) {
    for (size_t b = addr / wb; b <= (addr + len - 1) / wb; ++b) g_nor_programmed[b] = 1;
  }
}

/*
 * Reset the device: erase everything, program the base model into slot A and,
 * if given, an older model into slot B. Slot A becomes active.
 */
static void tmd_nor_setup(const tmd_nor_config& cfg, const uint8_t* base, size_t base_len,
                          const uint8_t* old, size_t old_len) {
  g_nor_cfg = cfg;
  uint32_t dev = tmd_nor_device_size();
  g_nor_mem.assign(dev, 0xFF);
  g_nor_programmed.assign(dev / cfg.write_block, 0);
  g_nor_stats = tmd_nor_stats();
  g_nor_stats.erases.assign(dev / cfg.sector_size, 0);
  g_nor_stats.programs.assign(dev / cfg.sector_size, 0);
  g_nor_active = 0;
#if TMD_FEAT_JOURNAL
  memset(&g_nor_journal, 0, sizeof(g_nor_journal));
#endif

  if (base) tmd_nor_preprogram(0, base, base_len);
  if (old) tmd_nor_preprogram(cfg.slot_size, old, old_len);

  g_nor_layout = tmd_layout_t();
  g_nor_layout.slotA.addr = 0;
  g_nor_layout.slotA.size = cfg.slot_size;
  g_nor_layout.slotB.addr = cfg.slot_size;
  g_nor_layout.slotB.size = cfg.slot_size;
  g_nor_layout.write_block = cfg.write_block;
}

static const uint8_t* tmd_nor_slot(uint8_t idx) {
  return g_nor_mem.data() + (idx == 0 ? 0u : g_nor_cfg.slot_size);
}
static uint8_t tmd_nor_active() { return g_nor_active; }
static const tmd_nor_stats& tmd_nor_get_stats() { return g_nor_stats; }

/* Counts the call; true when fault injection says this call fails. */
static bool tmd_nor_inject_fault() {
  g_nor_stats.ops++;
  return g_nor_cfg.fail_op != 0 && g_nor_stats.ops == g_nor_cfg.fail_op;
}

static bool tmd_nor_reject(const char* why, uint32_t addr, uint32_t len) {
  g_nor_stats.rejected++;
  fprintf(stderr, "[NOR] %s: addr=0x%08lx len=%lu\n", why, (unsigned long)addr,
          (unsigned long)len);
  return false;
}

// =============================================================================
// Flash primitives
// =============================================================================

static bool g_nor_erase(uint32_t addr, uint32_t len) {
  uint32_t ss = g_nor_cfg.sector_size;
  if (tmd_nor_inject_fault()) return false;
  if (!tmd_nor_in_range(addr, len))
    return tmd_nor_reject("erase out of range", addr, len);
  if (addr % ss != 0 || len % ss != 0) {
    return tmd_nor_reject("erase not sector-aligned", addr, len);
  }
  memset(g_nor_mem.data() + addr, 0xFF, len);
  uint32_t wb = g_nor_cfg.write_block;
  memset(g_nor_programmed.data() + addr / wb, 0, len / wb);
  for (uint32_t s = addr / ss; s < (addr + len) / ss; ++s) g_nor_stats.erases[s]++;
  return true;
}

static bool g_nor_write(uint32_t addr, const void* src, uint32_t len) {
  uint32_t wb = g_nor_cfg.write_block;
  if (tmd_nor_inject_fault()) return false;
  if (!src || !tmd_nor_in_range(addr, len)) {
    return tmd_nor_reject("write out of range", addr, len);
  }
  if (len == 0) return true;
  if (addr % wb != 0 || len % wb != 0) {
    return tmd_nor_reject("write not block-aligned", addr, len);
  }
  if (!g_nor_cfg.lenient) {
    for (uint32_t b = addr / wb; b < (addr + len) / wb; ++b) {
      if (g_nor_programmed[b])
        return tmd_nor_reject("block programmed twice", b * wb, wb);
    }
  }
  const uint8_t* p = (const uint8_t*)src;
  for (uint32_t i = 0; i < len; ++i) g_nor_mem[addr + i] &= p[i];
  memset(g_nor_programmed.data() + addr / wb, 1, len / wb);
  uint32_t ss = g_nor_cfg.sector_size;
  for (uint32_t s = addr / ss; s <= (addr + len - 1) / ss; ++s) g_nor_stats.programs[s]++;
  g_nor_stats.bytes_programmed += len;
  return true;
}

static bool g_nor_read(uint32_t addr, void* dst, uint32_t len) {
  if (!dst || !tmd_nor_in_range(addr, len)) return false;
  memcpy(dst, g_nor_mem.data() + addr, len);
  return true;
}

// =============================================================================
// Integrity
// =============================================================================

#if TMD_FEAT_CRC32
static uint32_t g_nor_crc32(const void* buf, size_t len) {
  const uint8_t* p = (const uint8_t*)buf;
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= p[i];
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}
#endif

// =============================================================================
// Slot marker and journal
// =============================================================================

static uint8_t g_nor_get_active(void) { return g_nor_active; }
static bool g_nor_set_active(uint8_t idx) {
  g_nor_active = idx;
  return true;
}

#if TMD_FEAT_JOURNAL
static bool g_nor_journal_read(tmd_journal_t* out) {
  if (!out) return false;
  *out = g_nor_journal;
  return true;
}
static bool g_nor_journal_write(const tmd_journal_t* in) {
  if (!in) return false;
  g_nor_journal = *in;
  return true;
}
static bool g_nor_journal_clear(void) {
  memset(&g_nor_journal, 0, sizeof(g_nor_journal));
  return true;
}
#endif

#if TMD_FEAT_LOG
static void g_nor_log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[TMD] ");
  vfprintf(stderr, fmt, ap);
  va_end(ap);
}
#endif

// =============================================================================
// Port struct + C linkage exports
// =============================================================================

static const tmd_ports_t g_nor_ports = {
    .flash_erase = g_nor_erase,
    .flash_write = g_nor_write,
    .flash_read = g_nor_read,
#if TMD_FEAT_CRC32
    .crc32 = g_nor_crc32,
#endif
    .get_active_slot = g_nor_get_active,
    .set_active_slot = g_nor_set_active,
#if TMD_FEAT_JOURNAL
    .journal_read = g_nor_journal_read,
    .journal_write = g_nor_journal_write,
    .journal_clear = g_nor_journal_clear,
#endif
#if TMD_FEAT_LOG
    .log = g_nor_log,
#endif
};

extern "C" const tmd_ports_t* tmd_ports(void) { return &g_nor_ports; }
extern "C" const tmd_layout_t* tmd_layout(void) { return &g_nor_layout; }

#endif  // TMD_PORT_NOR_H_
