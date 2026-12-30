#include "surface.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include "context.h"
#include "driver.h"
#include "drm/fourcc.h"
#include "drm/layout.h"
#include "fourcc.h"

typedef struct nv_va_fourcc_map {
   uint32_t va_fourcc;
   uint32_t drm_fourcc;
} nv_va_fourcc_map;

static const nv_va_fourcc_map va_fourcc_map[] = {
    {VA_FOURCC_NV12, DRM_FORMAT_NV12},
    {VA_FOURCC_NV21, DRM_FORMAT_NV21},
    {VA_FOURCC_P208, DRM_FORMAT_NV16},
    {VA_FOURCC('N', 'V', '1', '6'), DRM_FORMAT_NV16},
    {VA_FOURCC('N', 'V', '6', '1'), DRM_FORMAT_NV61},
    {VA_FOURCC_P010, DRM_FORMAT_P010},
    {VA_FOURCC_P012, DRM_FORMAT_P012},
    {VA_FOURCC_P016, DRM_FORMAT_P016},
    {VA_FOURCC_P210, DRM_FORMAT_P210},
    {VA_FOURCC_P212, DRM_FORMAT_P212},
    {VA_FOURCC_I420, DRM_FORMAT_YUV420},
    {VA_FOURCC_444P, DRM_FORMAT_YUV444},
    {VA_FOURCC_Q416, DRM_FORMAT_S416},
    {VA_FOURCC_NV24, DRM_FORMAT_NV24},
    {VA_FOURCC_P410, DRM_FORMAT_P410},
    {VA_FOURCC_P412, DRM_FORMAT_P412},
};

struct nv_va_surface_error_slot {
   VASurfaceID id;
   VASurfaceDecodeMBErrors records[2];
   struct nv_va_surface_error_slot* next;
};

uint32_t nv_va_fourcc_from_drm(uint32_t drm_fourcc) {
   for (size_t i = 0; i < sizeof va_fourcc_map / sizeof *va_fourcc_map; ++i) {
      if (va_fourcc_map[i].drm_fourcc == drm_fourcc) {
         return va_fourcc_map[i].va_fourcc;
      }
   }
   return 0;
}

static bool rt_format_matches(uint32_t format, const nv_format* candidate) {
   if (!candidate || candidate->plane_count < 2) {
      return false;
   }
   bool is_420 = candidate->planes[1].x_divisor == 2 && candidate->planes[1].y_divisor == 2;
   bool is_422 = candidate->planes[1].x_divisor == 2 && candidate->planes[1].y_divisor == 1;
   bool is_444 = candidate->planes[1].x_divisor == 1 && candidate->planes[1].y_divisor == 1;
   switch (format) {
      case VA_RT_FORMAT_YUV420:
         return candidate->bit_depth == 8 && is_420;
      case VA_RT_FORMAT_YUV422:
         return candidate->bit_depth == 8 && is_422;
      case VA_RT_FORMAT_YUV444:
         return candidate->bit_depth == 8 && is_444;
      case VA_RT_FORMAT_YUV420_10:
         return candidate->bit_depth == 10 && is_420;
      case VA_RT_FORMAT_YUV422_10:
         return candidate->bit_depth == 10 && is_422;
      case VA_RT_FORMAT_YUV444_10:
         return (candidate->bit_depth == 10 || candidate->fourcc == DRM_FORMAT_S416) && is_444;
      case VA_RT_FORMAT_YUV420_12:
         return candidate->bit_depth == 12 && is_420;
      case VA_RT_FORMAT_YUV422_12:
         return candidate->bit_depth == 12 && is_422;
      case VA_RT_FORMAT_YUV444_12:
         return (candidate->bit_depth == 12 || candidate->fourcc == DRM_FORMAT_S416) && is_444;
      default:
         return false;
   }
}

static bool map_va_fourcc(uint32_t va_fourcc, uint32_t* drm_fourcc) {
   for (size_t i = 0; i < sizeof va_fourcc_map / sizeof *va_fourcc_map; ++i) {
      if (va_fourcc_map[i].va_fourcc == va_fourcc) {
         *drm_fourcc = va_fourcc_map[i].drm_fourcc;
         return true;
      }
   }
   return false;
}

#define NV_VA_SURFACE_ATTRIB_MAX 32u
#define NV_VA_SURFACE_MIN_WIDTH 1u
#define NV_VA_SURFACE_MIN_HEIGHT 1u

static VASurfaceAttrib surface_int_attr(VASurfaceAttribType type, uint32_t flags, int32_t value) {
   return (VASurfaceAttrib){
       .type = type,
       .flags = flags,
       .value = {VAGenericValueTypeInteger, {.i = value}},
   };
}

static void append_global_surface_attributes(VASurfaceAttrib* attrs, uint32_t* count, const nv_decode_codec_caps* caps) {
   uint32_t n = *count;
   attrs[n++] = surface_int_attr(VASurfaceAttribMinWidth, VA_SURFACE_ATTRIB_GETTABLE, (int32_t)NV_VA_SURFACE_MIN_WIDTH);
   attrs[n++] = surface_int_attr(VASurfaceAttribMaxWidth, VA_SURFACE_ATTRIB_GETTABLE, (int32_t)caps->max_surface_width);
   attrs[n++] = surface_int_attr(VASurfaceAttribMinHeight, VA_SURFACE_ATTRIB_GETTABLE, (int32_t)NV_VA_SURFACE_MIN_HEIGHT);
   attrs[n++] = surface_int_attr(VASurfaceAttribMaxHeight, VA_SURFACE_ATTRIB_GETTABLE, (int32_t)caps->max_surface_height);
   attrs[n++] = surface_int_attr(VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
                                 VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3);
   attrs[n++] = surface_int_attr(VASurfaceAttribUsageHint, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
                                 VA_SURFACE_ATTRIB_USAGE_HINT_DECODER | VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY |
                                     VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT);
   *count = n;
}

static bool append_pixel_format(VASurfaceAttrib* attrs, uint32_t* count, uint32_t capacity, uint32_t va_fourcc, const rm_profile* profile) {
   uint32_t drm_fourcc = 0;
   if (!map_va_fourcc(va_fourcc, &drm_fourcc) || !rm_profile_supports_fourcc(profile, drm_fourcc)) {
      return true;
   }
   for (uint32_t i = 0; i < *count; ++i) {
      if (attrs[i].type == VASurfaceAttribPixelFormat && (uint32_t)attrs[i].value.value.i == va_fourcc) {
         return true;
      }
   }
   if (*count >= capacity) {
      return false;
   }
   attrs[(*count)++] = surface_int_attr(VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE, (int32_t)va_fourcc);
   return true;
}

static bool read_int_attr(const VASurfaceAttrib* attr, uint32_t* value) {
   if (attr->value.type != VAGenericValueTypeInteger || attr->value.value.i < 0) {
      return false;
   }
   *value = (uint32_t)attr->value.value.i;
   return true;
}

typedef struct nv_import_plane_info {
   uint32_t object_index;
   uint32_t offset;
   uint32_t pitch;
   uint32_t rows;
   uint32_t padded_rows;
   uint64_t extent;
} nv_import_plane_info;

static uint32_t import_ceil_div(uint32_t value, uint32_t divisor) {
   return (uint32_t)(((uint64_t)value + divisor - 1) / divisor);
}

static bool import_align_up(uint64_t value, uint64_t alignment, uint64_t* out) {
   if (!alignment) {
      *out = value;
      return true;
   }
   uint64_t rem = value % alignment;
   if (!rem) {
      *out = value;
      return true;
   }
   if (value > UINT64_MAX - (alignment - rem)) {
      return false;
   }
   *out = value + alignment - rem;
   return true;
}

static bool separate_layer_format_matches(const nv_format* format, uint32_t plane, uint32_t drm_format) {
   const nv_plane_format* pf = &format->planes[plane];
   bool wide = pf->bytes_per_channel > 1;
   if (pf->channels == 1) {
      return drm_format == (wide ? DRM_FORMAT_R16 : DRM_FORMAT_R8);
   }
   if (pf->channels != 2) {
      return false;
   }
   if (wide) {
      return drm_format == DRM_FORMAT_RG1616 || drm_format == DRM_FORMAT_GR1616;
   }
   return drm_format == DRM_FORMAT_RG88 || drm_format == DRM_FORMAT_GR88;
}

_Static_assert(offsetof(VADRMPRIME3SurfaceDescriptor, fourcc) == offsetof(VADRMPRIMESurfaceDescriptor, fourcc) &&
                   offsetof(VADRMPRIME3SurfaceDescriptor, width) == offsetof(VADRMPRIMESurfaceDescriptor, width) &&
                   offsetof(VADRMPRIME3SurfaceDescriptor, height) == offsetof(VADRMPRIMESurfaceDescriptor, height) &&
                   offsetof(VADRMPRIME3SurfaceDescriptor, num_objects) == offsetof(VADRMPRIMESurfaceDescriptor, num_objects) &&
                   offsetof(VADRMPRIME3SurfaceDescriptor, objects) == offsetof(VADRMPRIMESurfaceDescriptor, objects) &&
                   offsetof(VADRMPRIME3SurfaceDescriptor, num_layers) == offsetof(VADRMPRIMESurfaceDescriptor, num_layers) &&
                   offsetof(VADRMPRIME3SurfaceDescriptor, layers) == offsetof(VADRMPRIMESurfaceDescriptor, layers) &&
                   sizeof(((const VADRMPRIMESurfaceDescriptor*)0)->objects) == sizeof(((const VADRMPRIME3SurfaceDescriptor*)0)->objects) &&
                   sizeof(((const VADRMPRIMESurfaceDescriptor*)0)->layers) == sizeof(((const VADRMPRIME3SurfaceDescriptor*)0)->layers),
               "PRIME2 and PRIME3 descriptor common prefix");

static VAStatus parse_prime_surface(const rm_profile* profile, uint32_t mem_type, const VADRMPRIMESurfaceDescriptor* desc, uint32_t format, uint32_t width,
                                    uint32_t height, uint32_t usage, nv_surface_import* out) {
   if (!desc || (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3 && ((const VADRMPRIME3SurfaceDescriptor*)desc)->flags)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t drm_fourcc = 0;
   if (desc->fourcc == VA_FOURCC_P016) {
      /* P012 and P016 share the 16-bit MSB-aligned layout. Keep P012 as
       * the internal decode format and describe it as P016 on export. */
      drm_fourcc = DRM_FORMAT_P012;
   } else if (!map_va_fourcc(desc->fourcc, &drm_fourcc)) {
      return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
   }
   const nv_format* fmt = nv_format_find(drm_fourcc);
   if (!fmt || !rt_format_matches(format, fmt) || !rm_profile_supports_fourcc(profile, drm_fourcc)) {
      return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
   }
   if (desc->width != width || desc->height != height || !desc->num_objects || desc->num_objects > 4 || !desc->num_layers || desc->num_layers > 4 ||
       (desc->num_layers > 1 && desc->num_layers != fmt->plane_count)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }

   nv_import_plane_info planes[4] = {0};
   if (desc->num_layers == 1) {
      if (desc->layers[0].num_planes != fmt->plane_count) {
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      }
      uint32_t layer_format = desc->layers[0].drm_format;
      bool format_ok = layer_format == drm_fourcc || (drm_fourcc == DRM_FORMAT_P012 && (layer_format == DRM_FORMAT_P016 || layer_format == DRM_FORMAT_P012));
      if (!format_ok) {
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      }
      for (uint32_t p = 0; p < fmt->plane_count; ++p) {
         planes[p].object_index = desc->layers[0].object_index[p];
         planes[p].offset = desc->layers[0].offset[p];
         planes[p].pitch = desc->layers[0].pitch[p];
      }
   } else {
      if (desc->num_layers != fmt->plane_count) {
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      }
      for (uint32_t p = 0; p < fmt->plane_count; ++p) {
         if (desc->layers[p].num_planes != 1 || !separate_layer_format_matches(fmt, p, desc->layers[p].drm_format)) {
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
         }
         planes[p].object_index = desc->layers[p].object_index[0];
         planes[p].offset = desc->layers[p].offset[0];
         planes[p].pitch = desc->layers[p].pitch[0];
      }
   }

   uint32_t used_orig[2] = {0};
   int32_t orig_to_used[4] = {-1, -1, -1, -1};
   uint32_t used_count = 0;
   for (uint32_t p = 0; p < fmt->plane_count; ++p) {
      uint32_t oi = planes[p].object_index;
      if (oi >= desc->num_objects) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      if (orig_to_used[oi] < 0) {
         if (used_count >= NV_SURFACE_MAX_OBJECTS) {
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
         }
         orig_to_used[oi] = (int32_t)used_count;
         used_orig[used_count++] = oi;
      }
   }
   uint64_t modifier = 0;
   for (uint32_t i = 0; i < used_count; ++i) {
      uint32_t oi = used_orig[i];
      if (desc->objects[oi].fd < 0 || !desc->objects[oi].size) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      if (i == 0) {
         modifier = desc->objects[oi].drm_format_modifier;
      } else if (desc->objects[oi].drm_format_modifier != modifier) {
         return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
      }
   }

   enum nv_image_kind image_kind = NV_IMAGE_LINEAR;
   uint8_t gob_height = 0;
   if (modifier != DRM_FORMAT_MOD_LINEAR) {
      if (!nv_nvidia_block_modifier_h(modifier, &gob_height) || gob_height < 1 || gob_height > 4) {
         return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
      }
      image_kind = NV_IMAGE_BLOCK_LINEAR;
   }
   uint64_t block_rows = image_kind == NV_IMAGE_BLOCK_LINEAR ? 8ull << gob_height : 1;

   for (uint32_t p = 0; p < fmt->plane_count; ++p) {
      const nv_plane_format* pf = &fmt->planes[p];
      uint64_t row_bytes = (uint64_t)import_ceil_div(width, pf->x_divisor) * pf->channels * pf->bytes_per_channel;
      if (!planes[p].pitch || planes[p].pitch < row_bytes) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      planes[p].rows = import_ceil_div(height, pf->y_divisor);
      planes[p].padded_rows = planes[p].rows;
      if (image_kind == NV_IMAGE_BLOCK_LINEAR) {
         if (planes[p].pitch & 63) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         uint64_t rows;
         if (!import_align_up(planes[p].rows, block_rows, &rows) || rows > UINT32_MAX) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         planes[p].padded_rows = (uint32_t)rows;
      }
   }

   bool inferred_luma = false;
   if (fmt->plane_count == 2 && planes[0].object_index == planes[1].object_index && planes[1].offset % planes[0].pitch == 0) {
      uint64_t next_rows = planes[1].offset / planes[0].pitch;
      if (next_rows >= planes[0].rows && next_rows <= UINT32_MAX &&
          (image_kind != NV_IMAGE_BLOCK_LINEAR || next_rows % block_rows == 0)) {
         planes[0].padded_rows = (uint32_t)next_rows;
         inferred_luma = true;
      }
   }
   if (inferred_luma && fmt->plane_count == 2) {
      uint32_t padded = import_ceil_div(planes[0].padded_rows, fmt->planes[1].y_divisor);
      if (image_kind == NV_IMAGE_LINEAR ||
          (padded >= planes[1].rows && padded % (uint32_t)block_rows == 0)) {
         planes[1].padded_rows = padded;
      }
   }

   for (uint32_t p = 0; p < fmt->plane_count; ++p) {
      if (image_kind == NV_IMAGE_BLOCK_LINEAR && ((planes[p].offset & 255) || (!p && planes[p].offset))) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint64_t extent = (uint64_t)planes[p].pitch * planes[p].padded_rows;
      uint64_t end;
      if (!extent || extent > UINT64_MAX - planes[p].offset) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      end = extent + planes[p].offset;
      uint32_t oi = planes[p].object_index;
      if (planes[p].offset > desc->objects[oi].size || end > desc->objects[oi].size) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      planes[p].extent = extent;
   }
   for (uint32_t a = 0; a < fmt->plane_count; ++a) {
      for (uint32_t b = a + 1; b < fmt->plane_count; ++b) {
         if (planes[a].object_index != planes[b].object_index) {
            continue;
         }
         uint64_t a_end = (uint64_t)planes[a].offset + planes[a].extent;
         uint64_t b_end = (uint64_t)planes[b].offset + planes[b].extent;
         if (planes[a].offset < b_end && planes[b].offset < a_end) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
      }
   }

   nv_surface_import import = {
       .usage = usage,
       .layout =
           {
               .width = width,
               .height = height,
               .fourcc = drm_fourcc,
               .plane_count = fmt->plane_count,
               .object_count = 1,
               .image_kind = image_kind,
               .gob_height = gob_height,
               .modifier = modifier,
           },
       .object_count = used_count,
   };
   if (used_count == 1) {
      uint32_t oi = used_orig[0];
      uint64_t image_end = 0;
      for (uint32_t p = 0; p < fmt->plane_count; ++p) {
         import.layout.planes[p].pitch = planes[p].pitch;
         import.layout.planes[p].padded_rows = planes[p].padded_rows;
         import.layout.planes[p].offset = planes[p].offset;
         import.layout.planes[p].object_index = 0;
         uint64_t end = (uint64_t)planes[p].offset + planes[p].extent;
         if (end > image_end) {
            image_end = end;
         }
      }
      if (!image_end || image_end > UINT32_MAX) {
         return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
      }
      import.layout.image_size = image_end;
      import.layout.allocation_size = desc->objects[oi].size;
      import.objects[0] = (nv_surface_import_object){
          .fd = desc->objects[oi].fd,
          .size = desc->objects[oi].size,
          .map_offset = 0,
          .map_size = image_end,
      };
   } else if (used_count == 2) {
      if (fmt->plane_count != 2 || planes[0].object_index == planes[1].object_index || planes[1].offset) {
         return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
      }
      uint32_t oi0 = used_orig[0];
      uint32_t oi1 = used_orig[1];
      uint64_t y_end = (uint64_t)planes[0].offset + planes[0].extent;
      uint64_t base1;
      if (!import_align_up(y_end, 0x1000, &base1) || base1 > UINT32_MAX || planes[1].extent > UINT32_MAX - base1) {
         return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
      }
      import.layout.planes[0] = (nv_plane){
          .object_index = 0,
          .pitch = planes[0].pitch,
          .padded_rows = planes[0].padded_rows,
          .offset = planes[0].offset,
      };
      import.layout.planes[1] = (nv_plane){
          .object_index = 0,
          .pitch = planes[1].pitch,
          .padded_rows = planes[1].padded_rows,
          .offset = base1,
      };
      import.layout.image_size = base1 + planes[1].extent;
      import.layout.allocation_size = import.layout.image_size;
      import.split_planes = true;
      import.objects[0] = (nv_surface_import_object){
          .fd = desc->objects[oi0].fd,
          .size = desc->objects[oi0].size,
          .map_offset = 0,
          .map_size = y_end,
      };
      import.objects[1] = (nv_surface_import_object){
          .fd = desc->objects[oi1].fd,
          .size = desc->objects[oi1].size,
          .map_offset = base1,
          .map_size = planes[1].extent,
      };
   } else {
      return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
   }

   *out = import;
   return VA_STATUS_SUCCESS;
}

typedef struct nv_va_surface_attrs {
   bool have_pixel_format;
   uint32_t pixel_format;
   const uint64_t* modifiers;
   uint32_t modifier_count;
   uint32_t usage;
   uint32_t memory_type;
   const void* external_descriptor;
   bool have_external_descriptor;
} nv_va_surface_attrs;

static VAStatus parse_surface_attrs(const VASurfaceAttrib* attribs, uint32_t num_attribs, uint32_t index, nv_va_surface_attrs* out) {
   if ((num_attribs > 0 && !attribs) || !out) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   *out = (nv_va_surface_attrs){
       .usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE,
       .memory_type = VA_SURFACE_ATTRIB_MEM_TYPE_VA,
   };
   for (uint32_t i = 0; i < num_attribs; ++i) {
      const VASurfaceAttrib* attr = &attribs[i];
      switch (attr->type) {
         case VASurfaceAttribPixelFormat:
            if (!read_int_attr(attr, &out->pixel_format)) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            out->have_pixel_format = true;
            break;
         case VASurfaceAttribDRMFormatModifiers: {
            if (attr->value.type != VAGenericValueTypePointer) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            const VADRMFormatModifierList* list = attr->value.value.p;
            if (!list) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            /* va_drmcommon.h specifies one modifier list per surface. */
            list += index;
            if (list->num_modifiers > 0) {
               if (!list->modifiers) {
                  return VA_STATUS_ERROR_INVALID_PARAMETER;
               }
               out->modifiers = list->modifiers;
               out->modifier_count = list->num_modifiers;
            }
            break;
         }
         case VASurfaceAttribUsageHint: {
            uint32_t hint = 0;
            if (!read_int_attr(attr, &hint)) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (hint & (VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY | VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT)) {
               out->usage |= NV_SURFACE_USAGE_EXPORT;
            }
            break;
         }
         case VASurfaceAttribMemoryType:
            if (!read_int_attr(attr, &out->memory_type) || !out->memory_type) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            break;
         case VASurfaceAttribExternalBufferDescriptor:
            if (attr->value.type != VAGenericValueTypePointer) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            out->external_descriptor = attr->value.value.p;
            out->have_external_descriptor = true;
            break;
         default:
            break;
      }
   }
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_surface_desc_parse(const rm_profile* profile, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                  uint32_t num_attribs, uint32_t index, nv_surface_desc* out) {
   if (!profile || !out || !width || !height) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   nv_va_surface_attrs parsed;
   VAStatus status = parse_surface_attrs(attribs, num_attribs, index, &parsed);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (parsed.memory_type != VA_SURFACE_ATTRIB_MEM_TYPE_VA || parsed.have_external_descriptor) {
      return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
   }

   size_t format_count = 0;
   const nv_format* formats = nv_format_table(&format_count);
   uint32_t fourcc = 0;
   for (size_t i = 0; i < format_count; ++i) {
      if (rt_format_matches(format, &formats[i]) && rm_profile_supports_fourcc(profile, formats[i].fourcc)) {
         fourcc = formats[i].fourcc;
         break;
      }
   }
   if (!fourcc) {
      return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
   }
   if (parsed.have_pixel_format) {
      uint32_t drm_fourcc = 0;
      if (!map_va_fourcc(parsed.pixel_format, &drm_fourcc) || !rt_format_matches(format, nv_format_find(drm_fourcc)) ||
          !rm_profile_supports_fourcc(profile, drm_fourcc)) {
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      }
      fourcc = drm_fourcc;
   }
   *out = (nv_surface_desc){
       .width = width,
       .height = height,
       .fourcc = fourcc,
       .usage = parsed.usage,
       .modifiers = parsed.modifiers,
       .modifier_count = parsed.modifier_count,
   };
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_surface_import_parse(const rm_profile* profile, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                    uint32_t num_attribs, uint32_t index, nv_surface_import* out) {
   if (!profile || !out || !width || !height) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   nv_va_surface_attrs parsed;
   VAStatus status = parse_surface_attrs(attribs, num_attribs, index, &parsed);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (parsed.memory_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 && parsed.memory_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3) {
      return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
   }
   if (!parsed.external_descriptor) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const void* descriptor = (const char*)parsed.external_descriptor + (size_t)index * (parsed.memory_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3 ?
                                                                                       sizeof(VADRMPRIME3SurfaceDescriptor) :
                                                                                       sizeof(VADRMPRIMESurfaceDescriptor));
   status = parse_prime_surface(profile, parsed.memory_type, (const VADRMPRIMESurfaceDescriptor*)descriptor, format, width, height, parsed.usage, out);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (parsed.have_pixel_format) {
      uint32_t drm_fourcc = 0;
      if (!map_va_fourcc(parsed.pixel_format, &drm_fourcc) ||
          (drm_fourcc != out->layout.fourcc &&
           !(out->layout.fourcc == DRM_FORMAT_P012 && (drm_fourcc == DRM_FORMAT_P016 || drm_fourcc == DRM_FORMAT_P012)))) {
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      }
   }
   out->modifiers = parsed.modifiers;
   out->modifier_count = parsed.modifier_count;
   return VA_STATUS_SUCCESS;
}

static bool surface_attrs_request_import(const VASurfaceAttrib* attribs, uint32_t num_attribs) {
   uint32_t memory_type = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
   for (uint32_t i = 0; i < num_attribs; ++i) {
      if (attribs[i].type != VASurfaceAttribMemoryType) {
         continue;
      }
      uint32_t value = 0;
      if (!read_int_attr(&attribs[i], &value)) {
         return false;
      }
      memory_type = value;
   }
   return memory_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 || memory_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3;
}

static VAStatus status_from_rc(int32_t rc) {
   switch (rc) {
      case 0:
         return VA_STATUS_SUCCESS;
      case -EINVAL:
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      case -ENOMEM:
      case -ENOSPC:
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      case -ENOTSUP:
         return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
      case -ERANGE:
      case -EOVERFLOW:
         return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
      default:
         return VA_STATUS_ERROR_UNKNOWN;
   }
}

VAStatus nv_va_surface_query_attributes(const rm_profile* profile, const nv_va_profiles* profiles, const nv_va_config* config,
                                        VASurfaceAttrib* attrib_list, uint32_t* num_attribs) {
   if (!profile || !profiles || !config || !num_attribs || config->desc.codec >= NV_DECODE_CODEC_COUNT) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const nv_decode_codec_caps* caps = &profiles->hardware.codecs[config->desc.codec];
   const nv_va_codec_ops* ops = profiles->frontend[config->desc.codec];
   if (!ops || !ops->surface_attributes) {
      return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
   }

   VASurfaceAttrib codec_attrs[NV_VA_SURFACE_ATTRIB_MAX] = {0};
   uint32_t codec_count = NV_VA_SURFACE_ATTRIB_MAX;
   VAStatus status = ops->surface_attributes(caps, codec_attrs, &codec_count);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (codec_count > NV_VA_SURFACE_ATTRIB_MAX) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }

   VASurfaceAttrib available[NV_VA_SURFACE_ATTRIB_MAX] = {0};
   uint32_t available_count = 0;
   for (uint32_t i = 0; i < codec_count; ++i) {
      if (codec_attrs[i].type != VASurfaceAttribPixelFormat || codec_attrs[i].value.type != VAGenericValueTypeInteger ||
          codec_attrs[i].value.value.i < 0) {
         continue;
      }
      if (!append_pixel_format(available, &available_count, NV_VA_SURFACE_ATTRIB_MAX, (uint32_t)codec_attrs[i].value.value.i, profile)) {
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
   }
   append_global_surface_attributes(available, &available_count, caps);

   if (!attrib_list) {
      *num_attribs = available_count;
      return VA_STATUS_SUCCESS;
   }
   if (*num_attribs < available_count) {
      *num_attribs = available_count;
      return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
   }
   memcpy(attrib_list, available, available_count * sizeof *attrib_list);
   *num_attribs = available_count;
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_surface_get_attributes(const rm_profile* profile, const nv_va_profiles* profiles, const nv_va_config* config,
                                      VASurfaceAttrib* attrib_list, uint32_t num_attribs) {
   if (num_attribs && !attrib_list) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   VASurfaceAttrib available[NV_VA_SURFACE_ATTRIB_MAX] = {0};
   uint32_t available_count = NV_VA_SURFACE_ATTRIB_MAX;
   VAStatus status = nv_va_surface_query_attributes(profile, profiles, config, available, &available_count);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   for (uint32_t i = 0; i < num_attribs; ++i) {
      const VASurfaceAttrib* match = nullptr;
      if (attrib_list[i].type == VASurfaceAttribPixelFormat) {
         if (attrib_list[i].value.type != VAGenericValueTypeInteger || attrib_list[i].value.value.i < 0) {
            attrib_list[i].flags = VA_SURFACE_ATTRIB_NOT_SUPPORTED;
            continue;
         }
         uint32_t requested = (uint32_t)attrib_list[i].value.value.i;
         for (uint32_t j = 0; j < available_count; ++j) {
            if (available[j].type == VASurfaceAttribPixelFormat && (uint32_t)available[j].value.value.i == requested) {
               match = &available[j];
               break;
            }
         }
      } else {
         for (uint32_t j = 0; j < available_count; ++j) {
            if (available[j].type == attrib_list[i].type) {
               match = &available[j];
               break;
            }
         }
      }
      if (match) {
         attrib_list[i].flags = match->flags;
         attrib_list[i].value = match->value;
      } else {
         attrib_list[i].flags = VA_SURFACE_ATTRIB_NOT_SUPPORTED;
         if (attrib_list[i].type == VASurfaceAttribPixelFormat) {
            attrib_list[i].value.value.i = 0;
         }
      }
   }
   return VA_STATUS_SUCCESS;
}

int32_t nv_va_surface_pool_init(nv_va_surface_pool* pool, nv_driver* drv) {
   if (!pool || !drv) {
      return -EINVAL;
   }
   *pool = (nv_va_surface_pool){.drv = drv};
   int32_t rc = pthread_mutex_init(&pool->lock, nullptr);
   if (rc) {
      return -rc;
   }
   return 0;
}

static void destroy_surface(void* object) {
   surface_unref(object);
}

static nv_va_surface_error_slot* find_error_slot(nv_va_surface_error_slot* slot, VASurfaceID id) {
   while (slot && slot->id != id) {
      slot = slot->next;
   }
   return slot;
}

static void remove_error_slot(nv_va_surface_pool* pool, VASurfaceID id) {
   nv_va_surface_error_slot** link = &pool->errors;
   while (*link && (*link)->id != id) {
      link = &(*link)->next;
   }
   if (*link) {
      nv_va_surface_error_slot* slot = *link;
      *link = slot->next;
      free(slot);
   }
}

static void free_error_slots(nv_va_surface_error_slot* slot) {
   while (slot) {
      nv_va_surface_error_slot* next = slot->next;
      free(slot);
      slot = next;
   }
}

void nv_va_surface_pool_fini(nv_va_surface_pool* pool) {
   if (!pool) {
      return;
   }
   pthread_mutex_lock(&pool->lock);
   nv_va_pool objects = pool->objects;
   pool->objects = (nv_va_pool){0};
   nv_va_surface_error_slot* errors = pool->errors;
   pool->errors = nullptr;
   pthread_mutex_unlock(&pool->lock);

   nv_va_pool_fini(&objects, destroy_surface);
   free_error_slots(errors);
   pthread_mutex_destroy(&pool->lock);
}

static bool frontend_supports_fourcc(const nv_va_codec_ops* ops, const nv_decode_codec_caps* caps, uint32_t drm_fourcc) {
   uint32_t va_fourcc = nv_va_fourcc_from_drm(drm_fourcc);
   if (!va_fourcc || !ops || !ops->surface_attributes) {
      return false;
   }
   VASurfaceAttrib attrs[16];
   uint32_t count = sizeof attrs / sizeof *attrs;
   if (ops->surface_attributes(caps, attrs, &count) != VA_STATUS_SUCCESS) {
      return false;
   }
   if (count > sizeof attrs / sizeof *attrs) {
      count = sizeof attrs / sizeof *attrs;
   }
   for (uint32_t i = 0; i < count; ++i) {
      if (attrs[i].type == VASurfaceAttribPixelFormat && attrs[i].value.type == VAGenericValueTypeInteger && (uint32_t)attrs[i].value.value.i == va_fourcc) {
         return true;
      }
   }
   return false;
}

VAStatus nv_va_profiles_check_surface(const nv_va_profiles* profiles, uint32_t drm_fourcc, uint32_t width, uint32_t height) {
   if (!profiles) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   bool have_format = false;
   for (uint32_t i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
      const nv_decode_codec_caps* caps = &profiles->hardware.codecs[i];
      const nv_va_codec_ops* frontend = profiles->frontend[i];
      if (!caps->supported || !frontend || !profiles->backend[i] || !frontend_supports_fourcc(frontend, caps, drm_fourcc)) {
         continue;
      }
      have_format = true;
      if (width <= caps->max_surface_width && height <= caps->max_surface_height) {
         return VA_STATUS_SUCCESS;
      }
   }
   return have_format ? VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED : VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
}

static void destroy_created(nv_surface** created, uint32_t count) {
   for (uint32_t i = 0; i < count; ++i) {
      surface_unref(created[i]);
   }
   free(created);
}

VAStatus nv_va_surface_pool_create(nv_va_surface_pool* pool, nv_driver* drv, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                   uint32_t num_attribs, uint32_t count, VASurfaceID* ids) {
   if (!pool || !drv || !drv->rm || !ids || !count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   rm_device* dev = drv->rm;

   nv_surface** created = calloc(count, sizeof *created);
   if (!created) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   bool imported = surface_attrs_request_import(attribs, num_attribs);
   for (uint32_t i = 0; i < count; ++i) {
      int32_t rc;
      VAStatus status;
      if (imported) {
         nv_surface_import import;
         status = nv_va_surface_import_parse(&dev->profile, format, width, height, attribs, num_attribs, i, &import);
         if (status != VA_STATUS_SUCCESS) {
            destroy_created(created, i);
            return status;
         }
         status = nv_va_profiles_check_surface(&drv->profiles, import.layout.fourcc, import.layout.width, import.layout.height);
         if (status != VA_STATUS_SUCCESS) {
            destroy_created(created, i);
            return status;
         }
         rc = surface_import(dev, &import, &created[i]);
      } else {
         nv_surface_desc desc;
         status = nv_va_surface_desc_parse(&dev->profile, format, width, height, attribs, num_attribs, i, &desc);
         if (status != VA_STATUS_SUCCESS) {
            destroy_created(created, i);
            return status;
         }
         status = nv_va_profiles_check_surface(&drv->profiles, desc.fourcc, desc.width, desc.height);
         if (status != VA_STATUS_SUCCESS) {
            destroy_created(created, i);
            return status;
         }
         rc = surface_create(dev, &desc, &created[i]);
      }
      if (rc) {
         destroy_created(created, i);
         return imported && rc == -ENOTSUP ? VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE : status_from_rc(rc);
      }
   }

   pthread_mutex_lock(&pool->lock);
   uint32_t inserted = 0;
   VAStatus status = VA_STATUS_SUCCESS;
   for (; inserted < count; ++inserted) {
      status = nv_va_pool_insert(drv, &pool->objects, created[inserted], &ids[inserted]);
      if (status != VA_STATUS_SUCCESS) {
         break;
      }
   }
   if (status != VA_STATUS_SUCCESS) {
      for (uint32_t i = 0; i < inserted; ++i) {
         nv_va_pool_remove(&pool->objects, ids[i]);
      }
   }
   pthread_mutex_unlock(&pool->lock);
   if (status != VA_STATUS_SUCCESS) {
      destroy_created(created, count);
      return status;
   }

   free(created);
   return VA_STATUS_SUCCESS;
}

nv_surface* nv_va_surface_pool_get(nv_va_surface_pool* pool, VASurfaceID id) {
   if (!pool || !id) {
      return nullptr;
   }
   pthread_mutex_lock(&pool->lock);
   nv_surface* surface = nv_va_pool_get(&pool->objects, id);
   if (surface) {
      surface_ref(surface);
   }
   pthread_mutex_unlock(&pool->lock);
   return surface;
}

static VADecodeErrorType va_decode_error_type(nv_decode_error_type type) {
   switch (type) {
      case NV_DECODE_ERROR_SLICE_MISSING:
         return VADecodeSliceMissing;
      case NV_DECODE_ERROR_MB:
         return VADecodeMBError;
      case NV_DECODE_ERROR_RESET:
      default:
         return VADecodeReset;
   }
}

VAStatus nv_va_surface_lock_ready(nv_va_surface_pool* pool, nv_surface* surface) {
   if (!pool || !surface) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   for (;;) {
      pthread_mutex_lock(&surface->lock);
      uint64_t pending_job = surface->pending_job;
      if (!pending_job) {
         return VA_STATUS_SUCCESS;
      }
      pthread_mutex_unlock(&surface->lock);
      if (!pool->drv || !pool->retire_job) {
         return VA_STATUS_ERROR_OPERATION_FAILED;
      }
      (void)pool->retire_job(pool->drv, pending_job);
   }
}

VAStatus nv_va_surface_query_error(nv_va_surface_pool* pool, VASurfaceID id, VAStatus error_status, void** error_info) {
   if (!pool || !error_info) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   *error_info = nullptr;
   if (error_status == (VAStatus)-1) {
      /* This historical CRC query has no implementation here. */
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   nv_surface* surface = nv_va_surface_pool_get(pool, id);
   if (!surface) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   VAStatus lock_status = nv_va_surface_lock_ready(pool, surface);
   if (lock_status != VA_STATUS_SUCCESS) {
      surface_unref(surface);
      return lock_status;
   }
   nv_surface_error error = surface->error;
   pthread_mutex_unlock(&surface->lock);
   surface_unref(surface);

   pthread_mutex_lock(&pool->lock);
   nv_va_surface_error_slot* slot = find_error_slot(pool->errors, id);
   if (!slot) {
      slot = calloc(1, sizeof *slot);
      if (slot) {
         slot->id = id;
         slot->next = pool->errors;
         pool->errors = slot;
      }
   }
   VAStatus status = VA_STATUS_SUCCESS;
   if (!slot) {
      status = VA_STATUS_ERROR_ALLOCATION_FAILED;
   } else {
      memset(slot->records, 0, sizeof slot->records);
      if (error.type == NV_DECODE_ERROR_NONE) {
         slot->records[0].status = -1;
      } else {
         slot->records[0] = (VASurfaceDecodeMBErrors){
             .status = 1,
             .start_mb = error.start_mb,
             .end_mb = error.end_mb,
             .decode_error_type = va_decode_error_type(error.type),
             .num_mb = error.num_mb,
         };
         slot->records[1].status = -1;
      }
      *error_info = slot->records;
   }
   pthread_mutex_unlock(&pool->lock);
   return status;
}

VAStatus nv_va_surface_pool_destroy(nv_va_surface_pool* pool, const VASurfaceID* ids, uint32_t count) {
   if (!pool || (count > 0 && !ids)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (!count) {
      return VA_STATUS_SUCCESS;
   }

   nv_surface** surfaces = calloc(count, sizeof *surfaces);
   if (!surfaces) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }

   pthread_mutex_lock(&pool->lock);
   for (uint32_t i = 0; i < count; ++i) {
      if (!nv_va_pool_get(&pool->objects, ids[i])) {
         pthread_mutex_unlock(&pool->lock);
         free(surfaces);
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      for (uint32_t j = 0; j < i; ++j) {
         if (ids[j] == ids[i]) {
            pthread_mutex_unlock(&pool->lock);
            free(surfaces);
            return VA_STATUS_ERROR_INVALID_SURFACE;
         }
      }
   }

   for (uint32_t i = 0; i < count; ++i) {
      surfaces[i] = nv_va_pool_remove(&pool->objects, ids[i]);
      remove_error_slot(pool, ids[i]);
   }
   pthread_mutex_unlock(&pool->lock);

   for (uint32_t i = 0; i < count; ++i) {
      surface_unref(surfaces[i]);
   }
   free(surfaces);
   return VA_STATUS_SUCCESS;
}

static uint32_t wait_timeout_ms(uint64_t timeout_ns) {
   if (timeout_ns == VA_TIMEOUT_INFINITE) {
      return UINT32_MAX;
   }
   uint64_t ms = (timeout_ns + 999999u) / 1000000u;
   return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

/* Synchronous submission also holds the surface lock until the GPU release.
 * The recorded completion fence keeps the operation usable when submission
 * becomes asynchronous and does not require a monitor thread. */
VAStatus nv_va_surface_wait(nv_va_surface_pool* pool, VASurfaceID id, uint64_t timeout_ns, VASurfaceStatus* status) {
   nv_surface* surface = nv_va_surface_pool_get(pool, id);
   if (!surface) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   int32_t rc;
   if (timeout_ns == VA_TIMEOUT_INFINITE) {
      rc = pthread_mutex_lock(&surface->lock);
   } else if (!timeout_ns) {
      rc = pthread_mutex_trylock(&surface->lock);
   } else {
      struct timespec deadline;
      clock_gettime(CLOCK_MONOTONIC, &deadline);
      deadline.tv_sec += timeout_ns / 1000000000;
      deadline.tv_nsec += timeout_ns % 1000000000;
      if (deadline.tv_nsec >= 1000000000) {
         deadline.tv_nsec -= 1000000000;
         ++deadline.tv_sec;
      }
      rc = pthread_mutex_clocklock(&surface->lock, CLOCK_MONOTONIC, &deadline);
   }
   if (rc) {
      VAStatus result;
      if (rc == EBUSY || rc == ETIMEDOUT) {
         if (status) {
            *status = VASurfaceRendering;
            result = VA_STATUS_SUCCESS;
         } else {
            result = VA_STATUS_ERROR_TIMEDOUT;
         }
      } else {
         result = VA_STATUS_ERROR_OPERATION_FAILED;
      }
      surface_unref(surface);
      return result;
   }

   nv_fence fence = {0};
   nv_surface_storage* output = surface_output_storage(surface);
   bool have_fence = output && nv_fence_valid(&output->last_write);
   if (have_fence && nv_fence_copy(&fence, &output->last_write)) {
      have_fence = false;
      nv_fence_clear(&fence);
   }
   uint64_t pending_job = surface->pending_job;
   uint64_t generation = surface->generation;
   if (status) {
      bool complete = true;
      if (have_fence) {
         if (nv_fence_complete(&fence, &complete)) {
            complete = false;
         }
      }
      if (!complete) {
         *status = VASurfaceRendering;
         pthread_mutex_unlock(&surface->lock);
         nv_fence_clear(&fence);
         surface_unref(surface);
         return VA_STATUS_SUCCESS;
      }
      pthread_mutex_unlock(&surface->lock);
      if (pending_job && pool->drv && pool->retire_job) {
         (void)pool->retire_job(pool->drv, pending_job);
      }
      pthread_mutex_lock(&surface->lock);
      bool complete_now = true;
      if (have_fence) {
         if (nv_fence_complete(&fence, &complete_now)) {
            complete_now = false;
         }
      }
      *status = complete_now ? VASurfaceReady : VASurfaceRendering;
      pthread_mutex_unlock(&surface->lock);
      nv_fence_clear(&fence);
      surface_unref(surface);
      return VA_STATUS_SUCCESS;
   }
   pthread_mutex_unlock(&surface->lock);

   int32_t wait_rc = 0;
   if (have_fence) {
      wait_rc = nv_fence_wait(&fence, wait_timeout_ms(timeout_ns));
   }
   if (!wait_rc && pending_job && pool->drv && pool->retire_job) {
      (void)pool->retire_job(pool->drv, pending_job);
   }
   nv_fence_clear(&fence);
   if (wait_rc) {
      surface_unref(surface);
      return wait_rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
   }
   pthread_mutex_lock(&surface->lock);
   bool failed = surface->generation == generation && nv_surface_decode_failed(surface);
   pthread_mutex_unlock(&surface->lock);
   surface_unref(surface);
   return failed ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_SUCCESS;
}
