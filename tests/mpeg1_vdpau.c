/* Reference generator kept separate from the direct NVDEC executable. */
#include "mpeg2_ts.h"

#include <X11/Xlib.h>
#include <stdint.h>
#include <vdpau/vdpau_x11.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SURFACES = 3 };

static int32_t write_frame(VdpVideoSurfaceGetBitsYCbCr *get_bits, VdpVideoSurface surface,
                       uint32_t width, uint32_t height, uint8_t *frame, FILE *output)
{
    size_t luma = (size_t)width * height;
    void *planes[] = {frame, frame + luma};
    uint32_t pitches[] = {width, width};
    VdpStatus status = get_bits(surface, VDP_YCBCR_FORMAT_NV12, planes, pitches);
    if (status != VDP_STATUS_OK) {
        fprintf(stderr, "VDPAU NV12 readback failed (%u)\n", status);
        return 1;
    }
    size_t bytes = luma + luma / 2;
    return fwrite(frame, 1, bytes, output) != bytes;
}

#define VDP_CHECK(call) do {                                       \
    VdpStatus status = (call);                                     \
    if (status != VDP_STATUS_OK) {                                 \
        fprintf(stderr, "%s failed (%u)\n", #call, status);        \
        goto done;                                                 \
    }                                                             \
} while (0)

#define GET_PROC(type, id, output) type *output; do {              \
    void *fn = nullptr;                                              \
    VDP_CHECK(get_proc(device, VDP_FUNC_ID_##id, &fn));             \
    output = (type *)fn;                                          \
} while (0)

int32_t main(int32_t argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s input.ts output.nv12\n", argv[0]);
        return 2;
    }

    struct mpeg2_reader reader = {0};
    if (mpeg2_read_ts(argv[1], &reader)) {
        fprintf(stderr, "Cannot read MPEG-1 transport stream\n");
        return 1;
    }
    reader.mpeg1 = true;
    struct mpeg2_picture picture;
    int32_t next = mpeg2_next_picture(&reader, &picture);
    int32_t width = next > 0 ? picture.setup.FrameWidth : 0;
    int32_t height = next > 0 ? picture.setup.FrameHeight : 0;
    Display *display = nullptr;
    FILE *output = nullptr;
    uint8_t *frame = nullptr;
    VdpDevice device = VDP_INVALID_HANDLE;
    VdpDecoder decoder = VDP_INVALID_HANDLE;
    VdpVideoSurface surfaces[SURFACES] = {VDP_INVALID_HANDLE, VDP_INVALID_HANDLE, VDP_INVALID_HANDLE};
    VdpDeviceDestroy *destroy_device = nullptr;
    VdpDecoderDestroy *destroy_decoder = nullptr;
    VdpVideoSurfaceDestroy *destroy_surface = nullptr;
    int32_t rc = 1;

    if (width <= 0 || height <= 0 || ((width | height) & 1))
        goto done;
    display = XOpenDisplay(nullptr);
    if (!display) {
        fputs("Cannot open X display for MPEG-1 VDPAU reference\n", stderr);
        goto done;
    }
    VdpGetProcAddress *get_proc;
    VDP_CHECK(vdp_device_create_x11(display, DefaultScreen(display), &device, &get_proc));
    void *fn;
    VDP_CHECK(get_proc(device, VDP_FUNC_ID_DEVICE_DESTROY, &fn));
    destroy_device = (VdpDeviceDestroy *)fn;
    VDP_CHECK(get_proc(device, VDP_FUNC_ID_DECODER_DESTROY, &fn));
    destroy_decoder = (VdpDecoderDestroy *)fn;
    VDP_CHECK(get_proc(device, VDP_FUNC_ID_VIDEO_SURFACE_DESTROY, &fn));
    destroy_surface = (VdpVideoSurfaceDestroy *)fn;
    GET_PROC(VdpDecoderCreate, DECODER_CREATE, create_decoder);
    GET_PROC(VdpDecoderRender, DECODER_RENDER, render);
    GET_PROC(VdpVideoSurfaceCreate, VIDEO_SURFACE_CREATE, create_surface);
    GET_PROC(VdpVideoSurfaceGetBitsYCbCr, VIDEO_SURFACE_GET_BITS_Y_CB_CR, get_bits);
    VDP_CHECK(create_decoder(device, VDP_DECODER_PROFILE_MPEG1, width, height, 2, &decoder));
    for (uint32_t i = 0; i < SURFACES; ++i)
        VDP_CHECK(create_surface(device, VDP_CHROMA_TYPE_420, width, height, &surfaces[i]));

    frame = malloc((size_t)width * height * 3 / 2);
    if (!frame)
        goto done;
    output = fopen(argv[2], "wb");
    if (!output) {
        perror(argv[2]);
        goto done;
    }
    int32_t older = -1, latest = -1;
    do {
        const nvdec_mpeg2_pic_s *setup = &picture.setup;
        uint32_t type = setup->picture_coding_type;
        if (setup->FrameWidth != width || setup->FrameHeight != height ||
            (type == MPEG2_PICTURE_P && latest < 0) || (type == MPEG2_PICTURE_B && older < 0))
            goto done;
        int32_t dest = 0;
        while (dest == older || dest == latest)
            ++dest;
        VdpPictureInfoMPEG1Or2 info = {
            .forward_reference = type == MPEG2_PICTURE_B ? surfaces[older] :
                                 type == MPEG2_PICTURE_P ? surfaces[latest] : VDP_INVALID_HANDLE,
            .backward_reference = type == MPEG2_PICTURE_B ? surfaces[latest] : VDP_INVALID_HANDLE,
            .slice_count = setup->slice_count,
            .picture_structure = setup->picture_structure,
            .picture_coding_type = type,
            .frame_pred_frame_dct = setup->frame_pred_frame_dct,
            .full_pel_forward_vector = setup->full_pel_fwd_vector,
            .full_pel_backward_vector = setup->full_pel_bwd_vector,
            .f_code = {{setup->f_code[0], setup->f_code[1]}, {setup->f_code[2], setup->f_code[3]}},
        };
        memcpy(info.intra_quantizer_matrix, setup->quant_mat_8x8intra, 64);
        memcpy(info.non_intra_quantizer_matrix, setup->quant_mat_8x8nonintra, 64);
        if (picture.slice_bytes > UINT32_MAX)
            goto done;
        VdpBitstreamBuffer buffer = {VDP_BITSTREAM_BUFFER_VERSION, picture.slices, picture.slice_bytes};
        VDP_CHECK(render(decoder, surfaces[dest], &info, 1, &buffer));
        if (type == MPEG2_PICTURE_B) {
            if (write_frame(get_bits, surfaces[dest], width, height, frame, output))
                goto done;
        } else {
            if (latest >= 0 && write_frame(get_bits, surfaces[latest], width, height, frame, output))
                goto done;
            older = latest;
            latest = dest;
        }
    } while ((next = mpeg2_next_picture(&reader, &picture)) > 0);
    if (!next && latest >= 0)
        rc = write_frame(get_bits, surfaces[latest], width, height, frame, output);

done:
    if (output) {
        if (fclose(output))
            rc = 1;
        if (rc)
            remove(argv[2]);
    }
    if (decoder != VDP_INVALID_HANDLE)
        destroy_decoder(decoder);
    for (uint32_t i = 0; i < SURFACES; ++i)
        if (surfaces[i] != VDP_INVALID_HANDLE)
            destroy_surface(surfaces[i]);
    if (destroy_device)
        destroy_device(device);
    if (display)
        XCloseDisplay(display);
    free(frame);
    free(reader.data);
    return rc;
}
