/**
 * @file fault_harness.cpp
 * @brief Adversarial tests through the real core on the NOR-flash test port:
 *        every corruption of a valid patch, and power loss at every flash call.
 *
 *   fault_harness <mode> [options] <base.bin> <patch.tmd> <target.bin> <slot_size>
 *
 * The patch must turn base into target. Each mode first applies it unchanged
 * and checks the result, then runs every case of the mode on a fresh device:
 *
 *   bit-flips          each single-bit flip of the patch must be rejected before
 *                      anything is erased or programmed (the trailer CRC)
 *   bit-flips-recrc    the same flips with the trailer CRC recomputed, so they
 *                      reach the header, metadata and record checks: each must
 *                      be rejected, or build exactly the target
 *   truncations        the patch cut to every shorter length: rejected before
 *                      anything is erased or programmed
 *   truncations-recrc  the patch body cut to every shorter length and given a
 *                      new trailer CRC: rejected, or exactly the target
 *   power-fail         power lost during each erase, program and set_active_slot
 *                      call in turn, once with the call not done and once torn
 *                      (ports/tmd_port_nor.h). After the loss the active slot
 *                      must hold exactly the base, or the target if the new
 *                      marker was written; applying the patch again, as after
 *                      the reset, must leave exactly the target active (a
 *                      patch whose target starts with its base is applied
 *                      again after the flip; others are refused).
 *
 * Options: --write-block N, --lenient, --old FILE, as for core_apply_harness.
 *
 * Every apply also gets the slot checks of apply_checked() (harness_common.h):
 * the source slot's bytes and sectors are untouched, no sector is erased twice,
 * and the active slot flips only on success. And the port must never refuse a
 * flash call (unaligned, out of range, or a block programmed twice): a
 * rejection is only right when the core itself rejected the patch. "Exactly the target" means the
 * patch's target_len equals the target's length and the slot holds its bytes.
 *
 * Prints one summary line with the count of each status. Exit 0 when every
 * case held, 1 otherwise (the first failures on stderr), 2 on a usage or I/O
 * error. Needs a core built with TMD_FEAT_CRC32.
 *
 * License: Apache-2.0
 */
#include <csetjmp>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "tinymldelta.h"
#include "tmd_port_nor.h"
#include "harness_common.h"

#if !TMD_FEAT_CRC32
#error \
    "fault_harness needs TMD_FEAT_CRC32: the corruption modes recompute the trailer CRC"
#endif

namespace {

typedef std::vector<unsigned char> Bytes;

struct Setup {
  tmd_nor_config cfg;
  Bytes base;
  Bytes target;
  Bytes old;
  bool has_old = false;
  size_t slot = 0;
};

struct Tally {
  const char* mode = "";
  const char* how = ""; /* power-fail: how the call that lost power ended */
  size_t cases = 0;
  size_t failures = 0;
  size_t by_status[kStatusCount] = {};
};

const int kPowerLost = -2;
const char* const kRefused = "the port refused a flash call (above)";
const size_t kShownFailures = 5;

void fail(Tally& t, size_t index, const char* why) {
  if (t.failures < kShownFailures) {
    fprintf(stderr, "%s case %zu%s: %s\n", t.mode, index, t.how, why);
  }
  t.failures++;
}

/* Count a status the core returned; false for one it should never return. */
bool count_status(Tally& t, size_t index, int st) {
  if (st < 0 || st >= kStatusCount) {
    fail(t, index, "the core returned an unknown status");
    return false;
  }
  t.by_status[st]++;
  return true;
}

void reset_device(const Setup& s, const tmd_nor_config& cfg) {
  tmd_nor_setup(cfg, s.base.data(), s.base.size(), s.has_old ? s.old.data() : nullptr,
                s.old.size());
}

uint32_t le32(const unsigned char* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

/* Append the trailer: the CRC-32 of every byte before it. */
void append_crc(Bytes& p) {
  uint32_t crc = g_nor_crc32(p.data(), p.size());
  for (int i = 0; i < 4; ++i) p.push_back((unsigned char)(crc >> (8 * i)));
}

/* The active slot holds exactly the target that `patch` describes. */
bool holds_target(const Setup& s, const Bytes& patch) {
  const size_t kTargetLenAt = 8; /* header offset of target_len (docs/wire-format.md) */
  if (patch.size() < kTargetLenAt + 4 ||
      le32(patch.data() + kTargetLenAt) != (uint32_t)s.target.size()) {
    return false;
  }
  return memcmp(slot_bytes(active_slot()), s.target.data(), s.target.size()) == 0;
}

/*
 * Apply one corrupted patch on a fresh device. With `early` it must be
 * rejected before any erase or program call; otherwise it may also apply, but
 * only to exactly the target.
 */
void corrupt_case(const Setup& s, const Bytes& patch, bool early, size_t index,
                  Tally& t) {
  reset_device(s, s.cfg);
  int st =
      apply_checked(patch.data(), patch.size(), s.slot, early ? kWritesNone : kWritesAny);
  t.cases++;
  if (st < 0) return fail(t, index, "slot checks failed (above)");
  if (tmd_nor_get_stats().rejected != 0) return fail(t, index, kRefused);
  if (!count_status(t, index, st) || st != TMD_STATUS_OK) return;
  if (early) return fail(t, index, "applied; expected a rejection before any write");
  if (!holds_target(s, patch))
    return fail(t, index, "applied, but not exactly the target");
}

void bit_flips(const Setup& s, const Bytes& patch, bool recrc, Tally& t) {
  /* The CRC-32 in base_chk (header bytes 12 to 15, docs/wire-format.md): a flip
   * there is a wrong base, refused before any write even when the patch CRC
   * is recomputed. */
  const size_t kBaseCrcAt = 12;
  for (size_t bit = 0; bit < patch.size() * 8; ++bit) {
    Bytes p(patch);
    p[bit / 8] ^= (unsigned char)(1u << (bit % 8));
    if (recrc) {
      p.resize(p.size() - 4);
      append_crc(p);
    }
    bool in_base_crc = bit / 8 >= kBaseCrcAt && bit / 8 < kBaseCrcAt + 4;
    corrupt_case(s, p, !recrc || in_base_crc, bit, t);
  }
}

void truncations(const Setup& s, const Bytes& patch, bool recrc, Tally& t) {
  size_t cut_end = recrc ? patch.size() - 4 : patch.size(); /* body, or whole patch */
  for (size_t len = 0; len < cut_end; ++len) {
    Bytes p(patch.begin(), patch.begin() + (std::ptrdiff_t)len);
    if (recrc) append_crc(p);
    corrupt_case(s, p, !recrc, len, t);
  }
}

/*
 * Apply until the simulator cuts the power (kPowerLost) or the core returns.
 * Nothing in this frame changes between setjmp and longjmp.
 */
int apply_until_power_loss(const Bytes& patch) {
  if (setjmp(g_nor_power_jmp) != 0) return kPowerLost;
  return (int)tmd_apply_patch_from_memory(patch.data(), patch.size());
}

/* Power fails during call `at` (torn or not), then the device restarts. */
void power_case(const Setup& s, const Bytes& patch, uint32_t at, bool torn,
                uint32_t flip_at, Tally& t) {
  size_t index = at; /* the call that loses power, counted from 1 */
  t.how = torn ? " (call torn)" : " (call not done)";
  tmd_nor_config cfg = s.cfg;
  cfg.power_fail_at = at;
  cfg.torn = torn;
  reset_device(s, cfg);
  Bytes src_before(slot_bytes(0), slot_bytes(0) + s.slot);
  tmd_nor_stats before = tmd_nor_get_stats();

  int st = apply_until_power_loss(patch);
  t.cases++;
  if (st != kPowerLost) return fail(t, index, "the apply ended before the power failed");
  if (memcmp(src_before.data(), slot_bytes(0), s.slot) != 0) {
    return fail(t, index, "power loss: the source slot was modified");
  }
  if (!nor_sectors_ok(before, tmd_nor_get_stats(), s.slot, 0, kWritesAny)) {
    return fail(t, index, "power loss: sector checks failed (above)");
  }
  if (tmd_nor_get_stats().rejected != 0) return fail(t, index, kRefused);
  /* Only a torn flip (the marker written, the call cut off) changes the slot. */
  bool flipped = active_slot() == 1;
  if (flipped && !(torn && at == flip_at)) {
    return fail(t, index, "power loss: the active slot changed before the flip");
  }
  if (flipped && !holds_target(s, patch)) {
    return fail(t, index, "power loss after the flip: not exactly the target");
  }

  /* Restart and apply the same patch again. If the flip happened, the base
   * digest usually no longer matches the active slot and the patch is refused;
   * but when the target starts with the base, it still matches and the patch
   * is built again into the other slot. Either way the target ends up active. */
  g_nor_cfg.power_fail_at = 0;
  st = apply_checked(patch.data(), patch.size(), s.slot, kWritesAny);
  if (st < 0) return fail(t, index, "reapply: slot checks failed (above)");
  if (tmd_nor_get_stats().rejected != 0) return fail(t, index, kRefused);
  if (!count_status(t, index, st)) return;
  if (!flipped && st != TMD_STATUS_OK) return fail(t, index, "reapply did not succeed");
  /* A refused reapply must not touch slot 0, the previous model. */
  if (st != TMD_STATUS_OK && memcmp(src_before.data(), slot_bytes(0), s.slot) != 0) {
    return fail(t, index, "reapply refused, but it modified the previous model");
  }
  if (!holds_target(s, patch)) {
    return fail(t, index, "after the reapply: not exactly the target");
  }
}

void power_fail(const Setup& s, const Bytes& patch, Tally& t) {
  reset_device(s, s.cfg);
  if (apply_checked(patch.data(), patch.size(), s.slot, kWritesAny) != TMD_STATUS_OK)
    return;
  uint32_t events = tmd_nor_get_stats().events; /* the last one is the flip */
  for (uint32_t at = 1; at <= events; ++at) {
    power_case(s, patch, at, false, events, t);
    power_case(s, patch, at, true, events, t);
  }
}

int usage(const char* prog) {
  fprintf(stderr,
          "usage: %s bit-flips|bit-flips-recrc|truncations|truncations-recrc|power-fail\n"
          "          [--write-block N] [--lenient] [--old FILE] <base.bin> <patch.tmd>\n"
          "          <target.bin> <slot_size>\n",
          prog);
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage(argv[0]);
  Setup s;
  Tally t;
  t.mode = argv[1];
  std::string mode = argv[1];
  int i = 2;
  const char* old_path = nullptr;
  for (; i < argc && strncmp(argv[i], "--", 2) == 0; ++i) {
    std::string opt = argv[i];
    if (opt == "--lenient") {
      s.cfg.lenient = true;
    } else if (opt == "--write-block" && i + 1 < argc) {
      s.cfg.write_block = (uint32_t)strtoul(argv[++i], nullptr, 10);
    } else if (opt == "--old" && i + 1 < argc) {
      old_path = argv[++i];
    } else {
      return usage(argv[0]);
    }
  }
  if (argc - i != 4) return usage(argv[0]);
  s.base = read_file(argv[i]);
  Bytes patch = read_file(argv[i + 1]);
  s.target = read_file(argv[i + 2]);
  s.slot = strtoul(argv[i + 3], nullptr, 10);
  if (old_path) {
    s.old = read_file(old_path);
    s.has_old = true;
  }
  if (s.cfg.write_block == 0 || s.cfg.sector_size % s.cfg.write_block != 0 ||
      s.slot == 0 || s.slot % s.cfg.sector_size != 0 || s.base.size() > s.slot ||
      s.old.size() > s.slot || patch.size() < 4) {
    fprintf(stderr, "bad sizes: write block, sector, slot, base, old model or patch\n");
    return 2;
  }
  s.cfg.slot_size = (uint32_t)s.slot;

  /* The unchanged patch must apply; otherwise no case means anything. */
  reset_device(s, s.cfg);
  int st = apply_checked(patch.data(), patch.size(), s.slot, kWritesAny);
  if (st != TMD_STATUS_OK || !holds_target(s, patch)) {
    fprintf(stderr, "the unchanged patch does not apply to exactly the target (%s)\n",
            st < 0 ? "slot checks" : status_name(st));
    return 1;
  }

  if (mode == "bit-flips" || mode == "bit-flips-recrc") {
    bit_flips(s, patch, mode == "bit-flips-recrc", t);
  } else if (mode == "truncations" || mode == "truncations-recrc") {
    truncations(s, patch, mode == "truncations-recrc", t);
  } else if (mode == "power-fail") {
    power_fail(s, patch, t);
  } else {
    return usage(argv[0]);
  }

  printf("%s: %zu cases, %zu failed;", t.mode, t.cases, t.failures);
  for (int k = 0; k < kStatusCount; ++k) {
    if (t.by_status[k] != 0) printf(" %s %zu", kStatusNames[k], t.by_status[k]);
  }
  printf("\n");
  if (t.cases == 0) {
    fprintf(stderr, "%s: no cases ran\n", t.mode);
    return 1;
  }
  return t.failures == 0 ? 0 : 1;
}
