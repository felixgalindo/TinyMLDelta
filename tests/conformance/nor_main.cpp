/**
 * @file nor_main.cpp
 * @brief Runs the port-conformance check (tmd_conformance.c) on the NOR-flash
 *        test port, as a port author would on their device.
 *
 *   conformance_nor [--write-block N] [--lenient] [--no-crc32] [--defect NAME]
 *
 * --no-crc32 leaves out the optional crc32 hook, as a port may.
 *
 * --defect gives the port one fault, to show that the check finds it:
 *   erase-noop     flash_erase returns true but erases nothing
 *   write-short    flash_write leaves the last byte of each call unwritten
 *   read-offset    flash_read reads from one byte past the address
 *   crc-wrong      crc32 returns a wrong value
 *   active-bad     get_active_slot returns 2
 *   flip-noop      set_active_slot returns true but changes nothing
 *   slots-differ   slot B is one sector smaller than slot A
 *   block-odd      the layout reports a write block of 3
 *
 * Prints the report; exits with the number of failed checks (0 = conforms),
 * or 2 on a usage error.
 *
 * License: Apache-2.0
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#define TMD_NOR_NO_EXPORTS /* this file exports tmd_ports() and tmd_layout() */
#include "tmd_conformance.h"
#include "tmd_port_nor.h"

namespace {

const uint32_t kSlot = 65536;
std::string g_defect;
bool g_no_crc32 = false;
tmd_ports_t g_ports;
tmd_layout_t g_layout;

bool erase_noop(uint32_t, uint32_t) { return true; }

bool write_short(uint32_t addr, const void* src, uint32_t len) {
  /* Program the call's blocks, but leave its last byte erased. */
  static uint8_t buf[4096];
  if (len == 0 || len > sizeof(buf)) return g_nor_write(addr, src, len);
  memcpy(buf, src, len);
  buf[len - 1] = 0xFF;
  return g_nor_write(addr, buf, len);
}

bool read_offset(uint32_t addr, void* dst, uint32_t len) {
  return g_nor_read(addr + 1u, dst, len);
}

uint32_t crc_wrong(const void* buf, size_t len) { return g_nor_crc32(buf, len) ^ 1u; }
uint8_t active_bad(void) { return 2; }
bool flip_noop(uint8_t) { return true; }

void print_line(const char* line) { printf("%s\n", line); }

}  // namespace

extern "C" const tmd_ports_t* tmd_ports(void) { return &g_ports; }
extern "C" const tmd_layout_t* tmd_layout(void) { return &g_layout; }

int main(int argc, char** argv) {
  tmd_nor_config cfg;
  cfg.slot_size = kSlot;
  for (int i = 1; i < argc; ++i) {
    std::string opt = argv[i];
    if (opt == "--lenient") {
      cfg.lenient = true;
    } else if (opt == "--no-crc32") {
      g_no_crc32 = true;
    } else if (opt == "--write-block" && i + 1 < argc) {
      cfg.write_block = (uint32_t)strtoul(argv[++i], nullptr, 10);
    } else if (opt == "--defect" && i + 1 < argc) {
      g_defect = argv[++i];
    } else {
      fprintf(stderr,
              "usage: %s [--write-block N] [--lenient] [--no-crc32] [--defect NAME]\n",
              argv[0]);
      return 2;
    }
  }
  if (cfg.write_block == 0 || cfg.sector_size % cfg.write_block != 0) {
    fprintf(stderr, "the write block must divide the sector size\n");
    return 2;
  }
  tmd_nor_setup(cfg, nullptr, 0, nullptr, 0);
  g_ports = g_nor_ports;
  g_layout = g_nor_layout;
  if (g_no_crc32) g_ports.crc32 = nullptr;

  if (g_defect == "erase-noop") {
    g_ports.flash_erase = erase_noop;
  } else if (g_defect == "write-short") {
    g_ports.flash_write = write_short;
  } else if (g_defect == "read-offset") {
    g_ports.flash_read = read_offset;
  } else if (g_defect == "crc-wrong") {
    g_ports.crc32 = crc_wrong;
  } else if (g_defect == "active-bad") {
    g_ports.get_active_slot = active_bad;
  } else if (g_defect == "flip-noop") {
    g_ports.set_active_slot = flip_noop;
  } else if (g_defect == "slots-differ") {
    g_layout.slotB.size -= cfg.sector_size;
  } else if (g_defect == "block-odd") {
    g_layout.write_block = 3;
  } else if (!g_defect.empty()) {
    fprintf(stderr, "unknown defect %s\n", g_defect.c_str());
    return 2;
  }
  return tmd_conformance_run(print_line);
}
