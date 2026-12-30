#ifndef NV_RM_BACKEND_H
#define NV_RM_BACKEND_H

#include <stdint.h>

typedef struct rm_profile rm_profile;
typedef struct rm_abi_ops rm_abi_ops;
typedef struct rm_channel_ops rm_channel_ops;

typedef struct rm_backend {
   const rm_abi_ops* abi;
   const rm_channel_ops* channel;
} rm_backend;

int32_t rm_backend_select(uint32_t branch, const rm_profile* profile, rm_backend* out);

#endif
