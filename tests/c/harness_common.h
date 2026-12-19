/**
 * @file harness_common.h
 * @brief Helpers shared by the C test harnesses: status names, file reading,
 *        and one apply through the real core with the slot invariants checked,
 *        from memory or from a staged patch source.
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

/*
 * How apply_checked() hands the patch to the core. With piece 0 it calls
 * tmd_apply_patch_from_memory(). Otherwise it calls tmd_apply() with a source
 * that copies the patch out in pieces, as a staging partition or a file might:
 * a read returns at most the bytes up to the next multiple of `piece`, so the
 * pieces end at fixed boundaries and their sizes vary. With fail_read N, the
 * Nth read (counted over every apply in the program) returns 0, a failed read.
 */
struct PatchSource {
  uint32_t piece = 0;
  uint32_t fail_read = 0;
  uint32_t reads = 0;
};
PatchSource g_source;

/* One staged apply's patch, and whether the core read outside it. */
struct StagedPatch {
  const unsigned char* data;
  uint32_t len;
  bool out_of_bounds;
};

/* tmd_patch_src_t.read for a staged patch: bytes copied, 0 for a failed read. */
uint32_t staged_read(void* ctx, uint32_t off, uint8_t* dst, uint32_t len) {
  StagedPatch* s = static_cast<StagedPatch*>(ctx);
  g_source.reads++;
  if (dst == nullptr || len == 0 || off >= s->len || len > s->len - off) {
    s->out_of_bounds = true;
    return 0;
  }
  if (g_source.fail_read != 0 && g_source.reads == g_source.fail_read) return 0;
  uint32_t n = g_source.piece - off % g_source.piece;
  if (n > len) n = len;
  memcpy(dst, s->data + off, n);
  return n;
}

/* Apply through the entry point g_source selects. *in_bounds is set false if
 * the core read outside the patch. */
inline int apply_from_source(const unsigned char* patch, size_t patch_len,
                             bool* in_bounds) {
  *in_bounds = true;
  if (g_source.piece == 0) return (int)tmd_apply_patch_from_memory(patch, patch_len);
  StagedPatch staged = {patch, (uint32_t)patch_len, false};
  tmd_patch_src_t src = {staged_read, &staged, (uint32_t)patch_len};
  int st = (int)tmd_apply(&src);
  if (staged.out_of_bounds) {
    fprintf(stderr, "check failed: the core read outside the %u-byte patch\n",
            (unsigned)patch_len);
    *in_bounds = false;
  }
  return st;
}

/* Writes an apply must make: none (--no-writes), some (--writes), or either. */
enum Writes { kWritesAny, kWritesNone, kWritesSome };

#ifdef TMD_TEST_PORT_NOR
/*
 * Check what one apply did to the NOR sectors, from the stats before and after
 * it: no erase or program call touched the source slot `src`, no sector was
 * erased more than once, and with kWritesNone nothing was erased or programmed,
 * with kWritesSome something was.
 */
inline bool nor_sectors_ok(const tmd_nor_stats& before, const tmd_nor_stats& after,
                           size_t slot, uint8_t src, Writes writes) {
  bool ok = true;
  bool no_writes = writes == kWritesNone;
  bool wrote = false;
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
    if (erased != 0 || programmed != 0) wrote = true;
  }
  if (writes == kWritesSome && !wrote) {
    fprintf(stderr, "check failed: the apply erased and programmed nothing\n");
    ok = false;
  }
  return ok;
}
#endif

/*
 * Apply one patch (apply_from_source()) and check the slot invariants: the
 * source (active) slot's bytes are unchanged, and the active slot flipped on
 * success and stayed on failure. On the NOR port also nor_sectors_ok(); a
 * staged source must be read only within the patch. Returns the core's
 * status, or -1 if an invariant broke (the reason is printed).
 */
inline int apply_checked(const unsigned char* patch, size_t patch_len, size_t slot,
                         Writes writes) {
  uint8_t src = active_slot();
  std::vector<uint8_t> src_before(slot_bytes(src), slot_bytes(src) + slot);
#ifdef TMD_TEST_PORT_NOR
  tmd_nor_stats before = tmd_nor_get_stats();
#else
  (void)writes;
#endif

  bool ok = true;
  int st = apply_from_source(patch, patch_len, &ok);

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
  if (!nor_sectors_ok(before, tmd_nor_get_stats(), slot, src, writes)) ok = false;
#endif
  return ok ? st : -1;
}

}  // namespace

#endif  // TMD_HARNESS_COMMON_H_
