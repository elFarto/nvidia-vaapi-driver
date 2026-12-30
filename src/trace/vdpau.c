#define _GNU_SOURCE
#include "submission.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vdpau/vdpau_x11.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static VdpGetProcAddress *get_proc;
static VdpDecoderRender *render_picture;
static VdpDecoderGetParameters *decoder_parameters;

static VdpStatus traced_render(VdpDecoder decoder, VdpVideoSurface surface,
                               const VdpPictureInfo *picture, uint32_t count,
                               const VdpBitstreamBuffer *buffers)
{
    pthread_mutex_lock(&lock);
    VdpDecoderRender *real = render_picture;
    VdpDecoderGetParameters *parameters = decoder_parameters;
    pthread_mutex_unlock(&lock);
    VdpPictureInfoAV1 av1;
    VdpDecoderProfile profile;
    uint32_t width, height;
    if (picture && parameters &&
        parameters(decoder, &profile, &width, &height) == VDP_STATUS_OK &&
        profile == VDP_DECODER_PROFILE_AV1_MAIN) {
        const VdpPictureInfoAV1 *info = (const VdpPictureInfoAV1 *)picture;
        if (info->allow_intrabc && (info->frame_type == 0 || info->frame_type == 2)) {
            av1 = *info;
            bool replaced = false;
            /* This driver reads a reference pitch even for IntraBC, whose
             * prediction source is the current reconstruction. */
            for (uint32_t i = 0; i < 7; ++i)
                if (av1.ref_frame[i].index == VDP_INVALID_HANDLE) {
                    av1.ref_frame[i].index = surface;
                    av1.ref_frame[i].width = width;
                    av1.ref_frame[i].height = height;
                    replaced = true;
                }
            if (replaced) {
                fputs("rmtrace: NVIDIA AV1 IntraBC uses the destination for missing reference slots\n", stderr);
                picture = (const VdpPictureInfo *)&av1;
            }
        }
    }
    VdpStatus status = real(decoder, surface, picture, count, buffers);
    int32_t saved = errno;
    submission_snapshot(status);
    errno = saved;
    return status;
}

static VdpStatus traced_get_proc(VdpDevice device, VdpFuncId function, void **address)
{
    pthread_mutex_lock(&lock);
    VdpGetProcAddress *real = get_proc;
    pthread_mutex_unlock(&lock);
    VdpStatus status = real(device, function, address);
    if (status == VDP_STATUS_OK && function == VDP_FUNC_ID_DECODER_RENDER && *address) {
        void *parameters = nullptr, *info_address = nullptr;
        const char *information = nullptr;
        if (real(device, VDP_FUNC_ID_GET_INFORMATION_STRING, &info_address) == VDP_STATUS_OK &&
            info_address && ((VdpGetInformationString *)info_address)(&information) == VDP_STATUS_OK &&
            information && strstr(information, "NVIDIA VDPAU Driver Shared Library  615.78.08 "))
            real(device, VDP_FUNC_ID_DECODER_GET_PARAMETERS, &parameters);
        pthread_mutex_lock(&lock);
        if (!decoder_parameters)
            decoder_parameters = (VdpDecoderGetParameters *)parameters;
        if (!render_picture)
            render_picture = (VdpDecoderRender *)*address;
        if ((void *)render_picture == *address)
            *address = (void *)traced_render;
        pthread_mutex_unlock(&lock);
    }
    return status;
}

VdpStatus vdp_device_create_x11(Display *display, int32_t screen, VdpDevice *device,
                               VdpGetProcAddress **address)
{
    VdpDeviceCreateX11 *real = (VdpDeviceCreateX11 *)dlsym(RTLD_NEXT, "vdp_device_create_x11");
    if (!real)
        return VDP_STATUS_NO_IMPLEMENTATION;
    VdpStatus status = real(display, screen, device, address);
    if (status == VDP_STATUS_OK && getenv("RMTRACE_NVDEC")) {
        pthread_mutex_lock(&lock);
        if (!get_proc)
            get_proc = *address;
        if (get_proc == *address)
            *address = traced_get_proc;
        pthread_mutex_unlock(&lock);
    }
    return status;
}
