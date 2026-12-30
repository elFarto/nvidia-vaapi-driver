#ifndef NV_INPUT_H
#define NV_INPUT_H

#include <stdbool.h>
#include <stdint.h>

#include "rm/memory.h"

typedef struct nv_input_pool nv_input_pool;
typedef struct nv_decoder_input nv_decoder_input;

struct nv_decoder_input {
   nv_input_pool* pool;
   nv_decoder_input* next;
   rm_memory* memory;
   rm_cpu_mapping cpu;
   rm_gpu_mapping gpu;
   uint64_t size;
};

struct nv_input_pool {
   nv_decoder_input* idle;
   bool closing;
};

nv_decoder_input* nv_input_pool_acquire(nv_input_pool* pool, rm_device* dev, uint64_t bytes);
void nv_decoder_input_release(nv_decoder_input* input);
void nv_decoder_input_detach(nv_decoder_input* input, rm_gpu_mapping* gpu, rm_cpu_mapping* cpu, rm_memory** memory);
void nv_input_pool_fini(nv_input_pool* pool);

#endif
