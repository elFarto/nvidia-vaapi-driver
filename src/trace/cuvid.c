/* Only preload this interposer in NVDEC clients. FFmpeg looks up the
 * CUVID entry points on a private libnvcuvid handle at runtime. */
#define _GNU_SOURCE
#include "submission.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

typedef int32_t (*decode_picture_fn)(void *, void *);
static _Atomic(decode_picture_fn) decode_picture;

static int32_t traced_decode_picture(void *decoder, void *picture)
{
    int32_t result = decode_picture(decoder, picture);
    int32_t saved = errno;
    submission_snapshot(result);
    errno = saved;
    return result;
}

/* Post-processing may be deferred until the client requests an output. */
typedef int32_t (*map_frame_fn)(void *, int32_t, unsigned long long *, uint32_t *, void *);
static _Atomic(map_frame_fn) map_frame;

static int32_t traced_map_frame(void *decoder, int32_t index, unsigned long long *ptr,
                            uint32_t *pitch, void *params)
{
    int32_t result = map_frame(decoder, index, ptr, pitch, params);
    int32_t saved = errno;
    submission_after_map(result);
    errno = saved;
    return result;
}

void *dlsym(void *handle, const char *name)
{
    /* Original x86-64 glibc symbol, including on glibc >= 2.34. */
    void *(*lookup)(void *, const char *) = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    void *fn = lookup(handle, name);
    if (fn && !strcmp(name, "cuvidDecodePicture")) {
        decode_picture = fn;
        return traced_decode_picture;
    }
    if (fn && !strcmp(name, "cuvidMapVideoFrame64")) {
        map_frame = fn;
        return traced_map_frame;
    }
    return fn;
}
