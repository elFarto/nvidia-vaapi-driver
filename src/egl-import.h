#ifndef NVD_EGL_IMPORT_H
#define NVD_EGL_IMPORT_H

#include "vabackend.h"

void egl_initBackingImageFds(BackingImage *img);
bool egl_destroyBackingImage(NVDriver *drv, BackingImage *img);
void egl_attachBackingImageToSurface(NVSurface *surface, BackingImage *img);
bool egl_importExternalSurface(NVDriver *drv, NVSurface *surface, const VADRMPRIMESurfaceDescriptor *desc);
void eglResetImportState(void);
void eglConfigureExternalImport(NVDriver *drv);

#endif
