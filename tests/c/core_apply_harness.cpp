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
 *                    (with --fail-op or --fail-read, only the Nth call fails, so
 *                    the retry runs on whatever the failed build left in the
 *                    inactive slot)
 *   --write-block N  write-block size in bytes (default 1). On the RAM port it
 *                    only sets the write block the layout reports to the core.
 *   --source SRC     how the core gets the patch: `memory` (default) through
 *                    tmd_apply_patch_from_memory(), or `staged:N` through
 *                    tmd_apply() with a source that returns at most N bytes a
 *                    read, its pieces ending at multiples of N; every read must
 *                    lie within the patch (harness_common.h)
 *   --fail-read N    with a staged source, the Nth read (counted over every
 *                    apply in the run) fails
 * NOR port build only (-DTMD_TEST_PORT_NOR, see ports/tmd_port_nor.h):
 *   --old FILE       program FILE into slot B first, as an older model
 *   --lenient        SPI-NOR-like programming: AND bits, re-programming allowed
 *   --fail-op N      make the Nth erase or program call fail
 *   --no-writes      the apply must not erase or program anything (for
 *                    rejections that must come before the build starts)
 *   --writes         the apply must erase or program something (for failures
 *                    that must come during the build)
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
#include "harness_common.h"

namespace {

int parse_status(const char* s) {
  for (int i = 0; i < kStatusCount; ++i) {
    if (strcmp(s, kStatusNames[i]) == 0) return i;
  }
  return -1;
}

int usage(const char* prog) {
  fprintf(stderr,
          "usage: %s [--expect STATUS] [--then PATCH | --retry]\n"
          "          [--source memory|staged:N] [--fail-read N] [--write-block N]\n"
          "          [--old FILE] [--lenient] [--fail-op N] [--no-writes | --writes]\n"
          "          <base.bin> <patch.tmd> <out.bin> <slot_size>\n",
          prog);
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  int expect = TMD_STATUS_OK;
  const char* then_path = nullptr;
  bool retry = false;
  Writes writes = kWritesAny;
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
    if (opt == "--lenient" || opt == "--no-writes" || opt == "--writes") {
#ifdef TMD_TEST_PORT_NOR
      if (opt == "--lenient") cfg.lenient = true;
      if (opt == "--no-writes") writes = kWritesNone;
      if (opt == "--writes") writes = kWritesSome;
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
    } else if (opt == "--source") {
      std::string src = val;
      if (src == "memory") {
        g_source.piece = 0;
      } else if (src.compare(0, 7, "staged:") == 0) {
        g_source.piece = (uint32_t)strtoul(src.c_str() + 7, nullptr, 10);
        if (g_source.piece == 0) return usage(argv[0]);
      } else {
        return usage(argv[0]);
      }
    } else if (opt == "--fail-read") {
      g_source.fail_read = (uint32_t)strtoul(val, nullptr, 10);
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
  if (g_source.fail_read != 0 && g_source.piece == 0) {
    fprintf(stderr, "--fail-read needs a staged source\n");
    return 2;
  }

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

  int st = apply_checked(patch.data(), patch.size(), slot, writes);
  if (retry && st >= 0) {
    if (st != expect || st == TMD_STATUS_OK) {
      fprintf(stderr, "first apply returned %s, expected %s before the retry\n",
              status_name(st), status_name(expect));
      return 1;
    }
    st = apply_checked(patch.data(), patch.size(), slot, kWritesAny);
    expect = TMD_STATUS_OK;
  }
  if (then_path && st == TMD_STATUS_OK) {
    patch = read_file(then_path);
    st = apply_checked(patch.data(), patch.size(), slot, writes);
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
