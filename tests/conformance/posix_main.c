/**
 * @file posix_main.c
 * @brief Runs the port-conformance check (tmd_conformance.c) on the POSIX
 *        example port (examples/posix/tinymldelta_ports_posix.c).
 *
 *   conformance_posix <flash.bin> <active_slot.txt>
 *   conformance_posix --persist <1|2|3> <flash.bin> <active_slot.txt>
 *
 * flash.bin must already have the port's size (examples/posix/make_flash.py);
 * the check overwrites both slots in it and rewrites the marker file.
 * --persist runs one stage of the flip-across-reset check; each run is a new
 * process, which here stands for a reset.
 * Prints the report; exits with the number of failed checks (0 = conforms),
 * or 2 on a usage error.
 *
 * License: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "tmd_conformance.h"

void tmd_posix_set_flash_path(const char* path);
void tmd_posix_set_active_slot_path(const char* path);

static void print_line(const char* line) { printf("%s\n", line); }

int main(int argc, char** argv) {
  int stage = 0;
  if (argc == 5 && strcmp(argv[1], "--persist") == 0 && argv[2][0] >= '1' &&
      argv[2][0] <= '3' && argv[2][1] == '\0') {
    stage = argv[2][0] - '0';
    argv += 2;
    argc -= 2;
  }
  if (argc != 3) {
    fprintf(stderr, "usage: %s [--persist 1|2|3] <flash.bin> <active_slot.txt>\n",
            argv[0]);
    return 2;
  }
  tmd_posix_set_flash_path(argv[1]);
  tmd_posix_set_active_slot_path(argv[2]);
  return stage != 0 ? tmd_conformance_persist(stage, print_line)
                    : tmd_conformance_run(print_line);
}
