/**
 * @file core_apply_harness.cpp
 * @brief Applies .tmd patches through the real TinyMLDelta core on a test port,
 *        checks what the core did to the slots, and writes the result to a file.
 *
 *   core_apply [options] <base.bin> <patch.tmd> <out.bin> <slot_size>
 *
 * Options:
 *   --expect STATUS  status the last apply must return: OK (default), PARAM, HDR,
 *                    INTEGRITY, GUARDRAIL, FLASH, UNSUPPORTED, SIGNATURE or INTERNAL
 *   --then PATCH     after the first patch succeeds, apply PATCH to its result, so
 *                    the second update builds into the slot that holds the base
 *   --retry          the first apply must return the --expect status; then apply
 *                    the same patch again, as after a reset, and it must succeed
 *                    (with --fail-op, only the Nth call fails, so the retry runs
 *                    on whatever the failed build left in the inactive slot)
 *   --write-block N  write-block size in bytes (default 1). On the RAM port it
 *                    only sets the write block the layout reports to the core.
 * NOR port build only (-DTMD_TEST_PORT_NOR, see ports/tmd_port_nor.h):
 *   --old FILE       program FILE into slot B first, as an older model
 *   --lenient        SPI-NOR-like programming: AND bits, re-programming allowed
 *   --fail-op N      make the Nth erase or program call fail
 *   --no-writes      the apply must not erase or program anything (for
 *                    rejections that must come before the build starts)
 *
 * Checked on every apply, whatever the status:
 *   - the bytes of the source (active) slot are unchanged;
 *   - the active slot flipped to the other slot on success, and stayed on failure;
 *   - NOR port: no erase or program call touched the source slot, and no sector
 *     was erased more than once.
 *
 * On success <out.bin> receives the first target_len bytes (from the last
 * patch's header) of the new active slot; the driver compares them with the
 * expected target.
 *
 * Exit 0 when every apply returned the expected status and every check held,
 * 1 otherwise (reason on stderr), 2 on a usage or I/O error.
 *
 * License: Apache-2.0
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "tinymldelta.h"

#ifdef TMD_TEST_PORT_NOR
#include "tmd_port_nor.h"
#else
#include "tmd_port_ram.h"
#endif

namespace {

#ifdef TMD_TEST_PORT_NOR
const uint8_t* slot_bytes(uint8_t idx) { return tmd_nor_slot(idx); }
uint8_t active_slot() { return tmd_nor_active(); }
#else
const uint8_t* slot_bytes(uint8_t idx) { return tmd_mem_slot(idx); }
uint8_t active_slot() { return tmd_mem_active(); }
#endif

const char* const kStatusNames[] = {"OK",          "PARAM",     "HDR",
                                    "INTEGRITY",   "GUARDRAIL", "FLASH",
                                    "UNSUPPORTED", "SIGNATURE", "INTERNAL"};
const int kStatusCount = (int)(sizeof(kStatusNames) / sizeof(kStatusNames[0]));

const char* status_name(int st) {
  return (st >= 0 && st < kStatusCount) ? kStatusNames[st] : "?";
}

int parse_status(const char* s) {
  for (int i = 0; i < kStatusCount; ++i) {
    if (strcmp(s, kStatusNames[i]) == 0) return i;
  }
  return -1;
}

std::vector<unsigned char> read_file(const char* path) {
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

int usage(const char* prog) {
  fprintf(stderr,
          "usage: %s [--expect STATUS] [--then PATCH | --retry] [--write-block N]\n"
          "          [--old FILE] [--lenient] [--fail-op N] [--no-writes] <base.bin> "
          "<patch.tmd> <out.bin> <slot_size>\n",
          prog);
  return 2;
}

/*
 * Apply one patch and check the slot invariants. Returns the core's status, or
 * -1 if an invariant broke (the reason is printed).
 */
#ifdef TMD_TEST_PORT_NOR
bool g_no_writes = false;
#endif

int apply_checked(const std::vector<unsigned char>& patch, size_t slot) {
  uint8_t src = active_slot();
  std::vector<uint8_t> src_before(slot_bytes(src), slot_bytes(src) + slot);
#ifdef TMD_TEST_PORT_NOR
  tmd_nor_stats before = tmd_nor_get_stats();
#endif

  int st = (int)tmd_apply_patch_from_memory(patch.data(), patch.size());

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
  const tmd_nor_stats& after = tmd_nor_get_stats();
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
    if (g_no_writes && (erased != 0 || programmed != 0)) {
      fprintf(stderr, "check failed: sector %zu erased %u, programmed %u times\n", s,
              erased, programmed);
      ok = false;
    }
  }
#endif
  return ok ? st : -1;
}

}  // namespace

int main(int argc, char** argv) {
  int expect = TMD_STATUS_OK;
  const char* then_path = nullptr;
  bool retry = false;
#ifdef TMD_TEST_PORT_NOR
  tmd_nor_config cfg;
  const char* old_path = nullptr;
#else
  uint32_t ram_write_block = 1;
#endif
  int i = 1;
  for (; i < argc && strncmp(argv[i], "--", 2) == 0; ++i) {
    std::string opt = argv[i];
    if (opt == "--retry") {
      retry = true;
      continue;
    }
    if (opt == "--lenient" || opt == "--no-writes") {
#ifdef TMD_TEST_PORT_NOR
      if (opt == "--lenient") cfg.lenient = true;
      if (opt == "--no-writes") g_no_writes = true;
      continue;
#else
      return usage(argv[0]);
#endif
    }
    if (i + 1 >= argc) return usage(argv[0]);
    const char* val = argv[++i];
    if (opt == "--expect") {
      expect = parse_status(val);
      if (expect < 0) return usage(argv[0]);
    } else if (opt == "--then") {
      then_path = val;
#ifndef TMD_TEST_PORT_NOR
    } else if (opt == "--write-block") {
      ram_write_block = (uint32_t)strtoul(val, nullptr, 10);
#else
    } else if (opt == "--write-block") {
      cfg.write_block = (uint32_t)strtoul(val, nullptr, 10);
    } else if (opt == "--old") {
      old_path = val;
    } else if (opt == "--fail-op") {
      cfg.fail_op = (uint32_t)strtoul(val, nullptr, 10);
#endif
    } else {
      return usage(argv[0]);
    }
  }
  if (argc - i != 4 || (retry && then_path)) return usage(argv[0]);

  std::vector<unsigned char> base = read_file(argv[i]);
  std::vector<unsigned char> patch = read_file(argv[i + 1]);
  const char* out_path = argv[i + 2];
  size_t slot = strtoul(argv[i + 3], nullptr, 10);
  if (slot == 0 || base.size() > slot) {
    fprintf(stderr, "slot size must be non-zero and hold the base\n");
    return 2;
  }

#ifdef TMD_TEST_PORT_NOR
  if (cfg.write_block == 0 || cfg.sector_size % cfg.write_block != 0 ||
      slot % cfg.sector_size != 0) {
    fprintf(stderr,
            "write block must divide the sector size, which must divide the slot\n");
    return 2;
  }
  cfg.slot_size = (uint32_t)slot;
  std::vector<unsigned char> old;
  if (old_path) old = read_file(old_path);
  if (old.size() > slot) {
    fprintf(stderr, "--old file larger than the slot\n");
    return 2;
  }
  tmd_nor_setup(cfg, base.data(), base.size(), old_path ? old.data() : nullptr,
                old.size());
#else
  tmd_mem_setup(base.data(), base.size(), slot);
  g_layout.write_block = ram_write_block;
#endif

  int st = apply_checked(patch, slot);
  if (retry && st >= 0) {
    if (st != expect || st == TMD_STATUS_OK) {
      fprintf(stderr, "first apply returned %s, expected %s before the retry\n",
              status_name(st), status_name(expect));
      return 1;
    }
    st = apply_checked(patch, slot);
    expect = TMD_STATUS_OK;
  }
  if (then_path && st == TMD_STATUS_OK) {
    patch = read_file(then_path);
    st = apply_checked(patch, slot);
  } else if (then_path) {
    fprintf(stderr, "first patch failed (%s), --then patch not applied\n",
            status_name(st));
    return 1;
  }
  if (st < 0) return 1;
  if (st != expect) {
    fprintf(stderr, "apply returned %s, expected %s\n", status_name(st),
            status_name(expect));
    return 1;
  }

  if (st == TMD_STATUS_OK) {
    /* target_len is the uint32 LE at byte offset 8 of the patch header. */
    uint32_t target_len = 0;
    if (patch.size() < 12) return 2;
    memcpy(&target_len, patch.data() + 8, 4);
    if (target_len > slot) {
      fprintf(stderr, "target_len %lu larger than the slot\n", (unsigned long)target_len);
      return 1;
    }
    FILE* o = fopen(out_path, "wb");
    if (!o) {
      perror(out_path);
      return 2;
    }
    fwrite(slot_bytes(active_slot()), 1, target_len, o);
    fclose(o);
  }
#ifndef TMD_TEST_PORT_NOR
  tmd_mem_cleanup();
#endif
  return 0;
}
