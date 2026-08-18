#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef MFX_DEPRECATED_OFF
#define MFX_DEPRECATED_OFF
#endif

#define _WINSOCKAPI_
#define WIN32_LEAN_AND_MEAN

#include <d3d11.h>
#include <vpl/mfx.h>
#include <vpl/mfxdispatcher.h>
#include <vpl/mfxsession.h>
#include <vpl/mfxvideo++.h>

#include <cstdint>
#include <queue>
#include <vector>
#include <mutex>

#include <wrl/client.h>

class QsvFrameDecoder {
public:
    struct DecodedSurface {
        mfxFrameSurface1 *surface = nullptr;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        UINT width = 0;
        UINT height = 0;
    };

    QsvFrameDecoder();
    ~QsvFrameDecoder();

    bool Initialize(ID3D11Device *device, mfxU32 codecId);
    void Shutdown();

    bool SubmitFrame(const uint8_t *bytes, size_t length);
    bool HasReadySurface() const;
    bool AcquireSurface(DecodedSurface &outSurface);
    void ReleaseSurface(mfxFrameSurface1 *surface);
    bool Flush();
    void SetReadyDepthTargets(size_t steadyMin, size_t steadyMax);
    size_t ReadySurfaceCount() const;
    size_t ReadyHighWater() const { return readyHighWater_; }
    uint64_t ReadySurfaceDrops() const { return readySurfaceDrops_; }

    ID3D11Device *GetDevice() { return d3dDev_.Get(); }

private:
    struct SurfaceAllocation {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        mfxFrameSurface1 surface = {};
    };

    Microsoft::WRL::ComPtr<ID3D11Device> CreateD3DDevice(IDXGIAdapter *adapter);

    static mfxStatus AllocFrames(mfxHDL pthis, mfxFrameAllocRequest *request, mfxFrameAllocResponse *response);
    static mfxStatus FreeFrames(mfxHDL pthis, mfxFrameAllocResponse *response);
    static mfxStatus LockFrame(mfxHDL, mfxMemId, mfxFrameData *ptr);
    static mfxStatus UnlockFrame(mfxHDL, mfxMemId, mfxFrameData *ptr);
    static mfxStatus GetHandle(mfxHDL pthis, mfxMemId mid, mfxHDL *handle);

    mfxStatus allocFramesInternal(mfxFrameAllocRequest *request, mfxFrameAllocResponse *response);
    mfxStatus freeFramesInternal(mfxFrameAllocResponse *response);

    bool ensureBitstreamCapacity(size_t requiredBytes);
    bool ensureDecoderReady();
    bool decodeHeader();
    bool initSession();
    bool decodeLoop();
    bool acquireDecodeSurface(mfxFrameSurface1 **surface);
    bool flushDecoder();
    void enqueueSurface(mfxFrameSurface1 *surface);
    void compactBitstream();
    bool copySurfaceToTexture(mfxFrameSurface1 *surface, Microsoft::WRL::ComPtr<ID3D11Texture2D> &outTexture);
    void pruneReadySurfaces();

    ID3D11Device *device_ = nullptr;
    ID3D11DeviceContext *context_ = nullptr;

    mfxLoader loader_ = nullptr;
    mfxSession session_ = nullptr;
    mfxFrameAllocator allocator_ = {};
    mfxFrameAllocResponse allocResponse_ = {};
    std::vector<SurfaceAllocation *> allocations_;
    std::vector<mfxMemId> mids_;

    mfxVideoParam params_ = {};
    mfxBitstream bitstream_ = {};
    std::vector<uint8_t> bitstreamStorage_;

    mutable std::mutex readySurfacesMutex_;
    std::queue<DecodedSurface> readySurfaces_;
    size_t steadyMinReadySurfaces_ = 2;
    size_t steadyMaxReadySurfaces_ = 0; // 0 = disabled (unlimited), let receiver manage latency
    size_t readyHighWater_ = 0;
    uint64_t readySurfaceDrops_ = 0;

    mfxU32 codecId_ = MFX_CODEC_AV1;
    bool decoderInitialized_ = false;
    UINT width_ = 0;
    UINT height_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Device> d3dDev_;
};
