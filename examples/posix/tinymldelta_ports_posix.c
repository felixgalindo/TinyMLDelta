/**
 * @file tinymldelta_ports_posix.c
 * @brief TinyMLDelta ports implementation on top of a flash.bin file.
 *
 * This file implements the TinyMLDelta platform ports API using a simple
 * POSIX file-backed "flash" image (flash.bin) and a small text file
 * (active_slot.txt) to track which slot is currently active.
 *
 * Author: Felix Galindo
 * License: Apache-2.0
 *
 * -----------------------------------------------------------------------------
 * OVERVIEW
 * -----------------------------------------------------------------------------
 *
 *  - flash.bin
 *      Represents NOR flash as a flat binary file.
 *      The layout is described by flash_layout.h (g_layout).
 *
 *  - active_slot.txt
 *      A one-byte text file storing '0' or '1' to indicate which slot is
 *      currently active. The TinyMLDelta runtime uses this to determine
 *      the "source" slot (A or B) and which slot to patch into. It is
 *      replaced atomically (temporary file, then rename), as the flip
 *      contract in tinymldelta_ports.h requires.
 *
 * This POSIX port is purely for demos and tests; real MCU ports should
 * enforce flash geometry, erase block sizes, alignment rules, and wear
 * leveling as required by the underlying hardware.
 *
 * -----------------------------------------------------------------------------
 */

#define _POSIX_C_SOURCE 200809L /* fileno, fsync, open */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>

#include "tinymldelta_ports.h"
#include "flash_layout.h"

/* -------------------------------------------------------------------------- */
/* Global state for POSIX-backed flash + active-slot tracking                 */
/* -------------------------------------------------------------------------- */

/* Path to the flash image (flash.bin), configured by tmd_posix_set_flash_path. */
static const char* g_flash_path = NULL;
/* File handle used for all flash read/write/erase operations. */
static FILE* g_flash_fp = NULL;
/* Path to the active-slot marker file (e.g., active_slot.txt). */
static const char* g_active_slot_path = NULL;

/* -------------------------------------------------------------------------- */
/* Internal helpers                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Ensure g_flash_fp is open and ready for I/O.
 *
 * If flash.bin does not exist yet, it is created. For this POSIX demo we rely
 * on examples/posix/make_flash.py to size and initialize the file, so we do
 * not attempt to grow it or enforce size here.
 *
 * @return 0 on success, -1 on failure.
 */
static int ensure_flash_open(void) {
  if (!g_flash_path) {
    return -1;
  }
  if (!g_flash_fp) {
    /* Try to open existing flash.bin for read/write. */
    g_flash_fp = fopen(g_flash_path, "r+b");
    if (!g_flash_fp) {
      /* If it does not exist, create a new one. Caller (demo) is responsible
       * for making sure it has the right size and contents. */
      g_flash_fp = fopen(g_flash_path, "w+b");
      if (!g_flash_fp) {
        return -1;
      }
    }
  }
  return 0;
}

/* -------------------------------------------------------------------------- */
/* Flash operations                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Erase a region of flash by writing 0xFF bytes.
 *
 * This is a simple model of NOR flash erase behavior. It does not enforce
 * sector boundaries or erase block size; it simply overwrites the requested
 * range with 0xFF.
 */
static bool posix_flash_erase(uint32_t addr, uint32_t len) {
  if (ensure_flash_open() != 0) {
    return false;
  }
  if (fseek(g_flash_fp, (long)addr, SEEK_SET) != 0) {
    return false;
  }

  uint8_t buf[256];
  memset(buf, 0xFF, sizeof(buf));

  while (len > 0) {
    uint32_t chunk = (len > (uint32_t)sizeof(buf)) ? (uint32_t)sizeof(buf) : len;
    if (fwrite(buf, 1, chunk, g_flash_fp) != chunk) {
      return false;
    }
    len -= chunk;
  }
  fflush(g_flash_fp);
  return true;
}

/**
 * @brief Write a range of bytes into flash.bin.
 *
 * No alignment or wear-leveling is modeled here; this is a straight file
 * write used for the POSIX TinyMLDelta demo.
 */
static bool posix_flash_write(uint32_t addr, const void* src, uint32_t len) {
  if (ensure_flash_open() != 0) {
    return false;
  }
  if (fseek(g_flash_fp, (long)addr, SEEK_SET) != 0) {
    return false;
  }
  if (fwrite(src, 1, len, g_flash_fp) != len) {
    return false;
  }
  fflush(g_flash_fp);
  return true;
}

/**
 * @brief Read a range of bytes from flash.bin.
 */
static bool posix_flash_read(uint32_t addr, void* dst, uint32_t len) {
  if (ensure_flash_open() != 0) {
    return false;
  }
  if (fseek(g_flash_fp, (long)addr, SEEK_SET) != 0) {
    return false;
  }
  if (fread(dst, 1, len, g_flash_fp) != len) {
    return false;
  }
  return true;
}

/* -------------------------------------------------------------------------- */
/* CRC32 (software)                                                           */
/* -------------------------------------------------------------------------- */

#if TMD_FEAT_CRC32
/**
 * @brief Very small software CRC32 implementation (not optimized).
 *
 * This is sufficient for the POSIX demo and keeps the runtime fully
 * self-contained. Real firmware may wire this to a hardware CRC engine
 * or a more optimized library implementation.
 */
static uint32_t crc32_sw(const void* buf, size_t len) {
  const uint8_t* p = (const uint8_t*)buf;
  uint32_t crc = 0xFFFFFFFFu;

  for (size_t i = 0; i < len; ++i) {
    crc ^= p[i];
    for (int b = 0; b < 8; ++b) {
      uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}
#endif /* TMD_FEAT_CRC32 */

/* -------------------------------------------------------------------------- */
/* Active slot tracking (active_slot.txt)                                     */
/* -------------------------------------------------------------------------- */

/**
 * @brief Return which slot is currently active (0 or 1).
 *
 * The active slot is stored as a single character ('0' or '1') in
 * g_active_slot_path. If the file does not exist or cannot be read,
 * slot 0 is assumed to be active.
 */
static uint8_t posix_get_active_slot(void) {
  if (!g_active_slot_path) {
    return 0;
  }
  FILE* f = fopen(g_active_slot_path, "rb");
  if (!f) {
    return 0;
  }
  int c = fgetc(f);
  fclose(f);
  if (c == '1') {
    return 1;
  }
  return 0;
}

/**
 * @brief Flush the directory that holds path, so a rename in it is durable.
 */
static bool sync_parent_dir(const char* path) {
  char dir[1024];
  const char* slash = strrchr(path, '/');
  size_t len = slash ? (size_t)(slash - path) : 0u;
  if (!slash) {
    dir[0] = '.';
    len = 1u;
  } else if (len == 0u) {
    dir[0] = '/'; /* "/name": the root directory */
    len = 1u;
  } else if (len < sizeof(dir)) {
    memcpy(dir, path, len);
  } else {
    return false;
  }
  dir[len] = '\0';
  int fd = open(dir, O_RDONLY);
  if (fd < 0) {
    return false;
  }
  bool ok = fsync(fd) == 0;
  return (close(fd) == 0) && ok;
}

/**
 * @brief Persist the active slot index (0 or 1) into active_slot.txt.
 *
 * Meets the flip contract in tinymldelta_ports.h:
 *   1. flash.bin is synced first, so the new slot is on disk before the
 *      marker points at it;
 *   2. the new value goes to a temporary file, which is synced and then
 *      renamed over the marker. rename() replaces the file atomically, so
 *      after a power loss the marker holds the old value or the new one;
 *   3. the directory is synced, so the rename itself is on disk before this
 *      returns true.
 * On macOS fsync() hands the data to the drive but does not flush the
 * drive's own cache (that takes fcntl(F_FULLFSYNC)), so there "on disk"
 * holds against a crash of the OS, not a power cut.
 */
static bool posix_set_active_slot(uint8_t idx) {
  char tmp[1024];
  if (!g_active_slot_path) {
    return false;
  }
  if (g_flash_fp && (fflush(g_flash_fp) != 0 || fsync(fileno(g_flash_fp)) != 0)) {
    return false;
  }
  int n = snprintf(tmp, sizeof(tmp), "%s.tmp", g_active_slot_path);
  if (n < 0 || (size_t)n >= sizeof(tmp)) {
    return false;
  }
  FILE* f = fopen(tmp, "wb");
  if (!f) {
    return false;
  }
  bool ok = fputc(idx ? '1' : '0', f) != EOF && fflush(f) == 0 && fsync(fileno(f)) == 0;
  ok = (fclose(f) == 0) && ok;
  if (!ok || rename(tmp, g_active_slot_path) != 0) {
    remove(tmp);
    return false;
  }
  return sync_parent_dir(g_active_slot_path);
}

/* -------------------------------------------------------------------------- */
/* Logging (optional)                                                         */
/* -------------------------------------------------------------------------- */

#if TMD_FEAT_LOG
#include <stdarg.h>

/**
 * @brief Simple logger that prints to stderr.
 *
 * TinyMLDelta core calls this via TMD_LOG(...) when TMD_FEAT_LOG is enabled.
 */
static void posix_log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
}
#endif /* TMD_FEAT_LOG */

/* -------------------------------------------------------------------------- */
/* TinyMLDelta ports + layout accessors                                       */
/* -------------------------------------------------------------------------- */

/**
 * @brief Global ports instance used by TinyMLDelta core on POSIX.
 */
static tmd_ports_t g_ports = {
  .flash_erase = posix_flash_erase,
  .flash_write = posix_flash_write,
  .flash_read  = posix_flash_read,
#if TMD_FEAT_CRC32
  .crc32 = crc32_sw,
#endif
#if TMD_FEAT_SHA256
  .sha256_init   = NULL,
  .sha256_update = NULL,
  .sha256_final  = NULL,
#endif
#if TMD_FEAT_AES_CMAC
  .cmac_verify = NULL,
#endif
  .get_active_slot = posix_get_active_slot,
  .set_active_slot = posix_set_active_slot,
#if TMD_FEAT_LOG
  .log = posix_log,
#endif
};

/**
 * @brief Return the active ports implementation for this platform.
 */
const tmd_ports_t* tmd_ports(void) {
  return &g_ports;
}

/**
 * @brief Return the flash layout in use (slots and write-block size).
 */
const tmd_layout_t* tmd_layout(void) {
  return &g_layout;
}

/* -------------------------------------------------------------------------- */
/* POSIX-specific helpers used by demo_apply.c                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief Configure the path to the POSIX flash image (flash.bin).
 *
 * The demo app calls this once before invoking TinyMLDelta APIs.
 */
void tmd_posix_set_flash_path(const char* path) {
  g_flash_path = path;
}

/**
 * @brief Configure the path to the active-slot marker file.
 */
void tmd_posix_set_active_slot_path(const char* path) {
  g_active_slot_path = path;
}
