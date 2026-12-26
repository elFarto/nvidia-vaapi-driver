#ifndef NVD_ENCODE_H
#define NVD_ENCODE_H

#include "vabackend.h"

bool nvEncodeRequested(void);

bool nvEnableExperimentalDirectEncodeCudaArrayNv12(void);
bool nvEnableExperimentalDirectEncodeCudaPtrNv12(void);
bool isEncodeProfileSupportedByDriver(const NVDriver *drv, VAProfile profile);
bool isEncodeEntrypoint(VAEntrypoint entrypoint);
void clearCodedBuffer(NVBuffer *codedBuffer);
bool ensureCodedDataBuffer(NVBuffer *codedBuffer, size_t required);
void probeEncodeSupport(NVDriver *drv);
VAStatus nvEncodeEndPicture(VADriverContextP ctx, NVContext *nvCtx);
VAStatus nvEncodeGetConfigAttributes(NVDriver *drv, VAProfile profile, VAConfigAttrib *attrib_list, int num_attribs);
VAStatus nvEncodeCreateConfig(NVDriver *drv, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id);
VAStatus nvEncodeCreateContext(NVDriver *drv, NVConfig *cfg, int picture_width, int picture_height, VASurfaceID *render_targets, int num_render_targets, VAContextID *context);
VAStatus nvEncodeBeginPicture(NVContext *nvCtx, NVSurface *surface, VASurfaceID render_target);
VAStatus nvEncodeRenderPicture(NVContext *nvCtx, VABufferID *buffers, int num_buffers);
VAStatus nvEncodeQueryConfigAttributes(NVDriver *drv, NVConfig *cfg, VAConfigAttrib *attrib_list, int *num_attribs);
void nvEncodeResetTransientState(void);
void nvEncodeUnload(void);
bool nvEncodeResourcesIdle(void);
bool nvEncodeDestroyContext(NVContext *nvCtx);

#endif
