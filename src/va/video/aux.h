#ifndef NV_AUX_H
#define NV_AUX_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "rm/memory.h"

typedef struct nv_decoder_aux {
   rm_memory* memory;
   rm_cpu_mapping cpu;
   rm_gpu_mapping gpu;
   uint64_t size;
   _Atomic uint32_t refs;
} nv_decoder_aux;

int32_t nv_decoder_aux_alloc_local(rm_device* dev, uint64_t bytes, nv_decoder_aux** out);
int32_t nv_decoder_aux_alloc_cpu(rm_device* dev, uint64_t bytes, nv_decoder_aux** out);
void nv_decoder_aux_ref(nv_decoder_aux* aux);
void nv_decoder_aux_unref(nv_decoder_aux* aux);

#endif
