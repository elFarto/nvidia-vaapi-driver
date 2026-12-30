#include "export_desc.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <drm_fourcc.h>
#include <va/va.h>

#include "drm/fourcc.h"

typedef struct nv_export_planes {
   uint32_t drm_fourcc;
   uint32_t planes[4];
   uint32_t plane_count;
} nv_export_planes;

static const nv_export_planes export_planes[] = {
    {DRM_FORMAT_NV12, {DRM_FORMAT_R8, DRM_FORMAT_GR88}, 2},
    {DRM_FORMAT_NV21, {DRM_FORMAT_R8, DRM_FORMAT_RG88}, 2},
    {DRM_FORMAT_NV16, {DRM_FORMAT_R8, DRM_FORMAT_GR88}, 2},
    {DRM_FORMAT_NV61, {DRM_FORMAT_R8, DRM_FORMAT_RG88}, 2},
    {DRM_FORMAT_P010, {DRM_FORMAT_R16, DRM_FORMAT_GR1616}, 2},
    {DRM_FORMAT_P012, {DRM_FORMAT_R16, DRM_FORMAT_GR1616}, 2},
    {DRM_FORMAT_P016, {DRM_FORMAT_R16, DRM_FORMAT_GR1616}, 2},
    {DRM_FORMAT_P210, {DRM_FORMAT_R16, DRM_FORMAT_GR1616}, 2},
    {DRM_FORMAT_P212, {DRM_FORMAT_R16, DRM_FORMAT_GR1616}, 2},
    {DRM_FORMAT_NV24, {DRM_FORMAT_R8, DRM_FORMAT_GR88}, 2},
    {DRM_FORMAT_P410, {DRM_FORMAT_R16, DRM_FORMAT_GR1616}, 2},
    {DRM_FORMAT_P412, {DRM_FORMAT_R16, DRM_FORMAT_GR1616}, 2},
    {DRM_FORMAT_YUV420, {DRM_FORMAT_R8, DRM_FORMAT_R8, DRM_FORMAT_R8}, 3},
    {DRM_FORMAT_YUV444, {DRM_FORMAT_R8, DRM_FORMAT_R8, DRM_FORMAT_R8}, 3},
    {DRM_FORMAT_S416, {DRM_FORMAT_R16, DRM_FORMAT_R16, DRM_FORMAT_R16}, 3},
};

static const nv_export_planes* find_export_planes(uint32_t drm_fourcc) {
   for (size_t i = 0; i < sizeof export_planes / sizeof *export_planes; ++i) {
      if (export_planes[i].drm_fourcc == drm_fourcc) {
         return &export_planes[i];
      }
   }
   return nullptr;
}

static int32_t fill_composed_layer(const nv_layout* layout, VADRMPRIME3SurfaceDescriptor* out) {
   out->num_layers = 1;
   out->layers[0].drm_format = layout->fourcc;
   out->layers[0].num_planes = layout->plane_count;
   for (uint32_t i = 0; i < layout->plane_count; ++i) {
      out->layers[0].object_index[i] = layout->planes[i].object_index;
      out->layers[0].offset[i] = (uint32_t)layout->planes[i].offset;
      out->layers[0].pitch[i] = layout->planes[i].pitch;
   }
   return 0;
}

static int32_t fill_separate_layers(const nv_layout* layout, const nv_presentation_policy* policy, VADRMPRIME3SurfaceDescriptor* out) {
   const nv_export_planes* formats = find_export_planes(layout->fourcc);
   if (!formats || formats->plane_count != layout->plane_count) {
      return -ENOTSUP;
   }
   out->num_layers = layout->plane_count;
   for (uint32_t i = 0; i < layout->plane_count; ++i) {
      out->layers[i].drm_format = formats->planes[i];
      out->layers[i].num_planes = 1;
      out->layers[i].object_index[0] = layout->planes[i].object_index;
      out->layers[i].offset[0] = (uint32_t)layout->planes[i].offset;
      out->layers[i].pitch[0] = layout->planes[i].pitch;
   }
   if (layout->plane_count == 2) {
      out->layers[1].drm_format = nv_presentation_chroma(policy, layout);
   }
   return 0;
}

int32_t nv_va_export_fill_descriptor(const nv_layout* layout, uint32_t va_fourcc, uint32_t flags, const nv_export_object* objects,
                                     const nv_presentation_policy* policy, VADRMPRIME3SurfaceDescriptor* out) {
   if (!policy || !layout || !layout->plane_count || layout->plane_count > 4 || !va_fourcc || !objects || !out) {
      return -EINVAL;
   }
   if (!layout->object_count || layout->object_count > NV_SURFACE_MAX_OBJECTS) {
      return -ENOTSUP;
   }
   bool separate = (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) != 0;
   bool composed = (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) != 0;
   if (separate == composed) {
      return -EINVAL;
   }
   for (uint32_t i = 0; i < layout->plane_count; ++i) {
      if (layout->planes[i].object_index >= layout->object_count || layout->planes[i].offset > UINT32_MAX) {
         return -ENOTSUP;
      }
   }

   /* Firefox's VA-API path accepts NV12, YV12, P010 and P016 only. P012 and
    * P016 share the same two-plane 16-bit layout with MSB-aligned samples, so
    * describe 12-bit surfaces as P016 while keeping P012 in surface queries. */
   bool twelve_bit = layout->fourcc == DRM_FORMAT_P012;
   *out = (VADRMPRIME3SurfaceDescriptor){0};
   out->fourcc = twelve_bit ? VA_FOURCC_P016 : va_fourcc;
   out->width = layout->width;
   out->height = layout->height;
   out->num_objects = layout->object_count;
   for (uint32_t i = 0; i < layout->object_count; ++i) {
      if (objects[i].fd < 0 || !objects[i].size) {
         return -EINVAL;
      }
      out->objects[i].fd = objects[i].fd;
      out->objects[i].size = objects[i].size;
      out->objects[i].drm_format_modifier = layout->modifier;
   }
   int32_t rc = separate ? fill_separate_layers(layout, policy, out) : fill_composed_layer(layout, out);
   if (!rc && !separate && twelve_bit) {
      out->layers[0].drm_format = DRM_FORMAT_P016;
   }
   return rc;
}
