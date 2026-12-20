/**
 * @file tinymldelta_core.c
 * @brief TinyMLDelta — Generic patch applier using platform ports.
 * @author Felix Galindo
 * @license Apache-2.0
 */

#include <string.h>
#include "tinymldelta.h"
#include "tinymldelta_config.h"
#include "tinymldelta_internal.h"
#include "tinymldelta_ports.h"

#if TMD_FEAT_LOG
#define TMD_LOG(...) \
  do { \
    const tmd_ports_t* tmd_log_ports_ = tmd_ports(); \
    if (tmd_log_ports_ && tmd_log_ports_->log) tmd_log_ports_->log(__VA_ARGS__); \
  } while (0)
#else
#define TMD_LOG(...) \
  do { \
  } while (0)
#endif

/* The positional path decodes RLE straight to flash (TMD_USE_RLE); ADD
 * records decode RLE into the slot writer. Both use the LZ4 block decoder. */
#define TMD_USE_RLE     (TMD_FEAT_LEGACY_CHUNKS && TMD_FEAT_RLE)
#define TMD_USE_REC_RLE (TMD_FEAT_COPYADD && TMD_FEAT_RLE)

/* Fixed sizes from the wire format (tinymldelta_internal.h). */
#define TMD_HDR_LEN       ((uint32_t)sizeof(tmd_hdr_t))       /* 80 */
#define TMD_CHUNK_HDR_LEN ((uint32_t)sizeof(tmd_chunk_hdr_t)) /* 8 */
#define TMD_CHK_LEN       32u /* each digest field; CRC-32 uses its first 4 bytes */

#if TMD_READ_SZ < 1
#error "TMD_READ_SZ must be at least 1"
#endif

/**
 * @brief True when [off, off + len) lies within [0, size).
 *
 * Written so that nothing can wrap: a record with @p off near UINT32_MAX must
 * fail here, not pass because off + len overflowed to a small number.
 */
static bool tmd_range_ok(uint32_t off, uint32_t len, uint32_t size) {
  return off <= size && len <= size - off;
}

/* --------------------------------------------------------------------------
 *  Patch reader
 * -------------------------------------------------------------------------- */

/**
 * @brief Buffered reader over a patch source (tmd_patch_src_t).
 *
 * Consumes the patch from @c pos on, and nothing at or past @c end, which the
 * caller moves to bound a region (the metadata, the records, one LZ4 block).
 * Every byte goes through @c buf, which each source read refills from @c pos;
 * the source may return fewer bytes than asked. Bytes are consumed one at a
 * time, which keeps the code small; the source is still read up to
 * TMD_READ_SZ bytes at a time.
 *
 * Every function returns false when it would consume past @c end (a
 * malformed patch) or the source fails a read, which also sets @c failed;
 * tmd_rd_status() tells the two apart.
 */
typedef struct {
  const tmd_patch_src_t* src;
  uint32_t pos;  /**< patch offset of the next byte to consume */
  uint32_t end;  /**< nothing at or past this offset is consumed; <= src->len */
  uint32_t at;   /**< patch offset of buf[0] */
  uint32_t have; /**< bytes held in buf */
  bool failed;   /**< the source failed a read */
  uint8_t buf[TMD_READ_SZ];
} tmd_rd_t;

static void tmd_rd_init(tmd_rd_t* r, const tmd_patch_src_t* src) {
  r->src = src;
  r->pos = 0;
  r->end = src->len;
  r->at = 0;
  r->have = 0;
  r->failed = false;
}

/** @brief ERR_FLASH if the source failed a read, otherwise ERR_HDR. */
static tmd_status_t tmd_rd_status(const tmd_rd_t* r) {
  return r->failed ? TMD_STATUS_ERR_FLASH : TMD_STATUS_ERR_HDR;
}

/** @brief One source read of 1 to @p len bytes at pos into @p dst; 0 if it failed. */
static uint32_t tmd_rd_source(tmd_rd_t* r, uint8_t* dst, uint32_t len) {
  uint32_t got = r->src->read(r->src->ctx, r->pos, dst, len);
  if (got == 0u || got > len) {
    TMD_LOG("TinyMLDelta: patch read failed at %lu (asked %lu, got %lu)\n",
            (unsigned long)r->pos, (unsigned long)len, (unsigned long)got);
    r->failed = true;
    return 0u;
  }
  return got;
}

/**
 * @brief Consume the byte at pos. When buf does not hold it, refill buf from
 *        pos with one source read of up to TMD_READ_SZ bytes.
 */
static bool tmd_rd_u8(tmd_rd_t* r, uint8_t* out) {
  if (r->pos >= r->end) return false;
  uint32_t i = r->pos - r->at; /* wraps when pos < at, failing the test below */
  if (i >= r->have) {
    uint32_t want = r->src->len - r->pos;
    if (want > TMD_READ_SZ) want = TMD_READ_SZ;
    r->at = r->pos;
    r->have = tmd_rd_source(r, r->buf, want);
    if (r->have == 0u) return false;
    i = 0;
  }
  /* buf[i] is among the bytes the source's read() reported copying, which the
   * analyzer cannot see. */
  /* NOLINTNEXTLINE(clang-analyzer-core.uninitialized.Assign) */
  *out = r->buf[i];
  r->pos++;
  return true;
}

/** @brief Little-endian unsigned of @p n bytes (1 to 4). */
static bool tmd_rd_le(tmd_rd_t* r, uint32_t n, uint32_t* out) {
  uint32_t v = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint8_t b = 0;
    if (!tmd_rd_u8(r, &b)) return false;
    v |= (uint32_t)b << (8u * i);
  }
  *out = v;
  return true;
}

static bool tmd_rd_skip(tmd_rd_t* r, uint32_t n) {
  if (n > r->end - r->pos) return false;
  r->pos += n;
  return true;
}

#if TMD_FEAT_COPYADD || TMD_FEAT_LZ4TINY
/** @brief Copy the next @p n bytes to @p dst. */
static bool tmd_rd_take(tmd_rd_t* r, uint8_t* dst, uint32_t n) {
  for (uint32_t i = 0; i < n; ++i) {
    if (!tmd_rd_u8(r, &dst[i])) return false;
  }
  return true;
}
#endif

/**
 * @brief The patch header's fields, read one by one (tmd_hdr_t gives the
 *        layout). Each digest keeps its first 4 bytes, the CRC-32.
 *        tmd_read_head() fills them in this order.
 */
typedef struct {
  uint32_t v;
  uint32_t algo;
  uint32_t chunks_n;
  uint32_t base_len;
  uint32_t target_len;
  uint32_t base_crc;
  uint32_t target_crc;
  uint32_t meta_len;
  uint32_t flags;
} tmd_head_t;

/** @brief Read the header's fields, in order, little-endian. */
static bool tmd_read_head(tmd_rd_t* r, tmd_head_t* h) {
  /* Bytes in each tmd_head_t field, from v to flags. */
  static const uint8_t width[9] = {1, 1, 2, 4, 4, 4, 4, 2, 2};
  uint32_t f[9];
  for (uint32_t i = 0; i < 9u; ++i) {
    /* After base_crc and after target_crc: the rest of that digest field. */
    if ((i == 6u || i == 7u) && !tmd_rd_skip(r, TMD_CHK_LEN - 4u)) return false;
    if (!tmd_rd_le(r, width[i], &f[i])) return false;
  }
  h->v = f[0];
  h->algo = f[1];
  h->chunks_n = f[2];
  h->base_len = f[3];
  h->target_len = f[4];
  h->base_crc = f[5];
  h->target_crc = f[6];
  h->meta_len = f[7];
  h->flags = f[8];
  return true;
}

/** @brief tmd_patch_src_t.read over a patch in memory (ctx is a tmd_mem_t). */
typedef struct {
  const uint8_t* p;
} tmd_mem_t;

/* cppcheck-suppress constParameterCallback ; tmd_patch_src_t.read takes a void* ctx */
static uint32_t tmd_mem_read(void* ctx, uint32_t off, uint8_t* dst, uint32_t len) {
  memcpy(dst, ((const tmd_mem_t*)ctx)->p + off, len);
  return len;
}

/**
 * @brief In-memory view of parsed metadata TLVs.
 */
typedef struct {
  uint32_t present; /**< TMD_META_BIT(tag) for each tag below 32 in the patch */
  uint32_t req_arena_bytes;
  uint32_t opset_hash;
  uint32_t io_hash;
  uint16_t tflm_abi;
#if TMD_FEAT_OPSET_LIST
  uint32_t ops_at; /**< patch offset of the OPSET_LIST value */
  uint8_t ops_len; /**< its length in bytes */
#endif
} tmd_meta_state_t;

/**
 * @brief Simple RLE decode: [count][byte], count==0 => 256.
 *
 * Format:
 *   [c0][v0][c1][v1]...
 *
 * Where:
 *   - c == 0 encodes run length 256.
 *   - Otherwise, run length == c (1..255).
 */
#if TMD_USE_RLE
/** @brief Decoded length of an RLE payload (scan only, no output buffer). */
static uint32_t tmd_rle_decoded_len(const uint8_t* in, uint32_t in_len) {
  uint32_t o = 0;
  uint32_t i = 0;
  while (i + 1u < in_len) {            /* pairs of [count][value] */
    uint8_t count = in[i];
    i += 2u;
    o += (count == 0) ? 256u : (uint32_t)count;
  }
  return o;
}

/**
 * @brief Decode an RLE payload and write it to flash in <= @p cap windows.
 *
 * Streams the decode so an arbitrarily large RLE chunk needs only @p cap bytes
 * of RAM (the shared scratch buffer), not the full decoded size. A run that
 * does not fit the current window is split across flushes.
 *
 * @return ::TMD_STATUS_OK on success, ::TMD_STATUS_ERR_FLASH on a write failure.
 */
static tmd_status_t tmd_rle_decode_write(const tmd_ports_t* P, const uint8_t* in,
                                         uint32_t in_len, uint8_t* scratch, uint32_t cap,
                                         uint32_t dst_addr) {
  uint32_t i = 0;
  uint32_t o = 0;        /* bytes buffered in scratch  */
  uint32_t written = 0;  /* bytes already flushed       */

  TMD_LOG("TinyMLDelta: RLE stream decode (in_len=%lu cap=%lu)\n", (unsigned long)in_len,
          (unsigned long)cap);

  while (i + 1u < in_len) {
    uint8_t count = in[i++];
    uint8_t val = in[i++];
    uint32_t run = (count == 0) ? 256u : (uint32_t)count;
    while (run > 0) {
      if (o == cap) {                /* flush full window */
        if (!P->flash_write(dst_addr + written, scratch, o)) return TMD_STATUS_ERR_FLASH;
        written += o;
        o = 0;
      }
      uint32_t space = cap - o;
      uint32_t n = (run < space) ? run : space;
      memset(scratch + o, val, n);
      o += n;
      run -= n;
    }
  }
  if (o > 0) {                       /* flush tail */
    if (!P->flash_write(dst_addr + written, scratch, o)) return TMD_STATUS_ERR_FLASH;
  }
  return TMD_STATUS_OK;
}
#endif /* TMD_USE_RLE */

#if TMD_FEAT_LZ4TINY
/** Decode window for one LZ4 block (a positional chunk or an ADD record). */
static uint8_t tmd_lz4_window[TMD_LZ4_WINDOW];

/**
 * @brief Add an LZ4 length's extension bytes (255 means another follows) to
 *        *len; false at the block end, or once *len passes @p cap.
 */
static bool tmd_lz4_len(tmd_rd_t* r, uint32_t* len, uint32_t cap) {
  uint8_t b = 0;
  do {
    if (!tmd_rd_u8(r, &b)) return false;
    *len += b;
    if (*len > cap) return false; /* longer than any block may decode to */
  } while (b == 255u);
  return true;
}

/**
 * @brief Decode one LZ4 block (raw, no frame): the bytes from r->pos to r->end.
 *
 * Standard LZ4 block format: a sequence of [token][literals][offset][match].
 * Back-references point within @p dst, so each PatchGen LZ4 chunk or record is
 * an independent block that decodes to at most @p cap (TMD_LZ4_WINDOW) bytes:
 * no flash reads, and the compressed block is never held in RAM, only read
 * through @p r.
 *
 * Lengths are capped as their extension bytes add up (tmd_lz4_len) and
 * compared by subtraction, so a long run of 255 bytes cannot wrap a 32-bit
 * sum past the bounds.
 *
 * @return decoded byte count, or -1 for a malformed block, one that decodes
 *         past @p cap, or a failed read (r->failed).
 */
static int tmd_lz4_decode(tmd_rd_t* r, uint8_t* dst, uint32_t cap) {
  uint32_t dp = 0;
  while (r->pos < r->end) {
    uint8_t token = 0;
    if (!tmd_rd_u8(r, &token)) return -1;
    uint32_t lit = (uint32_t)token >> 4;
    if (lit == 15u && !tmd_lz4_len(r, &lit, cap)) return -1;
    if (lit > cap - dp || !tmd_rd_take(r, dst + dp, lit)) return -1;
    dp += lit;
    if (r->pos >= r->end) break; /* last sequence: literals only */

    uint32_t offset = 0;
    if (!tmd_rd_le(r, 2u, &offset) || offset == 0u || offset > dp) return -1;
    uint32_t match = token & 0x0Fu;
    if (match == 15u && !tmd_lz4_len(r, &match, cap)) return -1;
    match += 4u; /* LZ4 minmatch */
    if (match > cap - dp) return -1;
    uint32_t mp = dp - offset;
    for (uint32_t i = 0; i < match; ++i) dst[dp++] = dst[mp++]; /* overlap ok */
  }
  return (int)dp;
}
#endif /* TMD_FEAT_LZ4TINY */

#if TMD_FEAT_CRC32
/**
 * @brief Update a zlib CRC-32 register with @p n bytes.
 *
 * Start from 0xFFFFFFFF and invert the result. Bitwise, so it needs no table
 * and no port hook.
 */
static uint32_t tmd_crc32_update(uint32_t crc, const uint8_t* p, size_t n) {
  while (n-- > 0u) {
    crc ^= *p++;
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc;
}
#endif

#if TMD_FEAT_COPYADD

/**
 * @brief Append-only slot writer.
 *
 * Collects output in a RAM buffer and hands the port only whole write blocks,
 * at increasing addresses, into a slot erased beforehand, so each block is
 * programmed once (roadmap 1.10). The buffer is written out when full; the
 * last block is padded with 0xFF, the erased value.
 */
typedef struct {
  const tmd_ports_t* P;
  uint32_t addr;  /**< flash address of buf[0] */
  uint32_t fill;  /**< bytes held in buf */
  uint32_t block; /**< write-block size; divides TMD_SCRATCH_SZ */
  uint8_t* buf;   /**< TMD_SCRATCH_SZ bytes, the caller's work buffer */
} tmd_writer_t;

/** @brief Free bytes at buf + fill, writing the buffer out first if it is full. */
static bool tmd_writer_room(tmd_writer_t* w, uint32_t* room) {
  if (w->fill == TMD_SCRATCH_SZ) {
    if (!w->P->flash_write(w->addr, w->buf, TMD_SCRATCH_SZ)) return false;
    w->addr += TMD_SCRATCH_SZ;
    w->fill = 0;
  }
  *room = TMD_SCRATCH_SZ - w->fill;
  return true;
}

#if TMD_FEAT_LZ4TINY
/** @brief Append @p len bytes from RAM (a decoded LZ4 block). */
static bool tmd_writer_put(tmd_writer_t* w, const uint8_t* src, uint32_t len) {
  while (len > 0) {
    uint32_t n = 0;
    if (!tmd_writer_room(w, &n)) return false;
    if (n > len) n = len;
    memcpy(w->buf + w->fill, src, n);
    w->fill += n;
    src += n;
    len -= n;
  }
  return true;
}
#endif

/** @brief Append the next @p len bytes of the patch, copied from the reader's buffer. */
static bool tmd_writer_take(tmd_writer_t* w, tmd_rd_t* r, uint32_t len) {
  while (len > 0) {
    uint32_t n = 0;
    if (!tmd_writer_room(w, &n)) return false;
    if (n > len) n = len;
    if (!tmd_rd_take(r, w->buf + w->fill, n)) return false;
    w->fill += n;
    len -= n;
  }
  return true;
}

/** @brief Append @p len bytes of flash at @p addr, read straight into the buffer. */
static bool tmd_writer_copy(tmd_writer_t* w, uint32_t addr, uint32_t len) {
  while (len > 0) {
    uint32_t n = 0;
    if (!tmd_writer_room(w, &n)) return false;
    if (n > len) n = len;
    if (!w->P->flash_read(addr, w->buf + w->fill, n)) return false;
    w->fill += n;
    addr += n;
    len -= n;
  }
  return true;
}

#if TMD_USE_REC_RLE
/** @brief Append @p len copies of @p val (one RLE run). */
static bool tmd_writer_fill(tmd_writer_t* w, uint8_t val, uint32_t len) {
  while (len > 0) {
    uint32_t n = 0;
    if (!tmd_writer_room(w, &n)) return false;
    if (n > len) n = len;
    memset(w->buf + w->fill, val, n);
    w->fill += n;
    len -= n;
  }
  return true;
}
#endif

/** @brief Pad the last block with 0xFF and write out what is buffered. */
static bool tmd_writer_finish(tmd_writer_t* w) {
  uint32_t tail = w->fill % w->block;
  if (tail != 0) {
    memset(w->buf + w->fill, 0xFF, w->block - tail);
    w->fill += w->block - tail;
  }
  if (w->fill == 0) return true;
  if (!w->P->flash_write(w->addr, w->buf, w->fill)) return false;
  w->addr += w->fill;
  w->fill = 0;
  return true;
}

/**
 * @brief Start a writer at the inactive slot and erase the slot.
 *
 * @param write_block The port's write-block size (tmd_layout_t), 0 meaning 1.
 * @param buf         TMD_SCRATCH_SZ bytes the writer collects output in.
 */
static tmd_status_t tmd_writer_begin(tmd_writer_t* w, const tmd_ports_t* P,
                                     const tmd_slot_t* slot_dst, uint32_t write_block,
                                     uint8_t* buf) {
  w->P = P;
  w->buf = buf;
  w->addr = slot_dst->addr;
  w->fill = 0;
  w->block = (write_block == 0) ? 1u : write_block;

  /* Whole buffers and the padded last block must stay aligned and in the slot. */
  if (TMD_SCRATCH_SZ % w->block != 0 || slot_dst->addr % w->block != 0 ||
      slot_dst->size % w->block != 0) {
    TMD_LOG(
        "TinyMLDelta: write_block %lu does not divide the buffer, slot address or size\n",
        (unsigned long)w->block);
    return TMD_STATUS_ERR_PARAM;
  }
  if (!P->flash_erase(slot_dst->addr, slot_dst->size)) {
    TMD_LOG("TinyMLDelta: flash_erase failed @0x%08lx size=%lu\n",
            (unsigned long)slot_dst->addr, (unsigned long)slot_dst->size);
    return TMD_STATUS_ERR_FLASH;
  }
  return TMD_STATUS_OK;
}

/**
 * @brief Read the varint at the reader's position.
 *
 * Unsigned LEB128 of at most 5 bytes, value within 32 bits, shortest form.
 *
 * @return false for a truncated, over-long or over-32-bit encoding, or a
 *         failed read.
 */
static bool tmd_rd_varint(tmd_rd_t* r, uint32_t* out) {
  uint32_t v = 0;
  for (uint32_t i = 0; i < 5u; ++i) {
    uint8_t b = 0;
    if (!tmd_rd_u8(r, &b)) return false;
    if (i == 4u && b > 0x0Fu) return false; /* bits past 32, or a sixth byte */
    v |= (uint32_t)(b & 0x7Fu) << (7u * i);
    if ((b & 0x80u) == 0u) {
      if (b == 0u && i > 0u) return false; /* not the shortest form */
      *out = v;
      return true;
    }
  }
  return false; /* not reached: a fifth byte either ends the varint or fails */
}

#if TMD_FEAT_CRC32
/**
 * @brief Update a zlib CRC-32 register with the patch bytes from r->pos to
 *        r->end, in one pass through the reader's buffer.
 */
static bool tmd_rd_crc32(tmd_rd_t* r, uint32_t* crc) {
  while (r->pos < r->end) {
    uint8_t b = 0;
    if (!tmd_rd_u8(r, &b)) return false;
    *crc = tmd_crc32_update(*crc, &b, 1u);
  }
  return true;
}
#endif

/**
 * @brief Header checks and the whole-patch CRC of a COPY/ADD patch, before
 *        anything else in it is trusted or any flash is touched.
 *
 * @param end Receives the end of the records (the start of the trailer).
 */
static tmd_status_t tmd_check_records(tmd_rd_t* r, const tmd_head_t* h, uint32_t* end) {
  const uint32_t len = r->src->len;
  if (len - TMD_HDR_LEN < TMD_TRAILER_LEN) return TMD_STATUS_ERR_HDR;
  *end = len - TMD_TRAILER_LEN;
#if TMD_FEAT_CRC32
  uint32_t crc = 0xFFFFFFFFu;
  uint32_t want = 0;
  r->pos = 0;
  r->end = *end;
  if (!tmd_rd_crc32(r, &crc)) return tmd_rd_status(r);
  r->end = len;
  if (!tmd_rd_le(r, TMD_TRAILER_LEN, &want)) return tmd_rd_status(r);
  crc ^= 0xFFFFFFFFu;
  if (crc != want) {
    TMD_LOG("TinyMLDelta: patch CRC mismatch (got=0x%08lx)\n", (unsigned long)crc);
    return TMD_STATUS_ERR_INTEGRITY;
  }
#endif
  if (h->algo != 1u || h->flags != (TMD_FLAG_COPYADD | TMD_FLAG_RECORDS)) {
    TMD_LOG("TinyMLDelta: COPY/ADD algo=%u flags=0x%04x not supported\n",
            (unsigned)h->algo, (unsigned)h->flags);
    return TMD_STATUS_ERR_UNSUPPORTED;
  }
  return TMD_STATUS_OK;
}

/**
 * @brief Decode the next @p n patch bytes, one ADD payload, and append it.
 *
 * @param room Bytes left before target_len; decoding more is ERR_PARAM.
 * @param out  Receives the decoded length.
 */
static tmd_status_t tmd_record_add(tmd_writer_t* w, tmd_rd_t* r, uint8_t enc, uint32_t n,
                                   uint32_t room, uint32_t* out) {
  if (enc == TMD_ENC_RAW) {
    if (n > room) return TMD_STATUS_ERR_PARAM;
    if (!tmd_writer_take(w, r, n)) return TMD_STATUS_ERR_FLASH;
    *out = n;
    return TMD_STATUS_OK;
  }
#if TMD_USE_REC_RLE
  if (enc == TMD_ENC_RLE) { /* [count][value] pairs, count 0 meaning 256 */
    if (n % 2u != 0u) return TMD_STATUS_ERR_HDR;
    uint32_t total = 0;
    for (uint32_t i = 0; i < n; i += 2u) {
      uint32_t pair = 0; /* count, then the value */
      if (!tmd_rd_le(r, 2u, &pair)) return tmd_rd_status(r);
      uint32_t run = ((pair & 0xFFu) == 0u) ? 256u : (pair & 0xFFu);
      if (run > room - total) return TMD_STATUS_ERR_PARAM;
      if (!tmd_writer_fill(w, (uint8_t)(pair >> 8), run)) return TMD_STATUS_ERR_FLASH;
      total += run;
    }
    *out = total;
    return TMD_STATUS_OK;
  }
#endif
#if TMD_FEAT_LZ4TINY
  if (enc == TMD_ENC_LZ4) { /* one block, decoded size within TMD_LZ4_WINDOW */
    const uint32_t outer = r->end;
    r->end = r->pos + n;
    int dec = tmd_lz4_decode(r, tmd_lz4_window, TMD_LZ4_WINDOW);
    r->end = outer;
    if (dec < 0) return tmd_rd_status(r);
    if ((uint32_t)dec > room) return TMD_STATUS_ERR_PARAM;
    if (!tmd_writer_put(w, tmd_lz4_window, (uint32_t)dec)) return TMD_STATUS_ERR_FLASH;
    *out = (uint32_t)dec;
    return TMD_STATUS_OK;
  }
#endif
  TMD_LOG("TinyMLDelta: ADD encoding %u not supported\n", (unsigned)enc);
  return TMD_STATUS_ERR_UNSUPPORTED;
}

/**
 * @brief Read one record and append its output.
 *
 * COPY reads the active slot (at @p src_addr) within base_len; ADD decodes a
 * RAW, RLE or LZ4 payload. No record may take *cursor past target_len.
 */
static tmd_status_t tmd_next_record(tmd_writer_t* w, tmd_rd_t* r, const tmd_head_t* h,
                                    uint32_t src_addr, uint32_t* cursor) {
  uint8_t op = 0;
  uint32_t a = 0;   /* COPY source offset, or ADD payload length */
  uint32_t len = 0; /* bytes the record appends */
  if (!tmd_rd_u8(r, &op)) return tmd_rd_status(r);
  if (op == TMD_OP_COPY) {
    if (!tmd_rd_varint(r, &a) || !tmd_rd_varint(r, &len)) return tmd_rd_status(r);
    if (!tmd_range_ok(a, len, h->base_len) || !tmd_range_ok(*cursor, len, h->target_len))
      return TMD_STATUS_ERR_PARAM;
    if (!tmd_writer_copy(w, src_addr + a, len)) return TMD_STATUS_ERR_FLASH;
  } else if (op == TMD_OP_ADD) {
    uint8_t enc = 0;
    if (!tmd_rd_u8(r, &enc) || !tmd_rd_varint(r, &a)) return tmd_rd_status(r);
    if (a > r->end - r->pos) return TMD_STATUS_ERR_HDR;
    tmd_status_t st = tmd_record_add(w, r, enc, a, h->target_len - *cursor, &len);
    if (st != TMD_STATUS_OK) return st;
  } else {
    return TMD_STATUS_ERR_HDR;
  }
  *cursor += len;
  return TMD_STATUS_OK;
}

/**
 * @brief Build the inactive slot from COPY/ADD records.
 *
 * The records run from r->pos to r->end (the trailer); the caller has checked
 * the whole-patch CRC. Erases the slot, then appends each record through
 * tmd_writer_t. The records must end exactly at r->end with the cursor at
 * target_len. The active slot is never written; on power loss the build
 * restarts.
 */
static tmd_status_t tmd_apply_records(const tmd_ports_t* P, tmd_rd_t* r,
                                      const tmd_head_t* h, const tmd_slot_t* slot_src,
                                      const tmd_slot_t* slot_dst, uint32_t write_block,
                                      uint8_t* scratch) {
  tmd_writer_t w;
  tmd_status_t st = tmd_writer_begin(&w, P, slot_dst, write_block, scratch);
  if (st != TMD_STATUS_OK) return st;

  uint32_t cursor = 0;
  for (uint32_t i = 0; i < h->chunks_n; ++i) {
    st = tmd_next_record(&w, r, h, slot_src->addr, &cursor);
    if (st != TMD_STATUS_OK) {
      TMD_LOG("TinyMLDelta: record %lu rejected near byte %lu (%d)\n", (unsigned long)i,
              (unsigned long)r->pos, (int)st);
      return st;
    }
  }

  if (r->pos != r->end || cursor != h->target_len) {
    TMD_LOG("TinyMLDelta: COPY/ADD records end at %lu of %lu, cursor %lu of %lu\n",
            (unsigned long)r->pos, (unsigned long)r->end, (unsigned long)cursor,
            (unsigned long)h->target_len);
    return TMD_STATUS_ERR_HDR;
  }
  if (!tmd_writer_finish(&w)) return TMD_STATUS_ERR_FLASH;
  return TMD_STATUS_OK;
}
#endif /* TMD_FEAT_COPYADD */

/**
 * @brief Value length of a metadata tag the core interprets; 0 for any other.
 */
static uint8_t tmd_meta_value_len(uint8_t tag) {
  switch (tag) {
    case TMD_META_REQ_ARENA_BYTES:
    case TMD_META_OPSET_HASH:
    case TMD_META_IO_HASH:
      return 4u;
    case TMD_META_TFLM_ABI:
      return 2u;
    default:
      return 0u;
  }
}

/**
 * @brief Parse the metadata TLVs: the patch bytes from r->pos to r->end.
 *
 * The block must be a whole number of `[tag u8][len u8][value]` entries. A tag
 * the core interprets (REQ_ARENA_BYTES, TFLM_ABI, OPSET_HASH, IO_HASH) must
 * have its exact value length and appear at most once. Other tags are
 * skipped; those below 32 are recorded in @c present, so firmware can require
 * them (TMD_REQUIRE_META).
 *
 * @param r     Reader whose end is the end of the metadata.
 * @param meta  Output: the tags present and the interpreted values.
 *
 * @return TMD_STATUS_OK; TMD_STATUS_ERR_HDR for a malformed block;
 *         TMD_STATUS_ERR_FLASH for a failed read.
 */
static tmd_status_t tmd_parse_meta(tmd_rd_t* r, tmd_meta_state_t* meta) {
  memset(meta, 0, sizeof(*meta));

  TMD_LOG("TinyMLDelta: parsing meta TLVs (meta_len=%lu)\n",
          (unsigned long)(r->end - r->pos));

  while (r->pos < r->end) {
    /* Reading stops at the end of the metadata, so a TLV that runs past it
     * fails here or at its value. */
    uint32_t tl = 0; /* tag, then length */
    if (!tmd_rd_le(r, 2u, &tl)) {
      TMD_LOG("TinyMLDelta: meta ends inside a TLV header (off=%lu)\n",
              (unsigned long)r->pos);
      return tmd_rd_status(r);
    }
    const uint8_t tag = (uint8_t)tl;
    const uint8_t len = (uint8_t)(tl >> 8);

    const uint8_t want = tmd_meta_value_len(tag);
#if TMD_FEAT_OPSET_LIST
    if (tag == TMD_META_OPSET_LIST) {
      /* Its entries are read again by tmd_check_ops(); here only its form. */
      if (len % 3u != 0u || (meta->present & TMD_META_BIT(tag)) != 0u) {
        TMD_LOG("TinyMLDelta: OPSET_LIST of %u bytes or repeated\n", (unsigned)len);
        return TMD_STATUS_ERR_HDR;
      }
      meta->ops_at = r->pos;
      meta->ops_len = len;
    }
#endif
    if (want == 0u) {
      TMD_LOG("TinyMLDelta: meta TLV skipped (tag=%u len=%u)\n", (unsigned)tag,
              (unsigned)len);
      if (!tmd_rd_skip(r, len)) return TMD_STATUS_ERR_HDR;
      if (tag < 32u) meta->present |= TMD_META_BIT(tag);
      continue;
    }
    if (len != want || (meta->present & TMD_META_BIT(tag)) != 0u) {
      TMD_LOG("TinyMLDelta: meta TLV of wrong length or repeated (tag=%u len=%u)\n",
              (unsigned)tag, (unsigned)len);
      return TMD_STATUS_ERR_HDR;
    }
    meta->present |= TMD_META_BIT(tag);
    uint32_t val = 0;
    if (!tmd_rd_le(r, want, &val)) return tmd_rd_status(r);
    switch (tag) {
      case TMD_META_REQ_ARENA_BYTES:
        meta->req_arena_bytes = val;
        break;
      case TMD_META_TFLM_ABI:
        meta->tflm_abi = (uint16_t)val;
        break;
      case TMD_META_OPSET_HASH:
        meta->opset_hash = val;
        break;
      default: /* TMD_META_IO_HASH, the last tag with a length */
        meta->io_hash = val;
        break;
    }
  }
  return TMD_STATUS_OK;
}

/**
 * @brief Check that the patch carries every tag the firmware requires.
 *
 * @param present  TMD_META_BIT(tag) for each tag the patch carries.
 * @param required TMD_META_BIT(tag) for each tag the firmware requires.
 *
 * @return TMD_STATUS_OK, or TMD_STATUS_ERR_GUARDRAIL if any is missing.
 */
static tmd_status_t tmd_check_required(uint32_t present, uint32_t required) {
  const uint32_t missing = required & ~present;
  if (missing != 0u) {
    TMD_LOG("TinyMLDelta: required metadata missing (tag mask 0x%08lx)\n",
            (unsigned long)missing);
    return TMD_STATUS_ERR_GUARDRAIL;
  }
  return TMD_STATUS_OK;
}

/**
 * @brief Enforce the firmware's guardrails on the patch's metadata.
 *
 * Checks, in order:
 *   - every tag in TMD_REQUIRE_META is present;
 *   - REQ_ARENA_BYTES is at most TMD_FIRMWARE_ARENA_BYTES;
 *   - TFLM_ABI is at most TMD_FIRMWARE_TFLM_ABI;
 *   - OPSET_HASH equals TMD_FIRMWARE_OPSET_HASH, when that is not 0;
 *   - IO_HASH equals TMD_FIRMWARE_IO_HASH, with TMD_ENFORCE_IO_HASH and when
 *     that is not 0.
 * Each value check runs when the patch carries the tag, whatever its value;
 * a patch without the tag passes it unless the tag is required.
 *
 * @param meta Parsed metadata state.
 *
 * @return TMD_STATUS_OK if all guardrails pass, TMD_STATUS_ERR_GUARDRAIL
 *         otherwise.
 */
static tmd_status_t tmd_check_guardrails(const tmd_meta_state_t* meta) {
  TMD_LOG("TinyMLDelta: guardrail check (tags present 0x%08lx, required 0x%08lx)\n",
          (unsigned long)meta->present, (unsigned long)(TMD_REQUIRE_META));
  TMD_LOG("TinyMLDelta:  req_arena_bytes=%lu firmware=%lu\n",
          (unsigned long)meta->req_arena_bytes, (unsigned long)TMD_FIRMWARE_ARENA_BYTES);
  TMD_LOG("TinyMLDelta:  tflm_abi=%u firmware=%u\n", (unsigned)meta->tflm_abi,
          (unsigned)TMD_FIRMWARE_TFLM_ABI);
  TMD_LOG("TinyMLDelta:  opset_hash=0x%08lx firmware=0x%08lx\n",
          (unsigned long)meta->opset_hash, (unsigned long)TMD_FIRMWARE_OPSET_HASH);
#if TMD_ENFORCE_IO_HASH
  TMD_LOG("TinyMLDelta:  io_hash=0x%08lx firmware=0x%08lx\n",
          (unsigned long)meta->io_hash, (unsigned long)TMD_FIRMWARE_IO_HASH);
#endif

  tmd_status_t st = tmd_check_required(meta->present, (uint32_t)(TMD_REQUIRE_META));
  if (st != TMD_STATUS_OK) return st;

  if ((meta->present & TMD_META_BIT(TMD_META_REQ_ARENA_BYTES)) != 0u &&
      meta->req_arena_bytes > TMD_FIRMWARE_ARENA_BYTES) {
    TMD_LOG("TinyMLDelta: arena guardrail fail (%lu > %lu)\n",
            (unsigned long)meta->req_arena_bytes,
            (unsigned long)TMD_FIRMWARE_ARENA_BYTES);
    return TMD_STATUS_ERR_GUARDRAIL;
  }
  if ((meta->present & TMD_META_BIT(TMD_META_TFLM_ABI)) != 0u &&
      meta->tflm_abi > TMD_FIRMWARE_TFLM_ABI) {
    TMD_LOG("TinyMLDelta: TFLM ABI guardrail fail (%u > %u)\n", (unsigned)meta->tflm_abi,
            (unsigned)TMD_FIRMWARE_TFLM_ABI);
    return TMD_STATUS_ERR_GUARDRAIL;
  }
  /* With the default firmware hash of 0 the condition starts "0u && ...",
   * which cppcheck flags as always false; it matters when firmware sets a
   * hash. */
  if (TMD_FIRMWARE_OPSET_HASH &&
      /* cppcheck-suppress knownConditionTrueFalse */
      (meta->present & TMD_META_BIT(TMD_META_OPSET_HASH)) != 0u &&
      meta->opset_hash != TMD_FIRMWARE_OPSET_HASH) {
    TMD_LOG("TinyMLDelta: opset hash mismatch\n");
    return TMD_STATUS_ERR_GUARDRAIL;
  }
#if TMD_ENFORCE_IO_HASH
  if (TMD_FIRMWARE_IO_HASH &&
      /* cppcheck-suppress knownConditionTrueFalse ; see the opset check above */
      (meta->present & TMD_META_BIT(TMD_META_IO_HASH)) != 0u &&
      meta->io_hash != TMD_FIRMWARE_IO_HASH) {
    TMD_LOG("TinyMLDelta: IO hash mismatch\n");
    return TMD_STATUS_ERR_GUARDRAIL;
  }
#endif
  return TMD_STATUS_OK;
}

#if TMD_FEAT_OPSET_LIST
/**
 * @brief Ask the port about each operator in the patch's OPSET_LIST tag.
 *
 * Reads the entries again through @p r, at the offset tmd_parse_meta()
 * recorded, and puts the reader's position and end back afterwards.
 *
 * @return TMD_STATUS_OK when the patch has no list or op_supported() accepts
 *         every entry; TMD_STATUS_ERR_GUARDRAIL at the first entry it refuses,
 *         or when the port has no op_supported(); TMD_STATUS_ERR_FLASH for a
 *         failed read.
 */
static tmd_status_t tmd_check_ops(const tmd_ports_t* P, tmd_rd_t* r,
                                  const tmd_meta_state_t* meta) {
  if ((meta->present & TMD_META_BIT(TMD_META_OPSET_LIST)) == 0u) return TMD_STATUS_OK;
  if (!P->op_supported) {
    TMD_LOG("TinyMLDelta: OPSET_LIST present but no op_supported port\n");
    return TMD_STATUS_ERR_GUARDRAIL;
  }
  const uint32_t pos = r->pos;
  const uint32_t end = r->end;
  r->pos = meta->ops_at;
  r->end = meta->ops_at + meta->ops_len;
  tmd_status_t st = TMD_STATUS_OK;
  while (st == TMD_STATUS_OK && r->pos < r->end) {
    uint32_t e = 0; /* builtin code, then version */
    if (!tmd_rd_le(r, 3u, &e)) {
      st = tmd_rd_status(r);
    } else if (!P->op_supported((uint16_t)e, (uint8_t)(e >> 16))) {
      TMD_LOG("TinyMLDelta: operator %u version %u not supported\n",
              (unsigned)(e & 0xFFFFu), (unsigned)(e >> 16));
      st = TMD_STATUS_ERR_GUARDRAIL;
    }
  }
  r->pos = pos;
  r->end = end;
  return st;
}
#endif

#if TMD_FEAT_VERIFY_SIG
/**
 * @brief Verify patch authenticity via the platform verifier (fail-closed).
 *
 * The core is crypto-agnostic — the platform's verify_patch() implements the
 * scheme (SHA-256 + Ed25519/ECDSA, secure element, or SUIT+COSE). If no
 * verifier is configured, the patch is rejected. verify_patch() takes the
 * patch in memory, so a patch read through tmd_apply() (@p mem NULL) is
 * rejected too.
 */
static tmd_status_t tmd_verify_sig(const tmd_ports_t* P, const uint8_t* mem,
                                   uint32_t patch_len) {
  if (!P->verify_patch) {
    TMD_LOG("TinyMLDelta: VERIFY_SIG enabled but no verify_patch port\n");
    return TMD_STATUS_ERR_SIGNATURE;
  }
  if (!mem) {
    TMD_LOG("TinyMLDelta: VERIFY_SIG needs the patch in memory\n");
    return TMD_STATUS_ERR_SIGNATURE;
  }
  if (!P->verify_patch(mem, patch_len)) {
    TMD_LOG("TinyMLDelta: patch authenticity verification FAILED\n");
    return TMD_STATUS_ERR_SIGNATURE;
  }
  TMD_LOG("TinyMLDelta: patch authenticity OK\n");
  return TMD_STATUS_OK;
}
#endif

#if TMD_FEAT_CRC32
/**
 * @brief zlib CRC-32 of @p len bytes of flash at @p addr.
 *
 * Reads through @p buf (TMD_SCRATCH_SZ bytes) and updates the CRC
 * incrementally, so the port's crc32() (which needs the data in one buffer)
 * is not used.
 */
static tmd_status_t tmd_flash_crc32(const tmd_ports_t* P, uint32_t addr, uint32_t len,
                                    uint8_t* buf, uint32_t* out) {
  uint32_t crc = 0xFFFFFFFFu;
  while (len > 0) {
    uint32_t n = (len > TMD_SCRATCH_SZ) ? TMD_SCRATCH_SZ : len;
    if (!P->flash_read(addr, buf, n)) return TMD_STATUS_ERR_FLASH;
    crc = tmd_crc32_update(crc, buf, n);
    addr += n;
    len -= n;
  }
  *out = crc ^ 0xFFFFFFFFu;
  return TMD_STATUS_OK;
}
#endif

/**
 * @brief Read the built slot back and compare it with the target digest.
 *
 * Runs before the flip on every apply path (roadmap 1.1), so a slot that was
 * built wrong (a port that corrupts writes, flash that was not erased, or a
 * patch whose records do not produce its own target) is never activated.
 * Patches without a CRC-32 digest (algo 0) and builds without CRC32 skip it.
 */
static tmd_status_t tmd_verify_target(const tmd_ports_t* P, const tmd_head_t* h,
                                      const tmd_slot_t* slot_dst, uint8_t* scratch) {
#if TMD_FEAT_CRC32
  if (h->algo == 1u) {
    uint32_t crc = 0;
    tmd_status_t st = tmd_flash_crc32(P, slot_dst->addr, h->target_len, scratch, &crc);
    if (st != TMD_STATUS_OK) return st;
    if (crc != h->target_crc) {
      TMD_LOG("TinyMLDelta: target digest mismatch (got=0x%08lx exp=0x%08lx)\n",
              (unsigned long)crc, (unsigned long)h->target_crc);
      return TMD_STATUS_ERR_INTEGRITY;
    }
  }
#else
  (void)P;
  (void)h;
  (void)slot_dst;
  (void)scratch;
#endif
  return TMD_STATUS_OK;
}

#if TMD_FEAT_LEGACY_CHUNKS
/** @brief Little-endian uint32 at @p p (any alignment). */
static uint32_t tmd_le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

/**
 * @brief Copy an entire slot from src to dst using the ports interface.
 *
 * This is used to clone the currently-active slot into the inactive slot
 * before applying chunk-level modifications.
 *
 * @param P   Ports vtable.
 * @param src Source slot.
 * @param dst Destination slot.
 * @param buf TMD_SCRATCH_SZ bytes to copy through.
 *
 * @return TMD_STATUS_OK on success, error code otherwise.
 */
static tmd_status_t tmd_copy_slot(const tmd_ports_t* P, const tmd_slot_t* src,
                                  const tmd_slot_t* dst, uint8_t* buf) {
  uint32_t remaining = src->size;
  uint32_t src_off = 0;
  uint32_t dst_off = 0;

  TMD_LOG("TinyMLDelta: copy_slot src=0x%08lx dst=0x%08lx size=%lu\n",
          (unsigned long)src->addr, (unsigned long)dst->addr, (unsigned long)src->size);

  /* Erase destination range. */
  if (!P->flash_erase(dst->addr, dst->size)) {
    TMD_LOG("TinyMLDelta: flash_erase failed @0x%08lx size=%lu\n",
            (unsigned long)dst->addr, (unsigned long)dst->size);
    return TMD_STATUS_ERR_FLASH;
  }

  while (remaining > 0) {
    uint32_t chunk = (remaining > TMD_SCRATCH_SZ) ? TMD_SCRATCH_SZ : remaining;

    TMD_LOG("TinyMLDelta:  copy chunk src_off=%lu dst_off=%lu len=%lu\n",
            (unsigned long)src_off, (unsigned long)dst_off, (unsigned long)chunk);

    if (!P->flash_read(src->addr + src_off, buf, chunk)) {
      TMD_LOG("TinyMLDelta: flash_read failed @0x%08lx len=%lu\n",
              (unsigned long)(src->addr + src_off), (unsigned long)chunk);
      return TMD_STATUS_ERR_FLASH;
    }
    if (!P->flash_write(dst->addr + dst_off, buf, chunk)) {
      TMD_LOG("TinyMLDelta: flash_write failed @0x%08lx len=%lu\n",
              (unsigned long)(dst->addr + dst_off), (unsigned long)chunk);
      return TMD_STATUS_ERR_FLASH;
    }
    remaining -= chunk;
    src_off += chunk;
    dst_off += chunk;
  }

  TMD_LOG("TinyMLDelta: copy_slot done\n");
  return TMD_STATUS_OK;
}

/**
 * @brief Build the inactive slot from a positional chunk patch in memory.
 *
 * Copies the active slot into the inactive one, then writes each chunk at its
 * offset. Chunks overwrite bytes the copy already programmed, so this path
 * needs a port that can rewrite bytes in place (RAM-like); on NOR flash the
 * write fails or the target digest check rejects the result.
 *
 * Each chunk is `[off u32][len u16][enc u8][has_crc u8]` (tmd_chunk_hdr_t),
 * then a CRC-32 if has_crc, then len payload bytes.
 *
 * @return TMD_STATUS_OK when every chunk was written, error code otherwise.
 */
static tmd_status_t tmd_apply_chunks(const tmd_ports_t* P, const uint8_t* patch,
                                     uint32_t patch_len, const tmd_head_t* h,
                                     uint32_t off, const tmd_slot_t* slot_src,
                                     const tmd_slot_t* slot_dst, uint8_t* scratch) {
  /* Copy active slot to inactive slot. */
  tmd_status_t st = tmd_copy_slot(P, slot_src, slot_dst, scratch);
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: tmd_copy_slot failed (%d)\n", (int)st);
    return st;
  }

  /* Apply chunks. */
  for (uint32_t idx = 0; idx < h->chunks_n; ++idx) {
    if (patch_len - off < TMD_CHUNK_HDR_LEN) {
      TMD_LOG("TinyMLDelta: not enough data for chunk hdr idx=%lu\n", (unsigned long)idx);
      return TMD_STATUS_ERR_HDR;
    }
    const uint8_t* ch = patch + off;
    const uint32_t ch_off = tmd_le32(ch);
    const uint32_t ch_len = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8);
    const uint8_t ch_enc = ch[6];
    const uint8_t ch_has_crc = ch[7];
    off += TMD_CHUNK_HDR_LEN;

    TMD_LOG("TinyMLDelta: chunk[%lu]: off=%lu len=%lu enc=%u has_crc=%u\n",
            (unsigned long)idx, (unsigned long)ch_off, (unsigned long)ch_len,
            (unsigned)ch_enc, (unsigned)ch_has_crc);

    /* The CRC field is part of the record whatever the build: a build without
     * CRC32 skips it rather than reading it as payload. */
    uint32_t crc_val = 0;
    if (ch_has_crc) {
      if (patch_len - off < 4) {
        TMD_LOG("TinyMLDelta: not enough data for chunk CRC idx=%lu\n",
                (unsigned long)idx);
        return TMD_STATUS_ERR_HDR;
      }
      crc_val = tmd_le32(patch + off);
      off += 4;

      TMD_LOG("TinyMLDelta:  chunk[%lu] file_crc=0x%08lx\n", (unsigned long)idx,
              (unsigned long)crc_val);
    }
    if (ch_len > patch_len - off) {
      TMD_LOG("TinyMLDelta: chunk payload exceeds patch len idx=%lu\n",
              (unsigned long)idx);
      return TMD_STATUS_ERR_HDR;
    }
    const uint8_t* enc_data = patch + off;
    off += ch_len;

#if TMD_FEAT_CRC32
    if (ch_has_crc && P->crc32) {
      uint32_t got = P->crc32(enc_data, ch_len);
      if (got != crc_val) {
        TMD_LOG("TinyMLDelta: chunk CRC mismatch idx=%lu got=0x%08lx exp=0x%08lx\n",
                (unsigned long)idx, (unsigned long)got, (unsigned long)crc_val);
        return TMD_STATUS_ERR_INTEGRITY;
      }
    }
#else
    (void)crc_val;
#endif

    if (ch_enc == 0) { /* RAW: write verbatim from the patch buffer */
      if (!tmd_range_ok(ch_off, ch_len, slot_dst->size)) {
        TMD_LOG("TinyMLDelta: chunk out of range (off=%lu,len=%lu,size=%lu)\n",
                (unsigned long)ch_off, (unsigned long)ch_len,
                (unsigned long)slot_dst->size);
        return TMD_STATUS_ERR_PARAM;
      }
      uint32_t addr = slot_dst->addr + ch_off;
      TMD_LOG("TinyMLDelta:  chunk[%lu] RAW write addr=0x%08lx len=%lu\n",
              (unsigned long)idx, (unsigned long)addr, (unsigned long)ch_len);
      if (!P->flash_write(addr, enc_data, ch_len)) {
        TMD_LOG("TinyMLDelta: flash_write failed @0x%08lx len=%lu\n", (unsigned long)addr,
                (unsigned long)ch_len);
        return TMD_STATUS_ERR_FLASH;
      }
      /* With RLE and LZ4 both compiled out, their branches below are both
       * "return TMD_STATUS_ERR_UNSUPPORTED", which is intended. */
      /* NOLINTNEXTLINE(bugprone-branch-clone) */
    } else if (ch_enc == 1) { /* RLE: range-check, then stream decode -> flash */
#if TMD_USE_RLE
      uint32_t dec_len = tmd_rle_decoded_len(enc_data, ch_len);
      if (!tmd_range_ok(ch_off, dec_len, slot_dst->size)) {
        TMD_LOG("TinyMLDelta: chunk out of range (off=%lu,len=%lu,size=%lu)\n",
                (unsigned long)ch_off, (unsigned long)dec_len,
                (unsigned long)slot_dst->size);
        return TMD_STATUS_ERR_PARAM;
      }
      uint32_t addr = slot_dst->addr + ch_off;
      TMD_LOG("TinyMLDelta:  chunk[%lu] RLE decoded len=%lu -> addr=0x%08lx\n",
              (unsigned long)idx, (unsigned long)dec_len, (unsigned long)addr);
      tmd_status_t wst =
          tmd_rle_decode_write(P, enc_data, ch_len, scratch, TMD_SCRATCH_SZ, addr);
      if (wst != TMD_STATUS_OK) {
        TMD_LOG("TinyMLDelta: RLE decode/write failed idx=%lu\n", (unsigned long)idx);
        return wst;
      }
#else
      return TMD_STATUS_ERR_UNSUPPORTED;
#endif
    } else if (ch_enc == 2) { /* LZ4 block: decode into window, then flash */
#if TMD_FEAT_LZ4TINY
      tmd_mem_t m = {enc_data};
      const tmd_patch_src_t payload = {tmd_mem_read, &m, ch_len};
      tmd_rd_t pr;
      tmd_rd_init(&pr, &payload);
      int dec = tmd_lz4_decode(&pr, tmd_lz4_window, TMD_LZ4_WINDOW);
      if (dec < 0) {
        TMD_LOG("TinyMLDelta: LZ4 decode failed idx=%lu\n", (unsigned long)idx);
        return TMD_STATUS_ERR_HDR;
      }
      if (!tmd_range_ok(ch_off, (uint32_t)dec, slot_dst->size)) {
        TMD_LOG("TinyMLDelta: chunk out of range (off=%lu,len=%d,size=%lu)\n",
                (unsigned long)ch_off, dec, (unsigned long)slot_dst->size);
        return TMD_STATUS_ERR_PARAM;
      }
      uint32_t addr = slot_dst->addr + ch_off;
      TMD_LOG("TinyMLDelta:  chunk[%lu] LZ4 decoded len=%d -> addr=0x%08lx\n",
              (unsigned long)idx, dec, (unsigned long)addr);
      if (!P->flash_write(addr, tmd_lz4_window, (uint32_t)dec)) {
        TMD_LOG("TinyMLDelta: flash_write failed @0x%08lx len=%d\n", (unsigned long)addr,
                dec);
        return TMD_STATUS_ERR_FLASH;
      }
#else
      return TMD_STATUS_ERR_UNSUPPORTED;
#endif
    } else {
      TMD_LOG("TinyMLDelta: unsupported encoding %u\n", (unsigned)ch_enc);
      return TMD_STATUS_ERR_UNSUPPORTED;
    }
  }

  return TMD_STATUS_OK;
}
#endif /* TMD_FEAT_LEGACY_CHUNKS */

/**
 * @brief Apply a patch read through @p src.
 *
 * Flow:
 *   1. Read the header; for a COPY/ADD patch, check the whole-patch CRC in one
 *      pass over the patch.
 *   2. Check the signature, when TMD_FEAT_VERIFY_SIG is set.
 *   3. Parse metadata TLVs and enforce guardrails; check the base digest.
 *   4. Build the inactive slot: from COPY/ADD records, read through @p src,
 *      or, for positional chunks (TMD_FEAT_LEGACY_CHUNKS), from @p mem, by
 *      copying the active slot and writing the chunks over it.
 *   5. Read the inactive slot back and check the target digest.
 *   6. Flip the active slot to the updated one.
 * Nothing is written to flash before step 4.
 *
 * @param src  The patch.
 * @param mem  The same patch in memory, or NULL (tmd_apply()). Signature
 *             verification and positional chunks need it.
 *
 * @return TMD_STATUS_OK on success, error code otherwise.
 */
static tmd_status_t tmd_apply_source(const tmd_patch_src_t* src, const uint8_t* mem) {
  const tmd_ports_t* P = tmd_ports();
  const tmd_layout_t* L = tmd_layout();
  (void)mem; /* used only with TMD_FEAT_VERIFY_SIG or TMD_FEAT_LEGACY_CHUNKS */
  if (!P || !L || !src || !src->read || src->len < TMD_HDR_LEN) {
    TMD_LOG("TinyMLDelta: invalid params (P=%p L=%p src=%p)\n", (const void*)P,
            (const void*)L, (const void*)src);
    return TMD_STATUS_ERR_PARAM;
  }

  tmd_rd_t r;
  tmd_rd_init(&r, src);
  tmd_head_t h;
  /* The one work buffer, used by one step at a time: the base digest check,
   * the build and the target digest check. Callees borrow it rather than
   * declare their own, so peak stack does not depend on what gets inlined. */
  uint8_t scratch[TMD_SCRATCH_SZ];
  if (!tmd_read_head(&r, &h)) return tmd_rd_status(&r);

  /* Patch header debug. */
  TMD_LOG("TinyMLDelta: ---- Patch Header ----\n");
  TMD_LOG("TinyMLDelta: v=%u algo=%u chunks_n=%u len=%lu\n", (unsigned)h.v,
          (unsigned)h.algo, (unsigned)h.chunks_n, (unsigned long)src->len);
  TMD_LOG("TinyMLDelta: base_len=%lu target_len=%lu\n", (unsigned long)h.base_len,
          (unsigned long)h.target_len);
  TMD_LOG("TinyMLDelta: meta_len=%u flags=0x%04x\n", (unsigned)h.meta_len,
          (unsigned)h.flags);

  /* End of the records: the patch end for positional chunks, the trailer for
   * the COPY/ADD format. */
  uint32_t end = src->len;
  tmd_status_t st = TMD_STATUS_OK;
  if (TMD_IS_RECORDS(&h)) {
#if TMD_FEAT_COPYADD
    st = tmd_check_records(&r, &h, &end);
    if (st != TMD_STATUS_OK) return st;
#else
    TMD_LOG("TinyMLDelta: the COPY/ADD format needs TMD_FEAT_COPYADD\n");
    return TMD_STATUS_ERR_UNSUPPORTED;
#endif
  } else if (h.v == TMD_VERSION) {
    /* Positional chunks, or the old COPY/ADD layout (refused). */
#if TMD_FEAT_LEGACY_CHUNKS
    if (h.flags & TMD_FLAG_COPYADD) {
      TMD_LOG("TinyMLDelta: old COPY/ADD patches are no longer supported\n");
      return TMD_STATUS_ERR_UNSUPPORTED;
    }
    if (!mem) {
      TMD_LOG("TinyMLDelta: positional patches apply from memory only\n");
      return TMD_STATUS_ERR_UNSUPPORTED;
    }
#else
    TMD_LOG("TinyMLDelta: positional patch but TMD_FEAT_LEGACY_CHUNKS disabled\n");
    return TMD_STATUS_ERR_UNSUPPORTED;
#endif
  } else {
    TMD_LOG("TinyMLDelta: unsupported patch version %u\n", (unsigned)h.v);
    return TMD_STATUS_ERR_HDR;
  }

#if TMD_FEAT_VERIFY_SIG
  /* Authenticity before any metadata is trusted or flash is touched. A COPY/ADD
   * patch's CRC is checked first, so a corrupted patch reports INTEGRITY. */
  st = tmd_verify_sig(P, mem, src->len);
  if (st != TMD_STATUS_OK) return st;
#endif

#if TMD_USE_CRC32
  if (h.algo != 1u) {
    TMD_LOG("TinyMLDelta: algo=%u not supported (expected CRC32=1)\n", (unsigned)h.algo);
    return TMD_STATUS_ERR_UNSUPPORTED;
  }
#endif

  if (h.meta_len > end - TMD_HDR_LEN) {
    TMD_LOG("TinyMLDelta: meta_len out of range (meta_len=%u end=%lu)\n",
            (unsigned)h.meta_len, (unsigned long)end);
    return TMD_STATUS_ERR_HDR;
  }

  /* Parse metadata TLVs. */
  tmd_meta_state_t meta;
  r.pos = TMD_HDR_LEN;
  r.end = TMD_HDR_LEN + h.meta_len;
  st = tmd_parse_meta(&r, &meta);
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: tmd_parse_meta failed (%d)\n", (int)st);
    return st;
  }
  r.end = end; /* r.pos is at the first record */

  /* Guardrail checks. */
  st = tmd_check_guardrails(&meta);
#if TMD_FEAT_OPSET_LIST
  if (st == TMD_STATUS_OK) st = tmd_check_ops(P, &r, &meta);
#endif
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: guardrail check failed (%d)\n", (int)st);
    return st;
  }

  uint8_t active = P->get_active_slot();
  uint8_t inactive = (active == 0) ? 1 : 0;
  const tmd_slot_t* slot_src = (active == 0) ? &L->slotA : &L->slotB;
  const tmd_slot_t* slot_dst = (inactive == 0) ? &L->slotA : &L->slotB;

  TMD_LOG("TinyMLDelta: active slot=%u inactive=%u\n", (unsigned)active,
          (unsigned)inactive);
  TMD_LOG("TinyMLDelta: slotA addr=0x%08lx size=%lu\n", (unsigned long)L->slotA.addr,
          (unsigned long)L->slotA.size);
  TMD_LOG("TinyMLDelta: slotB addr=0x%08lx size=%lu\n", (unsigned long)L->slotB.addr,
          (unsigned long)L->slotB.size);

  if (slot_src->size != slot_dst->size) {
    TMD_LOG("TinyMLDelta: slot size mismatch (src=%lu dst=%lu)\n",
            (unsigned long)slot_src->size, (unsigned long)slot_dst->size);
    return TMD_STATUS_ERR_PARAM;
  }
  /* base_len bounds COPY records, so it must fit the slot in every build. */
  if (h.target_len > slot_dst->size || h.base_len > slot_src->size) {
    TMD_LOG("TinyMLDelta: base_len %lu or target_len %lu larger than the slot (%lu)\n",
            (unsigned long)h.base_len, (unsigned long)h.target_len,
            (unsigned long)slot_dst->size);
    return TMD_STATUS_ERR_PARAM;
  }

#if TMD_FEAT_VERIFY_BASE && TMD_FEAT_CRC32
  /* Verify the active slot matches the patch's base digest (CRC32). Rejects a
   * patch generated for a different base model before any flash is touched. */
  if (h.algo == 1u) {
    uint32_t crc = 0;
    st = tmd_flash_crc32(P, slot_src->addr, h.base_len, scratch, &crc);
    if (st != TMD_STATUS_OK) return st;
    if (crc != h.base_crc) {
      TMD_LOG("TinyMLDelta: base digest mismatch (got=0x%08lx exp=0x%08lx)\n",
              (unsigned long)crc, (unsigned long)h.base_crc);
      return TMD_STATUS_ERR_INTEGRITY;
    }
  }
#endif

  /* Build the inactive slot. COPY/ADD records write it from the start;
   * positional chunks copy the active slot and overwrite parts of it. Formats
   * this build does not apply were refused with the header. */
  if (TMD_IS_RECORDS(&h)) {
#if TMD_FEAT_COPYADD
    st = tmd_apply_records(P, &r, &h, slot_src, slot_dst, L->write_block, scratch);
#else
    return TMD_STATUS_ERR_UNSUPPORTED; /* not reached */
#endif
  } else {
#if TMD_FEAT_LEGACY_CHUNKS
    st = tmd_apply_chunks(P, mem, src->len, &h, r.pos, slot_src, slot_dst, scratch);
#else
    return TMD_STATUS_ERR_UNSUPPORTED; /* not reached */
#endif
  }
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: building slot %u failed (%d)\n", (unsigned)inactive, (int)st);
    return st;
  }

  /* Never activate a slot that does not hold the target. */
  st = tmd_verify_target(P, &h, slot_dst, scratch);
  if (st != TMD_STATUS_OK) return st;

  if (!P->set_active_slot(inactive)) {
    TMD_LOG("TinyMLDelta: set_active_slot(%u) failed\n", (unsigned)inactive);
    return TMD_STATUS_ERR_FLASH;
  }

  TMD_LOG("TinyMLDelta: patch applied OK, new active slot=%u\n", (unsigned)inactive);
  return TMD_STATUS_OK;
}

tmd_status_t tmd_apply(const tmd_patch_src_t* src) { return tmd_apply_source(src, NULL); }

tmd_status_t tmd_apply_patch_from_memory(const uint8_t* patch, size_t patch_len) {
  if (!patch || (size_t)(uint32_t)patch_len != patch_len) {
    TMD_LOG("TinyMLDelta: invalid params (patch=%p len=%lu)\n", (const void*)patch,
            (unsigned long)patch_len);
    return TMD_STATUS_ERR_PARAM;
  }
  tmd_mem_t m = {patch};
  const tmd_patch_src_t src = {tmd_mem_read, &m, (uint32_t)patch_len};
  return tmd_apply_source(&src, patch);
}
