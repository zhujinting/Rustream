#include "DesktopDuplicator.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <fstream>
#include <sstream>
#include <system_error>
#include <vector>
#include <cstring>
#include <string>

using Microsoft::WRL::ComPtr;

extern void Log(const std::string &message);

namespace {
std::string WideToUtf8(const std::wstring &text)
{
    if (text.empty()) {
        return {};
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) {
        return {};
    }
    std::string result(static_cast<size_t>(len) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), len, nullptr, nullptr);
    return result;
}

std::string ToUtf8(const wchar_t *text)
{
    if (!text) {
        return {};
    }
    return WideToUtf8(std::wstring(text));
}

void DupLog(const std::string &msg)
{
    Log("[DupTest] " + msg);
}

void DupLog(const std::wstring &msg)
{
    DupLog(WideToUtf8(msg));
}

std::wstring FormatHrMessage(const wchar_t *prefix, HRESULT hr)
{
    std::wostringstream oss;
    oss << prefix;
    if (FAILED(hr)) {
        oss << L" (hr=0x" << std::hex << hr << L")";
    }
    return oss.str();
}
}

DesktopDuplicator::DesktopDuplicator(ID3D11Device *device, UINT outputIndex)
    : device_(device), outputIndex_(outputIndex)
{
}

bool DesktopDuplicator::Initialize()
{
    DupLog("Initializing desktop duplicator for output index " + std::to_string(outputIndex_));
    if (!device_) {
        lastError_ = L"Invalid D3D11 device";
        DupLog(lastError_);
        return false;
    }

    device_->GetImmediateContext(&context_);

    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"QueryInterface(IDXGIDevice) failed", hr);
        return false;
    }

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"IDXGIDevice::GetAdapter failed", hr);
        return false;
    }

    ComPtr<IDXGIOutput> output;
    hr = adapter->EnumOutputs(outputIndex_, &output);
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"IDXGIAdapter::EnumOutputs failed", hr);
        DupLog(lastError_);
        return false;
    }

    DXGI_OUTPUT_DESC desc = {};
    if (SUCCEEDED(output->GetDesc(&desc))) {
        std::ostringstream os;
        const RECT &rc = desc.DesktopCoordinates;
        os << "Selected output '" << ToUtf8(desc.DeviceName) << "' coords=" << rc.left << "," << rc.top << "-"
           << rc.right << "," << rc.bottom;
        DupLog(os.str());
    }

    ComPtr<IDXGIOutput1> output1;
    hr = output->QueryInterface(IID_PPV_ARGS(&output1));
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"QueryInterface(IDXGIOutput1) failed", hr);
        DupLog(lastError_);
        return false;
    }

    hr = output1->DuplicateOutput(device_.Get(), &duplication_);
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"DuplicateOutput failed", hr);
        DupLog(lastError_);
        return false;
    }

    DupLog("DuplicateOutput succeeded.");

    lastError_.clear();
    return true;
}

bool DesktopDuplicator::CaptureFrameToFile(const std::filesystem::path &filePath)
{
    if (!duplication_) {
        lastError_ = L"Duplication interface not initialized";
        DupLog(lastError_);
        return false;
    }

    auto u8str = filePath.u8string();
    DupLog(std::string("Attempting to capture desktop frame to ") + std::string(u8str.begin(), u8str.end()));
    DXGI_OUTDUPL_FRAME_INFO info = {};
    ComPtr<IDXGIResource> resource;
    HRESULT hr = S_OK;
    constexpr int kFrameRetryCount = 3;
    bool gotFrame = false;
    for (int attempt = 0; attempt < kFrameRetryCount; ++attempt) {
        info = {};
        resource.Reset();

        hr = duplication_->AcquireNextFrame(500, &info, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            lastError_ = L"Timed out waiting for desktop frame";
            DupLog(lastError_);
            return false;
        }
        if (FAILED(hr)) {
            lastError_ = FormatHrMessage(L"AcquireNextFrame failed", hr);
            DupLog(lastError_);
            return false;
        }

        if (info.AccumulatedFrames == 0 || info.LastPresentTime.QuadPart == 0) {
            std::ostringstream os;
            os << "AcquireNextFrame returned no desktop changes (attempt " << (attempt + 1) << "/" << kFrameRetryCount
               << ").";
            DupLog(os.str());
            duplication_->ReleaseFrame();
            resource.Reset();
            continue;
        }

        gotFrame = true;
        break;
    }

    if (!gotFrame) {
        lastError_ = L"No desktop frame available after retries";
        DupLog(lastError_);
        return false;
    }

    ComPtr<ID3D11Texture2D> desktopTex;
    hr = resource->QueryInterface(IID_PPV_ARGS(&desktopTex));
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"QueryInterface(ID3D11Texture2D) failed", hr);
        duplication_->ReleaseFrame();
        return false;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desktopTex->GetDesc(&desc);
    {
        std::ostringstream os;
        os << "Captured desktop texture desc: " << desc.Width << "x" << desc.Height << " format=" << desc.Format;
        DupLog(os.str());
    }
    if (!EnsureStagingTexture(desc)) {
        duplication_->ReleaseFrame();
        return false;
    }

    context_->CopyResource(staging_.Get(), desktopTex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"Map failed", hr);
        duplication_->ReleaseFrame();
        return false;
    }

    const bool saved = SaveMappedFrame(mapped, desc.Width, desc.Height, desc.Format, filePath);

    context_->Unmap(staging_.Get(), 0);
    duplication_->ReleaseFrame();

    if (!saved) {
        if (lastError_.empty()) {
            lastError_ = L"Failed to write desktop frame to disk";
        }
        DupLog(lastError_);
        return false;
    }

    DupLog("Successfully wrote desktop frame to disk.");

    return true;
}

bool DesktopDuplicator::EnsureStagingTexture(const D3D11_TEXTURE2D_DESC &srcDesc)
{
    if (hasStagingDesc_ && staging_ && stagingDesc_.Width == srcDesc.Width && stagingDesc_.Height == srcDesc.Height &&
        stagingDesc_.Format == srcDesc.Format) {
        return true;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = srcDesc;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.MiscFlags = 0;
    stagingDesc.ArraySize = 1;
    stagingDesc.MipLevels = 1;

    staging_.Reset();
    HRESULT hr = device_->CreateTexture2D(&stagingDesc, nullptr, &staging_);
    if (FAILED(hr)) {
        lastError_ = FormatHrMessage(L"Failed to create staging texture", hr);
        DupLog(lastError_);
        return false;
    }

    std::ostringstream os;
    os << "Created staging texture " << stagingDesc.Width << "x" << stagingDesc.Height << " format="
       << stagingDesc.Format;
    DupLog(os.str());

    stagingDesc_ = stagingDesc;
    hasStagingDesc_ = true;
    return true;
}

bool DesktopDuplicator::SaveMappedFrame(const D3D11_MAPPED_SUBRESOURCE &mapped,
                                        UINT width,
                                        UINT height,
                                        DXGI_FORMAT format,
                                        const std::filesystem::path &filePath)
{
    const UINT bytesPerPixel = 4;
    if (format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM &&
        format != DXGI_FORMAT_B8G8R8X8_UNORM) {
        lastError_ = L"Unsupported desktop format for file dump";
        return false;
    }

    std::vector<uint8_t> buffer(static_cast<size_t>(width) * static_cast<size_t>(height) * bytesPerPixel);
    for (UINT row = 0; row < height; ++row) {
        const uint8_t *src = static_cast<const uint8_t *>(mapped.pData) + row * mapped.RowPitch;
        uint8_t *dst = buffer.data() + (static_cast<size_t>(height - 1 - row) * width * bytesPerPixel);
        memcpy(dst, src, static_cast<size_t>(width) * bytesPerPixel);
    }

    BITMAPFILEHEADER fileHeader = {};
    fileHeader.bfType = 0x4D42;
    fileHeader.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fileHeader.bfSize = fileHeader.bfOffBits + static_cast<DWORD>(buffer.size());

    BITMAPINFOHEADER infoHeader = {};
    infoHeader.biSize = sizeof(BITMAPINFOHEADER);
    infoHeader.biWidth = static_cast<LONG>(width);
    infoHeader.biHeight = static_cast<LONG>(height);
    infoHeader.biPlanes = 1;
    infoHeader.biBitCount = bytesPerPixel * 8;
    infoHeader.biCompression = BI_RGB;
    infoHeader.biSizeImage = static_cast<DWORD>(buffer.size());

    std::error_code ec;
    std::filesystem::create_directories(filePath.parent_path(), ec);

    std::ofstream file(filePath, std::ios::binary);
    if (!file) {
        lastError_ = L"Unable to open output file";
        DupLog(lastError_);
        return false;
    }

    file.write(reinterpret_cast<const char *>(&fileHeader), sizeof(fileHeader));
    file.write(reinterpret_cast<const char *>(&infoHeader), sizeof(infoHeader));
    file.write(reinterpret_cast<const char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));

    if (!file.good()) {
        lastError_ = L"Failed while writing desktop frame";
        DupLog(lastError_);
        return false;
    }

    return true;
}
