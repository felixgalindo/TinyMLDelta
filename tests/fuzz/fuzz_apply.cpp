/**
 * @file fuzz_apply.cpp
 * @brief libFuzzer target: the core's apply entry points on the NOR-flash test
 *        port, built with the default features and LZ4.
 *
 * Input: [options u8][base_len u16 LE][base][patch]
 *
 *   options bit 0  recompute the patch's trailer CRC, so that mutations reach
 *                  the header, metadata and record checks
 *   options bit 1  write block 8 instead of 1
 *   options bit 2  lenient (SPI-NOR-like) flash
 *   options bit 3  also apply the patch with tmd_apply() from a staged source,
 *                  on a fresh device, in pieces of 1, 7, 64 or 1025 bytes
 *                  (bits 4-5); it must return the same status and leave the
 *                  same bytes in both slots as the apply from memory
 *
 * The base goes into slot A (cut to the input and the 16 KiB slot) and the
 * patch is applied from memory. Any of these aborts, which the fuzzer reports:
 *   - apply_checked() finds the source slot changed or written, a sector
 *     erased twice, or the active slot moved on failure (harness_common.h);
 *   - the port refused a flash call (unaligned, out of range, or programming
 *     a block twice on strict flash);
 *   - a status outside tmd_status_t;
 *   - success, but the new active slot does not match the patch's target
 *     length and digest;
 *   - with bit 3, the staged apply read outside the patch, or ended
 *     differently from the apply from memory.
 * Sanitizers report memory and undefined-behaviour errors.
 *
 * Built with -DTMD_FUZZ_STANDALONE it has a main() that runs each file named
 * on the command line once, to replay a corpus without libFuzzer.
 *
 * License: Apache-2.0
 */
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "tinymldelta.h"
#include "tmd_port_nor.h"
#include "harness_common.h"

#if !TMD_FEAT_CRC32
#error "fuzz_apply needs TMD_FEAT_CRC32"
#endif

namespace {

const uint32_t kSlot = 16384;
const uint32_t kPieces[4] = {1, 7, 64, 1025};

void require(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "fuzz_apply: %s\n", what);
    abort();
  }
}

uint32_t le32(const unsigned char* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 3) return 0;
  const uint8_t options = data[0];
  size_t base_len = (size_t)data[1] | ((size_t)data[2] << 8);
  if (base_len > size - 3) base_len = size - 3;
  if (base_len > kSlot) base_len = kSlot;
  const uint8_t* base = data + 3;
  std::vector<unsigned char> patch(base + base_len, data + size);
  if ((options & 1u) != 0 && patch.size() >= 4) {
    uint32_t crc = g_nor_crc32(patch.data(), patch.size() - 4);
    for (size_t i = 0; i < 4; ++i) {
      patch[patch.size() - 4 + i] = (unsigned char)(crc >> (8 * i));
    }
  }

  tmd_nor_config cfg;
  cfg.slot_size = kSlot;
  cfg.write_block = (options & 2u) != 0 ? 8u : 1u;
  cfg.lenient = (options & 4u) != 0;
  tmd_nor_setup(cfg, base, base_len, nullptr, 0);

  g_source.piece = 0;
  int st = apply_checked(patch.data(), patch.size(), kSlot, kWritesAny);
  require(st >= 0, "slot checks failed (above)");
  require(st < kStatusCount, "the core returned an unknown status");
  require(tmd_nor_get_stats().rejected == 0, "the port refused a flash call (above)");
  if (st == TMD_STATUS_OK) {
    /* A default build applies only COPY/ADD patches, whose digest is CRC-32 (algo 1). */
    require(patch.size() >= 48, "applied a patch shorter than its header");
    const uint32_t target_len = le32(patch.data() + 8);
    require(target_len <= kSlot, "applied a target larger than the slot");
    require(g_nor_crc32(slot_bytes(active_slot()), target_len) == le32(patch.data() + 44),
            "applied, but the slot does not match the target digest");
  }

  if ((options & 8u) != 0) {
    /* Both slots are adjacent in the simulated device. */
    std::vector<unsigned char> device(slot_bytes(0), slot_bytes(0) + 2 * kSlot);
    const uint8_t active = active_slot();
    tmd_nor_setup(cfg, base, base_len, nullptr, 0);
    g_source.piece = kPieces[(options >> 4) & 3u];
    int staged = apply_checked(patch.data(), patch.size(), kSlot, kWritesAny);
    g_source.piece = 0;
    require(staged >= 0, "staged: slot or source checks failed (above)");
    require(tmd_nor_get_stats().rejected == 0, "staged: the port refused a flash call");
    require(staged == st, "staged: a different status from the apply from memory");
    require(active_slot() == active, "staged: a different active slot");
    require(memcmp(device.data(), slot_bytes(0), device.size()) == 0,
            "staged: different slot bytes from the apply from memory");
  }
  return 0;
}

#ifdef TMD_FUZZ_STANDALONE
int main(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    std::vector<unsigned char> input = read_file(argv[i]);
    LLVMFuzzerTestOneInput(input.data(), input.size());
  }
  printf("fuzz_apply: %d inputs replayed\n", argc - 1);
  return 0;
}
#endif
