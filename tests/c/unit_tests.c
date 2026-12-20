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
#define TMD_FEAT_LEGACY_CHUNKS  1 /* the positional RLE helpers */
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

/* Record varints: unsigned LEB128, at most 5 bytes, shortest form, 32 bits. */
static bool varint_is(const uint8_t* b, size_t n, uint32_t want, size_t want_off) {
  size_t off = 0;
  uint32_t v = 0;
  return tmd_rd_varint(b, n, &off, &v) && v == want && off == want_off;
}
static bool varint_bad(const uint8_t* b, size_t n) {
  size_t off = 0;
  uint32_t v = 0;
  return !tmd_rd_varint(b, n, &off, &v);
}
static void test_varint(void) {
  static const uint8_t v0[] = {0x00}, v127[] = {0x7F}, v128[] = {0x80, 0x01},
                       v16383[] = {0xFF, 0x7F}, v16384[] = {0x80, 0x80, 0x01},
                       vmax[] = {0xFF, 0xFF, 0xFF, 0xFF, 0x0F}, vnext[] = {0x05, 0x99};
  CHECK(varint_is(v0, 1, 0, 1), "varint 0");
  CHECK(varint_is(v127, 1, 127, 1), "varint 127, one byte");
  CHECK(varint_is(v128, 2, 128, 2), "varint 128, two bytes");
  CHECK(varint_is(v16383, 2, 16383, 2), "varint 16383, two bytes");
  CHECK(varint_is(v16384, 3, 16384, 3), "varint 16384, three bytes");
  CHECK(varint_is(vmax, 5, 0xFFFFFFFFu, 5), "varint 2^32 - 1, five bytes");
  CHECK(varint_is(vnext, 2, 5, 1), "varint stops at its last byte");

  static const uint8_t overlong[] = {0x80, 0x00},
                       overlong5[] = {0x81, 0x80, 0x80, 0x80, 0x00},
                       over32[] = {0xFF, 0xFF, 0xFF, 0xFF, 0x1F},
                       six[] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x01}, cut[] = {0x80, 0x80};
  CHECK(varint_bad(overlong, 2), "varint rejects a redundant 0x00 final byte");
  CHECK(varint_bad(overlong5, 5), "varint rejects a five-byte encoding of 1");
  CHECK(varint_bad(over32, 5), "varint rejects a value over 32 bits");
  CHECK(varint_bad(six, 6), "varint rejects more than five bytes");
  CHECK(varint_bad(cut, 2), "varint rejects input that ends inside it");
  CHECK(varint_bad(v0, 0), "varint rejects empty input");

  /* `end` bounds the read, whatever follows in memory. */
  size_t off = 1;
  uint32_t v = 0;
  CHECK(!tmd_rd_varint(v16384, 2, &off, &v), "varint does not read past end");
}

static void test_crc32_memory(void) {
  const uint8_t* s = (const uint8_t*)"123456789";
  CHECK((tmd_crc32_update(0xFFFFFFFFu, s, 9) ^ 0xFFFFFFFFu) == 0xCBF43926u,
        "crc32 of memory, check value");
  uint32_t c = tmd_crc32_update(0xFFFFFFFFu, s, 4);
  CHECK((tmd_crc32_update(c, s + 4, 5) ^ 0xFFFFFFFFu) == 0xCBF43926u,
        "crc32 of memory in two parts");
  CHECK(tmd_crc32_update(0x12345678u, s, 0) == 0x12345678u, "crc32 of nothing");
}

static void test_writer_fill(void) {
  tmd_ports_t P;
  memset(&P, 0, sizeof(P));
  P.flash_write = rec_write;
  memset(g_flash, 0x00, sizeof(g_flash));
  g_wr_calls = g_wr_unaligned = g_wr_next = 0;
  g_wr_backwards = false;

  tmd_writer_t w;
  w.P = &P;
  w.addr = 0;
  w.fill = 0;
  w.block = 8; /* rec_write checks 8-byte alignment */
  static const uint8_t ab[] = {'A', 'B'};
  /* A fill longer than the buffer is split across flushes. */
  bool ok = tmd_writer_put(&w, ab, 2) && tmd_writer_fill(&w, 0x5A, 3000) &&
            tmd_writer_put(&w, ab, 1) && tmd_writer_finish(&w);
  bool body = g_flash[0] == 'A' && g_flash[1] == 'B' && g_flash[3002] == 'A' &&
              g_flash[3003] == 0xFF;
  for (uint32_t i = 2; i < 3002; ++i) body = body && g_flash[i] == 0x5A;
  CHECK(ok && body, "writer fill output");
  CHECK(g_wr_unaligned == 0 && !g_wr_backwards,
        "writer fill writes whole blocks in order");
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

/* ---- metadata ------------------------------------------------------------ */

/* Appends the TLV [tag][len][val] to buf at *n. */
static void put_tlv(uint8_t* buf, uint16_t* n, uint8_t tag, const uint8_t* val,
                    uint8_t len) {
  buf[(*n)++] = tag;
  buf[(*n)++] = len;
  if (len) memcpy(buf + *n, val, len);
  *n = (uint16_t)(*n + len);
}

static void put_u32(uint8_t* buf, uint16_t* n, uint8_t tag, uint32_t v) {
  const uint8_t le[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                         (uint8_t)(v >> 24)};
  put_tlv(buf, n, tag, le, 4);
}

static void put_u16(uint8_t* buf, uint16_t* n, uint8_t tag, uint16_t v) {
  const uint8_t le[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
  put_tlv(buf, n, tag, le, 2);
}

static void test_parse_meta(void) {
  static const uint8_t len_of[5] = {0, 4, 2, 4, 4}; /* value length of tags 1-4 */
  const uint8_t val[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  uint8_t buf[64] = {0};
  uint16_t n;
  tmd_meta_state_t m;

  CHECK(tmd_parse_meta(buf, 0, &m) == TMD_STATUS_OK && m.present == 0, "meta empty");

  for (uint8_t tag = 1; tag <= 4; tag++) {
    const uint8_t len = len_of[tag];
    n = 0;
    put_tlv(buf, &n, tag, val, len);
    CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_OK && m.present == TMD_META_BIT(tag),
          "meta standard tag at its length");
    n = 0;
    put_tlv(buf, &n, tag, val, (uint8_t)(len - 1u));
    CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR,
          "meta standard tag one byte short");
    n = 0;
    put_tlv(buf, &n, tag, val, (uint8_t)(len + 1u));
    CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR,
          "meta standard tag one byte long");
    n = 0;
    put_tlv(buf, &n, tag, val, 0);
    CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR,
          "meta standard tag, empty value");
    n = 0;
    put_tlv(buf, &n, tag, val, len);
    put_tlv(buf, &n, tag, val, len);
    CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR, "meta standard tag twice");
  }

  n = 0;
  put_u32(buf, &n, TMD_META_REQ_ARENA_BYTES, 0x11223344u);
  put_u16(buf, &n, TMD_META_TFLM_ABI, 0x0102u);
  put_u32(buf, &n, TMD_META_OPSET_HASH, 0xa1b2c3d4u);
  put_u32(buf, &n, TMD_META_IO_HASH, 0x01020304u);
  CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_OK && m.present == 0x1eu &&
            m.req_arena_bytes == 0x11223344u && m.tflm_abi == 0x0102u &&
            m.opset_hash == 0xa1b2c3d4u && m.io_hash == 0x01020304u,
        "meta all four standard tags, little-endian values");

  /* Tags the core does not interpret are skipped, at any length and as often
   * as they appear; tags below 32 are recorded for TMD_REQUIRE_META. */
  n = 0;
  put_tlv(buf, &n, 0x05, val, 3);
  put_tlv(buf, &n, 0x05, val, 1);
  put_tlv(buf, &n, 0x1f, val, 0);
  put_tlv(buf, &n, 0x20, val, 2);
  put_tlv(buf, &n, TMD_META_VENDOR_BEGIN, val, 6);
  CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_OK &&
            m.present == (TMD_META_BIT(5) | TMD_META_BIT(31)),
        "meta unknown and vendor tags skipped, tags below 32 recorded");

  n = 0;
  put_u16(buf, &n, TMD_META_TFLM_ABI, 3);
  buf[n++] = 0x05; /* a tag with no length byte */
  CHECK(tmd_parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR,
        "meta ends inside a TLV header");

  n = 0;
  put_tlv(buf, &n, 0x05, val, 4);
  CHECK(tmd_parse_meta(buf, (uint16_t)(n - 1u), &m) == TMD_STATUS_ERR_HDR,
        "meta value runs past meta_len");
}

static void test_required_meta(void) {
  /* Every combination of the four standard tags, as required and as present. */
  int bad = 0;
  for (uint32_t req = 0; req < 16u; req++) {
    for (uint32_t have = 0; have < 16u; have++) {
      const tmd_status_t want = (req & ~have) ? TMD_STATUS_ERR_GUARDRAIL : TMD_STATUS_OK;
      if (tmd_check_required(have << 1, req << 1) != want) bad++;
    }
  }
  CHECK(bad == 0, "required tags: every combination of the four standard tags");
  CHECK(tmd_check_required(TMD_META_BIT(5) | TMD_META_BIT(31),
                           TMD_META_BIT(5) | TMD_META_BIT(31)) == TMD_STATUS_OK,
        "required tags the core does not interpret, present");
  CHECK(tmd_check_required(TMD_META_BIT(5), TMD_META_BIT(31)) == TMD_STATUS_ERR_GUARDRAIL,
        "required tag 31 missing");
}

/* Parses a patch's metadata holding one standard TLV of value v, then applies
 * the guardrails. */
static tmd_status_t guard_one(uint8_t tag, uint32_t v) {
  uint8_t buf[8];
  uint16_t n = 0;
  tmd_meta_state_t m;
  if (tag == TMD_META_TFLM_ABI) {
    put_u16(buf, &n, tag, (uint16_t)v);
  } else {
    put_u32(buf, &n, tag, v);
  }
  if (tmd_parse_meta(buf, n, &m) != TMD_STATUS_OK) return TMD_STATUS_ERR_HDR;
  return tmd_check_guardrails(&m);
}

static void test_guardrails(void) {
  const uint32_t arena = (uint32_t)TMD_FIRMWARE_ARENA_BYTES;
  const uint32_t abi = (uint32_t)TMD_FIRMWARE_TFLM_ABI;
  const uint8_t none[1] = {0};
  tmd_meta_state_t m;
  CHECK(tmd_parse_meta(none, 0, &m) == TMD_STATUS_OK &&
            tmd_check_guardrails(&m) == TMD_STATUS_OK,
        "guard no metadata, nothing required");

  CHECK(guard_one(TMD_META_REQ_ARENA_BYTES, arena + 1u) == TMD_STATUS_ERR_GUARDRAIL,
        "guard arena over");
  CHECK(guard_one(TMD_META_REQ_ARENA_BYTES, arena) == TMD_STATUS_OK,
        "guard arena at the limit");
  CHECK(guard_one(TMD_META_REQ_ARENA_BYTES, 0) == TMD_STATUS_OK, "guard arena 0");

  CHECK(guard_one(TMD_META_TFLM_ABI, abi + 1u) == TMD_STATUS_ERR_GUARDRAIL,
        "guard abi over");
  CHECK(guard_one(TMD_META_TFLM_ABI, abi) == TMD_STATUS_OK, "guard abi at the limit");

  CHECK(guard_one(TMD_META_OPSET_HASH, 0xdeadbeefu) == TMD_STATUS_ERR_GUARDRAIL,
        "guard opset mismatch");
  CHECK(guard_one(TMD_META_OPSET_HASH, 0x1234abcdu) == TMD_STATUS_OK,
        "guard opset match");
  CHECK(guard_one(TMD_META_OPSET_HASH, 0) == TMD_STATUS_ERR_GUARDRAIL,
        "guard opset 0 is compared, not taken as absent");

  CHECK(guard_one(TMD_META_IO_HASH, 0x11111111u) == TMD_STATUS_ERR_GUARDRAIL,
        "guard io mismatch");
  CHECK(guard_one(TMD_META_IO_HASH, 0xdeadbeefu) == TMD_STATUS_OK, "guard io match");
  CHECK(guard_one(TMD_META_IO_HASH, 0) == TMD_STATUS_ERR_GUARDRAIL,
        "guard io 0 is compared, not taken as absent");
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
  test_varint();
  test_crc32_memory();
  test_writer_fill();
  test_rle_decoded_len();
  test_rle_decode_write();
  test_lz4_literals();
  test_lz4_match();
  test_lz4_overflow_rejected();
  test_parse_meta();
  test_required_meta();
  test_guardrails();
  test_verify_sig();
  printf("\nC unit tests: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
