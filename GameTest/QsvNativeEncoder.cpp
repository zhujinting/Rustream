#include "QsvNativeEncoder.h"
#include <stdexcept>
#include <cstring>
#include <algorithm>
#include <limits>
#include <thread>
#include <chrono>
#include <sstream>
#include <dxgi1_2.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

extern void Log(const std::string& message);

namespace {
constexpr size_t kInitialBitstreamSize = 4 * 1024 * 1024;
constexpr mfxU32 kSyncTimeoutMs = 1000;
constexpr std::chrono::milliseconds kDeviceBusyDelay(1);

std::string StatusToString(mfxStatus sts) {
    switch (sts) {
    case MFX_ERR_NONE: return "MFX_ERR_NONE";
    case MFX_ERR_MORE_DATA: return "MFX_ERR_MORE_DATA";
    case MFX_ERR_NOT_ENOUGH_BUFFER: return "MFX_ERR_NOT_ENOUGH_BUFFER";
    case MFX_ERR_INVALID_VIDEO_PARAM: return "MFX_ERR_INVALID_VIDEO_PARAM";
    case MFX_ERR_UNSUPPORTED: return "MFX_ERR_UNSUPPORTED";
    case MFX_ERR_DEVICE_FAILED: return "MFX_ERR_DEVICE_FAILED";
    case MFX_ERR_DEVICE_LOST: return "MFX_ERR_DEVICE_LOST";
    case MFX_ERR_NULL_PTR: return "MFX_ERR_NULL_PTR";
    case MFX_WRN_DEVICE_BUSY: return "MFX_WRN_DEVICE_BUSY";
    case MFX_WRN_IN_EXECUTION: return "MFX_WRN_IN_EXECUTION";
    case MFX_WRN_INCOMPATIBLE_VIDEO_PARAM: return "MFX_WRN_INCOMPATIBLE_VIDEO_PARAM";
    default:
        std::ostringstream oss;
        oss << "status=" << sts;
        return oss.str();
    }
}

void LogStatus(const char* stage, mfxStatus sts) {
    if (sts == MFX_ERR_NONE) return;
    std::ostringstream oss;
    oss << "[QSV] " << stage << " -> " << StatusToString(sts);
    Log(oss.str());
}
}

QsvNativeEncoder::QsvNativeEncoder() {}
QsvNativeEncoder::~QsvNativeEncoder() { Close(); }

mfxStatus QsvNativeEncoder::AllocFrames(mfxHDL pthis, mfxFrameAllocRequest* request, mfxFrameAllocResponse* response) {
    if (!pthis) return MFX_ERR_MEMORY_ALLOC;
    return reinterpret_cast<QsvNativeEncoder*>(pthis)->allocFramesInternal(request, response);
}

mfxStatus QsvNativeEncoder::FreeFrames(mfxHDL pthis, mfxFrameAllocResponse* response) {
    if (!pthis) return MFX_ERR_MEMORY_ALLOC;
    return reinterpret_cast<QsvNativeEncoder*>(pthis)->freeFramesInternal(response);
}

mfxStatus QsvNativeEncoder::LockFrame(mfxHDL, mfxMemId, mfxFrameData*) {
    return MFX_ERR_NONE;
}

mfxStatus QsvNativeEncoder::UnlockFrame(mfxHDL, mfxMemId, mfxFrameData*) {
    return MFX_ERR_NONE;
}

mfxStatus QsvNativeEncoder::GetHandle(mfxHDL pthis, mfxMemId mid, mfxHDL* handle) {
    if (!pthis || !mid || !handle) return MFX_ERR_INVALID_HANDLE;
    auto* self = reinterpret_cast<QsvNativeEncoder*>(pthis);
    auto* alloc = reinterpret_cast<SurfaceAllocation*>(mid);
    *handle = reinterpret_cast<mfxHDL>(alloc ? alloc->texture : nullptr);
    return alloc && alloc->texture ? MFX_ERR_NONE : MFX_ERR_INVALID_HANDLE;
}

bool QsvNativeEncoder::Init(ID3D11Device* d3d11Dev,
                            UINT width,
                            UINT height,
                            UINT fps,
                            bool useP010,
                            UINT bitrateKbps,
                            bool lowLatency,
                            mfxU32 codecId) {
    Close();
    if (!d3d11Dev) {
        Log("[QSV] Invalid device pointers passed to Init.");
        return false;
    }
    {
        std::ostringstream oss;
        oss << "[QSV] Init request width=" << width << " height=" << height
            << " fps=" << fps << " codec=" << codecId
            << " useP010=" << (useP010 ? "true" : "false")
            << " bitrateKbps=" << bitrateKbps;
        Log(oss.str());
    }
    width_ = width; height_ = height; fps_ = fps; useP010_ = useP010; codecId_ = codecId;
    d3dDev_ = d3d11Dev;
    d3dDev_->GetImmediateContext(&d3dCtx_);
    surfaceFormat_ = useP010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;

    allocator_.pthis = this;
    allocator_.Alloc = &QsvNativeEncoder::AllocFrames;
    allocator_.Free = &QsvNativeEncoder::FreeFrames;
    allocator_.Lock = &QsvNativeEncoder::LockFrame;
    allocator_.Unlock = &QsvNativeEncoder::UnlockFrame;
    allocator_.GetHDL = &QsvNativeEncoder::GetHandle;

    if (!initSession()) {
        Close();
        return false;
    }
    mfxStatus stsAllocator = MFXVideoCORE_SetFrameAllocator(session_, &allocator_);
    if (stsAllocator != MFX_ERR_NONE) {
        LogStatus("MFXVideoCORE_SetFrameAllocator", stsAllocator);
        Close();
        return false;
    }
    if (!configureParams(width_, height_, fps_, useP010_, bitrateKbps, lowLatency)) {
        Close();
        return false;
    }
    if (!allocSurfaces(width_, height_)) {
        Close();
        return false;
    }

    std::memset(&bitstream_, 0, sizeof(bitstream_));
    if (!ensureBitstreamCapacity(kInitialBitstreamSize)) {
        Log("[QSV] Failed to allocate initial bitstream buffer.");
        return false;
    }
    bitstream_.DataLength = 0;
    bitstream_.DataOffset = 0;

    mfxStatus sts = MFXVideoENCODE_Init(session_, &params_);
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXVideoENCODE_Init", sts);
        return false;
    }

    nextSurface_ = 0;

    return true;
}

void QsvNativeEncoder::Close() {
    if (session_) {
        MFXVideoENCODE_Close(session_);
        session_.Close();
    }
    bitstreamStorage_.clear();
    bitstream_.Data = nullptr;
    bitstream_.MaxLength = 0;
    bitstream_.DataLength = 0;
    bitstream_.DataOffset = 0;
    freeFramesInternal(&allocResponse_);
    surfaces_.clear();
    if (d3dCtx_) { d3dCtx_->Release(); d3dCtx_ = nullptr; }
    d3dDev_ = nullptr;
}

bool QsvNativeEncoder::initSession() {
    session_.Close();

    mfxInitParam mfxparams = {};
    mfxparams.Implementation = impl_;
    mfxparams.Version.Major = 1;
    mfxparams.Version.Minor = 0;
    mfxparams.GPUCopy = MFX_GPUCOPY_OFF;
    mfxStatus sts = session_.InitEx(mfxparams);
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXVideoSession::InitEx", sts);
        return false;
    }

    if (d3dDev_) {
        ComPtr<IDXGIDevice> dxgiDevice;
        HRESULT hr = d3dDev_->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
        if (SUCCEEDED(hr)) {
            ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
                DXGI_ADAPTER_DESC desc;
                if (SUCCEEDED(adapter->GetDesc(&desc))) {
                    std::wstring wdesc(desc.Description);
                    std::ostringstream oss;
                    oss << "[QSV] Binding D3D11 device: adapterLuid=" << desc.AdapterLuid.HighPart << ":" << desc.AdapterLuid.LowPart
                        << " vendor=0x" << std::hex << desc.VendorId
                        << " device=0x" << desc.DeviceId << std::dec
                        << " description=" << std::string(wdesc.begin(), wdesc.end());
                    Log(oss.str());
                }
            }
        } else {
            //LogStatus("ID3D11Device->QueryInterface(IDXGIDevice)", hr);
        }
    }

    if (d3dDev_) {
        sts = session_.SetHandle((mfxHandleType)MFX_HANDLE_D3D11_DEVICE, (mfxHDL)d3dDev_);
        if (sts != MFX_ERR_NONE) {
            LogStatus("MFXVideoCORE_SetHandle(D3D11_DEVICE)", sts);
            std::ostringstream oss;
            oss << "[QSV] SetHandle failed for device ptr=" << d3dDev_;
            Log(oss.str());
            session_.Close();
            return false;
        }
    }

    return true;
}

bool QsvNativeEncoder::configureParams(UINT width, UINT height, UINT fps, bool useP010, UINT bitrateKbps, bool lowLatency) {
    std::memset(&params_, 0, sizeof(params_));
    params_.mfx.CodecId = codecId_;

    params_.mfx.FrameInfo.Width  = (mfxU16)((width + 15) & ~15);
    params_.mfx.FrameInfo.Height = (mfxU16)((height + 15) & ~15);
    params_.mfx.FrameInfo.CropW  = (mfxU16)width;
    params_.mfx.FrameInfo.CropH  = (mfxU16)height;
    params_.mfx.FrameInfo.CropX  = 0;
    params_.mfx.FrameInfo.CropY  = 0;

    params_.mfx.FrameInfo.FourCC = useP010 ? MFX_FOURCC_P010 : MFX_FOURCC_NV12;
    params_.mfx.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
    params_.mfx.FrameInfo.FrameRateExtN = (mfxU32)fps;
    params_.mfx.FrameInfo.FrameRateExtD = 1;

    params_.mfx.TargetUsage = MFX_TARGETUSAGE_BALANCED;
    params_.mfx.TargetKbps  = (mfxU16)bitrateKbps;
    params_.mfx.RateControlMethod = MFX_RATECONTROL_VBR;
    params_.AsyncDepth = lowLatency ? 1 : 3;

    params_.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;

    mfxStatus sts = MFXVideoENCODE_Query(session_, &params_, &params_);
    if (sts == MFX_WRN_INCOMPATIBLE_VIDEO_PARAM) {
        Log("[QSV] MFXVideoENCODE_Query adjusted incompatible video parameters.");
    }
    if (sts != MFX_ERR_NONE && sts != MFX_WRN_INCOMPATIBLE_VIDEO_PARAM) {
        LogStatus("MFXVideoENCODE_Query", sts);
        return false;
    }

    return true;
}

bool QsvNativeEncoder::allocSurfaces(UINT width, UINT height) {
    mfxFrameAllocRequest req = {};
    mfxStatus sts = MFXVideoENCODE_QueryIOSurf(session_, &params_, &req);
    if (sts != MFX_ERR_NONE) {
        LogStatus("MFXVideoENCODE_QueryIOSurf", sts);
        return false;
    }

    req.Type |= MFX_MEMTYPE_FROM_ENCODE | MFX_MEMTYPE_EXTERNAL_FRAME | MFX_MEMTYPE_VIDEO_MEMORY_PROCESSOR_TARGET;
    req.Info = params_.mfx.FrameInfo;

    allocResponse_ = {};
    sts = allocator_.Alloc(allocator_.pthis, &req, &allocResponse_);
    if (sts != MFX_ERR_NONE) {
        LogStatus("Allocator::Alloc", sts);
        return false;
    }

    surfaces_.resize(allocResponse_.NumFrameActual);
    for (UINT i = 0; i < allocResponse_.NumFrameActual; ++i) {
        std::memset(&surfaces_[i], 0, sizeof(mfxFrameSurface1));
        surfaces_[i].Info = params_.mfx.FrameInfo;
        surfaces_[i].Data.MemId = allocResponse_.mids[i];
        surfaces_[i].Data.MemType = req.Type;
    }

    return true;
}

bool QsvNativeEncoder::copyToSurface(ID3D11Texture2D* srcTex, mfxFrameSurface1* surface) {
    if (!srcTex || !surface) return false;

    auto* alloc = reinterpret_cast<SurfaceAllocation*>(surface->Data.MemId);
    ID3D11Texture2D* dstTex = alloc ? alloc->texture : nullptr;
    if (!dstTex) return false;

    d3dCtx_->CopyResource(dstTex, srcTex);
    return true;
}

bool QsvNativeEncoder::doEncode(mfxFrameSurface1* surface, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    if (!session_) return false;

    mfxSyncPoint syncp = nullptr;
    while (true) {
        mfxStatus sts = MFXVideoENCODE_EncodeFrameAsync(session_, nullptr, surface, &bitstream_, &syncp);
        if (sts == MFX_ERR_NONE || sts == MFX_WRN_IN_EXECUTION) {
            break;
        }
        if (sts == MFX_ERR_MORE_DATA) {
            return true;
        }
        if (sts == MFX_ERR_NOT_ENOUGH_BUFFER) {
            size_t growTarget = bitstreamStorage_.empty() ? kInitialBitstreamSize : bitstreamStorage_.size() * 2;
            if (!ensureBitstreamCapacity(growTarget)) {
                Log("[QSV] Failed to grow bitstream buffer.");
                return false;
            }
            continue;
        }
        if (sts == MFX_WRN_DEVICE_BUSY) {
            std::this_thread::sleep_for(kDeviceBusyDelay);
            continue;
        }
        LogStatus("MFXVideoENCODE_EncodeFrameAsync", sts);
        return false;
    }

    if (!syncp) {
        return true;
    }

    mfxStatus syncSts = MFXVideoCORE_SyncOperation(session_, syncp, kSyncTimeoutMs);
    if (syncSts != MFX_ERR_NONE) {
        LogStatus("MFXVideoCORE_SyncOperation", syncSts);
        return false;
    }
    Log("AV1 frame encoded successfully");

    if (bitstream_.DataLength == 0) {
        return true;
    }

    outBytes.assign(bitstream_.Data + bitstream_.DataOffset,
                    bitstream_.Data + bitstream_.DataOffset + bitstream_.DataLength);
    bitstream_.DataLength = 0;
    bitstream_.DataOffset = 0;
    return true;
}

bool QsvNativeEncoder::Encode(ID3D11Texture2D* srcTex, std::vector<uint8_t>& outBytes) {
    if (!srcTex || surfaces_.empty()) return false;

    mfxFrameSurface1* s = &surfaces_[nextSurface_];
    nextSurface_ = (nextSurface_ + 1) % static_cast<UINT>(surfaces_.size());

    if (!copyToSurface(srcTex, s)) return false;

    return doEncode(s, outBytes);
}

bool QsvNativeEncoder::ensureBitstreamCapacity(size_t requiredBytes) {
    size_t target = std::max(requiredBytes, static_cast<size_t>(bitstreamStorage_.size()));
    target = std::min(target, static_cast<size_t>(std::numeric_limits<mfxU32>::max()));
    if (target <= bitstreamStorage_.size()) {
        bitstream_.Data = bitstreamStorage_.data();
        bitstream_.MaxLength = static_cast<mfxU32>(bitstreamStorage_.size());
        return true;
    }
    try {
        bitstreamStorage_.resize(target);
    } catch (...) {
        Log("[QSV] std::vector allocation failed while growing bitstream buffer.");
        return false;
    }
    bitstream_.Data = bitstreamStorage_.data();
    bitstream_.MaxLength = static_cast<mfxU32>(bitstreamStorage_.size());
    return true;
}

mfxStatus QsvNativeEncoder::allocFramesInternal(mfxFrameAllocRequest* request, mfxFrameAllocResponse* response) {
    if (!request || !response || !d3dDev_) {
        return MFX_ERR_NULL_PTR;
    }

    mfxU16 numSurfaces = request->NumFrameSuggested ? request->NumFrameSuggested : request->NumFrameMin;
    if (!numSurfaces) numSurfaces = 4;

    DXGI_FORMAT format = surfaceFormat_;
    if (request->Info.FourCC == MFX_FOURCC_P010) {
        format = DXGI_FORMAT_P010;
    } else if (request->Info.FourCC == MFX_FOURCC_NV12) {
        format = DXGI_FORMAT_NV12;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = request->Info.Width;
    desc.Height = request->Info.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DECODER;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;

    freeFramesInternal(&allocResponse_);
    allocMids_.assign(numSurfaces, nullptr);
    allocations_.reserve(numSurfaces);

    for (mfxU16 i = 0; i < numSurfaces; ++i) {
        ID3D11Texture2D* tex = nullptr;
        HRESULT hr = d3dDev_->CreateTexture2D(&desc, nullptr, &tex);
        if (FAILED(hr)) {
            Log("[QSV] Failed to allocate encoder surface");
            if (tex) tex->Release();
            freeFramesInternal(response);
            return MFX_ERR_MEMORY_ALLOC;
        }

        auto* entry = new SurfaceAllocation();
        entry->texture = tex;
        allocations_.push_back(entry);
        allocMids_[i] = reinterpret_cast<mfxMemId>(entry);
    }

    response->mids = allocMids_.data();
    response->NumFrameActual = numSurfaces;
    return MFX_ERR_NONE;
}

mfxStatus QsvNativeEncoder::freeFramesInternal(mfxFrameAllocResponse* response) {
    for (auto* entry : allocations_) {
        if (entry) {
            if (entry->texture) entry->texture->Release();
            delete entry;
        }
    }
    allocations_.clear();
    allocMids_.clear();
    if (response) {
        response->mids = nullptr;
        response->NumFrameActual = 0;
    }
    return MFX_ERR_NONE;
}