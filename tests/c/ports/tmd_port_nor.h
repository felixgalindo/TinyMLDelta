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
 * Power loss: with power_fail_at = N, power fails during the Nth erase, program
 * or set_active_slot call. That call is either not done at all or, with torn,
 * done part-way (see tmd_nor_tear_erase, tmd_nor_tear_write; a torn flip has
 * written the new marker). The simulator then longjmps to g_nor_power_jmp, so
 * no more core code runs, as on a reset. The test must setjmp(g_nor_power_jmp)
 * before the apply.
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

#include <csetjmp>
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
  uint32_t power_fail_at = 0; /* 1-based erase/program/flip call that loses power */
  bool torn = false;          /* that call is done part-way, not skipped */
};

struct tmd_nor_stats {
  std::vector<uint32_t> erases;    /* erase calls that covered each sector */
  std::vector<uint32_t> programs;  /* program calls that touched each sector */
  uint64_t bytes_programmed = 0;
  uint32_t ops = 0;                /* erase + program calls, including failed ones */
  uint32_t rejected = 0;           /* calls refused for breaking a rule */
  uint32_t events = 0;             /* erase, program and set_active_slot calls */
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
static jmp_buf g_nor_power_jmp;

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

  if (base) tmd_nor_preprogram(0, base, base_len);
  if (old) tmd_nor_preprogram(cfg.slot_size, old, old_len);

  g_nor_layout = tmd_layout_t();
  g_nor_layout.slotA.addr = 0;
  g_nor_layout.slotA.size = cfg.slot_size;
  g_nor_layout.slotB.addr = cfg.slot_size;
  g_nor_layout.slotB.size = cfg.slot_size;
  g_nor_layout.write_block = cfg.write_block;
}

static inline const uint8_t* tmd_nor_slot(uint8_t idx) {
  return g_nor_mem.data() + (idx == 0 ? 0u : g_nor_cfg.slot_size);
}
static inline uint8_t tmd_nor_active() { return g_nor_active; }
static inline const tmd_nor_stats& tmd_nor_get_stats() { return g_nor_stats; }

/* Counts the call; true when fault injection says this call fails. */
static bool tmd_nor_inject_fault() {
  g_nor_stats.ops++;
  return g_nor_cfg.fail_op != 0 && g_nor_stats.ops == g_nor_cfg.fail_op;
}

/* Counts the call; true when power fails during it (power_fail_at). */
static bool tmd_nor_power_event() {
  g_nor_stats.events++;
  return g_nor_cfg.power_fail_at != 0 && g_nor_stats.events == g_nor_cfg.power_fail_at;
}

[[noreturn]] static void tmd_nor_power_off() { longjmp(g_nor_power_jmp, 1); }

static void tmd_nor_mark(uint32_t addr, uint32_t len, uint8_t programmed) {
  uint32_t wb = g_nor_cfg.write_block;
  memset(g_nor_programmed.data() + addr / wb, programmed, len / wb);
}

/* Count an erase or program call against each sector of [addr, addr+len). */
static void tmd_nor_count(std::vector<uint32_t>& per_sector, uint32_t addr,
                          uint32_t len) {
  uint32_t ss = g_nor_cfg.sector_size;
  if (len == 0) return;
  for (uint32_t s = addr / ss; s <= (addr + len - 1) / ss; ++s) per_sector[s]++;
}

/*
 * An erase cut short: the first half of the range (in whole write blocks) is
 * erased; in the rest only some bits have gone back to 1, and its blocks count
 * as programmed, so strict mode refuses to program them before an erase.
 */
static void tmd_nor_tear_erase(uint32_t addr, uint32_t len) {
  uint32_t wb = g_nor_cfg.write_block;
  uint32_t half = (len / wb / 2) * wb;
  memset(g_nor_mem.data() + addr, 0xFF, half);
  for (uint32_t i = half; i < len; ++i) g_nor_mem[addr + i] |= 0xA5;
  tmd_nor_mark(addr, half, 0);
  tmd_nor_mark(addr + half, len - half, 1);
  tmd_nor_count(g_nor_stats.erases, addr, len);
}

/*
 * A program cut short: the first half of the blocks are programmed; in the
 * rest only some of the bits that should clear to 0 have.
 */
static void tmd_nor_tear_write(uint32_t addr, const uint8_t* p, uint32_t len) {
  uint32_t wb = g_nor_cfg.write_block;
  uint32_t half = (len / wb / 2) * wb;
  for (uint32_t i = 0; i < len; ++i) {
    g_nor_mem[addr + i] &= (i < half) ? p[i] : (uint8_t)(p[i] | 0x5A);
  }
  tmd_nor_mark(addr, len, 1);
  tmd_nor_count(g_nor_stats.programs, addr, len);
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

static bool tmd_nor_erase_valid(uint32_t addr, uint32_t len) {
  uint32_t ss = g_nor_cfg.sector_size;
  if (!tmd_nor_in_range(addr, len))
    return tmd_nor_reject("erase out of range", addr, len);
  if (addr % ss != 0 || len % ss != 0) {
    return tmd_nor_reject("erase not sector-aligned", addr, len);
  }
  return true;
}

static bool g_nor_erase(uint32_t addr, uint32_t len) {
  if (tmd_nor_power_event()) {
    if (g_nor_cfg.torn && tmd_nor_erase_valid(addr, len)) tmd_nor_tear_erase(addr, len);
    tmd_nor_power_off();
  }
  if (tmd_nor_inject_fault()) return false;
  if (!tmd_nor_erase_valid(addr, len)) return false;
  memset(g_nor_mem.data() + addr, 0xFF, len);
  tmd_nor_mark(addr, len, 0);
  tmd_nor_count(g_nor_stats.erases, addr, len);
  return true;
}

static bool tmd_nor_write_valid(uint32_t addr, const void* src, uint32_t len) {
  uint32_t wb = g_nor_cfg.write_block;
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
  return true;
}

static bool g_nor_write(uint32_t addr, const void* src, uint32_t len) {
  const uint8_t* p = (const uint8_t*)src;
  if (tmd_nor_power_event()) {
    if (g_nor_cfg.torn && len != 0 && tmd_nor_write_valid(addr, src, len)) {
      tmd_nor_tear_write(addr, p, len);
    }
    tmd_nor_power_off();
  }
  if (tmd_nor_inject_fault()) return false;
  if (!tmd_nor_write_valid(addr, src, len)) return false;
  if (len == 0) return true;
  for (uint32_t i = 0; i < len; ++i) g_nor_mem[addr + i] &= p[i];
  tmd_nor_mark(addr, len, 1);
  tmd_nor_count(g_nor_stats.programs, addr, len);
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
// Slot marker
// =============================================================================

static uint8_t g_nor_get_active(void) { return g_nor_active; }
static bool g_nor_set_active(uint8_t idx) {
  if (tmd_nor_power_event()) {
    if (g_nor_cfg.torn) g_nor_active = idx; /* written, but the call never returned */
    tmd_nor_power_off();
  }
  g_nor_active = idx;
  return true;
}

#if TMD_FEAT_LOG
static void g_nor_log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[TMD] ");
  vfprintf(stderr, fmt, ap);
  va_end(ap);
}
#endif

#if TMD_FEAT_VERIFY_SIG
/* A stand-in verifier for builds with TMD_FEAT_VERIFY_SIG: it checks no
 * signature and accepts every call, so only the core can refuse a patch. */
static bool g_nor_verify(const uint8_t* patch, size_t patch_len) {
  (void)patch;
  (void)patch_len;
  return true;
}
#endif

#if TMD_FEAT_OPSET_LIST
/* A stand-in for the firmware's operator check in builds with
 * TMD_FEAT_OPSET_LIST: it runs CONV_2D (3) up to version 5 and
 * FULLY_CONNECTED (9) up to version 12. tests/c/run_core_tests.sh writes
 * operator lists on either side of that. */
static bool g_nor_op_supported(uint16_t code, uint8_t version) {
  return (code == 3u && version <= 5u) || (code == 9u && version <= 12u);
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
#if TMD_FEAT_VERIFY_SIG
    .verify_patch = g_nor_verify,
#endif
#if TMD_FEAT_OPSET_LIST
    .op_supported = g_nor_op_supported,
#endif
    .get_active_slot = g_nor_get_active,
    .set_active_slot = g_nor_set_active,
#if TMD_FEAT_LOG
    .log = g_nor_log,
#endif
};

/* A program that wraps the port (tests/conformance/nor_main.cpp) defines
 * TMD_NOR_NO_EXPORTS and exports its own tmd_ports() and tmd_layout(). */
#ifndef TMD_NOR_NO_EXPORTS
extern "C" const tmd_ports_t* tmd_ports(void) { return &g_nor_ports; }
extern "C" const tmd_layout_t* tmd_layout(void) { return &g_nor_layout; }
#endif

#endif  // TMD_PORT_NOR_H_
