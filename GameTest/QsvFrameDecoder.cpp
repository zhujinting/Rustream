#include "QsvFrameDecoder.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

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

QsvFrameDecoder::~QsvFrameDecoder()
{
    Shutdown();
}

bool QsvFrameDecoder::Initialize(ID3D11Device *device, mfxU32 codecId)
{
    Shutdown();
    if (!device)
        return false;

    codecId_ = codecId;
    decoderInitialized_ = false;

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

    mfxStatus sts = MFXVideoCORE_SetFrameAllocator(session_, &allocator_);
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXVideoCORE_SetFrameAllocator", sts);
        Shutdown();
        return false;
    }

    std::ostringstream oss;
    oss << "[QSV-DEC] Initialized session with codec=" << codecId_;
    Log(oss.str());
    return true;
}

void QsvFrameDecoder::Shutdown()
{
    while (!readySurfaces_.empty())
        readySurfaces_.pop();

    decoderInitialized_ = false;
    width_ = 0;
    height_ = 0;

    if (session_) {
        MFXVideoDECODE_Close(session_);
        session_.Close();
    }

    freeFramesInternal(&allocResponse_);
    allocResponse_ = {};

    bitstreamStorage_.clear();
    std::memset(&bitstream_, 0, sizeof(bitstream_));

    SafeRelease(&context_);
    SafeRelease(&device_);
}

bool QsvFrameDecoder::SubmitFrame(const uint8_t *bytes, size_t length)
{
    if (!bytes || length == 0)
        return true;

    if (!ensureBitstreamCapacity(length))
        return false;

    std::memcpy(bitstream_.Data + bitstream_.DataOffset + bitstream_.DataLength, bytes, length);
    bitstream_.DataLength += static_cast<mfxU32>(length);

    if (!ensureDecoderReady())
        return true;

    return decodeLoop();
}

bool QsvFrameDecoder::HasReadySurface() const
{
    return !readySurfaces_.empty();
}

bool QsvFrameDecoder::AcquireSurface(DecodedSurface &outSurface)
{
    if (readySurfaces_.empty())
        return false;
    outSurface = std::move(readySurfaces_.front());
    readySurfaces_.pop();
    return outSurface.surface != nullptr && outSurface.texture;
}

void QsvFrameDecoder::ReleaseSurface(mfxFrameSurface1 *surface)
{
    if (!surface)
        return;
    if (surface->FrameInterface && surface->FrameInterface->Release) {
        surface->FrameInterface->Release(surface);
        return;
    }
    if (surface->Data.Locked > 0)
        surface->Data.Locked--;
}

bool QsvFrameDecoder::ensureBitstreamCapacity(size_t requiredBytes)
{
    const size_t needed = bitstream_.DataOffset + bitstream_.DataLength + requiredBytes;
    if (needed <= bitstreamStorage_.size())
        return true;

    size_t newSize = bitstreamStorage_.size() ? bitstreamStorage_.size() : kInitialBitstreamSize;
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
    // Optimize for low latency
    params_.AsyncDepth = 1;  // Minimal async depth for low latency
    params_.mfx.NumThread = 1;  // Single thread to reduce overhead

    width_ = params_.mfx.FrameInfo.CropW ? params_.mfx.FrameInfo.CropW : params_.mfx.FrameInfo.Width;
    height_ = params_.mfx.FrameInfo.CropH ? params_.mfx.FrameInfo.CropH : params_.mfx.FrameInfo.Height;

    std::ostringstream oss;
    oss << "[QSV-DEC] Header parsed width=" << width_ << " height=" << height_;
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

bool QsvFrameDecoder::initSession()
{
    struct Candidate {
        mfxIMPL implementation;
        const char *label;
        bool bindD3D11Handle;
    };

    const std::array<Candidate, 2> candidates = {{{MFX_IMPL_HARDWARE_ANY | MFX_IMPL_VIA_D3D11, "hardware+d3d11", true},
                                                  {MFX_IMPL_SOFTWARE, "software", false}}};

    mfxInitParam initParams = {};
    initParams.Version.Major = 2;
    initParams.Version.Minor = 6;
    initParams.GPUCopy = MFX_GPUCOPY_DEFAULT;

    for (const auto &candidate : candidates) {
        session_.Close();
        initParams.Implementation = candidate.implementation;

        mfxStatus sts = session_.InitEx(initParams);
        if (sts != MFX_ERR_NONE) {
            std::ostringstream oss;
            oss << "[QSV-DEC] Implementation " << candidate.label << " unavailable.";
            Log(oss.str());
            LogStatus("MFXVideoSession::InitEx", sts);
            continue;
        }

        if (candidate.bindD3D11Handle) {
            if (!device_) {
                Log("[QSV-DEC] Skipping hardware decode path because no D3D11 device is available.");
                session_.Close();
                continue;
            }

            sts = session_.SetHandle(static_cast<mfxHandleType>(MFX_HANDLE_D3D11_DEVICE), device_);
            if (sts != MFX_ERR_NONE) {
                LogStatus("MFXVideoCORE_SetHandle", sts);
                session_.Close();
                continue;
            }
        }

        std::ostringstream oss;
        oss << "[QSV-DEC] Using implementation " << candidate.label;
        Log(oss.str());
        return true;
    }

    Log("[QSV-DEC] Failed to initialize any supported QSV implementation.");
    return false;
}

bool QsvFrameDecoder::decodeLoop()
{
    bool produced = false;

    while (bitstream_.DataLength > 0) {
        mfxFrameSurface1 *decodedSurface = nullptr;
        mfxSyncPoint syncp = nullptr;
        mfxStatus sts = MFXVideoDECODE_DecodeFrameAsync(session_, &bitstream_, nullptr, &decodedSurface, &syncp);
        if (sts == MFX_ERR_MORE_DATA) {
            break;
        }
        if (sts == MFX_WRN_DEVICE_BUSY) {
            std::this_thread::sleep_for(kDeviceBusyDelay);
            continue;
        }
        if (sts == MFX_ERR_MORE_SURFACE) {
            continue;
        }
        if (sts != MFX_ERR_NONE && sts != MFX_WRN_IN_EXECUTION) {
            LogStatus("MFXVideoDECODE_DecodeFrameAsync", sts);
            return false;
        }
        if (!syncp)
            continue;

        mfxStatus syncSts = MFXVideoCORE_SyncOperation(session_, syncp, kSyncTimeoutMs);
        if (syncSts != MFX_ERR_NONE) {
            LogStatus("MFXVideoCORE_SyncOperation", syncSts);
            return false;
        }
        enqueueSurface(decodedSurface);
        produced = true;
    }

    compactBitstream();
    return produced;
}

void QsvFrameDecoder::enqueueSurface(mfxFrameSurface1 *surface)
{
    if (!surface)
        return;

    auto *alloc = surface->Data.MemId ? reinterpret_cast<SurfaceAllocation *>(surface->Data.MemId) : nullptr;
    DecodedSurface ready;
    ready.surface = surface;
    ready.width = width_;
    ready.height = height_;
    if (alloc && alloc->texture)
        ready.texture = alloc->texture;
    readySurfaces_.push(std::move(ready));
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
        numSurfaces = 8;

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
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &tex);
        if (FAILED(hr)) {
            Log("[QSV-DEC] Failed to allocate decode surface");
            freeFramesInternal(response);
            return MFX_ERR_MEMORY_ALLOC;
        }
        auto *entry = new SurfaceAllocation();
        entry->texture = tex;
        allocations_.push_back(entry);
        mids_[i] = reinterpret_cast<mfxMemId>(entry);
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
