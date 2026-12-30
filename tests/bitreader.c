#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "bitreader.h"

#define CHECK(cond)                                                        \
   do {                                                                    \
      if (!(cond)) {                                                       \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
         exit(EXIT_FAILURE);                                               \
      }                                                                    \
   } while (0)

int32_t main(void) {
   static const uint8_t bytes[] = {0xab, 0xcd, 0xef};
   nv_bitreader r;
   nv_bitreader_init(&r, bytes, sizeof bytes);
   CHECK(r.bits == 24 && r.pos == 0 && !r.failed);
   CHECK(nv_bitreader_remaining(&r) == 24);
   CHECK(nv_bitreader_peek(&r, 4) == 0xa);
   CHECK(nv_bitreader_peek(&r, 16) == 0xabcd);
   CHECK(r.pos == 0);
   CHECK(nv_bitreader_read(&r, 4) == 0xa);
   CHECK(nv_bitreader_read(&r, 8) == 0xbc);
   CHECK(r.pos == 12);
   CHECK(nv_bitreader_skip(&r, 4));
   CHECK(r.pos == 16);
   CHECK(nv_bitreader_read(&r, 8) == 0xef);
   CHECK(nv_bitreader_remaining(&r) == 0);
   CHECK(!nv_bitreader_skip(&r, 1));
   CHECK(r.failed);
   CHECK(nv_bitreader_read(&r, 1) == 0);

   nv_bitreader_init(&r, bytes, sizeof bytes);
   CHECK(nv_bitreader_read(&r, 5) == 0x15);
   nv_bitreader_align(&r);
   CHECK(r.pos == 8);
   CHECK(nv_bitreader_read(&r, 8) == 0xcd);
   CHECK(nv_bitreader_peek(&r, 16) == 0xef00);
   CHECK(nv_bitreader_read(&r, 8) == 0xef);
   CHECK(nv_bitreader_remaining(&r) == 0);
   CHECK(nv_bitreader_read(&r, 1) == 0);
   CHECK(r.failed);

   nv_bitreader_init(&r, nullptr, 1);
   CHECK(r.failed);

   printf("bitreader: PASS\n");
   return 0;
}
