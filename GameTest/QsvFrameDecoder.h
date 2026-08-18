#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef MFX_DEPRECATED_OFF
#define MFX_DEPRECATED_OFF
#endif

#include <d3d11.h>
#include <mfxdispatcher.h>
#include <mfxstructures.h>
#include <mfxvideo++.h>

#include <cstdint>
#include <queue>
#include <vector>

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

    UINT FrameWidth() const { return width_; }
    UINT FrameHeight() const { return height_; }
    mfxU32 CodecId() const { return codecId_; }

private:
    struct SurfaceAllocation {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    };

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
    void enqueueSurface(mfxFrameSurface1 *surface);
    void compactBitstream();

    ID3D11Device *device_ = nullptr;
    ID3D11DeviceContext *context_ = nullptr;

    MFXVideoSession session_;
    mfxFrameAllocator allocator_ = {};
    mfxFrameAllocResponse allocResponse_ = {};
    std::vector<SurfaceAllocation *> allocations_;
    std::vector<mfxMemId> mids_;

    mfxVideoParam params_ = {};
    mfxBitstream bitstream_ = {};
    std::vector<uint8_t> bitstreamStorage_;

    std::queue<DecodedSurface> readySurfaces_;

    mfxU32 codecId_ = MFX_CODEC_AV1;
    bool decoderInitialized_ = false;
    UINT width_ = 0;
    UINT height_ = 0;
};
