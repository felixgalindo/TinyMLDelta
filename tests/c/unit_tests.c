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
#define TMD_FEAT_OPSET_LIST     1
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

/* ---- patch readers ------------------------------------------------------- */

/* A reader over n bytes of memory, as tmd_apply_patch_from_memory() makes. */
typedef struct {
  tmd_mem_t m;
  tmd_patch_src_t src;
  tmd_rd_t r;
} mem_reader_t;

static tmd_rd_t* mem_reader(mem_reader_t* mr, const uint8_t* p, uint32_t n) {
  mr->m.p = p;
  mr->src.read = tmd_mem_read;
  mr->src.ctx = &mr->m;
  mr->src.len = n;
  tmd_rd_init(&mr->r, &mr->src);
  return &mr->r;
}

/* A source over g_pd that returns at most g_piece bytes a read. Read number
 * g_fail_at fails; with g_over every read claims one byte more than asked. */
static const uint8_t* g_pd;
static uint32_t g_piece, g_reads, g_fail_at;
static bool g_over;
static uint32_t piece_read(void* ctx, uint32_t off, uint8_t* dst, uint32_t len) {
  (void)ctx;
  g_reads++;
  if (g_fail_at != 0 && g_reads == g_fail_at) return 0;
  if (g_over) return len + 1u;
  uint32_t n = (len < g_piece) ? len : g_piece;
  memcpy(dst, g_pd + off, n);
  return n;
}

static void piece_source(tmd_patch_src_t* src, const uint8_t* p, uint32_t n,
                         uint32_t piece) {
  g_pd = p;
  g_piece = piece;
  g_reads = g_fail_at = 0;
  g_over = false;
  src->read = piece_read;
  src->ctx = NULL;
  src->len = n;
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
  uint8_t buf[TMD_SCRATCH_SZ];

  memcpy(g_flash + 5, "123456789", 9); /* the CRC-32 check value */
  CHECK(tmd_flash_crc32(&P, 5, 9, buf, &crc) == TMD_STATUS_OK && crc == 0xCBF43926u,
        "flash_crc32 check value");

  /* 3000 bytes span three scratch-buffer reads: same CRC as computed at once */
  for (uint32_t i = 0; i < 3000; ++i) g_flash[i] = (uint8_t)(i * 7u + 3u);
  uint32_t ref = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < 3000; ++i) {
    ref ^= g_flash[i];
    for (int k = 0; k < 8; ++k) ref = (ref >> 1) ^ (0xEDB88320u & (0u - (ref & 1u)));
  }
  CHECK(tmd_flash_crc32(&P, 0, 3000, buf, &crc) == TMD_STATUS_OK &&
            crc == (ref ^ 0xFFFFFFFFu),
        "flash_crc32 across scratch reads");
  CHECK(tmd_flash_crc32(&P, 8000, 1000, buf, &crc) == TMD_STATUS_ERR_FLASH,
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
  uint8_t wbuf[TMD_SCRATCH_SZ];
  w.buf = wbuf;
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
static bool varint_is(const uint8_t* b, uint32_t n, uint32_t want, uint32_t want_off) {
  mem_reader_t mr;
  tmd_rd_t* r = mem_reader(&mr, b, n);
  uint32_t v = 0;
  return tmd_rd_varint(r, &v) && v == want && r->pos == want_off;
}
static bool varint_bad(const uint8_t* b, uint32_t n) {
  mem_reader_t mr;
  uint32_t v = 0;
  return !tmd_rd_varint(mem_reader(&mr, b, n), &v);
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

  /* The reader's end bounds the read, whatever follows in the patch. */
  mem_reader_t mr;
  tmd_rd_t* r = mem_reader(&mr, v16384, 3);
  uint32_t v = 0;
  r->end = 2;
  CHECK(!tmd_rd_varint(r, &v) && !r->failed, "varint does not read past end");
}

static void test_reader(void) {
  uint8_t data[300];
  for (uint32_t i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)(i * 7u + 1u);
  tmd_patch_src_t src;
  tmd_rd_t r;
  uint8_t out[300];
  uint8_t b = 0;
  uint32_t v = 0;

  /* Pieces of 3 bytes: single bytes, a long copy past the buffer, a skip and
   * a little-endian value all see the patch's bytes in order. */
  piece_source(&src, data, sizeof(data), 3);
  tmd_rd_init(&r, &src);
  bool ok = true;
  for (uint32_t i = 0; i < 10u; ++i) ok = ok && tmd_rd_u8(&r, &b) && b == data[i];
  CHECK(ok, "reader bytes, from reads of 3 bytes");
  CHECK(tmd_rd_take(&r, out, 200) && memcmp(out, data + 10, 200) == 0 && r.pos == 210,
        "reader take, across reads and the buffer");
  CHECK(tmd_rd_skip(&r, 50) && tmd_rd_le(&r, 4, &v) && v == tmd_le32(data + 260),
        "reader skip, then a little-endian u32");
  r.end = 266;
  CHECK(tmd_rd_take(&r, out, 2) && !tmd_rd_take(&r, out, 1) && !r.failed &&
            tmd_rd_status(&r) == TMD_STATUS_ERR_HDR,
        "reader take stops at end: malformed (ERR_HDR), not a failed read");
  CHECK(!tmd_rd_u8(&r, &b) && !tmd_rd_skip(&r, 1) && r.pos == 266,
        "reader byte and skip stop at end");

  /* A position before the buffer is read again. */
  r.pos = 1;
  r.end = sizeof(data);
  CHECK(tmd_rd_u8(&r, &b) && b == data[1], "reader seek back");

  /* The whole-patch CRC in pieces equals the CRC of the bytes in memory. */
  piece_source(&src, data, sizeof(data), 5);
  tmd_rd_init(&r, &src);
  uint32_t crc = 0xFFFFFFFFu;
  CHECK(tmd_rd_crc32(&r, &crc) && crc == tmd_crc32_update(0xFFFFFFFFu, data, 300) &&
            r.pos == 300,
        "reader crc32 over reads of 5 bytes");

  /* A read the source fails: ERR_FLASH, not ERR_HDR. */
  piece_source(&src, data, sizeof(data), 3);
  g_fail_at = 2;
  tmd_rd_init(&r, &src);
  ok = tmd_rd_u8(&r, &b) && tmd_rd_u8(&r, &b) && tmd_rd_u8(&r, &b);
  CHECK(ok && !tmd_rd_u8(&r, &b) && r.failed && tmd_rd_status(&r) == TMD_STATUS_ERR_FLASH,
        "reader reports a failed read");
  piece_source(&src, data, sizeof(data), 3);
  g_fail_at = 1;
  tmd_rd_init(&r, &src);
  CHECK(!tmd_rd_take(&r, out, 100) && r.failed, "reader take reports a failed read");

  /* A source that claims more bytes than asked is a failed read. */
  piece_source(&src, data, sizeof(data), 3);
  g_over = true;
  tmd_rd_init(&r, &src);
  CHECK(!tmd_rd_u8(&r, &b) && r.failed, "reader rejects a read longer than asked");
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
  uint8_t wbuf[TMD_SCRATCH_SZ];
  w.buf = wbuf;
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

/* Decode an LZ4 block held in memory. */
static int lz4_decode(const uint8_t* blk, uint32_t n, uint8_t* dst, uint32_t cap) {
  mem_reader_t mr;
  return tmd_lz4_decode(mem_reader(&mr, blk, n), dst, cap);
}

static void test_lz4_literals(void) {
  uint8_t dst[64];
  uint8_t blk[] = {0x50, 'H', 'e', 'l', 'l', 'o'}; /* token litlen=5, literals */
  int n = lz4_decode(blk, sizeof(blk), dst, sizeof(dst));
  CHECK(n == 5 && memcmp(dst, "Hello", 5) == 0, "lz4 literals-only");
}

static void test_lz4_match(void) {
  uint8_t dst[64];
  /* literals "AB", then match offset=2 len=4 -> "ABABAB" */
  uint8_t blk[] = {0x20, 'A', 'B', 0x02, 0x00};
  int n = lz4_decode(blk, sizeof(blk), dst, sizeof(dst));
  CHECK(n == 6 && memcmp(dst, "ABABAB", 6) == 0, "lz4 back-reference match");

  /* The same block from a source that returns one byte a read. */
  tmd_patch_src_t src;
  tmd_rd_t r;
  piece_source(&src, blk, sizeof(blk), 1);
  tmd_rd_init(&r, &src);
  n = tmd_lz4_decode(&r, dst, sizeof(dst));
  CHECK(n == 6 && memcmp(dst, "ABABAB", 6) == 0, "lz4 match, read one byte at a time");
}

static void test_lz4_overflow_rejected(void) {
  uint8_t dst[3];
  uint8_t blk[] = {0x50, 'H', 'e', 'l', 'l', 'o'}; /* needs 5, cap 3 */
  CHECK(lz4_decode(blk, sizeof(blk), dst, sizeof(dst)) < 0,
        "lz4 output-overflow rejected");
  uint8_t big[64];
  /* A literal length of 15 + 255 + 255 + ... grows past the cap before the
   * block ends. */
  uint8_t ext[] = {0xF0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
  CHECK(lz4_decode(ext, sizeof(ext), big, sizeof(big)) < 0,
        "lz4 length extension past the cap rejected");
  uint8_t cut[] = {0x50, 'H', 'e'}; /* five literals announced, two present */
  CHECK(lz4_decode(cut, sizeof(cut), big, sizeof(big)) < 0,
        "lz4 truncated literals rejected");
  uint8_t far[] = {0x10, 'A', 0x02, 0x00}; /* offset 2 with one byte decoded */
  CHECK(lz4_decode(far, sizeof(far), big, sizeof(big)) < 0,
        "lz4 offset before the block start rejected");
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

/* Parse n bytes of metadata held in memory. */
static tmd_status_t parse_meta(const uint8_t* buf, uint16_t n, tmd_meta_state_t* m) {
  mem_reader_t mr;
  return tmd_parse_meta(mem_reader(&mr, buf, n), m);
}

static void test_parse_meta(void) {
  static const uint8_t len_of[5] = {0, 4, 2, 4, 4}; /* value length of tags 1-4 */
  const uint8_t val[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  uint8_t buf[64] = {0};
  uint16_t n;
  tmd_meta_state_t m;

  CHECK(parse_meta(buf, 0, &m) == TMD_STATUS_OK && m.present == 0, "meta empty");

  for (uint8_t tag = 1; tag <= 4; tag++) {
    const uint8_t len = len_of[tag];
    n = 0;
    put_tlv(buf, &n, tag, val, len);
    CHECK(parse_meta(buf, n, &m) == TMD_STATUS_OK && m.present == TMD_META_BIT(tag),
          "meta standard tag at its length");
    n = 0;
    put_tlv(buf, &n, tag, val, (uint8_t)(len - 1u));
    CHECK(parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR,
          "meta standard tag one byte short");
    n = 0;
    put_tlv(buf, &n, tag, val, (uint8_t)(len + 1u));
    CHECK(parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR,
          "meta standard tag one byte long");
    n = 0;
    put_tlv(buf, &n, tag, val, 0);
    CHECK(parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR, "meta standard tag, empty value");
    n = 0;
    put_tlv(buf, &n, tag, val, len);
    put_tlv(buf, &n, tag, val, len);
    CHECK(parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR, "meta standard tag twice");
  }

  n = 0;
  put_u32(buf, &n, TMD_META_REQ_ARENA_BYTES, 0x11223344u);
  put_u16(buf, &n, TMD_META_TFLM_ABI, 0x0102u);
  put_u32(buf, &n, TMD_META_OPSET_HASH, 0xa1b2c3d4u);
  put_u32(buf, &n, TMD_META_IO_HASH, 0x01020304u);
  CHECK(parse_meta(buf, n, &m) == TMD_STATUS_OK && m.present == 0x1eu &&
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
  CHECK(parse_meta(buf, n, &m) == TMD_STATUS_OK &&
            m.present == (TMD_META_BIT(5) | TMD_META_BIT(31)),
        "meta unknown and vendor tags skipped, tags below 32 recorded");

  n = 0;
  put_u16(buf, &n, TMD_META_TFLM_ABI, 3);
  buf[n++] = 0x05; /* a tag with no length byte */
  CHECK(parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR, "meta ends inside a TLV header");

  n = 0;
  put_tlv(buf, &n, 0x05, val, 4);
  CHECK(parse_meta(buf, (uint16_t)(n - 1u), &m) == TMD_STATUS_ERR_HDR,
        "meta value runs past meta_len");

  n = 0;
  put_u32(buf, &n, TMD_META_REQ_ARENA_BYTES, 7);
  CHECK(parse_meta(buf, (uint16_t)(n - 1u), &m) == TMD_STATUS_ERR_HDR,
        "meta standard value runs past meta_len");

  /* Read through a source that fails part-way: ERR_FLASH. */
  tmd_patch_src_t src;
  tmd_rd_t r;
  piece_source(&src, buf, n, 1);
  g_fail_at = 4;
  tmd_rd_init(&r, &src);
  CHECK(tmd_parse_meta(&r, &m) == TMD_STATUS_ERR_FLASH, "meta read failure");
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
  if (parse_meta(buf, n, &m) != TMD_STATUS_OK) return TMD_STATUS_ERR_HDR;
  return tmd_check_guardrails(&m);
}

static void test_guardrails(void) {
  const uint32_t arena = (uint32_t)TMD_FIRMWARE_ARENA_BYTES;
  const uint32_t abi = (uint32_t)TMD_FIRMWARE_TFLM_ABI;
  const uint8_t none[1] = {0};
  tmd_meta_state_t m;
  CHECK(parse_meta(none, 0, &m) == TMD_STATUS_OK &&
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

/* ---- operator list (TMD_FEAT_OPSET_LIST) -------------------------------- */

/* The firmware in these tests runs CONV_2D (3) up to version 5,
 * FULLY_CONNECTED (9) up to version 12, and operator 0x0102 at version 1. */
static uint32_t g_op_calls;
static bool op_supported(uint16_t code, uint8_t version) {
  g_op_calls++;
  return (code == 3u && version <= 5u) || (code == 9u && version <= 12u) ||
         (code == 0x0102u && version == 1u);
}

/* Appends an OPSET_LIST TLV: count entries of [code u16][version u8]. */
static void put_ops(uint8_t* buf, uint16_t* n, const uint16_t* codes,
                    const uint8_t* versions, uint8_t count) {
  uint8_t val[3 * 8];
  for (uint8_t i = 0; i < count; ++i) {
    val[3 * i] = (uint8_t)codes[i];
    val[3 * i + 1] = (uint8_t)(codes[i] >> 8);
    val[3 * i + 2] = versions[i];
  }
  put_tlv(buf, n, TMD_META_OPSET_LIST, val, (uint8_t)(3u * count));
}

/* Parses n bytes of metadata through a source that returns at most piece
 * bytes a read (read number fail_at fails, 0 for none), then checks the
 * patch's operator list against P. INTERNAL if the check moved the reader. */
static tmd_status_t ops_check(const tmd_ports_t* P, const uint8_t* buf, uint16_t n,
                              uint32_t piece, uint32_t fail_at) {
  tmd_patch_src_t src;
  tmd_rd_t r;
  tmd_meta_state_t m;
  piece_source(&src, buf, n, piece);
  g_fail_at = fail_at;
  tmd_rd_init(&r, &src);
  tmd_status_t st = tmd_parse_meta(&r, &m);
  if (st != TMD_STATUS_OK) return st;
  const uint32_t pos = r.pos;
  const uint32_t end = r.end;
  g_op_calls = 0;
  st = tmd_check_ops(P, &r, &m);
  if (r.pos != pos || r.end != end) return TMD_STATUS_ERR_INTERNAL;
  return st;
}

static void test_opset_list(void) {
  const uint16_t codes[3] = {3, 9, 0x0102};
  const uint8_t ok_v[3] = {5, 12, 1};
  uint8_t buf[64];
  uint16_t n = 0;
  tmd_meta_state_t m;
  tmd_ports_t P;
  memset(&P, 0, sizeof(P));
  P.op_supported = op_supported;

  /* The tag's form: a whole number of 3-byte entries, at most once. */
  for (uint8_t count = 0; count <= 3u; ++count) {
    n = 0;
    put_ops(buf, &n, codes, ok_v, count);
    CHECK(parse_meta(buf, n, &m) == TMD_STATUS_OK &&
              m.present == TMD_META_BIT(TMD_META_OPSET_LIST),
          "ops list of 0 to 3 entries parsed");
  }
  const uint8_t val[4] = {3, 0, 1, 9};
  for (uint8_t len = 1; len <= 4u; ++len) {
    if (len == 3u) continue;
    n = 0;
    put_tlv(buf, &n, TMD_META_OPSET_LIST, val, len);
    CHECK(parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR,
          "ops list not a whole number of entries");
  }
  n = 0;
  put_ops(buf, &n, codes, ok_v, 1);
  put_ops(buf, &n, codes, ok_v, 1);
  CHECK(parse_meta(buf, n, &m) == TMD_STATUS_ERR_HDR, "ops list twice");

  /* Every operator within the firmware's: accepted, each asked about once. */
  n = 0;
  put_u16(buf, &n, TMD_META_TFLM_ABI, 3);
  put_ops(buf, &n, codes, ok_v, 3);
  put_u32(buf, &n, TMD_META_REQ_ARENA_BYTES, 64);
  CHECK(ops_check(&P, buf, n, 64, 0) == TMD_STATUS_OK && g_op_calls == 3u,
        "ops within the firmware's, codes little-endian");
  CHECK(ops_check(&P, buf, n, 1, 0) == TMD_STATUS_OK && g_op_calls == 3u,
        "ops within the firmware's, staged in pieces of 1");

  /* An operator the firmware did not link. */
  const uint16_t more[3] = {3, 22, 9};
  const uint8_t more_v[3] = {1, 1, 1};
  n = 0;
  put_ops(buf, &n, more, more_v, 3);
  CHECK(ops_check(&P, buf, n, 64, 0) == TMD_STATUS_ERR_GUARDRAIL,
        "ops: an operator the firmware lacks");
  CHECK(ops_check(&P, buf, n, 1, 0) == TMD_STATUS_ERR_GUARDRAIL,
        "ops: an operator the firmware lacks, staged in pieces of 1");

  /* An operator at a newer version than the firmware runs. */
  const uint8_t new_v[3] = {5, 13, 1};
  n = 0;
  put_ops(buf, &n, codes, new_v, 3);
  CHECK(ops_check(&P, buf, n, 64, 0) == TMD_STATUS_ERR_GUARDRAIL,
        "ops: a version newer than the firmware's");

  /* No list, or an empty one: nothing to check. */
  n = 0;
  put_u16(buf, &n, TMD_META_TFLM_ABI, 3);
  CHECK(ops_check(&P, buf, n, 64, 0) == TMD_STATUS_OK && g_op_calls == 0u,
        "ops: a patch without the list is not checked");
  n = 0;
  put_ops(buf, &n, codes, ok_v, 0);
  CHECK(ops_check(&P, buf, n, 64, 0) == TMD_STATUS_OK && g_op_calls == 0u,
        "ops: an empty list");

  /* A list and no hook in the port: refused, as nothing can vouch for it. */
  n = 0;
  put_ops(buf, &n, codes, ok_v, 1);
  P.op_supported = NULL;
  CHECK(ops_check(&P, buf, n, 64, 0) == TMD_STATUS_ERR_GUARDRAIL,
        "ops: a list and no op_supported hook");
  P.op_supported = op_supported;

  /* The parse skips the list's value, so in pieces of 1 its first byte is the
   * third read; failing that read fails the check. */
  CHECK(ops_check(&P, buf, n, 1, 3) == TMD_STATUS_ERR_FLASH,
        "ops: a read failure in the list");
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
  CHECK(tmd_verify_sig(&P, NULL, 4) == TMD_STATUS_ERR_SIGNATURE,
        "verify_sig rejects a patch not in memory (tmd_apply), fail-closed");
}

int main(void) {
  test_range_ok();
  test_flash_crc32();
  test_writer();
  test_varint();
  test_reader();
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
  test_opset_list();
  test_verify_sig();
  printf("\nC unit tests: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
