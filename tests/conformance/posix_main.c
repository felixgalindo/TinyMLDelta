/**
 * @file posix_main.c
 * @brief Runs the port-conformance check (tmd_conformance.c) on the POSIX
 *        example port (examples/posix/tinymldelta_ports_posix.c).
 *
 *   conformance_posix <flash.bin> <active_slot.txt>
 *
 * flash.bin must already have the port's size (examples/posix/make_flash.py);
 * the check overwrites both slots in it and rewrites the marker file.
 * Prints the report; exits with the number of failed checks (0 = conforms),
 * or 2 on a usage error.
 *
 * License: Apache-2.0
 */
#include <stdio.h>

#include "tmd_conformance.h"

void tmd_posix_set_flash_path(const char* path);
void tmd_posix_set_active_slot_path(const char* path);

static void print_line(const char* line) { printf("%s\n", line); }

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <flash.bin> <active_slot.txt>\n", argv[0]);
    return 2;
  }
  tmd_posix_set_flash_path(argv[1]);
  tmd_posix_set_active_slot_path(argv[2]);
  return tmd_conformance_run(print_line);
}
