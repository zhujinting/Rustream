#include "ObsQsvEncoder.h"

#include <algorithm>
#include <sstream>

#include <vpl/mfxstructures.h>

#include "qsv_port/common_utils.h"

extern void Log(const std::string &message);

ObsQsvEncoder::~ObsQsvEncoder()
{
    Shutdown();
}

bool ObsQsvEncoder::Initialize(UINT width,
                                UINT height,
                                UINT fps,
                                bool useP010,
                                UINT bitrateKbps,
                                bool allowSoftware)
{
    Shutdown();
    fps_ = fps;
    useP010_ = useP010;

    const CodecCandidate candidates[] = {
        {QSV_CODEC_AV1, "AV1", MFX_PROFILE_AV1_MAIN},
        {QSV_CODEC_HEVC, "HEVC", useP010 ? MFX_PROFILE_HEVC_MAIN10 : MFX_PROFILE_HEVC_MAIN},
        {QSV_CODEC_AVC, "H264", MFX_PROFILE_AVC_HIGH},
    };

    for (const auto &candidate : candidates) {
        if (TryInitializeCodec(candidate, width, height, fps, useP010, bitrateKbps, allowSoftware)) {
            activeCodec_ = candidate;
            std::ostringstream oss;
            oss << "QSV encoder initialized using " << candidate.name
                << (useP010 ? " (P010)." : " (NV12).");
            Log(oss.str());
            Log("QSV encoder initialized at " + std::to_string(width) + "x" + std::to_string(height));
            return true;
        }
    }

    Log("QSV encoder failed to initialize for all codec candidates.");
    return false;
}

bool ObsQsvEncoder::TryInitializeCodec(const CodecCandidate &candidate,
                                        UINT width,
                                        UINT height,
                                        UINT fps,
                                        bool useP010,
                                        UINT bitrateKbps,
                                        bool allowSoftware)
{
    Log("TryInitializeCodec called with width=" + std::to_string(width) + " height=" + std::to_string(height) + " codec=" + candidate.name);
    params_ = {};
    params_.nTargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
    params_.nWidth = static_cast<mfxU16>(width);
    params_.nHeight = static_cast<mfxU16>(height);
    params_.nAsyncDepth = 1;
    params_.nFpsNum = static_cast<mfxU16>(fps);
    params_.nFpsDen = 1;
    params_.nTargetBitRate = static_cast<mfxU16>(std::min<UINT>(bitrateKbps, 60000u));
    params_.nMaxBitRate = params_.nTargetBitRate;
    params_.nCodecProfile = candidate.profile;
    params_.nRateControl = MFX_RATECONTROL_CQP;
    params_.nAccuracy = 1;
    params_.nConvergence = 1;
    params_.nQPI = 23;
    params_.nQPP = 23;
    params_.nQPB = 23;
    params_.nLADEPTH = 0;
    params_.nKeyIntSec = 2;
    params_.nbFrames = 0;
    params_.nICQQuality = 23;
    params_.VideoFormat = 5;
    params_.VideoFullRange = 1;
    params_.ChromaSampleLocTypeTopField = 0;
    params_.ChromaSampleLocTypeBottomField = 0;
    params_.DisplayPrimariesX[0] = params_.DisplayPrimariesX[1] = params_.DisplayPrimariesX[2] = 0;
    params_.DisplayPrimariesY[0] = params_.DisplayPrimariesY[1] = params_.DisplayPrimariesY[2] = 0;
    params_.WhitePointX = 0;
    params_.WhitePointY = 0;
    params_.MaxDisplayMasteringLuminance = 0;
    params_.MinDisplayMasteringLuminance = 0;
    params_.MaxContentLightLevel = 0;
    params_.MaxPicAverageLightLevel = 0;
    params_.video_fmt_10bit = useP010;
    params_.bRepeatHeaders = true;

    FillColorMetadata();

    context_ = qsv_encoder_open(&params_, candidate.codec, true, allowSoftware);
    if (!context_) {
        std::ostringstream oss;
        oss << "QSV encoder init failed for " << candidate.name
            << (useP010 ? " (P010)." : " (NV12)." );
        Log(oss.str());
        return false;
    }
    return true;
}

void ObsQsvEncoder::FillColorMetadata()
{
    params_.ColourPrimaries = 1;
    params_.TransferCharacteristics = 1;
    params_.MatrixCoefficients = 1;
}

bool ObsQsvEncoder::EncodeTexture(ID3D11Texture2D *texture,
                                   uint64_t pts90k,
                                   std::vector<uint8_t> &bitstream,
                                   bool *isKeyFrame)
{
    if (!context_ || !texture)
        return false;

    if (isKeyFrame)
        *isKeyFrame = false;

    encoder_texture tex = {};
    tex.handle = 0;
    tex.tex[0] = texture;

    mfxBitstream *output = nullptr;
    uint64_t nextKey = 0;
    int ret = qsv_encoder_encode_tex(context_, pts90k, &tex, 0, &nextKey, &output);
    if (ret < 0)
        return false;

    bitstream.clear();
    if (output && output->DataLength > 0) {
        if (isKeyFrame) {
            const mfxU16 frameType = output->FrameType;
            const bool key = (frameType & (MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR)) != 0;
            *isKeyFrame = key;
        }
        bitstream.assign(output->Data + output->DataOffset,
                         output->Data + output->DataOffset + output->DataLength);
        output->DataLength = 0;
        output->DataOffset = 0;
        return true;
    }
    return true;
}

bool ObsQsvEncoder::EncodeSystemMemory(const uint8_t *yPlane,
                                        const uint8_t *uvPlane,
                                        UINT strideY,
                                        UINT strideUV,
                                        uint64_t pts90k,
                                        std::vector<uint8_t> &bitstream)
{
    if (!context_ || !yPlane || !uvPlane)
        return false;

    mfxBitstream *output = nullptr;
    int ret = qsv_encoder_encode(context_, pts90k, const_cast<uint8_t *>(yPlane),
                                 const_cast<uint8_t *>(uvPlane), strideY, strideUV, &output);
    if (ret < 0)
        return false;

    bitstream.clear();
    if (output && output->DataLength > 0) {
        bitstream.assign(output->Data + output->DataOffset,
                         output->Data + output->DataOffset + output->DataLength);
        output->DataLength = 0;
        output->DataOffset = 0;
        return true;
    }
    return true;
}

std::string ObsQsvEncoder::ActiveCodecName() const
{
    return activeCodec_.name ? activeCodec_.name : "";
}

void ObsQsvEncoder::Shutdown()
{
    if (context_) {
        qsv_encoder_close(context_);
        context_ = nullptr;
    }
}
