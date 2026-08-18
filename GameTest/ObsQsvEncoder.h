#pragma once

#include <d3d11.h>
#include <stdint.h>
#include <string>
#include <vector>

#include "qsv_port/QSV_Encoder.h"

class ObsQsvEncoder {
public:
    ObsQsvEncoder() = default;
    ~ObsQsvEncoder();

    bool Initialize(UINT width,
                     UINT height,
                     UINT fps,
                     bool useP010,
                     UINT bitrateKbps,
                     bool allowSoftware = false);
    bool EncodeTexture(ID3D11Texture2D *texture,
                       uint64_t pts90k,
                       std::vector<uint8_t> &bitstream,
                       bool *isKeyFrame = nullptr);
    bool EncodeSystemMemory(const uint8_t *yPlane,
                             const uint8_t *uvPlane,
                             UINT strideY,
                             UINT strideUV,
                             uint64_t pts90k,
                             std::vector<uint8_t> &bitstream);
    void Shutdown();
    bool IsInitialized() const { return context_ != nullptr; }
    std::string ActiveCodecName() const;

private:
    struct CodecCandidate {
        qsv_codec codec;
        const char *name;
        mfxU16 profile;
    };

    bool TryInitializeCodec(const CodecCandidate &candidate,
                            UINT width,
                            UINT height,
                            UINT fps,
                            bool useP010,
                            UINT bitrateKbps,
                            bool allowSoftware);
    void FillColorMetadata();

    qsv_t *context_ = nullptr;
    qsv_param_t params_ = {};
    CodecCandidate activeCodec_{QSV_CODEC_AV1, "AV1", MFX_PROFILE_AV1_MAIN};
    bool useP010_ = false;
    UINT fps_ = 0;
};
