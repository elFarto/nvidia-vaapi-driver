#ifndef NVD_DRIVER_PRIVATE_H
#define NVD_DRIVER_PRIVATE_H

#include "vabackend.h"
#include <sys/stat.h>

unsigned long long nv_getmonotonic_us(void);
uint64_t counterLoad(const uint64_t *value);
uint64_t counterAdd(uint64_t *value, uint64_t delta);
uint64_t counterSub(uint64_t *value, uint64_t delta);
void counterUpdatePeak(uint64_t *peak, uint64_t candidate);
bool recycleCudaContextAfterLastSession(NVDriver *drv, const char *reason);
void appendBuffer(AppendableBuffer *ab, const void *buf, uint64_t size);
void freeBuffer(AppendableBuffer *ab);
Object allocateObject(NVDriver *drv, ObjectType type, size_t allocatePtrSize);
void* getObjectPtr(NVDriver *drv, ObjectType type, VAGenericID id);
void deleteObject(NVDriver *drv, VAGenericID id);
bool isVideoProcEntrypoint(VAEntrypoint entrypoint);
CudaFunctions *nvCudaFunctions(void);
uint32_t nvDriverInstanceCount(void);

bool backingImageFdMatchesStat(const BackingImage *img, const struct stat *fdStat, int index);

#endif
