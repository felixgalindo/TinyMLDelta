/**
 * @file unit_tests.c
 * @brief Per-function unit tests for TinyMLDelta core internals.
 *
 * The core's helpers are `static`, so we #include the core .c directly to reach
 * them. Feature flags and firmware-guardrail constants are #defined first so the
 * gated code (LZ4, COPY/ADD) compiles and the guardrail thresholds are known.
 *
 * License: Apache-2.0
 */
#define TMD_FEAT_LZ4TINY        1
#define TMD_FEAT_COPYADD        1
#define TMD_FEAT_VERIFY_SIG     1
#define TMD_FIRMWARE_OPSET_HASH 0x1234abcdu
#define TMD_ENFORCE_IO_HASH     1
#define TMD_FIRMWARE_IO_HASH    0xdeadbeefu

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "../../runtime/src/tinymldelta_core.c"

/* Linker stubs: the core references these (used only by apply()), which the
 * unit tests never call. */
const tmd_ports_t* tmd_ports(void) { return NULL; }
const tmd_layout_t* tmd_layout(void) { return NULL; }

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) \
  do { \
    if (cond) { \
      g_pass++; \
    } else { \
      g_fail++; \
      printf("  [FAIL] %s\n", (msg)); \
    } \
  } while (0)

/* ---- mock flash ---------------------------------------------------------- */
static uint8_t g_flash[8192];
static bool mock_write(uint32_t addr, const void* src, uint32_t len) {
  if (addr + len > sizeof(g_flash)) return false;
  memcpy(g_flash + addr, src, len);
  return true;
}
static bool mock_read(uint32_t addr, void* dst, uint32_t len) {
  if (addr + len > sizeof(g_flash)) return false;
  memcpy(dst, g_flash + addr, len);
  return true;
}

/* ---- tests ------------------------------------------------------------- */

static void test_range_ok(void) {
  CHECK(tmd_range_ok(0, 100, 100), "range_ok whole slot");
  CHECK(tmd_range_ok(100, 0, 100), "range_ok empty range at the end");
  CHECK(!tmd_range_ok(1, 100, 100), "range_ok one byte past the end");
  CHECK(!tmd_range_ok(101, 0, 100), "range_ok offset past the end");
  CHECK(!tmd_range_ok(0xFFFFFFF0u, 0x10u, 100), "range_ok offset + length wraps to 0");
  CHECK(!tmd_range_ok(0xFFFFFFFFu, 0xFFFFFFFFu, 100), "range_ok both maximal");
}

static void test_flash_crc32(void) {
  tmd_ports_t P;
  memset(&P, 0, sizeof(P));
  P.flash_read = mock_read;
  uint32_t crc = 0;

  memcpy(g_flash + 5, "123456789", 9); /* the CRC-32 check value */
  CHECK(tmd_flash_crc32(&P, 5, 9, &crc) == TMD_STATUS_OK && crc == 0xCBF43926u,
        "flash_crc32 check value");

  /* 3000 bytes span three scratch-buffer reads: same CRC as computed at once */
  for (uint32_t i = 0; i < 3000; ++i) g_flash[i] = (uint8_t)(i * 7u + 3u);
  uint32_t ref = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < 3000; ++i) {
    ref ^= g_flash[i];
    for (int k = 0; k < 8; ++k) ref = (ref >> 1) ^ (0xEDB88320u & (0u - (ref & 1u)));
  }
  CHECK(tmd_flash_crc32(&P, 0, 3000, &crc) == TMD_STATUS_OK && crc == (ref ^ 0xFFFFFFFFu),
        "flash_crc32 across scratch reads");
  CHECK(tmd_flash_crc32(&P, 8000, 1000, &crc) == TMD_STATUS_ERR_FLASH,
        "flash_crc32 read failure");
}

/* Records every write so the writer's output can be checked block by block. */
static uint32_t g_wr_calls, g_wr_unaligned, g_wr_next;
static bool g_wr_backwards;
static bool rec_write(uint32_t addr, const void* src, uint32_t len) {
  g_wr_calls++;
  if (addr % 8 != 0 || len % 8 != 0) g_wr_unaligned++;
  if (addr < g_wr_next) g_wr_backwards = true;
  g_wr_next = addr + len;
  return mock_write(addr, src, len);
}

static void test_writer(void) {
  tmd_ports_t P;
  memset(&P, 0, sizeof(P));
  P.flash_write = rec_write;
  P.flash_read = mock_read;
  memset(g_flash, 0xFF, sizeof(g_flash));
  g_wr_calls = g_wr_unaligned = g_wr_next = 0;
  g_wr_backwards = false;

  uint8_t src[1500];
  for (uint32_t i = 0; i < sizeof(src); ++i) src[i] = (uint8_t)(i * 13u + 1u);
  memcpy(g_flash + 6000, src, 100); /* COPY source */

  tmd_writer_t w;
  w.P = &P;
  w.addr = 16;
  w.fill = 0;
  w.block = 8;
  bool ok = tmd_writer_put(&w, src, 3) && tmd_writer_put(&w, src + 3, 1497) &&
            tmd_writer_copy(&w, 6000, 100) && tmd_writer_finish(&w);
  CHECK(ok, "writer put, copy and finish succeed");
  /* 1600 bytes: one full 1024-byte buffer, then 576 bytes (already whole blocks). */
  CHECK(g_wr_calls == 2, "writer writes whole buffers, then the rest");
  CHECK(g_wr_unaligned == 0, "writer writes only whole, aligned blocks");
  CHECK(!g_wr_backwards, "writer writes in increasing address order");
  CHECK(memcmp(g_flash + 16, src, 1500) == 0 && memcmp(g_flash + 1516, src, 100) == 0,
        "writer output equals its input");

  /* A partial last block is padded with 0xFF. */
  g_wr_calls = g_wr_unaligned = 0;
  memset(g_flash, 0x00, 64);
  w.addr = 0;
  w.fill = 0;
  ok = tmd_writer_put(&w, src, 13) && tmd_writer_finish(&w);
  CHECK(ok && g_wr_calls == 1 && g_wr_unaligned == 0, "writer pads the last block");
  CHECK(memcmp(g_flash, src, 13) == 0 && g_flash[13] == 0xFF && g_flash[15] == 0xFF &&
            g_flash[16] == 0x00,
        "writer pad bytes are 0xFF and stop at the block end");

  /* A failed flash write is reported. */
  P.flash_write = mock_write;
  w.addr = sizeof(g_flash); /* past the mock flash: the write fails */
  w.fill = 0;
  CHECK(tmd_writer_put(&w, src, 8) && !tmd_writer_finish(&w),
        "writer reports a write failure");
}

static void test_rle_decoded_len(void) {
  uint8_t a[] = {3, 'A', 2, 'B'};                 /* AAABB -> 5 */
  CHECK(tmd_rle_decoded_len(a, 4) == 5, "rle_decoded_len basic");
  uint8_t b[] = {0, 'X'};                          /* count 0 => 256 */
  CHECK(tmd_rle_decoded_len(b, 2) == 256, "rle_decoded_len run-of-256");
}

static void test_rle_decode_write(void) {
  tmd_ports_t P;
  memset(&P, 0, sizeof(P));
  P.flash_write = mock_write;
  uint8_t scratch[1024];
  uint8_t in[] = {4, 'A', 3, 'B'};                 /* AAAABBB */
  memset(g_flash, 0, sizeof(g_flash));
  tmd_status_t st = tmd_rle_decode_write(&P, in, 4, scratch, sizeof(scratch), 0);
  CHECK(st == TMD_STATUS_OK, "rle_decode_write status");
  CHECK(memcmp(g_flash, "AAAABBB", 7) == 0, "rle_decode_write output");
}

static void test_lz4_literals(void) {
  uint8_t dst[64];
  uint8_t blk[] = {0x50, 'H', 'e', 'l', 'l', 'o'}; /* token litlen=5, literals */
  int n = tmd_lz4_block_decode(blk, sizeof(blk), dst, sizeof(dst));
  CHECK(n == 5 && memcmp(dst, "Hello", 5) == 0, "lz4 literals-only");
}

static void test_lz4_match(void) {
  uint8_t dst[64];
  /* literals "AB", then match offset=2 len=4 -> "ABABAB" */
  uint8_t blk[] = {0x20, 'A', 'B', 0x02, 0x00};
  int n = tmd_lz4_block_decode(blk, sizeof(blk), dst, sizeof(dst));
  CHECK(n == 6 && memcmp(dst, "ABABAB", 6) == 0, "lz4 back-reference match");
}

static void test_lz4_overflow_rejected(void) {
  uint8_t dst[3];
  uint8_t blk[] = {0x50, 'H', 'e', 'l', 'l', 'o'}; /* needs 5, cap 3 */
  CHECK(tmd_lz4_block_decode(blk, sizeof(blk), dst, sizeof(dst)) < 0,
        "lz4 output-overflow rejected");
}

static void test_guardrails(void) {
  tmd_meta_state_t m;
  memset(&m, 0, sizeof(m));
  CHECK(tmd_check_guardrails(&m) == TMD_STATUS_OK, "guard empty accepts");

  memset(&m, 0, sizeof(m));
  m.req_arena_bytes = TMD_FIRMWARE_ARENA_BYTES + 1;
  CHECK(tmd_check_guardrails(&m) == TMD_STATUS_ERR_GUARDRAIL, "guard arena over");
  m.req_arena_bytes = TMD_FIRMWARE_ARENA_BYTES;
  CHECK(tmd_check_guardrails(&m) == TMD_STATUS_OK, "guard arena at-limit");

  memset(&m, 0, sizeof(m));
  m.tflm_abi = TMD_FIRMWARE_TFLM_ABI + 1;
  CHECK(tmd_check_guardrails(&m) == TMD_STATUS_ERR_GUARDRAIL, "guard abi over");

  memset(&m, 0, sizeof(m));
  m.opset_hash = 0xdeadbeefu;                      /* != firmware opset */
  CHECK(tmd_check_guardrails(&m) == TMD_STATUS_ERR_GUARDRAIL, "guard opset mismatch");
  m.opset_hash = 0x1234abcdu;                      /* == firmware opset */
  CHECK(tmd_check_guardrails(&m) == TMD_STATUS_OK, "guard opset match");

  memset(&m, 0, sizeof(m));
  m.io_hash = 0x11111111u;                         /* != firmware io (enforced) */
  CHECK(tmd_check_guardrails(&m) == TMD_STATUS_ERR_GUARDRAIL, "guard io mismatch");
}

static bool verify_accept(const uint8_t* p, size_t n) {
  (void)p;
  (void)n;
  return true;
}
static bool verify_reject(const uint8_t* p, size_t n) {
  (void)p;
  (void)n;
  return false;
}

static void test_verify_sig(void) {
  tmd_ports_t P;
  uint8_t dummy[4] = {0};
  memset(&P, 0, sizeof(P));               /* no verifier -> fail-closed */
  CHECK(tmd_verify_sig(&P, dummy, 4) == TMD_STATUS_ERR_SIGNATURE,
        "verify_sig no-verifier rejects (fail-closed)");
  P.verify_patch = verify_reject;
  CHECK(tmd_verify_sig(&P, dummy, 4) == TMD_STATUS_ERR_SIGNATURE, "verify_sig reject");
  P.verify_patch = verify_accept;
  CHECK(tmd_verify_sig(&P, dummy, 4) == TMD_STATUS_OK, "verify_sig accept");
}

int main(void) {
  test_range_ok();
  test_flash_crc32();
  test_writer();
  test_rle_decoded_len();
  test_rle_decode_write();
  test_lz4_literals();
  test_lz4_match();
  test_lz4_overflow_rejected();
  test_guardrails();
  test_verify_sig();
  printf("\nC unit tests: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
