#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef MFX_DEPRECATED_OFF
#define MFX_DEPRECATED_OFF
#endif

#include <d3d11.h>
#include <vector>
#include <string>
#include <memory>
#include <cstdint>

#include <mfxvideo++.h>
#include <mfxstructures.h>
#include <mfxdispatcher.h>

class QsvNativeEncoder {
public:
    QsvNativeEncoder();
    ~QsvNativeEncoder();

    bool Init(ID3D11Device* d3d11Dev,
              UINT width,
              UINT height,
              UINT fps,
              bool useP010,
              UINT bitrateKbps,
              bool lowLatency,
              mfxU32 codecId);
    bool Encode(ID3D11Texture2D* srcTex, std::vector<uint8_t>& outBytes);
    void Close();

private:
    struct SurfaceAllocation {
        ID3D11Texture2D* texture = nullptr;
    };

    static mfxStatus AllocFrames(mfxHDL pthis, mfxFrameAllocRequest* request, mfxFrameAllocResponse* response);
    static mfxStatus FreeFrames(mfxHDL pthis, mfxFrameAllocResponse* response);
    static mfxStatus LockFrame(mfxHDL pthis, mfxMemId mid, mfxFrameData* ptr);
    static mfxStatus UnlockFrame(mfxHDL pthis, mfxMemId mid, mfxFrameData* ptr);
    static mfxStatus GetHandle(mfxHDL pthis, mfxMemId mid, mfxHDL* handle);

    mfxStatus allocFramesInternal(mfxFrameAllocRequest* request, mfxFrameAllocResponse* response);
    mfxStatus freeFramesInternal(mfxFrameAllocResponse* response);

    bool initSession();
    bool configureParams(UINT width, UINT height, UINT fps, bool useP010, UINT bitrateKbps, bool lowLatency);
    bool allocSurfaces(UINT width, UINT height);
    bool copyToSurface(ID3D11Texture2D* srcTex, mfxFrameSurface1* surface);
    bool doEncode(mfxFrameSurface1* surface, std::vector<uint8_t>& outBytes);
    bool ensureBitstreamCapacity(size_t requiredBytes);

    MFXVideoSession        session_;
    mfxVideoParam          params_        = {};
    mfxBitstream           bitstream_     = {};
    mfxIMPL                impl_          = MFX_IMPL_HARDWARE_ANY | MFX_IMPL_VIA_D3D11;
    mfxVersion             version_       = {0, 1};
    mfxU32                 codecId_       = MFX_CODEC_AV1;
    mfxFrameAllocator      allocator_     = {};
    mfxFrameAllocResponse  allocResponse_ = {};

    ID3D11Device*          d3dDev_        = nullptr;
    ID3D11DeviceContext*   d3dCtx_        = nullptr;
    std::vector<mfxFrameSurface1> surfaces_;
    std::vector<SurfaceAllocation*> allocations_;
    std::vector<mfxMemId>  allocMids_;
    std::vector<mfxU8>     bitstreamStorage_;

    UINT                   width_         = 0;
    UINT                   height_        = 0;
    bool                   useP010_       = false;
    UINT                   fps_           = 0;
    UINT                   nextSurface_   = 0;
    DXGI_FORMAT            surfaceFormat_ = DXGI_FORMAT_NV12;
};