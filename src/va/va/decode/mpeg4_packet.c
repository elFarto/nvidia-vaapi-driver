#include "mpeg4_packet.h"

#include <stdint.h>
#include <stdlib.h>

#include "bitreader.h"

typedef struct vlc {
   uint16_t prefix, length, value;
} vlc;

#include "mpeg4_codes.h"

typedef struct writer {
   uint8_t* data;
   size_t pos, capacity;
   bool failed;
} writer;

static void put(writer* w, uint32_t n, uint32_t value) {
   if (n > w->capacity - w->pos) {
      w->failed = true;
      return;
   }
   while (n) {
      uint32_t room = 8 - w->pos % 8;
      uint32_t chunk = n < room ? n : room;
      n -= chunk;
      uint32_t part = (value >> n) & ((1u << chunk) - 1);
      w->data[w->pos / 8] |= part << (room - chunk);
      w->pos += chunk;
   }
}

static void copy(writer* w, nv_bitreader start, size_t end) {
   if (end > start.bits) {
      w->failed = true;
      return;
   }
   while (start.pos < end && !w->failed) {
      uint32_t n = end - start.pos > 24 ? 24 : end - start.pos;
      put(w, n, nv_bitreader_read(&start, n));
   }
}

static uint32_t symbol(nv_bitreader* r, const vlc* table, size_t count) {
   uint32_t prefix = nv_bitreader_peek(r, 16);
   size_t lo = 0, hi = count;
   while (lo + 1 < hi) {
      size_t mid = (lo + hi) / 2;
      if (table[mid].prefix <= prefix) {
         lo = mid;
      } else {
         hi = mid;
      }
   }
   const vlc* c = &table[lo];
   if (nv_bitreader_read(r, c->length) != (uint32_t)c->prefix >> (16 - c->length)) {
      r->failed = true;
   }
   return c->value;
}

#define VLC(r, table) symbol(r, table, sizeof(table) / sizeof *(table))

/* Reversible and short-header escapes have different marker and sign
 * conventions. Ordinary MPEG-4 escape 3 represents every run and level. */
static void escape(writer* w, uint32_t last, uint32_t run, int32_t level) {
   put(w, 9, 15); /* 0000011 11 */
   put(w, 1, last);
   put(w, 6, run);
   put(w, 1, 1);
   put(w, 12, level);
   put(w, 1, 1);
}

static bool texture(nv_bitreader* r, writer* w, bool intra, bool reversible, bool h263) {
   uint32_t position = intra;
   for (uint32_t i = 0; i < 64 && !r->failed && !w->failed; ++i) {
      nv_bitreader start = *r;
      uint32_t code, last;
      if (reversible || h263) {
         code = h263 ? VLC(r, ac_inter) : intra ? VLC(r, rev_intra) : VLC(r, rev_inter);
         int32_t level;
         uint32_t run;
         if (code) {
            last = code >> 12;
            run = (code >> 6) & 63;
            level = code & 63;
            if (nv_bitreader_read(r, 1)) {
               level = -level;
            }
         } else if (h263) {
            last = nv_bitreader_read(r, 1);
            run = nv_bitreader_read(r, 6);
            level = (int8_t)nv_bitreader_read(r, 8);
            if (level == -128) {
               /* H.263 escape levels outside the signed byte range use
                * five low bits and a signed six-bit high part. */
               uint32_t low = nv_bitreader_read(r, 5);
               int32_t high = (int32_t)nv_bitreader_read(r, 6);
               if (high & 32) {
                  high -= 64;
               }
               level = high * 32 + (int32_t)low;
            }
         } else {
            if (!nv_bitreader_read(r, 1)) {
               return false;
            }
            last = nv_bitreader_read(r, 1);
            run = nv_bitreader_read(r, 6);
            if (!nv_bitreader_read(r, 1)) {
               return false;
            }
            level = nv_bitreader_read(r, 11);
            if (nv_bitreader_read(r, 5) != 16) {
               return false;
            }
            if (nv_bitreader_read(r, 1)) {
               level = -level;
            }
         }
         position += run + 1;
         if (!level || position > 64) {
            return false;
         }
         /* Non-escape inter codewords are identical in both standards. */
         if (h263 && !intra && code) {
            copy(w, start, r->pos);
         } else {
            escape(w, last, run, level);
         }
      } else {
         code = intra ? VLC(r, ac_intra) : VLC(r, ac_inter);
         if (!code && nv_bitreader_read(r, 1) && nv_bitreader_read(r, 1)) {
            last = nv_bitreader_read(r, 1);
            nv_bitreader_read(r, 20);
         } else {
            if (!code) {
               code = intra ? VLC(r, ac_intra) : VLC(r, ac_inter);
               if (!code) {
                  return false;
               }
            }
            last = code >> 12;
            nv_bitreader_read(r, 1);
         }
         copy(w, start, r->pos);
      }
      if (last) {
         return !r->failed && !w->failed;
      }
   }
   return false;
}

typedef struct macroblock {
   size_t start, head, motion_end, dc[7], pattern, pattern_end, quant;
   bool skip, intra, dquant;
   uint32_t cbp;
} macroblock;

static void dc_codes(nv_bitreader* r, macroblock* mb) {
   for (uint32_t i = 0; i < 6; ++i) {
      mb->dc[i] = r->pos;
      uint32_t n = i < 4 ? VLC(r, dc_y) : VLC(r, dc_c);
      nv_bitreader_read(r, n + (n > 8));
   }
   mb->dc[6] = r->pos;
}

static void vectors(nv_bitreader* r, uint32_t count, uint32_t fcode) {
   for (uint32_t i = 0; i < count; ++i) {
      if (VLC(r, motion)) {
         nv_bitreader_read(r, fcode);
      }
   }
}

static void stuffing(writer* w) {
   put(w, 1, 0);
   put(w, (8 - w->pos % 8) % 8, 255);
}

/* The first partition carries motion (or intra DC), the second carries
 * patterns and the remaining DCs. Keep bit spans until texture arrives. */
static bool packet(nv_bitreader* r, writer* w, macroblock* list, uint32_t remaining, uint32_t* count, bool intra, uint32_t fcode, bool reversible) {
   uint32_t marker = intra ? 0x6b001 : 0x1f001;
   uint32_t length = intra ? 19 : 17;
   uint32_t n = 0;
   while (nv_bitreader_peek(r, length) != marker && !r->failed) {
      if (nv_bitreader_peek(r, intra ? 9 : 10) == 1) {
         nv_bitreader_read(r, intra ? 9 : 10);
         continue;
      }
      if (n == remaining) {
         return false;
      }
      macroblock* mb = &list[n++];
      *mb = (macroblock){.start = r->pos};
      if (!intra && nv_bitreader_read(r, 1)) {
         mb->skip = true;
         continue;
      }
      uint32_t type = intra ? VLC(r, intra_mb) : VLC(r, inter_mb);
      mb->head = r->pos;
      mb->intra = intra || (type & 4);
      mb->dquant = type & (intra ? 4 : 8);
      mb->cbp = type & 3;
      if (intra) {
         mb->quant = r->pos;
         if (mb->dquant) {
            nv_bitreader_read(r, 2);
         }
         dc_codes(r, mb);
      } else if (!mb->intra) {
         vectors(r, type & 16 ? 8 : 2, fcode);
         mb->motion_end = r->pos;
      }
   }
   if (!n || nv_bitreader_read(r, length) != marker) {
      return false;
   }
   for (uint32_t i = 0; i < n; ++i) {
      macroblock* mb = &list[i];
      if (mb->skip) {
         continue;
      }
      mb->pattern = r->pos;
      if (mb->intra) {
         nv_bitreader_read(r, 1);
      }
      mb->cbp |= (VLC(r, cbpy) ^ (mb->intra ? 0 : 15)) << 2;
      mb->pattern_end = r->pos;
      if (!intra) {
         mb->quant = r->pos;
         if (mb->dquant) {
            nv_bitreader_read(r, 2);
         }
         if (mb->intra) {
            dc_codes(r, mb);
         }
      }
   }
   if (r->failed) {
      return false;
   }
   nv_bitreader span = *r;
   for (uint32_t i = 0; i < n; ++i) {
      const macroblock* mb = &list[i];
      if (mb->skip) {
         put(w, 1, 1);
         continue;
      }
      span.pos = mb->start;
      copy(w, span, mb->head);
      span.pos = mb->pattern;
      copy(w, span, mb->pattern_end);
      if (mb->dquant) {
         span.pos = mb->quant;
         copy(w, span, mb->quant + 2);
      }
      if (!mb->intra) {
         span.pos = mb->head;
         copy(w, span, mb->motion_end);
      }
      for (uint32_t j = 0; j < 6; ++j) {
         if (mb->intra) {
            span.pos = mb->dc[j];
            copy(w, span, mb->dc[j + 1]);
         }
         if ((mb->cbp & (32 >> j)) && !texture(r, w, mb->intra, reversible, false)) {
            return false;
         }
      }
   }
   *count = n;
   return !w->failed && !r->failed;
}

static bool partitions(nv_bitreader* r, writer* w, macroblock* list, uint32_t total, const nvdec_mpeg4_pic_s* p, bool reversible) {
   uint32_t mb_bits = 1;
   while ((1u << mb_bits) < total) {
      ++mb_bits;
   }
   uint32_t done = 0;
   while (done < total) {
      uint32_t count;
      if (!packet(r, w, list, total - done, &count, p->ptype == MPEG4_I, p->vop_fcode_forward, reversible)) {
         return false;
      }
      done += count;
      stuffing(w);
      if (done < total) {
         nv_bitreader_read(r, 8 - r->pos % 8);
         nv_bitreader header = *r;
         if (nv_bitreader_read(r, 16 + p->vop_fcode_forward) != 1 || nv_bitreader_read(r, mb_bits) != done || !nv_bitreader_read(r, 5) || nv_bitreader_read(r, 1)) {
            return false;
         }
         copy(w, header, r->pos);
      }
   }
   return !r->failed && !w->failed;
}

static void emit_dc(writer* w, int32_t diff, bool luma) {
   uint32_t n = 0;
   for (int32_t v = abs(diff); v; v >>= 1) {
      ++n;
   }
   const vlc* table = luma ? dc_y : dc_c;
   for (uint32_t i = 0; i < sizeof dc_y / sizeof *dc_y; ++i) {
      if (table[i].value == n) {
         put(w, table[i].length, table[i].prefix >> (16 - table[i].length));
         put(w, n, diff < 0 ? diff - 1 : diff);
         if (n > 8) {
            put(w, 1, 1);
         }
         return;
      }
   }
   w->failed = true;
}

static uint32_t dc_scale(uint32_t q, bool luma) {
   if (q < 5) {
      return 8;
   }
   if (!luma) {
      return q < 25 ? (q + 13) / 2 : q - 6;
   }
   return q < 9 ? 2 * q : q < 25 ? q + 8 : 2 * q - 16;
}

/* H.263 baseline uses absolute intra DC and the inter VLC for all AC.
 * Keep a one-block border of neutral DC predictors around each plane. */
static bool short_packet(nv_bitreader* r, writer* w, uint32_t width, uint32_t height, bool intra, uint32_t q, int32_t* dc) {
   uint32_t stride = 2 * width + 1;
   uint32_t plane = stride * (2 * height + 1);
   uint32_t chroma = (width + 1) * (height + 1);
   for (uint32_t i = 0; i < plane + 2 * chroma; ++i) {
      dc[i] = 1024;
   }
   uint32_t mb_bits = 1;
   while ((1u << mb_bits) < width * height) {
      ++mb_bits;
   }
   for (uint32_t i = 0; i < width * height && !r->failed;) {
      /* A baseline GOB starts on a row boundary. Recreate the
       * equivalent video packet and reset the top DC predictors. */
      if (i && !(i % width) && !nv_bitreader_peek(r, 16)) {
         uint32_t row = i / width;
         uint32_t rows = height > 36 ? 4 : height > 18 ? 2 : 1;
         while (!r->failed && !nv_bitreader_read(r, 1)) {
         }
         if (r->failed || nv_bitreader_read(r, 5) * rows != row) {
            return false;
         }
         nv_bitreader_read(r, 2); /* GFID */
         q = nv_bitreader_read(r, 5);
         if (r->failed || !q) {
            return false;
         }
         stuffing(w);
         put(w, 17, 1);
         put(w, mb_bits, i);
         put(w, 5, q);
         put(w, 1, 0);
         for (uint32_t k = 0; k < stride; ++k) {
            dc[2 * row * stride + k] = 1024;
         }
         for (uint32_t k = 0; k <= width; ++k) {
            dc[plane + row * (width + 1) + k] = 1024;
            dc[plane + chroma + row * (width + 1) + k] = 1024;
         }
      }
      nv_bitreader start = *r;
      if (!intra && nv_bitreader_read(r, 1)) {
         put(w, 1, 1);
         ++i;
         continue;
      }
      uint32_t type = intra ? VLC(r, intra_mb) : VLC(r, inter_mb);
      if (type == (intra ? 8 : 20)) {
         continue;
      }
      bool spatial = intra || (type & 4);
      copy(w, start, r->pos);
      if (spatial) {
         put(w, 1, 0); /* ac_pred_flag */
      }
      start = *r;
      uint32_t cbp = (type & 3) | ((VLC(r, cbpy) ^ (spatial ? 0 : 15)) << 2);
      if (type & (intra ? 4 : 8)) {
         static const int32_t delta[] = {-1, -2, 1, 2};
         q += delta[nv_bitreader_read(r, 2)];
         if (!q || q > 31) {
            return false;
         }
      }
      if (!spatial) {
         vectors(r, type & 16 ? 8 : 2, 1);
      }
      copy(w, start, r->pos);
      for (uint32_t j = 0; j < 6; ++j) {
         if (spatial) {
            uint32_t x = i % width, y = i / width;
            uint32_t pitch = j < 4 ? stride : width + 1;
            uint32_t pos = j < 4 ? (2 * y + 1 + j / 2) * stride + 2 * x + 1 + j % 2 : plane + (j - 4) * chroma + (y + 1) * pitch + x + 1;
            int32_t left = dc[pos - 1], above = dc[pos - pitch], corner = dc[pos - pitch - 1];
            int32_t pred = abs(left - corner) < abs(above - corner) ? above : left;
            int32_t value = nv_bitreader_read(r, 8);
            if (!value || value == 128) {
               return false;
            }
            int32_t scale = dc_scale(q, j < 4);
            int32_t level = ((value == 255 ? 128 : value) * 8 + scale / 2) / scale;
            dc[pos] = level * scale;
            emit_dc(w, level - (pred + scale / 2) / scale, j < 4);
         }
         if ((cbp & (32 >> j)) && !texture(r, w, spatial, false, true)) {
            return false;
         }
      }
      ++i;
   }
   stuffing(w);
   return !r->failed && !w->failed;
}

VAStatus nv_va_mpeg4_repack(nv_picture_mpeg4* pic, uint32_t header_bits, uint32_t quant, bool reversible, bool h263) {
   nv_bitstream* stream = &pic->base.stream;
   uint32_t width = (pic->base.coded.width + 15) / 16;
   uint32_t height = (pic->base.coded.height + 15) / 16;
   if (!width || !height || width > 128 || height > 128 || stream->size > UINT32_MAX / 16 || header_bits >= stream->size * 8) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   /* Short VLCs can expand to 30-bit escapes. Limit both allocation
    * and output length even if the client supplies a corrupt packet. */
   uint32_t factor = h263 || reversible ? 12 : 1;
   if (stream->size > (64u * 1024 * 1024) / factor) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   size_t bytes = stream->size * factor + 2 * width * height + 16;
   if (bytes > 64 * 1024 * 1024) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   nv_bitreader r;
   nv_bitreader_init(&r, stream->data, stream->size);
   writer w = {.data = calloc(1, bytes), .capacity = bytes * 8};
   void* work = h263 ? calloc(3 * (2 * width + 1) * (2 * height + 1), sizeof(int32_t)) : calloc(width * height, sizeof(macroblock));
   if (!w.data || !work) {
      free(w.data);
      free(work);
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   copy(&w, r, header_bits);
   r.pos = header_bits;
   bool ok =
       h263 ? short_packet(&r, &w, width, height, pic->setup.ptype == MPEG4_I, quant, work) : partitions(&r, &w, work, width * height, &pic->setup, reversible);
   free(work);
   if (!ok) {
      free(w.data);
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   free(stream->data);
   stream->data = w.data;
   stream->size = w.pos / 8;
   stream->capacity = bytes;
   return VA_STATUS_SUCCESS;
}
