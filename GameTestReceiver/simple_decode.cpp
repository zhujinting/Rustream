#include <iostream>
#include <vector>
#include <fstream>
#include <vpl/mfx.h>
#include <vpl/mfxdispatcher.h>
#include <d3d11.h>
#include <wrl/client.h>

int main(int argc, char *argv[]) {
    if (argc < 2) {
        std::cout << "Usage: " << argv[0] << " <input.av1>" << std::endl;
        return 1;
    }

    std::string inputFile = argv[1];

    // Initialize D3D11
    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dContext;
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3dDevice, &featureLevel, &d3dContext);
    if (FAILED(hr)) {
        std::cout << "Failed to create D3D11 device" << std::endl;
        return 1;
    }

    // Load VPL
    mfxLoader loader = MFXLoad();
    if (!loader) {
        std::cout << "Failed to load VPL" << std::endl;
        return 1;
    }

    // Set to hardware
    mfxConfig config = MFXCreateConfig(loader);
    if (!config) {
        std::cout << "Failed to create config" << std::endl;
        MFXUnload(loader);
        return 1;
    }
    mfxVariant variant = {};
    variant.Type = MFX_VARIANT_TYPE_U32;
    variant.Data.U32 = MFX_IMPL_TYPE_HARDWARE;
    mfxStatus configSts = MFXSetConfigFilterProperty(config, (mfxU8*)"mfxImplDescription.Impl", variant);
    if (configSts != MFX_ERR_NONE) {
        std::cout << "Failed to set hardware config" << std::endl;
    }

    // Create session
    mfxSession session = nullptr;
    mfxStatus sts = MFXCreateSession(loader, 0, &session);
    if (sts != MFX_ERR_NONE) {
        std::cout << "Failed to create session, sts=" << sts << std::endl;
        MFXUnload(loader);
        return 1;
    }

    // Query implementation
    mfxIMPL impl = 0;
    sts = MFXQueryIMPL(session, &impl);
    if (sts == MFX_ERR_NONE) {
        std::cout << "Implementation: " << std::hex << impl << std::endl;
    }

    // Read input file
    std::ifstream file(inputFile, std::ios::binary);
    if (!file) {
        std::cout << "Failed to open input file" << std::endl;
        MFXClose(session);
        MFXUnload(loader);
        return 1;
    }
    std::vector<uint8_t> buffer(std::istreambuf_iterator<char>(file), {});
    file.close();

    mfxBitstream bitstream = {};
    bitstream.Data = buffer.data();
    bitstream.DataLength = static_cast<mfxU32>(buffer.size());
    bitstream.MaxLength = bitstream.DataLength;
    bitstream.CodecId = MFX_CODEC_AV1;
    bitstream.DataFlag = MFX_BITSTREAM_COMPLETE_FRAME;

    // Decode header
    mfxVideoParam decodeParams = {};
    sts = MFXVideoDECODE_DecodeHeader(session, &bitstream, &decodeParams);
    if (sts != MFX_ERR_NONE) {
        std::cout << "Failed to decode header, sts=" << sts << std::endl;
        MFXClose(session);
        MFXUnload(loader);
        return 1;
    }

    decodeParams.mfx.CodecId = MFX_CODEC_AV1;
    decodeParams.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;

    // Initialize decoder
    sts = MFXVideoDECODE_Init(session, &decodeParams);
    if (sts != MFX_ERR_NONE) {
        std::cout << "Failed to init decoder" << std::endl;
        MFXClose(session);
        MFXUnload(loader);
        return 1;
    }

    // Decode frames
    int frameCount = 0;
    while (true) {
        mfxFrameSurface1 *surface_out = nullptr;
        mfxSyncPoint syncp = nullptr;
        sts = MFXVideoDECODE_DecodeFrameAsync(session, &bitstream, nullptr, &surface_out, &syncp);
        if (sts == MFX_ERR_MORE_DATA) {
            break;
        }
        if (sts != MFX_ERR_NONE && sts != MFX_WRN_IN_EXECUTION) {
            std::cout << "Decode error" << std::endl;
            break;
        }
        if (syncp) {
            MFXVideoCORE_SyncOperation(session, syncp, 1000);
            frameCount++;
            std::cout << "Decoded frame " << frameCount << std::endl;
        }
    }

    std::cout << "Total frames decoded: " << frameCount << std::endl;

    MFXVideoDECODE_Close(session);
    MFXClose(session);
    MFXUnload(loader);
    return 0;
}