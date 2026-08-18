#include "QsvFrameDecoder.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#include <vpl/mfxstructures.h>
// Removed WIC snapshot saving includes to avoid debug I/O and performance impact

using Microsoft::WRL::ComPtr;

extern void Log(const std::string &message);

namespace {
template <typename T> void SafeRelease(T **ptr)
{
    if (ptr && *ptr) {
        (*ptr)->Release();
        *ptr = nullptr;
    }
}

constexpr size_t kInitialBitstreamSize = 2 * 1024 * 1024;
constexpr mfxU32 kSyncTimeoutMs = 1000;
constexpr std::chrono::milliseconds kDeviceBusyDelay(1);

std::string StatusToString(mfxStatus sts)
{
    switch (sts) {
    case MFX_ERR_NONE:
        return "MFX_ERR_NONE";
    case MFX_ERR_MORE_DATA:
        return "MFX_ERR_MORE_DATA";
    case MFX_ERR_MORE_SURFACE:
        return "MFX_ERR_MORE_SURFACE";
    case MFX_ERR_NOT_ENOUGH_BUFFER:
        return "MFX_ERR_NOT_ENOUGH_BUFFER";
    case MFX_ERR_INVALID_VIDEO_PARAM:
        return "MFX_ERR_INVALID_VIDEO_PARAM";
    case MFX_ERR_UNSUPPORTED:
        return "MFX_ERR_UNSUPPORTED";
    case MFX_ERR_DEVICE_FAILED:
        return "MFX_ERR_DEVICE_FAILED";
    case MFX_ERR_DEVICE_LOST:
        return "MFX_ERR_DEVICE_LOST";
    case MFX_ERR_NULL_PTR:
        return "MFX_ERR_NULL_PTR";
    case MFX_ERR_INVALID_HANDLE:
        return "MFX_ERR_INVALID_HANDLE";
    case MFX_ERR_NOT_INITIALIZED:
        return "MFX_ERR_NOT_INITIALIZED";
    case MFX_WRN_DEVICE_BUSY:
        return "MFX_WRN_DEVICE_BUSY";
    case MFX_WRN_PARTIAL_ACCELERATION:
        return "MFX_WRN_PARTIAL_ACCELERATION";
    case MFX_WRN_IN_EXECUTION:
        return "MFX_WRN_IN_EXECUTION";
    default: {
        std::ostringstream oss;
        oss << "status=" << sts;
        return oss.str();
    }
    }
}

void LogStatus(const char *label, mfxStatus sts)
{
    std::ostringstream oss;
    oss << "[QSV-DEC] " << label << " -> " << StatusToString(sts);
    Log(oss.str());
}
} // namespace

QsvFrameDecoder::QsvFrameDecoder()
{
    std::memset(&bitstream_, 0, sizeof(bitstream_));
    std::memset(&params_, 0, sizeof(params_));
}

// Snapshot saving removed: avoid debug I/O and format-conversion work on hot path



QsvFrameDecoder::~QsvFrameDecoder()
{
    Shutdown();
}

Microsoft::WRL::ComPtr<ID3D11Device> QsvFrameDecoder::CreateD3DDevice(IDXGIAdapter *adapter)
{
    UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_11_0;

    ID3D11Device *device = nullptr;
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, requested,
                                   _countof(requested), D3D11_SDK_VERSION, &device, &actual, nullptr);
    if (FAILED(hr)) {
        Log("Failed to create D3D11 device for QSV decoder");
        return nullptr;
    }
    return device;
}

bool QsvFrameDecoder::Initialize(ID3D11Device *device, mfxU32 codecId)
{
    Shutdown();
    if (!device) {
        Log("[QSV-DEC] device is nullptr");
        return false;
    }

    codecId_ = codecId;
    decoderInitialized_ = false;

    d3dDev_ = device;
    device_ = device;
    device_->AddRef();
    device_->GetImmediateContext(&context_);

    allocator_.pthis = this;
    allocator_.Alloc = &QsvFrameDecoder::AllocFrames;
    allocator_.Free = &QsvFrameDecoder::FreeFrames;
    allocator_.Lock = &QsvFrameDecoder::LockFrame;
    allocator_.Unlock = &QsvFrameDecoder::UnlockFrame;
    allocator_.GetHDL = &QsvFrameDecoder::GetHandle;

    bitstreamStorage_.clear();
    bitstreamStorage_.resize(kInitialBitstreamSize);
    std::memset(&bitstream_, 0, sizeof(bitstream_));
    bitstream_.Data = bitstreamStorage_.data();
    bitstream_.MaxLength = static_cast<mfxU32>(bitstreamStorage_.size());
    bitstream_.DataLength = 0;
    bitstream_.DataOffset = 0;

    if (!initSession()) {
        Shutdown();
        return false;
    }

    if (codecId_ == MFX_CODEC_AV1) {
        Log("[QSV-DEC] Using internal video-memory surfaces for AV1");
    } else {
        mfxStatus sts = MFXVideoCORE_SetFrameAllocator(session_, &allocator_);
        if (sts != MFX_ERR_NONE) {
            LogStatus("MFXVideoCORE_SetFrameAllocator", sts);
            Shutdown();
            return false;
        }
    }

    std::ostringstream oss;
    oss << "[QSV-DEC] Initialized session with codec=" << codecId_;
    Log(oss.str());
    return true;
}

void QsvFrameDecoder::Shutdown()
{
    {
        std::lock_guard<std::mutex> lock(readySurfacesMutex_);
        while (!readySurfaces_.empty())
            readySurfaces_.pop();
        readyHighWater_ = 0;
        readySurfaceDrops_ = 0;
    }

    decoderInitialized_ = false;
    width_ = 0;
    height_ = 0;

    if (session_) {
        MFXClose(session_);
        session_ = nullptr;
    }
    if (loader_) {
        MFXUnload(loader_);
        loader_ = nullptr;
    }

    freeFramesInternal(&allocResponse_);
    allocResponse_ = {};

    bitstreamStorage_.clear();
    std::memset(&bitstream_, 0, sizeof(bitstream_));

    SafeRelease(&context_);
    SafeRelease(&device_);
    d3dDev_.Reset();
}

bool QsvFrameDecoder::SubmitFrame(const uint8_t *bytes, size_t length)
{
    if (!bytes || length == 0)
        return true;

    if (!ensureBitstreamCapacity(bitstream_.DataLength + length))
        return false;

    std::memcpy(bitstream_.Data + bitstream_.DataOffset + bitstream_.DataLength, bytes, length);
    bitstream_.DataLength += static_cast<mfxU32>(length);
    // std::ostringstream oss;
    // oss << "[QSV-DEC] Bitstream now has " << bitstream_.DataLength << " bytes, offset=" << bitstream_.DataOffset;
    // Log(oss.str());

    if (!ensureDecoderReady())
        return true; // need more data for headers, not an error

    return decodeLoop();
}

bool QsvFrameDecoder::HasReadySurface() const
{
    std::lock_guard<std::mutex> lock(readySurfacesMutex_);
    return !readySurfaces_.empty();
}

void QsvFrameDecoder::SetReadyDepthTargets(size_t steadyMin, size_t steadyMax)
{
    steadyMinReadySurfaces_ = std::max<size_t>(1, steadyMin);
    steadyMaxReadySurfaces_ = std::max(steadyMinReadySurfaces_, steadyMax);
    pruneReadySurfaces();
}

size_t QsvFrameDecoder::ReadySurfaceCount() const
{
    std::lock_guard<std::mutex> lock(readySurfacesMutex_);
    return readySurfaces_.size();
}

bool QsvFrameDecoder::AcquireSurface(DecodedSurface &outSurface)
{
    std::lock_guard<std::mutex> lock(readySurfacesMutex_);
    if (readySurfaces_.empty()) {
        // Log("[QSV-DEC] AcquireSurface: readySurfaces_ is empty");
        return false;
    }
    
    // Enforce minimum buffer depth to handle jitter
    if (readySurfaces_.size() < steadyMinReadySurfaces_) {
        return false;
    }

    // std::ostringstream oss;
    // oss << "[QSV-DEC] AcquireSurface: readySurfaces_ size=" << readySurfaces_.size();
    // Log(oss.str());
    outSurface = std::move(readySurfaces_.front());
    readySurfaces_.pop();
    // Log("AcquireSurface: outSurface.texture is " + textureStatus);
    if (!outSurface.surface || !outSurface.texture) {
        Log("[QSV-DEC] AcquireSurface: invalid surface or texture");
    // return false;
    }
    return true;
}

void QsvFrameDecoder::ReleaseSurface(mfxFrameSurface1 *surface)
{
    if (!surface)
        return;

    // Log("[QSV-DEC] ReleaseSurface called");
    // if (surface->FrameInterface && surface->FrameInterface->Release) {
    //     surface->FrameInterface->Release(surface);
    //     return;
    // }
    if (surface->Data.Locked > 0)
        surface->Data.Locked--;
}

bool QsvFrameDecoder::Flush()
{
    if (!decoderInitialized_ || !session_)
        return true;
    return flushDecoder();
}

bool QsvFrameDecoder::ensureBitstreamCapacity(size_t requiredBytes)
{
    const size_t needed = bitstream_.DataOffset + bitstream_.DataLength + requiredBytes;
    if (needed <= bitstreamStorage_.size())
        return true;

    size_t newSize = bitstreamStorage_.size();
    while (newSize < needed)
        newSize *= 2;

    try {
        bitstreamStorage_.resize(newSize);
        bitstream_.Data = bitstreamStorage_.data();
        bitstream_.MaxLength = static_cast<mfxU32>(bitstreamStorage_.size());
    } catch (...) {
        Log("[QSV-DEC] Failed to grow bitstream buffer.");
        return false;
    }
    return true;
}

bool QsvFrameDecoder::ensureDecoderReady()
{
    if (decoderInitialized_)
        return true;
    return decodeHeader();
}

bool QsvFrameDecoder::decodeHeader()
{
    if (!bitstream_.DataLength)
        return false;

    // For AV1, try to query decoder parameters first
    if (codecId_ == MFX_CODEC_AV1) {
        mfxVideoParam queryParams = {};
        queryParams.mfx.CodecId = MFX_CODEC_AV1;
        queryParams.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;

        mfxStatus querySts = MFXVideoDECODE_Query(session_, &queryParams, &queryParams);
        if (querySts != MFX_ERR_NONE) {
            LogStatus("MFXVideoDECODE_Query", querySts);
            // Try DecodeHeader as a fallback for AV1
            mfxVideoParam headerParams = {};
            headerParams.mfx.CodecId = MFX_CODEC_AV1;
            headerParams.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
            mfxStatus hdrSts = MFXVideoDECODE_DecodeHeader(session_, &bitstream_, &headerParams);
            if (hdrSts == MFX_ERR_MORE_DATA) {
                // Need more data to parse headers; wait for more bitstream
                return false;
            }
            if (hdrSts != MFX_ERR_NONE) {
                LogStatus("MFXVideoDECODE_DecodeHeader", hdrSts);
                // Fall back to conservative defaults
                params_.mfx.CodecId = MFX_CODEC_AV1;
                params_.mfx.FrameInfo.Width = 1920;
                params_.mfx.FrameInfo.Height = 1088; // prefer an aligned height if we don't know
                params_.mfx.FrameInfo.FourCC = MFX_FOURCC_NV12;
                params_.mfx.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
                params_.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
            } else {
                params_ = headerParams;
                params_.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
            }
        } else {
            params_ = queryParams;
            params_.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
            // Ensure crop fields reflect the actual content (sender uses 1920x1080)
            if (!params_.mfx.FrameInfo.CropW)
                params_.mfx.FrameInfo.CropW = 1920;
            if (!params_.mfx.FrameInfo.CropH)
                params_.mfx.FrameInfo.CropH = 1080;
            std::ostringstream qoss;
            qoss << "[QSV-DEC] Using queried coded size " << params_.mfx.FrameInfo.Width << "x" << params_.mfx.FrameInfo.Height
                 << " crop=" << params_.mfx.FrameInfo.CropW << "x" << params_.mfx.FrameInfo.CropH;
            Log(qoss.str());
        }

        width_ = params_.mfx.FrameInfo.CropW ? params_.mfx.FrameInfo.CropW : params_.mfx.FrameInfo.Width;
        height_ = params_.mfx.FrameInfo.CropH ? params_.mfx.FrameInfo.CropH : params_.mfx.FrameInfo.Height;

        std::ostringstream oss;
        oss << "[QSV-DEC] AV1 params queried, coded=" << params_.mfx.FrameInfo.Width << "x" << params_.mfx.FrameInfo.Height
            << " crop=" << params_.mfx.FrameInfo.CropW << "x" << params_.mfx.FrameInfo.CropH;
        Log(oss.str());

        mfxStatus initSts = MFXVideoDECODE_Init(session_, &params_);
        if (initSts != MFX_ERR_NONE && initSts != MFX_WRN_PARTIAL_ACCELERATION) {
            LogStatus("MFXVideoDECODE_Init", initSts);
            return false;
        }
        decoderInitialized_ = true;
        return true;
    }

    mfxVideoParam headerParams = {};
    headerParams.mfx.CodecId = codecId_;
    headerParams.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;

    mfxStatus sts = MFXVideoDECODE_DecodeHeader(session_, &bitstream_, &headerParams);
    if (sts == MFX_ERR_MORE_DATA)
        return false;
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXVideoDECODE_DecodeHeader", sts);
        return false;
    }

    params_ = headerParams;
    params_.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
    // Ensure crop fields reflect actual content; don't override coded (padded) size
    if (!params_.mfx.FrameInfo.CropW)
        params_.mfx.FrameInfo.CropW = 1920;
    if (!params_.mfx.FrameInfo.CropH)
        params_.mfx.FrameInfo.CropH = 1080;

    width_ = params_.mfx.FrameInfo.CropW ? params_.mfx.FrameInfo.CropW : params_.mfx.FrameInfo.Width;
    height_ = params_.mfx.FrameInfo.CropH ? params_.mfx.FrameInfo.CropH : params_.mfx.FrameInfo.Height;

    std::ostringstream oss;
    oss << "[QSV-DEC] Header parsed coded=" << params_.mfx.FrameInfo.Width << "x" << params_.mfx.FrameInfo.Height
        << " crop=" << params_.mfx.FrameInfo.CropW << "x" << params_.mfx.FrameInfo.CropH;
    Log(oss.str());

    mfxStatus initSts = MFXVideoDECODE_Init(session_, &params_);
    if (initSts != MFX_ERR_NONE && initSts != MFX_WRN_PARTIAL_ACCELERATION) {
        LogStatus("MFXVideoDECODE_Init", initSts);
        return false;
    }
    decoderInitialized_ = true;
    compactBitstream();
    return true;
}

bool QsvFrameDecoder::flushDecoder()
{
    bool produced = false;
    int flushAttempts = 0;

    while (true) {
        flushAttempts++;
        mfxFrameSurface1 *surface_out = nullptr;
        mfxSyncPoint syncp = nullptr;
        mfxStatus sts = MFXVideoDECODE_DecodeFrameAsync(session_, nullptr, nullptr, &surface_out, &syncp);
        // std::ostringstream oss;
        // oss << "[QSV-DEC] Flush attempt " << flushAttempts << " -> " << StatusToString(sts);
        // Log(oss.str());
        if (sts == MFX_ERR_MORE_DATA) {
            Log("[QSV-DEC] Flush complete, no more data.");
            break;
        }
        if (sts == MFX_WRN_DEVICE_BUSY) {
            std::this_thread::sleep_for(kDeviceBusyDelay);
            continue;
        }
        if (sts == MFX_ERR_MORE_SURFACE) {
            Log("[QSV-DEC] Flush needs more surfaces.");
            continue;
        }
        if (sts != MFX_ERR_NONE && sts != MFX_WRN_IN_EXECUTION) {
            LogStatus("MFXVideoDECODE_DecodeFrameAsync(Flush)", sts);
            return produced;
        }
        if (!syncp) {
            Log("[QSV-DEC] Flush: no sync point.");
            continue;
        }

        mfxStatus syncSts = MFXVideoCORE_SyncOperation(session_, syncp, kSyncTimeoutMs);
        if (syncSts != MFX_ERR_NONE) {
            LogStatus("MFXVideoCORE_SyncOperation(Flush)", syncSts);
            return produced;
        }
        Log("AV1 frame decoded successfully (flush)");
        enqueueSurface(surface_out);
        produced = true;
    }

    std::ostringstream oss;
    oss << "[QSV-DEC] Flush finished after " << flushAttempts << " attempts, produced=" << produced;
    Log(oss.str());
    return produced;
}

bool QsvFrameDecoder::initSession()
{
    Log("[QSV-DEC] initSession start");
    if (session_) {
        MFXClose(session_);
        session_ = nullptr;
    }
    if (loader_) {
        MFXUnload(loader_);
        loader_ = nullptr;
    }

    loader_ = MFXLoad();
    if (!loader_) {
        Log("[QSV-DEC] MFXLoad failed.");
        return false;
    }

    auto teardown = [this]() {
        if (session_) {
            MFXClose(session_);
            session_ = nullptr;
        }
        if (loader_) {
            MFXUnload(loader_);
            loader_ = nullptr;
        }
    };

    mfxConfig implCfg = MFXCreateConfig(loader_);
    if (!implCfg) {
        Log("[QSV-DEC] MFXCreateConfig failed.");
        teardown();
        return false;
    }

    auto toMfxKey = [](const char *key) {
        return reinterpret_cast<mfxU8 *>(const_cast<char *>(key));
    };

    mfxVariant impl = {};
    impl.Type = MFX_VARIANT_TYPE_U32;
    impl.Data.U32 = MFX_IMPL_TYPE_HARDWARE;
    mfxStatus sts = MFXSetConfigFilterProperty(implCfg, toMfxKey("mfxImplDescription.Impl"), impl);
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXSetConfigFilterProperty(Impl)", sts);
        teardown();
        return false;
    }

    mfxVariant accel = {};
    accel.Type = MFX_VARIANT_TYPE_U32;
    accel.Data.U32 = MFX_ACCEL_MODE_VIA_D3D11;
    sts = MFXSetConfigFilterProperty(implCfg, toMfxKey("mfxImplDescription.AccelerationMode"), accel);
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXSetConfigFilterProperty(AccelerationMode)", sts);
        teardown();
        return false;
    }

    mfxImplDescription *implDesc = nullptr;
    mfxU32 implIndex = 0;
    bool foundD3D11 = false;
    for (implIndex = 0;; ++implIndex) {
        mfxStatus enumSts = MFXEnumImplementations(
            loader_, implIndex, MFX_IMPLCAPS_IMPLDESCSTRUCTURE, reinterpret_cast<mfxHDL *>(&implDesc));
        if (enumSts == MFX_ERR_NOT_FOUND)
            break;
        if (enumSts != MFX_ERR_NONE) {
            LogStatus("MFXEnumImplementations", enumSts);
            teardown();
            return false;
        }
        if (implDesc && implDesc->AccelerationMode == MFX_ACCEL_MODE_VIA_D3D11) {
            foundD3D11 = true;
            break;
        }
        MFXDispReleaseImplDescription(loader_, implDesc);
        implDesc = nullptr;
    }

    if (!foundD3D11) {
        Log("[QSV-DEC] No D3D11-capable VPL implementation found.");
        if (implDesc) {
            MFXDispReleaseImplDescription(loader_, implDesc);
            implDesc = nullptr;
        }
        teardown();
        return false;
    }

    sts = MFXCreateSession(loader_, implIndex, &session_);
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXCreateSession", sts);
        if (implDesc) {
            MFXDispReleaseImplDescription(loader_, implDesc);
            implDesc = nullptr;
        }
        teardown();
        return false;
    }

    if (implDesc) {
        std::ostringstream oss;
        oss << "[QSV-DEC] Using implementation '" << implDesc->ImplName << "' accelMode="
            << implDesc->AccelerationMode;
        Log(oss.str());
        MFXDispReleaseImplDescription(loader_, implDesc);
        implDesc = nullptr;
    }

    if (device_) {
        sts = MFXVideoCORE_SetHandle(session_, MFX_HANDLE_D3D11_DEVICE, device_);
        if (sts != MFX_ERR_NONE) {
            LogStatus("MFXVideoCORE_SetHandle", sts);
            teardown();
            return false;
        }
        Log("[QSV-DEC] Shared D3D11 device bound to decoder session.");
    }

    return true;
}

bool QsvFrameDecoder::decodeLoop()
{
    bool produced = false;
    int decodeAttempts = 0;
    const int maxAttempts = 100000; // Allow plenty of iterations before aborting

    while (bitstream_.DataLength > 0 && decodeAttempts < maxAttempts) {
        decodeAttempts++;
        mfxFrameSurface1 *workSurface = nullptr;

        if (codecId_ != MFX_CODEC_AV1) {
            if (!acquireDecodeSurface(&workSurface)) {
                Log("[QSV-DEC] Failed to acquire decode surface.");
                return false;
            }
        }

        auto releaseWorkSurface = [&]() {
            if (workSurface && codecId_ != MFX_CODEC_AV1) {
                std::ostringstream oss;
                size_t idx = 0;
                for (auto *alloc : allocations_) {
                    if (alloc && &alloc->surface == workSurface) {
        // oss << "[QSV-DEC] Releasing work surface idx=" << idx;
        // Log(oss.str());
                        break;
                    }
                    ++idx;
                }
                ReleaseSurface(workSurface);
                workSurface = nullptr;
            }
        };

        mfxFrameSurface1 *surface_out = nullptr;
        mfxSyncPoint syncp = nullptr;
        mfxStatus sts = MFXVideoDECODE_DecodeFrameAsync(session_, &bitstream_, workSurface, &surface_out, &syncp);
        std::ostringstream oss;
        oss << "[QSV-DEC] Decode attempt " << decodeAttempts << " -> " << StatusToString(sts);
        // Log(oss.str());
        if (sts == MFX_ERR_MORE_DATA) {
            releaseWorkSurface();
            // Log("[QSV-DEC] More data needed.");
            break;
        }
        if (sts == MFX_WRN_DEVICE_BUSY) {
            releaseWorkSurface();
            std::this_thread::sleep_for(kDeviceBusyDelay);
            continue;
        }
        if (sts == MFX_ERR_MORE_SURFACE) {
            // Do not release the surface; let the decoder manage it for subsequent calls
            // Log("[QSV-DEC] Decoder requested additional surfaces; keeping surface locked and retrying.");
            continue;
        }
        if (sts != MFX_ERR_NONE && sts != MFX_WRN_IN_EXECUTION) {
            releaseWorkSurface();
            LogStatus("MFXVideoDECODE_DecodeFrameAsync", sts);
            return false;
        }
        if (!syncp) {
            Log("[QSV-DEC] No sync point returned.");
            continue;
        }

        mfxStatus syncSts = MFXVideoCORE_SyncOperation(session_, syncp, kSyncTimeoutMs);
        if (syncSts != MFX_ERR_NONE) {
            LogStatus("MFXVideoCORE_SyncOperation", syncSts);
            return false;
        }
        // Log("AV1 frame decoded successfully");
        if (!surface_out)
            surface_out = workSurface;
        std::ostringstream surfOss;
        surfOss << "[QSV-DEC] surface_out=" << surface_out;
        if (surface_out) {
            surfOss << " MemType=" << surface_out->Data.MemType << " Y=" << (void*)surface_out->Data.Y << " UV=" << (void*)surface_out->Data.UV;
        }
        // Log(surfOss.str());
        enqueueSurface(surface_out);
        produced = true;
    }

    if (decodeAttempts >= maxAttempts && bitstream_.DataLength > 0) {
        std::ostringstream warn;
        warn << "[QSV-DEC] Decode loop aborted after reaching max attempts with " << bitstream_.DataLength
             << " bytes still buffered.";
        Log(warn.str());
    }

    std::ostringstream oss;
    oss << "[QSV-DEC] Decode loop finished after " << decodeAttempts << " attempts, produced=" << produced;
    // Log(oss.str());
    compactBitstream();
    return produced;
}

bool QsvFrameDecoder::acquireDecodeSurface(mfxFrameSurface1 **surface)
{
    if (!surface)
        return false;

    size_t idx = 0;
    for (auto *allocation : allocations_) {
        if (!allocation) {
            ++idx;
            continue;
        }

        auto &candidate = allocation->surface;
        auto *handle = allocation->texture ? allocation->texture.Get() : nullptr;

        {
            std::ostringstream oss;
            oss << "[QSV-DEC] Surface idx=" << idx << " locked=" << candidate.Data.Locked
                << " handle=" << handle;
            // Log(oss.str());
        }

        if (candidate.Data.Locked == 0) {
            candidate.Data.Locked = 1;
            *surface = &candidate;

            std::ostringstream oss;
            oss << "[QSV-DEC] Acquired surface idx=" << idx << " handle=" << handle;
            // Log(oss.str());

            return true;
        }

        ++idx;
    }

    Log("[QSV-DEC] No free decode surfaces available.");
    return false;
}

void QsvFrameDecoder::enqueueSurface(mfxFrameSurface1 *surface)
{
    // Log("[QSV-DEC] enqueueSurface called");
    if (!surface)
        return;

    DecodedSurface ready;
    ready.surface = surface;
    ready.width = width_;
    ready.height = height_;

    // Log("Receiver decoded surface " + std::to_string(ready.width) + " x " + std::to_string(ready.height));

    if (codecId_ == MFX_CODEC_AV1) {
        if (!copySurfaceToTexture(surface, ready.texture)) {
            Log("[QSV-DEC] Failed to export AV1 surface to texture");
            ReleaseSurface(surface);
            return;
        }
    } else {
        auto *alloc = surface->Data.MemId ? reinterpret_cast<SurfaceAllocation *>(surface->Data.MemId) : nullptr;
        if (alloc && alloc->texture)
            ready.texture = alloc->texture;
    }

    std::string textureStatus = ready.texture ? "valid" : "null";
    // Log("enqueueSurface: ready.texture is " + textureStatus);
    // Do not perform any debug snapshot or CPU/GPU readback here to avoid
    // harming runtime performance. Ready texture is handed to consumer.
    {
        std::lock_guard<std::mutex> lock(readySurfacesMutex_);
        readySurfaces_.push(std::move(ready));
        readyHighWater_ = std::max(readyHighWater_, readySurfaces_.size());
    }
    pruneReadySurfaces();
}

void QsvFrameDecoder::pruneReadySurfaces()
{
    // Disabled to prevent desync with GameTestReceiver's timestamp queue.
    // The receiver application manages latency by dropping frames if they are too old.
    /*
    if (!steadyMaxReadySurfaces_)
        return;
    
    std::lock_guard<std::mutex> lock(readySurfacesMutex_);
    while (readySurfaces_.size() > steadyMaxReadySurfaces_) {
        auto &drop = readySurfaces_.front();
        if (drop.surface)
            ReleaseSurface(drop.surface);
        readySurfaces_.pop();
        ++readySurfaceDrops_;
        Log("[QSV-DEC] Dropped ready surface to respect jitter buffer cap");
    }
    */
}


bool QsvFrameDecoder::copySurfaceToTexture(mfxFrameSurface1 *surface,
                                           Microsoft::WRL::ComPtr<ID3D11Texture2D> &outTexture)
{
    if (!surface || !device_ || !context_) {
        Log("[QSV-DEC] copySurfaceToTexture invalid inputs");
        return false;
    }
    if (!surface->FrameInterface || !surface->FrameInterface->GetNativeHandle) {
        Log("[QSV-DEC] Surface lacks GetNativeHandle capability");
        return false;
    }

    mfxHDL nativeHandle = nullptr;
    mfxResourceType resourceType = MFX_RESOURCE_SYSTEM_SURFACE;
    mfxStatus sts = surface->FrameInterface->GetNativeHandle(surface, &nativeHandle, &resourceType);
    if (sts != MFX_ERR_NONE) {
        LogStatus("FrameInterface::GetNativeHandle", sts);
        return false;
    }
    if (resourceType != MFX_RESOURCE_DX11_TEXTURE || !nativeHandle) {
        Log("[QSV-DEC] Surface native handle is not a D3D11 texture");
        return false;
    }

    ID3D11Texture2D *srcTex = reinterpret_cast<ID3D11Texture2D *>(nativeHandle);
    bool success = false;
    if (srcTex) {
        D3D11_TEXTURE2D_DESC desc = {};
        srcTex->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_NV12 && desc.Format != DXGI_FORMAT_P010) {
            std::ostringstream fmt;
            fmt << "[QSV-DEC] Unexpected DXGI format from exported surface: " << desc.Format;
            Log(fmt.str());
            return false;
        }
          static bool loggedDescOnce = false;
          if (!loggedDescOnce) {
            std::ostringstream debug;
            debug << "[QSV-DEC] Src tex desc: Width=" << desc.Width << " Height=" << desc.Height
                << " Format=" << desc.Format << " BindFlags=0x" << std::hex << desc.BindFlags
                << " Usage=" << desc.Usage << " CPUAccessFlags=0x" << desc.CPUAccessFlags
                << " MiscFlags=0x" << desc.MiscFlags << " ArraySize=" << desc.ArraySize
                << " MipLevels=" << desc.MipLevels << " SampleDesc.Count=" << desc.SampleDesc.Count;
            Log(debug.str());
            loggedDescOnce = true;
          }
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DECODER;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> copyTex;
        HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &copyTex);
        if (SUCCEEDED(hr)) {
            context_->CopyResource(copyTex.Get(), srcTex);
            outTexture = copyTex;
            success = true;
        } else {
            std::ostringstream oss;
            oss << "[QSV-DEC] Failed to create NV12 copy texture from exported surface hr=0x" << std::hex << hr;
            Log(oss.str());
        }
    } else {
        Log("[QSV-DEC] Exported surface missing D3D11 texture");
    }

    return success;
}

void QsvFrameDecoder::compactBitstream()
{
    if (bitstream_.DataOffset == 0)
        return;
    if (bitstream_.DataLength > 0)
        std::memmove(bitstream_.Data, bitstream_.Data + bitstream_.DataOffset, bitstream_.DataLength);
    bitstream_.DataOffset = 0;
}

mfxStatus QsvFrameDecoder::AllocFrames(mfxHDL pthis,
                                       mfxFrameAllocRequest *request,
                                       mfxFrameAllocResponse *response)
{
    if (!pthis)
        return MFX_ERR_MEMORY_ALLOC;
    return reinterpret_cast<QsvFrameDecoder *>(pthis)->allocFramesInternal(request, response);
}

mfxStatus QsvFrameDecoder::FreeFrames(mfxHDL pthis, mfxFrameAllocResponse *response)
{
    if (!pthis)
        return MFX_ERR_MEMORY_ALLOC;
    return reinterpret_cast<QsvFrameDecoder *>(pthis)->freeFramesInternal(response);
}

mfxStatus QsvFrameDecoder::LockFrame(mfxHDL, mfxMemId, mfxFrameData *)
{
    return MFX_ERR_NONE;
}

mfxStatus QsvFrameDecoder::UnlockFrame(mfxHDL, mfxMemId, mfxFrameData *)
{
    return MFX_ERR_NONE;
}

mfxStatus QsvFrameDecoder::GetHandle(mfxHDL pthis, mfxMemId mid, mfxHDL *handle)
{
    if (!pthis || !mid || !handle)
        return MFX_ERR_INVALID_HANDLE;
    auto *self = reinterpret_cast<QsvFrameDecoder *>(pthis);
    auto *alloc = reinterpret_cast<SurfaceAllocation *>(mid);
    if (!alloc || !alloc->texture)
        return MFX_ERR_INVALID_HANDLE;
    *handle = alloc->texture.Get();
    return MFX_ERR_NONE;
}

mfxStatus QsvFrameDecoder::allocFramesInternal(mfxFrameAllocRequest *request, mfxFrameAllocResponse *response)
{
    if (!request || !response || !device_)
        return MFX_ERR_NULL_PTR;

    freeFramesInternal(&allocResponse_);

    mfxU16 numSurfaces = request->NumFrameSuggested ? request->NumFrameSuggested : request->NumFrameMin;
    if (!numSurfaces)
        numSurfaces = 64;  // Increased from 16 to 64 to handle more frames

    DXGI_FORMAT format = DXGI_FORMAT_NV12;
    if (request->Info.FourCC == MFX_FOURCC_P010)
        format = DXGI_FORMAT_P010;

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = request->Info.Width;
    desc.Height = request->Info.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;

    mids_.assign(numSurfaces, nullptr);
    allocations_.reserve(numSurfaces);

    for (mfxU16 i = 0; i < numSurfaces; ++i) {
        ComPtr<ID3D11Texture2D> tex;
        HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &tex);
        if (FAILED(hr)) {
            Log("[QSV-DEC] Failed to allocate decode surface");
            freeFramesInternal(response);
            return MFX_ERR_MEMORY_ALLOC;
        }
        auto *entry = new SurfaceAllocation();
        entry->texture = tex;
        std::memset(&entry->surface, 0, sizeof(entry->surface));
        entry->surface.Info = request->Info;
        entry->surface.Data.MemId = reinterpret_cast<mfxMemId>(entry);
        entry->surface.Data.Locked = 0;
        allocations_.push_back(entry);
        mids_[i] = reinterpret_cast<mfxMemId>(entry);

        std::ostringstream oss;
        oss << "[QSV-DEC] Allocated surface idx=" << i << " locked=" << entry->surface.Data.Locked
            << " handle=" << entry->texture.Get();
        Log(oss.str());
    }

    response->mids = mids_.data();
    response->NumFrameActual = numSurfaces;
    allocResponse_ = *response;
    return MFX_ERR_NONE;
}

mfxStatus QsvFrameDecoder::freeFramesInternal(mfxFrameAllocResponse *response)
{
    for (auto *entry : allocations_) {
        if (entry) {
            entry->texture.Reset();
            delete entry;
        }
    }
    allocations_.clear();
    mids_.clear();
    if (response) {
        response->mids = nullptr;
        response->NumFrameActual = 0;
    }
    return MFX_ERR_NONE;
}
