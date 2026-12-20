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
 * records decode RLE into the slot writer. Both use the LZ4 block decoder. Old
 * COPY/ADD ADD payloads are RAW. */
#define TMD_USE_RLE     (TMD_FEAT_LEGACY_CHUNKS && TMD_FEAT_RLE)
#define TMD_USE_REC_RLE (TMD_FEAT_COPYADD && TMD_FEAT_RLE)

/**
 * @brief True when [off, off + len) lies within [0, size).
 *
 * Written so that nothing can wrap: a record with @p off near UINT32_MAX must
 * fail here, not pass because off + len overflowed to a small number.
 */
static bool tmd_range_ok(uint32_t off, uint32_t len, uint32_t size) {
  return off <= size && len <= size - off;
}

/**
 * @brief In-memory view of parsed metadata TLVs.
 */
typedef struct {
  uint32_t req_arena_bytes;
  uint16_t tflm_abi;
  uint32_t opset_hash;
  uint32_t io_hash;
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
 *
 * @param in       Pointer to encoded input buffer.
 * @param in_len   Length of encoded input.
 * @param out      Destination buffer for decoded bytes.
 * @param out_cap  Capacity of @p out in bytes.
 * @param out_len  Receives decoded length on success.
 *
 * @return 0 on success, -1 on error (e.g., overflow).
 */
#if TMD_USE_RLE
/** @brief Decoded length of an RLE payload (scan only, no output buffer). */
static uint32_t tmd_rle_decoded_len(const uint8_t* in, uint16_t in_len) {
  uint32_t o = 0;
  uint16_t i = 0;
  while (i + 1 < in_len) {            /* pairs of [count][value] */
    uint8_t count = in[i];
    i += 2;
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
                                         uint16_t in_len, uint8_t* scratch, uint32_t cap,
                                         uint32_t dst_addr) {
  uint16_t i = 0;
  uint32_t o = 0;        /* bytes buffered in scratch  */
  uint32_t written = 0;  /* bytes already flushed       */

  TMD_LOG("TinyMLDelta: RLE stream decode (in_len=%u cap=%lu)\n", (unsigned)in_len,
          (unsigned long)cap);

  while (i + 1 < in_len) {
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
 * @brief Decode one LZ4 block (raw, no frame) into @p dst.
 *
 * Standard LZ4 block format: a sequence of [token][literals][offset][match].
 * Back-references point within @p dst, so each PatchGen LZ4 chunk or record is
 * an independent block sized <= dstcap (TMD_LZ4_WINDOW) — no flash reads needed.
 *
 * Lengths are checked as they grow and compared by subtraction, so a long run
 * of 255 extension bytes cannot wrap a 32-bit sum past the bounds.
 *
 * @return decoded byte count, or -1 on malformed input / overflow.
 */
static int tmd_lz4_block_decode(const uint8_t* src, uint32_t srclen, uint8_t* dst,
                                uint32_t dstcap) {
  uint32_t sp = 0, dp = 0;
  while (sp < srclen) {
    uint8_t token = src[sp++];
    uint32_t litlen = token >> 4;
    if (litlen == 15) {
      uint8_t b;
      do {
        if (sp >= srclen) return -1;
        b = src[sp++];
        litlen += b;
        if (litlen > dstcap) return -1; /* longer than any block may decode to */
      } while (b == 255);
    }
    if (litlen > srclen - sp || litlen > dstcap - dp) return -1;
    for (uint32_t i = 0; i < litlen; ++i) dst[dp++] = src[sp++];
    if (sp >= srclen) break;                  /* last sequence: literals only */

    if (srclen - sp < 2) return -1;
    uint32_t offset = (uint32_t)src[sp] | ((uint32_t)src[sp + 1] << 8);
    sp += 2;
    if (offset == 0 || offset > dp) return -1;
    uint32_t matchlen = token & 0x0F;
    if (matchlen == 15) {
      uint8_t b;
      do {
        if (sp >= srclen) return -1;
        b = src[sp++];
        matchlen += b;
        if (matchlen > dstcap) return -1;
      } while (b == 255);
    }
    matchlen += 4;                            /* LZ4 minmatch */
    if (matchlen > dstcap - dp) return -1;
    uint32_t mp = dp - offset;
    for (uint32_t i = 0; i < matchlen; ++i) dst[dp++] = dst[mp++];  /* overlap ok */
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

#if TMD_FEAT_COPYADD || TMD_FEAT_CRC32
/** @brief Little-endian uint32 at @p p (any alignment). */
static uint32_t tmd_rd_u32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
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
  uint8_t buf[TMD_SCRATCH_SZ];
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

/** @brief Append @p len bytes from RAM. */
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
 */
static tmd_status_t tmd_writer_begin(tmd_writer_t* w, const tmd_ports_t* P,
                                     const tmd_slot_t* slot_dst, uint32_t write_block) {
  w->P = P;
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
 * @brief Apply an old COPY/ADD opcode stream, building the inactive slot from
 *        cursor 0 (no slot pre-copy needed).
 *
 * Erases the inactive slot, then writes the target through tmd_writer_t: COPY
 * runs are read from the active slot, ADD runs are RAW literals from the patch.
 * The active slot is never written; on power loss the build restarts.
 *
 * @param write_block The port's write-block size (tmd_layout_t), 0 meaning 1.
 */
static tmd_status_t tmd_apply_copyadd(const tmd_ports_t* P, const uint8_t* patch,
                                      size_t patch_len, const tmd_hdr_t* hdr, size_t off,
                                      const tmd_slot_t* slot_src,
                                      const tmd_slot_t* slot_dst, uint32_t write_block) {
  uint32_t cursor = 0;
  uint8_t has_crc = (hdr->algo == 1);
  tmd_writer_t w;
  tmd_status_t st = tmd_writer_begin(&w, P, slot_dst, write_block);
  if (st != TMD_STATUS_OK) return st;

  for (uint32_t i = 0; i < hdr->chunks_n; ++i) {
    if (patch_len - off < 1) return TMD_STATUS_ERR_HDR;
    uint8_t op = patch[off++];

    if (op == TMD_OP_COPY) {
      if (patch_len - off < 8) return TMD_STATUS_ERR_HDR;
      uint32_t src = tmd_rd_u32(patch + off);
      uint32_t len = tmd_rd_u32(patch + off + 4);
      off += 8;
      if (!tmd_range_ok(src, len, slot_src->size) ||
          !tmd_range_ok(cursor, len, slot_dst->size))
        return TMD_STATUS_ERR_PARAM;
      if (!tmd_writer_copy(&w, slot_src->addr + src, len)) return TMD_STATUS_ERR_FLASH;
      cursor += len;
    } else if (op == TMD_OP_ADD) {
      if (patch_len - off < 5) return TMD_STATUS_ERR_HDR;
      uint8_t enc = patch[off];
      uint32_t len = tmd_rd_u32(patch + off + 1);
      off += 5;
      uint32_t crc_val = 0;
      if (has_crc) {
        if (patch_len - off < 4) return TMD_STATUS_ERR_HDR;
        crc_val = tmd_rd_u32(patch + off);
        off += 4;
      }
      if (len > patch_len - off) return TMD_STATUS_ERR_HDR;
      const uint8_t* data = patch + off;
      off += len;
#if TMD_FEAT_CRC32
      if (has_crc && P->crc32 && P->crc32(data, len) != crc_val)
        return TMD_STATUS_ERR_INTEGRITY;
#else
      (void)crc_val;
#endif
      if (enc != 0) return TMD_STATUS_ERR_UNSUPPORTED;  /* ADD payloads are RAW */
      if (!tmd_range_ok(cursor, len, slot_dst->size)) return TMD_STATUS_ERR_PARAM;
      if (!tmd_writer_put(&w, data, len)) return TMD_STATUS_ERR_FLASH;
      cursor += len;
    } else {
      return TMD_STATUS_ERR_UNSUPPORTED;
    }
  }

  if (cursor != hdr->target_len) {
    TMD_LOG("TinyMLDelta: COPY/ADD cursor %lu != target_len %lu\n", (unsigned long)cursor,
            (unsigned long)hdr->target_len);
    return TMD_STATUS_ERR_INTERNAL;
  }
  if (!tmd_writer_finish(&w)) return TMD_STATUS_ERR_FLASH;
  return TMD_STATUS_OK;
}

/**
 * @brief Read the varint at p[*off], reading nothing at or past @p end.
 *
 * Unsigned LEB128 of at most 5 bytes, value within 32 bits, shortest form.
 * Advances *off past it.
 *
 * @return false for a truncated, over-long or over-32-bit encoding.
 */
static bool tmd_rd_varint(const uint8_t* p, size_t end, size_t* off, uint32_t* out) {
  uint32_t v = 0;
  for (uint32_t i = 0; i < 5u; ++i) {
    if (*off >= end) return false;
    uint8_t b = p[(*off)++];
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

/**
 * @brief Header checks and the whole-patch CRC of a COPY/ADD patch, before
 *        anything else in it is trusted or any flash is touched.
 *
 * @param end Receives the end of the records (the start of the trailer).
 */
static tmd_status_t tmd_check_records(const uint8_t* patch, size_t patch_len,
                                      const tmd_hdr_t* hdr, size_t* end) {
  if (patch_len - sizeof(tmd_hdr_t) < TMD_TRAILER_LEN) return TMD_STATUS_ERR_HDR;
  *end = patch_len - TMD_TRAILER_LEN;
#if TMD_FEAT_CRC32
  uint32_t crc = tmd_crc32_update(0xFFFFFFFFu, patch, *end) ^ 0xFFFFFFFFu;
  if (crc != tmd_rd_u32(patch + *end)) {
    TMD_LOG("TinyMLDelta: patch CRC mismatch (got=0x%08lx)\n", (unsigned long)crc);
    return TMD_STATUS_ERR_INTEGRITY;
  }
#else
  (void)patch; /* a build without CRC32 checks no digests */
#endif
  if (hdr->algo != 1u || hdr->flags != (TMD_FLAG_COPYADD | TMD_FLAG_RECORDS)) {
    TMD_LOG("TinyMLDelta: COPY/ADD algo=%u flags=0x%04x not supported\n",
            (unsigned)hdr->algo, (unsigned)hdr->flags);
    return TMD_STATUS_ERR_UNSUPPORTED;
  }
  return TMD_STATUS_OK;
}

/**
 * @brief Decode one ADD payload of @p n bytes and append it.
 *
 * @param room Bytes left before target_len; decoding more is ERR_PARAM.
 * @param out  Receives the decoded length.
 */
static tmd_status_t tmd_record_add(tmd_writer_t* w, uint8_t enc, const uint8_t* data,
                                   uint32_t n, uint32_t room, uint32_t* out) {
  if (enc == TMD_ENC_RAW) {
    if (n > room) return TMD_STATUS_ERR_PARAM;
    if (!tmd_writer_put(w, data, n)) return TMD_STATUS_ERR_FLASH;
    *out = n;
    return TMD_STATUS_OK;
  }
#if TMD_USE_REC_RLE
  if (enc == TMD_ENC_RLE) { /* [count][value] pairs, count 0 meaning 256 */
    if (n % 2u != 0u) return TMD_STATUS_ERR_HDR;
    uint32_t total = 0;
    for (uint32_t i = 0; i < n; i += 2u) {
      uint32_t run = (data[i] == 0u) ? 256u : data[i];
      if (run > room - total) return TMD_STATUS_ERR_PARAM;
      if (!tmd_writer_fill(w, data[i + 1u], run)) return TMD_STATUS_ERR_FLASH;
      total += run;
    }
    *out = total;
    return TMD_STATUS_OK;
  }
#endif
#if TMD_FEAT_LZ4TINY
  if (enc == TMD_ENC_LZ4) { /* one block, decoded size within TMD_LZ4_WINDOW */
    int dec = tmd_lz4_block_decode(data, n, tmd_lz4_window, TMD_LZ4_WINDOW);
    if (dec < 0) return TMD_STATUS_ERR_HDR;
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
 * @brief Read one record at patch[*off], before @p end, and append its output.
 *
 * COPY reads the active slot (at @p src_addr) within base_len; ADD decodes a
 * RAW, RLE or LZ4 payload. No record may take *cursor past target_len.
 */
static tmd_status_t tmd_next_record(tmd_writer_t* w, const uint8_t* patch, size_t end,
                                    size_t* off, const tmd_hdr_t* hdr, uint32_t src_addr,
                                    uint32_t* cursor) {
  if (*off >= end) return TMD_STATUS_ERR_HDR;
  uint8_t op = patch[(*off)++];
  uint32_t a = 0;   /* COPY source offset, or ADD payload length */
  uint32_t len = 0; /* bytes the record appends */
  if (op == TMD_OP_COPY) {
    if (!tmd_rd_varint(patch, end, off, &a) || !tmd_rd_varint(patch, end, off, &len))
      return TMD_STATUS_ERR_HDR;
    if (!tmd_range_ok(a, len, hdr->base_len) ||
        !tmd_range_ok(*cursor, len, hdr->target_len))
      return TMD_STATUS_ERR_PARAM;
    if (!tmd_writer_copy(w, src_addr + a, len)) return TMD_STATUS_ERR_FLASH;
  } else if (op == TMD_OP_ADD) {
    if (*off >= end) return TMD_STATUS_ERR_HDR;
    uint8_t enc = patch[(*off)++];
    if (!tmd_rd_varint(patch, end, off, &a) || a > end - *off) return TMD_STATUS_ERR_HDR;
    tmd_status_t st =
        tmd_record_add(w, enc, patch + *off, a, hdr->target_len - *cursor, &len);
    if (st != TMD_STATUS_OK) return st;
    *off += a;
  } else {
    return TMD_STATUS_ERR_HDR;
  }
  *cursor += len;
  return TMD_STATUS_OK;
}

/**
 * @brief Build the inactive slot from COPY/ADD records.
 *
 * The records run from @p off to @p end (the trailer); the caller has checked
 * the whole-patch CRC. Erases the slot, then appends each record through
 * tmd_writer_t. The records must end exactly at @p end with the cursor at
 * target_len. The active slot is never written; on power loss the build
 * restarts.
 */
static tmd_status_t tmd_apply_records(const tmd_ports_t* P, const uint8_t* patch,
                                      size_t end, const tmd_hdr_t* hdr, size_t off,
                                      const tmd_slot_t* slot_src,
                                      const tmd_slot_t* slot_dst, uint32_t write_block) {
  tmd_writer_t w;
  tmd_status_t st = tmd_writer_begin(&w, P, slot_dst, write_block);
  if (st != TMD_STATUS_OK) return st;

  uint32_t cursor = 0;
  for (uint32_t i = 0; i < hdr->chunks_n; ++i) {
    st = tmd_next_record(&w, patch, end, &off, hdr, slot_src->addr, &cursor);
    if (st != TMD_STATUS_OK) {
      TMD_LOG("TinyMLDelta: record %lu rejected near byte %lu (%d)\n", (unsigned long)i,
              (unsigned long)off, (int)st);
      return st;
    }
  }

  if (off != end || cursor != hdr->target_len) {
    TMD_LOG("TinyMLDelta: COPY/ADD records end at %lu of %lu, cursor %lu of %lu\n",
            (unsigned long)off, (unsigned long)end, (unsigned long)cursor,
            (unsigned long)hdr->target_len);
    return TMD_STATUS_ERR_HDR;
  }
  if (!tmd_writer_finish(&w)) return TMD_STATUS_ERR_FLASH;
  return TMD_STATUS_OK;
}
#endif /* TMD_FEAT_COPYADD */

/**
 * @brief Parse metadata TLV block from the patch header.
 *
 * Core understands the standard TLVs; vendor TLVs are ignored.
 *
 * @param buf       Pointer to TLV blob.
 * @param meta_len  Length of TLV blob in bytes.
 * @param meta      Output: parsed metadata state.
 *
 * @return TMD_STATUS_OK on success, error status otherwise.
 */
static tmd_status_t tmd_parse_meta(const uint8_t* buf, uint16_t meta_len,
                                   tmd_meta_state_t* meta) {
  memset(meta, 0, sizeof(*meta));
  uint16_t off = 0;

  TMD_LOG("TinyMLDelta: parsing meta TLVs (meta_len=%u)\n", (unsigned)meta_len);

  while (off + sizeof(tmd_meta_tlv_t) <= meta_len) {
    const tmd_meta_tlv_t* tlv = (const tmd_meta_tlv_t*)(buf + off);
    uint16_t val_off = off + sizeof(tlv->tag) + sizeof(tlv->len);
    uint16_t avail = (uint16_t)(meta_len - val_off);

    if (tlv->len > avail) {
      TMD_LOG("TinyMLDelta: TLV length exceed (tag=%u len=%u avail=%u)\n",
              (unsigned)tlv->tag, (unsigned)tlv->len, (unsigned)avail);
      return TMD_STATUS_ERR_HDR;
    }

    const uint8_t* val = buf + val_off;
    switch (tlv->tag) {
      case TMD_META_REQ_ARENA_BYTES:
        if (tlv->len == 4) {
          meta->req_arena_bytes = (uint32_t)val[0] | ((uint32_t)val[1] << 8) |
                                  ((uint32_t)val[2] << 16) | ((uint32_t)val[3] << 24);
          TMD_LOG("TinyMLDelta: meta.req_arena_bytes=%lu\n",
                  (unsigned long)meta->req_arena_bytes);
        }
        break;
      case TMD_META_TFLM_ABI:
        if (tlv->len == 2) {
          meta->tflm_abi = (uint16_t)((uint16_t)val[0] | ((uint16_t)val[1] << 8));
          TMD_LOG("TinyMLDelta: meta.tflm_abi=%u\n", (unsigned)meta->tflm_abi);
        }
        break;
      case TMD_META_OPSET_HASH:
        if (tlv->len == 4) {
          meta->opset_hash = (uint32_t)val[0] | ((uint32_t)val[1] << 8) |
                             ((uint32_t)val[2] << 16) | ((uint32_t)val[3] << 24);
          TMD_LOG("TinyMLDelta: meta.opset_hash=0x%08lx\n",
                  (unsigned long)meta->opset_hash);
        }
        break;
      case TMD_META_IO_HASH:
        if (tlv->len == 4) {
          meta->io_hash = (uint32_t)val[0] | ((uint32_t)val[1] << 8) |
                          ((uint32_t)val[2] << 16) | ((uint32_t)val[3] << 24);
          TMD_LOG("TinyMLDelta: meta.io_hash=0x%08lx\n", (unsigned long)meta->io_hash);
        }
        break;
      default:
        /* Vendor / unknown TLVs are ignored by core. */
        TMD_LOG("TinyMLDelta: meta TLV ignored (tag=%u len=%u)\n", (unsigned)tlv->tag,
                (unsigned)tlv->len);
        break;
    }

    off = (uint16_t)(val_off + tlv->len);
  }

  return TMD_STATUS_OK;
}

/**
 * @brief Enforce firmware guardrails based on metadata TLVs.
 *
 * Checks:
 *   - Required arena <= firmware's configured arena.
 *   - Required TFLM ABI <= firmware ABI.
 *   - Optional opset hash match.
 *   - Optional IO hash match (if enabled).
 *
 * @param meta Parsed metadata state.
 *
 * @return TMD_STATUS_OK if all guardrails pass, error otherwise.
 */
static tmd_status_t tmd_check_guardrails(const tmd_meta_state_t* meta) {
  TMD_LOG("TinyMLDelta: guardrail check\n");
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

  if (meta->req_arena_bytes && meta->req_arena_bytes > TMD_FIRMWARE_ARENA_BYTES) {
    TMD_LOG("TinyMLDelta: arena guardrail fail (%lu > %lu)\n",
            (unsigned long)meta->req_arena_bytes,
            (unsigned long)TMD_FIRMWARE_ARENA_BYTES);
    return TMD_STATUS_ERR_GUARDRAIL;
  }
  if (meta->tflm_abi && meta->tflm_abi > TMD_FIRMWARE_TFLM_ABI) {
    TMD_LOG("TinyMLDelta: TFLM ABI guardrail fail (%u > %u)\n", (unsigned)meta->tflm_abi,
            (unsigned)TMD_FIRMWARE_TFLM_ABI);
    return TMD_STATUS_ERR_GUARDRAIL;
  }
  /* With the default firmware hash of 0 the expansion reads "0u && h && h != 0u",
   * which cppcheck flags as redundant; the check matters when firmware sets a
   * hash. The guardrails are reworked in roadmap 1.7. */
  if (TMD_FIRMWARE_OPSET_HASH &&
      /* cppcheck-suppress knownConditionTrueFalse */
      meta->opset_hash && meta->opset_hash != TMD_FIRMWARE_OPSET_HASH) {
    TMD_LOG("TinyMLDelta: opset hash mismatch\n");
    return TMD_STATUS_ERR_GUARDRAIL;
  }
#if TMD_ENFORCE_IO_HASH
  if (TMD_FIRMWARE_IO_HASH &&
      /* cppcheck-suppress knownConditionTrueFalse ; see the opset check above */
      meta->io_hash && meta->io_hash != TMD_FIRMWARE_IO_HASH) {
    TMD_LOG("TinyMLDelta: IO hash mismatch\n");
    return TMD_STATUS_ERR_GUARDRAIL;
  }
#endif
  return TMD_STATUS_OK;
}

#if TMD_FEAT_VERIFY_SIG
/**
 * @brief Verify patch authenticity via the platform verifier (fail-closed).
 *
 * The core is crypto-agnostic — the platform's verify_patch() implements the
 * scheme (SHA-256 + Ed25519/ECDSA, secure element, or SUIT+COSE). If no
 * verifier is configured, the patch is rejected.
 */
static tmd_status_t tmd_verify_sig(const tmd_ports_t* P, const uint8_t* patch,
                                   size_t patch_len) {
  if (!P->verify_patch) {
    TMD_LOG("TinyMLDelta: VERIFY_SIG enabled but no verify_patch port\n");
    return TMD_STATUS_ERR_SIGNATURE;
  }
  if (!P->verify_patch(patch, patch_len)) {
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
 * Reads through a scratch buffer and updates the CRC incrementally, so the
 * port's crc32() (which needs the data in one buffer) is not used.
 */
static tmd_status_t tmd_flash_crc32(const tmd_ports_t* P, uint32_t addr, uint32_t len,
                                    uint32_t* out) {
  uint8_t buf[TMD_SCRATCH_SZ];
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
static tmd_status_t tmd_verify_target(const tmd_ports_t* P, const tmd_hdr_t* hdr,
                                      const tmd_slot_t* slot_dst) {
#if TMD_FEAT_CRC32
  if (hdr->algo == 1) {
    uint32_t crc = 0;
    tmd_status_t st = tmd_flash_crc32(P, slot_dst->addr, hdr->target_len, &crc);
    if (st != TMD_STATUS_OK) return st;
    uint32_t expect = tmd_rd_u32(hdr->target_chk);
    if (crc != expect) {
      TMD_LOG("TinyMLDelta: target digest mismatch (got=0x%08lx exp=0x%08lx)\n",
              (unsigned long)crc, (unsigned long)expect);
      return TMD_STATUS_ERR_INTEGRITY;
    }
  }
#else
  (void)P;
  (void)hdr;
  (void)slot_dst;
#endif
  return TMD_STATUS_OK;
}

#if TMD_FEAT_LEGACY_CHUNKS
/**
 * @brief Copy an entire slot from src to dst using the ports interface.
 *
 * This is used to clone the currently-active slot into the inactive slot
 * before applying chunk-level modifications.
 *
 * @param P   Ports vtable.
 * @param src Source slot.
 * @param dst Destination slot.
 *
 * @return TMD_STATUS_OK on success, error code otherwise.
 */
static tmd_status_t tmd_copy_slot(const tmd_ports_t* P, const tmd_slot_t* src,
                                  const tmd_slot_t* dst) {
  uint8_t buf[TMD_SCRATCH_SZ];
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
 * @brief Build the inactive slot from a positional chunk patch.
 *
 * Copies the active slot into the inactive one, then writes each chunk at its
 * offset. Chunks overwrite bytes the copy already programmed, so this path
 * needs a port that can rewrite bytes in place (RAM-like); on NOR flash the
 * write fails or the target digest check rejects the result.
 *
 * @return TMD_STATUS_OK when every chunk was written, error code otherwise.
 */
static tmd_status_t tmd_apply_chunks(const tmd_ports_t* P, const uint8_t* patch,
                                     size_t patch_len, const tmd_hdr_t* hdr, size_t off,
                                     const tmd_slot_t* slot_src,
                                     const tmd_slot_t* slot_dst) {
  /* Copy active slot to inactive slot. */
  tmd_status_t st = tmd_copy_slot(P, slot_src, slot_dst);
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: tmd_copy_slot failed (%d)\n", (int)st);
    return st;
  }

#if TMD_USE_RLE
  uint8_t scratch[TMD_SCRATCH_SZ];
#endif

  /* Apply chunks. */
  for (uint32_t idx = 0; idx < hdr->chunks_n; ++idx) {
    if (patch_len - off < sizeof(tmd_chunk_hdr_t)) {
      TMD_LOG("TinyMLDelta: not enough data for chunk hdr idx=%lu\n", (unsigned long)idx);
      return TMD_STATUS_ERR_HDR;
    }
    const tmd_chunk_hdr_t* ch = (const tmd_chunk_hdr_t*)(patch + off);
    off += sizeof(tmd_chunk_hdr_t);

    TMD_LOG("TinyMLDelta: chunk[%lu]: off=%lu len=%u enc=%u has_crc=%u\n",
            (unsigned long)idx, (unsigned long)ch->off, (unsigned)ch->len,
            (unsigned)ch->enc, (unsigned)ch->has_crc);

    /* The CRC field is part of the record whatever the build: a build without
     * CRC32 skips it rather than reading it as payload. */
    uint32_t crc_val = 0;
    if (ch->has_crc) {
      if (patch_len - off < 4) {
        TMD_LOG("TinyMLDelta: not enough data for chunk CRC idx=%lu\n",
                (unsigned long)idx);
        return TMD_STATUS_ERR_HDR;
      }
      crc_val = (uint32_t)patch[off] | ((uint32_t)patch[off + 1] << 8) |
                ((uint32_t)patch[off + 2] << 16) | ((uint32_t)patch[off + 3] << 24);
      off += 4;

      TMD_LOG("TinyMLDelta:  chunk[%lu] file_crc=0x%08lx\n", (unsigned long)idx,
              (unsigned long)crc_val);
    }
    if (ch->len > patch_len - off) {
      TMD_LOG("TinyMLDelta: chunk payload exceeds patch len idx=%lu\n",
              (unsigned long)idx);
      return TMD_STATUS_ERR_HDR;
    }
    const uint8_t* enc_data = patch + off;
    off += ch->len;

#if TMD_FEAT_CRC32
    if (ch->has_crc && P->crc32) {
      uint32_t got = P->crc32(enc_data, ch->len);
      if (got != crc_val) {
        TMD_LOG("TinyMLDelta: chunk CRC mismatch idx=%lu got=0x%08lx exp=0x%08lx\n",
                (unsigned long)idx, (unsigned long)got, (unsigned long)crc_val);
        return TMD_STATUS_ERR_INTEGRITY;
      }
    }
#else
    (void)crc_val;
#endif

    if (ch->enc == 0) { /* RAW: write verbatim from the patch buffer */
      if (!tmd_range_ok(ch->off, ch->len, slot_dst->size)) {
        TMD_LOG("TinyMLDelta: chunk out of range (off=%lu,len=%u,size=%lu)\n",
                (unsigned long)ch->off, (unsigned)ch->len, (unsigned long)slot_dst->size);
        return TMD_STATUS_ERR_PARAM;
      }
      uint32_t addr = slot_dst->addr + ch->off;
      TMD_LOG("TinyMLDelta:  chunk[%lu] RAW write addr=0x%08lx len=%u\n",
              (unsigned long)idx, (unsigned long)addr, (unsigned)ch->len);
      if (!P->flash_write(addr, enc_data, ch->len)) {
        TMD_LOG("TinyMLDelta: flash_write failed @0x%08lx len=%u\n", (unsigned long)addr,
                (unsigned)ch->len);
        return TMD_STATUS_ERR_FLASH;
      }
      /* With RLE and LZ4 both compiled out, their branches below are both
       * "return TMD_STATUS_ERR_UNSUPPORTED", which is intended. */
      /* NOLINTNEXTLINE(bugprone-branch-clone) */
    } else if (ch->enc == 1) { /* RLE: range-check, then stream decode -> flash */
#if TMD_USE_RLE
      uint32_t dec_len = tmd_rle_decoded_len(enc_data, ch->len);
      if (!tmd_range_ok(ch->off, dec_len, slot_dst->size)) {
        TMD_LOG("TinyMLDelta: chunk out of range (off=%lu,len=%lu,size=%lu)\n",
                (unsigned long)ch->off, (unsigned long)dec_len,
                (unsigned long)slot_dst->size);
        return TMD_STATUS_ERR_PARAM;
      }
      uint32_t addr = slot_dst->addr + ch->off;
      TMD_LOG("TinyMLDelta:  chunk[%lu] RLE decoded len=%lu -> addr=0x%08lx\n",
              (unsigned long)idx, (unsigned long)dec_len, (unsigned long)addr);
      tmd_status_t wst =
          tmd_rle_decode_write(P, enc_data, ch->len, scratch, sizeof(scratch), addr);
      if (wst != TMD_STATUS_OK) {
        TMD_LOG("TinyMLDelta: RLE decode/write failed idx=%lu\n", (unsigned long)idx);
        return wst;
      }
#else
      return TMD_STATUS_ERR_UNSUPPORTED;
#endif
    } else if (ch->enc == 2) { /* LZ4 block: decode into window, then flash */
#if TMD_FEAT_LZ4TINY
      int dec = tmd_lz4_block_decode(enc_data, ch->len, tmd_lz4_window, TMD_LZ4_WINDOW);
      if (dec < 0) {
        TMD_LOG("TinyMLDelta: LZ4 decode failed idx=%lu\n", (unsigned long)idx);
        return TMD_STATUS_ERR_HDR;
      }
      if (!tmd_range_ok(ch->off, (uint32_t)dec, slot_dst->size)) {
        TMD_LOG("TinyMLDelta: chunk out of range (off=%lu,len=%d,size=%lu)\n",
                (unsigned long)ch->off, dec, (unsigned long)slot_dst->size);
        return TMD_STATUS_ERR_PARAM;
      }
      uint32_t addr = slot_dst->addr + ch->off;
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
      TMD_LOG("TinyMLDelta: unsupported encoding %u\n", (unsigned)ch->enc);
      return TMD_STATUS_ERR_UNSUPPORTED;
    }
  }

  return TMD_STATUS_OK;
}
#endif /* TMD_FEAT_LEGACY_CHUNKS */

/**
 * @brief Apply a TinyMLDelta patch already resident in memory.
 *
 * Flow:
 *   1. Check the header; for a COPY/ADD patch, also the whole-patch CRC.
 *   2. Check the signature, when TMD_FEAT_VERIFY_SIG is set.
 *   3. Parse metadata TLVs and enforce guardrails; check the base digest.
 *   4. Build the inactive slot: from COPY/ADD records or an old COPY/ADD stream, or by
 *      copying the active slot and writing positional chunks over it.
 *   5. Read the inactive slot back and check the target digest.
 *   6. Flip the active slot to the updated one.
 * Nothing is written to flash before step 4.
 *
 * @param patch      Pointer to patch bytes.
 * @param patch_len  Length of patch in bytes.
 *
 * @return TMD_STATUS_OK on success, error code otherwise.
 */
tmd_status_t tmd_apply_patch_from_memory(const uint8_t* patch, size_t patch_len) {
  const tmd_ports_t* P = tmd_ports();
  const tmd_layout_t* L = tmd_layout();
  if (!P || !L || !patch || patch_len < sizeof(tmd_hdr_t)) {
    TMD_LOG("TinyMLDelta: invalid params (P=%p L=%p patch=%p len=%lu)\n", (const void*)P,
            (const void*)L, (const void*)patch, (unsigned long)patch_len);
    return TMD_STATUS_ERR_PARAM;
  }

  const tmd_hdr_t* hdr = (const tmd_hdr_t*)patch;

  /* Patch header debug. */
  TMD_LOG("TinyMLDelta: ---- Patch Header ----\n");
  TMD_LOG("TinyMLDelta: v=%u algo=%u chunks_n=%u\n", (unsigned)hdr->v,
          (unsigned)hdr->algo, (unsigned)hdr->chunks_n);
  TMD_LOG("TinyMLDelta: base_len=%lu target_len=%lu\n", (unsigned long)hdr->base_len,
          (unsigned long)hdr->target_len);
  TMD_LOG("TinyMLDelta: meta_len=%u flags=0x%04x\n", (unsigned)hdr->meta_len,
          (unsigned)hdr->flags);

  /* End of the records: the patch end for positional chunks, the trailer for
   * the COPY/ADD format. */
  size_t end = patch_len;
  tmd_status_t st = TMD_STATUS_OK;
  if (TMD_IS_RECORDS(hdr)) {
#if TMD_FEAT_COPYADD
    st = tmd_check_records(patch, patch_len, hdr, &end);
    if (st != TMD_STATUS_OK) return st;
#else
    TMD_LOG("TinyMLDelta: the COPY/ADD format needs TMD_FEAT_COPYADD\n");
    return TMD_STATUS_ERR_UNSUPPORTED;
#endif
  } else if (hdr->v != TMD_VERSION) {
    TMD_LOG("TinyMLDelta: unsupported patch version %u\n", (unsigned)hdr->v);
    return TMD_STATUS_ERR_HDR;
  }

#if TMD_FEAT_VERIFY_SIG
  /* Authenticity before any metadata is trusted or flash is touched. A COPY/ADD
   * patch's CRC is checked first, so a corrupted patch reports INTEGRITY. */
  {
    tmd_status_t sst = tmd_verify_sig(P, patch, patch_len);
    if (sst != TMD_STATUS_OK) return sst;
  }
#endif

#if TMD_USE_CRC32
  if (hdr->algo != 1) {
    TMD_LOG("TinyMLDelta: algo=%u not supported (expected CRC32=1)\n",
            (unsigned)hdr->algo);
    return TMD_STATUS_ERR_UNSUPPORTED;
  }
#else
  (void)hdr;
#endif

  size_t off = sizeof(tmd_hdr_t);
  if (hdr->meta_len > end - off) {
    TMD_LOG("TinyMLDelta: meta_len out of range (off=%lu meta_len=%u end=%lu)\n",
            (unsigned long)off, (unsigned)hdr->meta_len, (unsigned long)end);
    return TMD_STATUS_ERR_HDR;
  }

  /* Parse metadata TLVs. */
  tmd_meta_state_t meta;
  st = tmd_parse_meta(patch + off, hdr->meta_len, &meta);
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: tmd_parse_meta failed (%d)\n", (int)st);
    return st;
  }

  /* Guardrail checks. */
  st = tmd_check_guardrails(&meta);
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: guardrail check failed (%d)\n", (int)st);
    return st;
  }

  off += hdr->meta_len;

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
  if (hdr->target_len > slot_dst->size || hdr->base_len > slot_src->size) {
    TMD_LOG("TinyMLDelta: base_len %lu or target_len %lu larger than the slot (%lu)\n",
            (unsigned long)hdr->base_len, (unsigned long)hdr->target_len,
            (unsigned long)slot_dst->size);
    return TMD_STATUS_ERR_PARAM;
  }

#if TMD_FEAT_VERIFY_BASE && TMD_FEAT_CRC32
  /* Verify the active slot matches the patch's base digest (CRC32). Rejects a
   * patch generated for a different base model before any flash is touched. */
  if (hdr->algo == 1) {
    uint32_t crc = 0;
    st = tmd_flash_crc32(P, slot_src->addr, hdr->base_len, &crc);
    if (st != TMD_STATUS_OK) return st;
    uint32_t expect = tmd_rd_u32(hdr->base_chk);
    if (crc != expect) {
      TMD_LOG("TinyMLDelta: base digest mismatch (got=0x%08lx exp=0x%08lx)\n",
              (unsigned long)crc, (unsigned long)expect);
      return TMD_STATUS_ERR_INTEGRITY;
    }
  }
#endif

  /* Build the inactive slot. COPY/ADD records and old COPY/ADD streams write it from
   * the start; positional chunk patches copy the active slot and overwrite
   * parts of it. */
  if (TMD_IS_RECORDS(hdr)) {
#if TMD_FEAT_COPYADD
    st = tmd_apply_records(P, patch, end, hdr, off, slot_src, slot_dst, L->write_block);
#else
    return TMD_STATUS_ERR_UNSUPPORTED; /* not reached: refused with the header */
#endif
  } else if (hdr->flags & TMD_FLAG_COPYADD) {
#if TMD_FEAT_COPYADD
    st = tmd_apply_copyadd(P, patch, patch_len, hdr, off, slot_src, slot_dst,
                           L->write_block);
#else
    TMD_LOG("TinyMLDelta: COPY/ADD patch but TMD_FEAT_COPYADD disabled\n");
    return TMD_STATUS_ERR_UNSUPPORTED;
#endif
  } else {
#if TMD_FEAT_LEGACY_CHUNKS
    st = tmd_apply_chunks(P, patch, patch_len, hdr, off, slot_src, slot_dst);
#else
    TMD_LOG("TinyMLDelta: positional chunk patch but TMD_FEAT_LEGACY_CHUNKS disabled\n");
    return TMD_STATUS_ERR_UNSUPPORTED;
#endif
  }
  if (st != TMD_STATUS_OK) {
    TMD_LOG("TinyMLDelta: building slot %u failed (%d)\n", (unsigned)inactive, (int)st);
    return st;
  }

  /* Never activate a slot that does not hold the target. */
  st = tmd_verify_target(P, hdr, slot_dst);
  if (st != TMD_STATUS_OK) return st;

  if (!P->set_active_slot(inactive)) {
    TMD_LOG("TinyMLDelta: set_active_slot(%u) failed\n", (unsigned)inactive);
    return TMD_STATUS_ERR_FLASH;
  }

  TMD_LOG("TinyMLDelta: patch applied OK, new active slot=%u\n", (unsigned)inactive);
  return TMD_STATUS_OK;
}
