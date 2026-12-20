/**
 * @file demo_apply.c
 * @brief TinyMLDelta POSIX demo: apply a .tmd patch to a simulated flash image.
 *
 * This is a small command-line utility used by the POSIX demo environment.
 *
 * It demonstrates how an embedded device would:
 *   1) Keep a received patch in storage (here a file, on a device a flash
 *      staging partition)
 *   2) Hand the core a read callback for it, with tmd_apply(), so the core
 *      reads the patch in pieces and it never has to fit in RAM
 *   3) Let the core update the inactive flash slot safely
 *   4) Have the core flip the active slot only if all checks pass
 *
 * The "flash" is just a file (flash.bin), and the active slot index is stored
 * in a small companion file (active_slot.txt). These are provided by the
 * POSIX port (tinymldelta_ports_posix.c).
 *
 * Usage:
 *      ./demo_apply flash.bin patch.tmd
 */

#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

#include "tinymldelta.h"
#include "tinymldelta_ports.h"

/*
 * These functions are implemented in tinymldelta_ports_posix.c.
 *
 * They configure:
 *   - Where the simulated flash storage is (flash.bin)
 *   - Where the POSIX port stores/reads the "active slot" index
 *
 * The TinyMLDelta runtime calls the port layer when it needs to:
 *   - read/erase/write flash
 *   - update active slot
 *   - print log messages (when built with TMD_FEAT_LOG=1)
 */
void tmd_posix_set_flash_path(const char* path);
void tmd_posix_set_active_slot_path(const char* path);

/**
 * @brief tmd_patch_src_t.read over the patch file (ctx is its FILE*).
 *
 * Returns the bytes read, or 0 on an error, which stops the apply with
 * TMD_STATUS_ERR_FLASH. A device reads its staging partition the same way.
 */
static uint32_t read_patch(void* ctx, uint32_t off, uint8_t* dst, uint32_t len) {
  FILE* f = (FILE*)ctx;
  if (fseek(f, (long)off, SEEK_SET) != 0) return 0;
  return (uint32_t)fread(dst, 1, len, f);
}

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr,
            "Usage: %s flash.bin patch.tmd\n"
            "Example:\n"
            "    ./demo_apply flash.bin patch.tmd\n",
            argv[0]);
    return 1;
  }

  const char* flash_path = argv[1];
  const char* patch_path = argv[2];

  /*
   * Tell the POSIX port where the simulated flash file lives.
   * The TinyMLDelta core will read/write flash via the tmd_ports_t interface.
   */
  tmd_posix_set_flash_path(flash_path);

  /*
   * The POSIX demo stores the "active slot index" in a small text file.
   * This mimics how a bootloader might store slot state in NVM.
   */
  tmd_posix_set_active_slot_path("active_slot.txt");

  struct stat info;
  FILE* f = fopen(patch_path, "rb");
  if (!f || stat(patch_path, &info) != 0 || (uint64_t)info.st_size > UINT32_MAX) {
    fprintf(stderr, "Failed to open patch file: %s\n", patch_path);
    if (f) fclose(f);
    return 1;
  }

  /*
   * Apply the patch, read through read_patch().
   *
   * Internally, TinyMLDelta will:
   *   - Read the patch header and check the whole-patch CRC-32
   *   - Validate compatibility guardrails (arena, ABI, opset, IO schema)
   *   - Check the base digest of the active slot
   *   - Write to the inactive slot
   *   - Read it back and check the target digest
   *   - Atomically flip active slot on success
   */
  tmd_patch_src_t src = {read_patch, f, (uint32_t)info.st_size};
  tmd_status_t st = tmd_apply(&src);
  fclose(f);

  if (st != TMD_STATUS_OK) {
    fprintf(stderr, "Patch apply failed with status %d\n", (int)st);
    return 2;
  }

  fprintf(stdout, "Patch applied successfully.\n");
  return 0;
}
