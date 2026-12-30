/* Test-only interposer that supplies client DMA-BUFs to vaCreateSurfaces.
 * NV_TEST_IMPORT=gbm allocates NV12 GBM buffers; NV_TEST_IMPORT=export uses
 * freshly exported surfaces so the test covers both higher-GOB copy and
 * two-GOB direct decoder destinations. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <gbm.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

#define MAX_OBJECTS 256

static int32_t drm_fd = -1;
static struct gbm_device* gbm;
static struct gbm_bo* bos[MAX_OBJECTS];
static uint32_t bo_count;
static VASurfaceID donors[MAX_OBJECTS];
static uint32_t donor_count;

static int32_t init_gbm(void) {
   if (gbm) {
      return 0;
   }
   const char* node = getenv("NV_TEST_DRM");
   if (!node || !*node) {
      node = "/dev/dri/renderD128";
   }
   drm_fd = open(node, O_RDWR | O_CLOEXEC);
   if (drm_fd < 0) {
      perror(node);
      return -errno;
   }
   gbm = gbm_create_device(drm_fd);
   if (!gbm) {
      fprintf(stderr, "failed to create GBM device for %s\n", node);
      return -ENODEV;
   }
   return 0;
}

static int32_t fill_export_descriptor(VADisplay dpy, uint32_t format, uint32_t width, uint32_t height, VASurfaceAttrib* attrs, uint32_t num_attrs,
                                  VADRMPRIMESurfaceDescriptor* desc) {
   typeof(&vaCreateSurfaces) real_create = dlsym(RTLD_NEXT, "vaCreateSurfaces");
   typeof(&vaExportSurfaceHandle) real_export = dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
   if (!real_create || !real_export || donor_count >= MAX_OBJECTS) {
      return -ENOSPC;
   }
   VASurfaceID donor = VA_INVALID_SURFACE;
   VAStatus status = real_create(dpy, format, width, height, &donor, 1, attrs, num_attrs);
   if (status != VA_STATUS_SUCCESS) {
      fprintf(stderr, "import test donor create failed: %d\n", status);
      return -EIO;
   }
   donors[donor_count++] = donor;
   uint32_t flags = getenv("NV_TEST_SEPARATE") ? VA_EXPORT_SURFACE_SEPARATE_LAYERS : VA_EXPORT_SURFACE_COMPOSED_LAYERS;
   status = real_export(dpy, donor, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, flags, desc);
   if (status != VA_STATUS_SUCCESS) {
      fprintf(stderr, "import test donor export failed: %d\n", status);
      return -EIO;
   }
   return 0;
}

VAStatus vaCreateSurfaces(VADisplay dpy, uint32_t format, uint32_t width, uint32_t height, VASurfaceID* ids, uint32_t count,
                          VASurfaceAttrib* attrs, uint32_t num_attrs) {
   typeof(&vaCreateSurfaces) real = dlsym(RTLD_NEXT, "vaCreateSurfaces");
   if (!real) {
      return VA_STATUS_ERROR_UNKNOWN;
   }
   const char* mode = getenv("NV_TEST_IMPORT");
   if (!mode || !*mode || !ids || !count) {
      return real(dpy, format, width, height, ids, count, attrs, num_attrs);
   }
   bool use_gbm = !strcmp(mode, "gbm");
   bool use_export = !strcmp(mode, "export");
   if (!use_gbm && !use_export) {
      return real(dpy, format, width, height, ids, count, attrs, num_attrs);
   }
   if (use_gbm) {
      if (format != VA_RT_FORMAT_YUV420) {
         return real(dpy, format, width, height, ids, count, attrs, num_attrs);
      }
      int32_t rc = init_gbm();
      if (rc) {
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
   }
   if (bo_count + count > MAX_OBJECTS || donor_count + count > MAX_OBJECTS) {
      return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
   }
   VADRMPRIMESurfaceDescriptor* descs = calloc(count, sizeof *descs);
   int32_t* fds = calloc(count, sizeof *fds);
   if (!descs || !fds) {
      free(descs);
      free(fds);
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   for (uint32_t i = 0; i < count; ++i) {
      if (use_export) {
         int32_t rc = fill_export_descriptor(dpy, format, width, height, attrs, num_attrs, &descs[i]);
         if (rc) {
            free(descs);
            free(fds);
            return VA_STATUS_ERROR_OPERATION_FAILED;
         }
         continue;
      }
      struct gbm_bo* bo = gbm_bo_create(gbm, width, height, DRM_FORMAT_NV12, GBM_BO_USE_RENDERING);
      if (!bo) {
         fprintf(stderr, "import test GBM allocation failed\n");
         free(descs);
         free(fds);
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      bos[bo_count++] = bo;
      int32_t fd = gbm_bo_get_fd(bo);
      if (fd < 0) {
         free(descs);
         free(fds);
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      off_t size = lseek(fd, 0, SEEK_END);
      if (size <= 0) {
         close(fd);
         free(descs);
         free(fds);
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      VADRMPRIMESurfaceDescriptor* d = &descs[i];
      d->fourcc = VA_FOURCC_NV12;
      d->width = width;
      d->height = height;
      d->num_objects = 1;
      d->objects[0].fd = fd;
      d->objects[0].size = (uint32_t)size;
      d->objects[0].drm_format_modifier = gbm_bo_get_modifier(bo);
      d->num_layers = 1;
      d->layers[0].drm_format = DRM_FORMAT_NV12;
      d->layers[0].num_planes = 2;
      for (uint32_t p = 0; p < 2; ++p) {
         d->layers[0].object_index[p] = 0;
         d->layers[0].offset[p] = gbm_bo_get_offset(bo, p);
         d->layers[0].pitch[p] = gbm_bo_get_stride_for_plane(bo, p);
      }
      fds[i] = fd;
   }
   VASurfaceAttrib import_attrs[2] = {
       {
           .type = VASurfaceAttribMemoryType,
           .flags = VA_SURFACE_ATTRIB_SETTABLE,
           .value = {.type = VAGenericValueTypeInteger, .value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2},
       },
       {
           .type = VASurfaceAttribExternalBufferDescriptor,
           .flags = VA_SURFACE_ATTRIB_SETTABLE,
           .value = {.type = VAGenericValueTypePointer, .value.p = descs},
       },
   };
   VAStatus status = real(dpy, format, width, height, ids, count, import_attrs, 2);
   if (status != VA_STATUS_SUCCESS) {
      fprintf(stderr, "import test vaCreateSurfaces failed: %d\n", status);
   } else {
      fprintf(stderr, "Imported %u surfaces via %s\n", count, mode);
   }
   for (uint32_t i = 0; i < count; ++i) {
      if (use_export) {
         for (uint32_t o = 0; o < descs[i].num_objects; ++o) {
            close(descs[i].objects[o].fd);
         }
      } else if (fds[i] >= 0) {
         close(fds[i]);
      }
   }
   free(fds);
   free(descs);
   return status;
}
