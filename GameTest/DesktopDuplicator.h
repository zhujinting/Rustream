#pragma once

#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <filesystem>
#include <string>

class DesktopDuplicator {
public:
    DesktopDuplicator(ID3D11Device *device, UINT outputIndex = 0);

    bool Initialize();
    bool CaptureFrameToFile(const std::filesystem::path &filePath);

    std::wstring GetLastError() const { return lastError_; }

private:
    bool EnsureStagingTexture(const D3D11_TEXTURE2D_DESC &desc);
    bool SaveMappedFrame(const D3D11_MAPPED_SUBRESOURCE &mapped,
                         UINT width,
                         UINT height,
                         DXGI_FORMAT format,
                         const std::filesystem::path &filePath);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
    UINT outputIndex_ = 0;
    D3D11_TEXTURE2D_DESC stagingDesc_{};
    bool hasStagingDesc_ = false;
    std::wstring lastError_;
};
