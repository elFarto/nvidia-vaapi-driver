#ifndef NVD_SURFACE_IMPORT_H
#define NVD_SURFACE_IMPORT_H

#include "vabackend.h"

VAStatus nvCreateEncodeSurfaces(
            VADriverContextP    ctx,
            unsigned int        format,
            unsigned int        width,
            unsigned int        height,
            VASurfaceID        *surfaces,
            unsigned int        num_surfaces,
            VASurfaceAttrib    *attrib_list,
            unsigned int        num_attribs
        );

#endif
