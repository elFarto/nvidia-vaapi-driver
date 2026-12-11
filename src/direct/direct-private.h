#ifndef NVD_DIRECT_PRIVATE_H
#define NVD_DIRECT_PRIVATE_H

#include "../vabackend.h"

void directNoteBackingCreate(BackingImage *img);
void directAdvanceResourceEpoch(void);
bool directResourcesIdle(void);
void directInitBackingImage(BackingImage *img, bool importedGpuCopy);
void direct_initBackingImageFds(BackingImage *img);
BackingImage *direct_allocateBackingImage(NVDriver *drv, NVSurface *surface, bool importedGpuCopy);
void destroyBackingImage(NVDriver *drv, BackingImage *img);
void direct_attachBackingImageToSurface(NVDriver *drv, NVSurface *surface, BackingImage *img);
void directPurgeOldImportGpuCopyBackings(NVDriver *drv);
void directReleaseOldImportGpuCopyBackingCudaViews(NVDriver *drv);
void directConfigureExternalImport(NVDriver *drv);
void directCloseImportedPlaneFd(int fd, const char *reason);
bool import_to_cuda(NVDriver *drv, NVDriverImage *image, int bpc, int channels, NVCudaImage *cudaImage, CUarray *array);
bool import_to_cuda_buffer(
    NVDriver *drv,
    NVDriverImage *image,
    NVCudaImage *cudaImage
);
void directReleaseCudaImportedFd(NVCudaImage *cudaImage, const char *reason);
bool direct_importExternalSurface(NVDriver *drv, NVSurface *surface, const VADRMPRIMESurfaceDescriptor *desc);
void directReleaseWholeFrameNv12CudaArray(
    NVDriver *drv,
    BackingImage *img,
    const char *reason
);
bool directEnsureWholeFrameNv12CudaArray(NVDriver *drv, BackingImage *img);
bool directEnsureWholeFrameNv12CudaBuffer(NVDriver *drv, BackingImage *img);

#endif
