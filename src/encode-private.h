#ifndef NVD_ENCODE_PRIVATE_H
#define NVD_ENCODE_PRIVATE_H

#include "vabackend.h"

struct NVEncodeContext {
    bool                encodeSessionInitialized;
    bool                encodeConfigDirty;
    void                *encoder;
    NV_ENCODE_API_FUNCTION_LIST encodeApi;
    NV_ENC_CONFIG       encodeConfig;
    NV_ENC_INITIALIZE_PARAMS encodeInitParams;
    uint32_t            encodeNvencApiVersion;
    CUdeviceptr         encodeInputBuffer;
    size_t              encodeInputBytes;
    size_t              encodeInputPitch;
    long long           encodeVisibleNetDeltaUsed;
    long long           encodeVisibleCumulativeDeltaUsed;
    long long           encodeVisiblePeakCumulativeDeltaUsed;
    uint32_t            encodeVisibleDeltaSamples;
    NV_ENC_REGISTERED_PTR encodeRegisteredInput;
    NV_ENC_OUTPUT_PTR   encodeBitstream;
    NV_ENC_BUFFER_FORMAT encodeInputFormat;
    uint64_t            encodeFrameIdx;
    VABufferID          encodeCodedBuffer;
    uint32_t            encodeBitrate;
    uint32_t            encodeFrameRateNum;
    uint32_t            encodeFrameRateDen;
    uint32_t            encodeIntraPeriod;
    uint32_t            encodeIntraIDRPeriod;
    uint32_t            encodeIPPeriod;
    uint32_t            encodeCropWidth;
    uint32_t            encodeCropHeight;
    uint32_t            encodeRateControl;
    uint32_t            encodePackedHeaderMask;
    uint32_t            encodeTargetPercentage;
    uint32_t            encodeInitialQp;
    uint32_t            encodeMinQp;
    uint32_t            encodeMaxQp;
    uint32_t            encodePicInitQp;
    bool                encodeInitialQpFromMisc;
    bool                encodeForceIDR;
    AppendableBuffer    encodePackedHeaders;
    uint32_t            encodePackedHeaderType;
    uint32_t            encodePackedHeaderBitLength;
    bool                encodePackedHeaderHasEmulationBytes;
    bool                encodePackedHeaderHasSequence;
    bool                encodePackedHeaderHasPicture;
};

#endif
