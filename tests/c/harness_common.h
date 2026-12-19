/**
 * @file harness_common.h
 * @brief Helpers shared by the C test harnesses: status names, file reading,
 *        and one apply through the real core with the slot invariants checked.
 *
 * Include after the test port (ports/tmd_port_nor.h with -DTMD_TEST_PORT_NOR,
 * otherwise ports/tmd_port_ram.h), once per program.
 *
 * License: Apache-2.0
 */
#ifndef TMD_HARNESS_COMMON_H_
#define TMD_HARNESS_COMMON_H_

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "tinymldelta.h"

namespace {

#ifdef TMD_TEST_PORT_NOR
inline const uint8_t* slot_bytes(uint8_t idx) { return tmd_nor_slot(idx); }
inline uint8_t active_slot() { return tmd_nor_active(); }
#else
inline const uint8_t* slot_bytes(uint8_t idx) { return tmd_mem_slot(idx); }
inline uint8_t active_slot() { return tmd_mem_active(); }
#endif

const char* const kStatusNames[] = {"OK",          "PARAM",     "HDR",
                                    "INTEGRITY",   "GUARDRAIL", "FLASH",
                                    "UNSUPPORTED", "SIGNATURE", "INTERNAL"};
const int kStatusCount = (int)(sizeof(kStatusNames) / sizeof(kStatusNames[0]));

inline const char* status_name(int st) {
  return (st >= 0 && st < kStatusCount) ? kStatusNames[st] : "?";
}

inline std::vector<unsigned char> read_file(const char* path) {
  FILE* f = fopen(path, "rb");
  if (!f) {
    perror(path);
    exit(2);
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<unsigned char> buf(n > 0 ? (size_t)n : 0);
  if (n > 0 && fread(buf.data(), 1, (size_t)n, f) != (size_t)n) {
    perror("read");
    exit(2);
  }
  fclose(f);
  return buf;
}

#ifdef TMD_TEST_PORT_NOR
/*
 * Check what one apply did to the NOR sectors, from the stats before and after
 * it: no erase or program call touched the source slot `src`, no sector was
 * erased more than once, and with `no_writes` nothing was erased or programmed.
 */
inline bool nor_sectors_ok(const tmd_nor_stats& before, const tmd_nor_stats& after,
                           size_t slot, uint8_t src, bool no_writes) {
  bool ok = true;
  size_t per_slot = slot / g_nor_cfg.sector_size;
  for (size_t s = 0; s < after.erases.size(); ++s) {
    bool in_src = (s / per_slot) == src;
    uint32_t erased = after.erases[s] - before.erases[s];
    uint32_t programmed = after.programs[s] - before.programs[s];
    if (in_src && (erased != 0 || programmed != 0)) {
      fprintf(stderr,
              "check failed: source slot sector %zu erased %u, programmed %u times\n", s,
              erased, programmed);
      ok = false;
    }
    if (erased > 1) {
      fprintf(stderr, "check failed: sector %zu erased %u times in one apply\n", s,
              erased);
      ok = false;
    }
    if (no_writes && (erased != 0 || programmed != 0)) {
      fprintf(stderr, "check failed: sector %zu erased %u, programmed %u times\n", s,
              erased, programmed);
      ok = false;
    }
  }
  return ok;
}
#endif

/*
 * Apply one patch and check the slot invariants: the source (active) slot's
 * bytes are unchanged, and the active slot flipped on success and stayed on
 * failure. On the NOR port also nor_sectors_ok(). Returns the core's status,
 * or -1 if an invariant broke (the reason is printed).
 */
inline int apply_checked(const unsigned char* patch, size_t patch_len, size_t slot,
                         bool no_writes) {
  uint8_t src = active_slot();
  std::vector<uint8_t> src_before(slot_bytes(src), slot_bytes(src) + slot);
#ifdef TMD_TEST_PORT_NOR
  tmd_nor_stats before = tmd_nor_get_stats();
#else
  (void)no_writes;
#endif

  int st = (int)tmd_apply_patch_from_memory(patch, patch_len);

  bool ok = true;
  if (memcmp(src_before.data(), slot_bytes(src), slot) != 0) {
    fprintf(stderr, "check failed: the source slot %u was modified\n", (unsigned)src);
    ok = false;
  }
  uint8_t want_active = (st == TMD_STATUS_OK) ? (uint8_t)(1 - src) : src;
  if (active_slot() != want_active) {
    fprintf(stderr, "check failed: active slot is %u, expected %u after status %s\n",
            (unsigned)active_slot(), (unsigned)want_active, status_name(st));
    ok = false;
  }
#ifdef TMD_TEST_PORT_NOR
  if (!nor_sectors_ok(before, tmd_nor_get_stats(), slot, src, no_writes)) ok = false;
#endif
  return ok ? st : -1;
}

}  // namespace

#endif  // TMD_HARNESS_COMMON_H_
