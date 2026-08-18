#include <sdkddkver.h>
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER _WIN32_WINNT
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION NTDDI_WIN10
#endif
#define NOMINMAX
#include <windows.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>
#include <cwchar>

#include "ObsQsvEncoder.h"
#include "qsv_port/common_directx11.h"
#include "UdpFrameStreamer.h"
#include "ReceiverApp.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "Shcore.lib")

using Microsoft::WRL::ComPtr;

struct EncoderSurface {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
};

// Global D3D/duplication state
ID3D11Device *g_pd3dDevice = nullptr;
ID3D11DeviceContext *g_pImmediateContext = nullptr;
IDXGISwapChain *g_pSwapChain = nullptr;
ID3D11RenderTargetView *g_pRenderTargetView = nullptr;
IDXGIOutputDuplication *g_pDuplication = nullptr;
ComPtr<ID3D11Texture2D> g_backBuffer;
ComPtr<IDXGIAdapter1> g_captureAdapter;
ComPtr<IDXGIAdapter1> g_intelAdapter;
ID3D11Device *g_qsvDevice = nullptr;
ID3D11DeviceContext *g_qsvImmediateContext = nullptr;

UINT g_desktopWidth = 0;
UINT g_desktopHeight = 0;
UINT g_systemDpi = 96; // Default DPI

std::vector<EncoderSurface> g_encoderSurfaces;
size_t g_encoderSurfaceIndex = 0;
std::vector<uint8_t> g_qsvBitstream;
std::ofstream g_bitstreamFile;
std::filesystem::path g_bitstreamPath;
bool g_enableBitstreamDump = false;  // Set to true to enable bitstream dumping
bool g_enableGpuConversion = false;
ComPtr<ID3D11VideoDevice> g_videoDevice;
ComPtr<ID3D11VideoContext> g_videoContext;
ComPtr<ID3D11VideoProcessorEnumerator> g_videoEnumerator;
ComPtr<ID3D11VideoProcessor> g_videoProcessor;
UINT g_videoProcessorWidth = 0;
UINT g_videoProcessorHeight = 0;
std::unique_ptr<UdpFrameStreamer> g_udpStreamer;

ObsQsvEncoder g_obsEncoder;
UINT g_outputWidth = 1920;
UINT g_outputHeight = 1080;
UINT g_targetFps = 30;
bool g_useP010 = false;
UINT64 g_nextPts90k = 0;

void EnsureConsole();
void Log(const std::string &msg);
void LogHr(const char *msg, HRESULT hr);
std::string WideToUtf8(const std::wstring &text);

enum class AppRole { Sender, Receiver };

AppRole DetermineAppRole();

namespace {

bool IsLoggingEnabled()
{
    return true;  // Enable logging to check timings
}

template <typename T> void SafeRelease(T **ptr)
{
    if (ptr && *ptr) {
        (*ptr)->Release();
        *ptr = nullptr;
    }
}

uint16_t DetermineCodecId(const std::string &name)
{
    if (name == "H264" || name == "AVC")
        return 1;
    if (name == "HEVC" || name == "H265")
        return 2;
    if (name == "AV1")
        return 3;
    return 0;
}

std::optional<UdpFrameStreamer::Config> ReadUdpConfigFromEnv()
{
    wchar_t *target = _wgetenv(L"GAMETEST_UDP_TARGET");
    if (!target)
        return std::nullopt;

    std::wstring raw(target);
    if (raw.empty())
        return std::nullopt;

    const size_t colon = raw.find(L':');
    if (colon == std::wstring::npos)
        return std::nullopt;

    std::wstring host = raw.substr(0, colon);
    std::wstring portStr = raw.substr(colon + 1);
    if (host.empty() || portStr.empty())
        return std::nullopt;

    const int portVal = _wtoi(portStr.c_str());
    if (portVal <= 0 || portVal > 65535)
        return std::nullopt;

    UdpFrameStreamer::Config cfg;
    cfg.address = WideToUtf8(host);
    cfg.port = static_cast<uint16_t>(portVal);

    wchar_t *chunkEnv = _wgetenv(L"GAMETEST_UDP_CHUNK");
    if (chunkEnv) {
        const int chunkVal = _wtoi(chunkEnv);
        if (chunkVal >= 512 && chunkVal <= 1400)
            cfg.chunkPayloadBytes = static_cast<size_t>(chunkVal);
    }

    return cfg;
}

void InitializeUdpStreamerIfConfigured()
{
    auto cfg = ReadUdpConfigFromEnv();
    if (!cfg) {
        g_udpStreamer.reset();
        return;
    }

    cfg->codecId = DetermineCodecId(g_obsEncoder.ActiveCodecName());
    if (cfg->codecId == 0) {
        Log("UDP streaming disabled: unknown codec id.");
        return;
    }

    auto streamer = UdpFrameStreamer::Create(*cfg);
    if (!streamer) {
        Log("UDP streaming initialization failed; disabling network output.");
        return;
    }

    std::stringstream ss;
    ss << "UDP streaming enabled to " << cfg->address << ':' << cfg->port << " codecId=" << cfg->codecId
       << " chunk=" << cfg->chunkPayloadBytes;
    Log(ss.str());
    g_udpStreamer = std::move(streamer);
}
}

std::filesystem::path GetExecutableDirectory()
{
    wchar_t buffer[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (len == 0 || len == std::size(buffer))
        return std::filesystem::current_path();
    std::filesystem::path exePath(buffer);
    if (exePath.has_parent_path())
        return exePath.parent_path();
    return std::filesystem::current_path();
}

std::string WideToUtf8(const std::wstring &text)
{
    if (text.empty())
        return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1)
        return {};
    std::string utf8(static_cast<size_t>(needed) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

AppRole DetermineAppRole()
{
    wchar_t *roleEnv = _wgetenv(L"GAMETEST_ROLE");
    if (!roleEnv)
        return AppRole::Sender;

    if (_wcsicmp(roleEnv, L"receiver") == 0 || _wcsicmp(roleEnv, L"rx") == 0)
        return AppRole::Receiver;
    if (_wcsicmp(roleEnv, L"sender") == 0 || _wcsicmp(roleEnv, L"tx") == 0)
        return AppRole::Sender;

    std::wstring raw(roleEnv);
    std::ostringstream ss;
    ss << "Unknown GAMETEST_ROLE=" << WideToUtf8(raw) << "; defaulting to sender.";
    Log(ss.str());
    return AppRole::Sender;
}

using Clock = std::chrono::steady_clock;

double DurationMs(Clock::time_point start, Clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

struct FrameStageTimings {
    double captureMs = 0.0;
    double convertMs = 0.0;
    double encodeMs = 0.0;
    double decodeMs = 0.0; // No decode stage in current pipeline.
    double renderMs = 0.0;
    double totalMs = 0.0;
};

class ScopedDurationRecorder {
public:
    explicit ScopedDurationRecorder(double *target)
        : target_(target)
    {
        if (target_)
            start_ = Clock::now();
    }

    ~ScopedDurationRecorder()
    {
        if (target_)
            *target_ = DurationMs(start_, Clock::now());
    }

private:
    double *target_ = nullptr;
    Clock::time_point start_{};
};

bool EnsureVideoProcessor(UINT inputWidth, UINT inputHeight, UINT outputWidth, UINT outputHeight)
{
    Log("EnsureVideoProcessor called with input " + std::to_string(inputWidth) + "x" + std::to_string(inputHeight) + " output " + std::to_string(outputWidth) + "x" + std::to_string(outputHeight));
    if (!g_pd3dDevice)
        return false;

    const bool sizeChanged = (g_videoProcessorWidth != outputWidth || g_videoProcessorHeight != outputHeight);
    if (!sizeChanged && g_videoProcessor && g_videoEnumerator)
        return true;

    g_videoProcessor.Reset();
    g_videoEnumerator.Reset();

    if (!g_videoDevice) {
        HRESULT hr = g_pd3dDevice->QueryInterface(IID_PPV_ARGS(&g_videoDevice));
        if (FAILED(hr)) {
            LogHr("QueryInterface(ID3D11VideoDevice)", hr);
            g_enableGpuConversion = false;
            return false;
        }
    }

    if (!g_videoContext && g_pImmediateContext) {
        if (FAILED(g_pImmediateContext->QueryInterface(IID_PPV_ARGS(&g_videoContext)))) {
            Log("Failed to acquire ID3D11VideoContext; disabling GPU conversion.");
            g_enableGpuConversion = false;
            return false;
        }
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputWidth = inputWidth;
    contentDesc.InputHeight = inputHeight;
    contentDesc.OutputWidth = outputWidth;
    contentDesc.OutputHeight = outputHeight;
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = g_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &g_videoEnumerator);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessorEnumerator", hr);
        g_enableGpuConversion = false;
        return false;
    }

    static bool loggedBgraFormatCaps = false;
    static bool loggedNv12FormatCaps = false;

    auto logFormatCaps = [](const char *label, UINT flags) {
        std::stringstream ss;
        ss << "Video processor format support for " << label << " flags=0x" << std::hex << flags;
        Log(ss.str());
    };

    UINT bgraFlags = 0;
    hr = g_videoEnumerator->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &bgraFlags);
    if (FAILED(hr)) {
        LogHr("CheckVideoProcessorFormat(BGRA)", hr);
        g_enableGpuConversion = false;
        return false;
    }
    if (!loggedBgraFormatCaps) {
        logFormatCaps("BGRA input", bgraFlags);
        loggedBgraFormatCaps = true;
    }
    if ((bgraFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0) {
        Log("Video processor missing required input support for BGRA; disabling GPU conversion.");
        g_enableGpuConversion = false;
        return false;
    }

    UINT nv12Flags = 0;
    hr = g_videoEnumerator->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &nv12Flags);
    if (FAILED(hr)) {
        LogHr("CheckVideoProcessorFormat(NV12)", hr);
        g_enableGpuConversion = false;
        return false;
    }
    if (!loggedNv12FormatCaps) {
        logFormatCaps("NV12 output", nv12Flags);
        loggedNv12FormatCaps = true;
    }
    if ((nv12Flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0) {
        Log("Video processor missing required output support for NV12; disabling GPU conversion.");
        g_enableGpuConversion = false;
        return false;
    }

    hr = g_videoDevice->CreateVideoProcessor(g_videoEnumerator.Get(), 0, &g_videoProcessor);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessor", hr);
        g_enableGpuConversion = false;
        return false;
    }

    g_videoProcessorWidth = outputWidth;
    g_videoProcessorHeight = outputHeight;
    return true;
}

bool ConvertWithVideoProcessor(ID3D11Texture2D *src, EncoderSurface &surface)
{
    if (!src || !surface.texture || !surface.outputView || !g_videoProcessor || !g_videoEnumerator || !g_videoContext ||
        !g_videoDevice)
        return false;

    static bool loggedFirstSuccess = false;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputDesc.Texture2D.MipSlice = 0;
    inputDesc.Texture2D.ArraySlice = 0;

    ComPtr<ID3D11VideoProcessorInputView> inputView;
    HRESULT hr = g_videoDevice->CreateVideoProcessorInputView(src, g_videoEnumerator.Get(), &inputDesc, &inputView);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessorInputView", hr);
        return false;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();

    hr = g_videoContext->VideoProcessorBlt(g_videoProcessor.Get(), surface.outputView.Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        LogHr("VideoProcessorBlt", hr);
        return false;
    }
    if (!loggedFirstSuccess) {
        Log("Video processor blit path is active.");
        loggedFirstSuccess = true;
    }
    return true;
}

void EnsureConsole()
{
    static bool initialized = false;
    if (initialized)
        return;
    if (!IsLoggingEnabled())
        return;

    if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
        AllocConsole();
    }

    FILE *fp = nullptr;
    freopen_s(&fp, "CONOUT$", "w", stdout);
    freopen_s(&fp, "CONOUT$", "w", stderr);
    initialized = true;
}

void Log(const std::string &msg)
{
    if (!IsLoggingEnabled())
        return;
    static const std::filesystem::path logPath = GetExecutableDirectory() / L"GameTest.runtime.log";
    static const std::filesystem::path fallbackPath = L"C:/Users/Public/GameTest.runtime.log";
    static std::ofstream logFile(logPath, std::ios::app);
    static std::ofstream fallbackFile(fallbackPath, std::ios::app);
    if (logFile)
        logFile << msg << std::endl;
    if (fallbackFile)
        fallbackFile << msg << std::endl;
    // Removed OutputDebugStringA and cout.flush() to avoid blocking
}

void LogHr(const char *msg, HRESULT hr)
{
    std::stringstream ss;
    ss << msg << " (hr=0x" << std::hex << hr << ")";
    Log(ss.str());
}

constexpr UINT kIntelVendorId = 0x8086;

bool AdapterIsIntel(IDXGIAdapter1 *adapter)
{
    if (!adapter)
        return false;
    DXGI_ADAPTER_DESC1 desc = {};
    if (FAILED(adapter->GetDesc1(&desc)))
        return false;
    return desc.VendorId == kIntelVendorId;
}

std::string DescribeAdapter(IDXGIAdapter1 *adapter)
{
    if (!adapter)
        return "(null adapter)";
    DXGI_ADAPTER_DESC1 desc = {};
    if (FAILED(adapter->GetDesc1(&desc)))
        return "(adapter desc unavailable)";
    std::wstringstream wss;
    wss << desc.Description;
    std::stringstream ss;
    ss << WideToUtf8(wss.str()) << " vendor=0x" << std::hex << desc.VendorId << " device=0x" << desc.DeviceId;
    return ss.str();
}

ComPtr<IDXGIAdapter1> FindIntelAdapter()
{
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return nullptr;

    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(idx, &candidate) == DXGI_ERROR_NOT_FOUND)
            break;
        DXGI_ADAPTER_DESC1 desc = {};
        if (FAILED(candidate->GetDesc1(&desc)))
            continue;
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
            continue;
        if (desc.VendorId == kIntelVendorId)
            return candidate;
    }
    return nullptr;
}

bool VerifyIntelGpuCapabilities(ID3D11Device *device)
{
    if (!device)
        return false;

    ComPtr<ID3D11Device1> device1;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device1));
    if (FAILED(hr)) {
        LogHr("QueryInterface(ID3D11Device1)", hr);
        return false;
    }

    D3D11_FEATURE_DATA_D3D11_OPTIONS options = {};
    hr = device1->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options));
    if (FAILED(hr)) {
        LogHr("CheckFeatureSupport(D3D11_OPTIONS)", hr);
        return false;
    }
    if (!options.ExtendedResourceSharing) {
        Log("Intel GPU missing ExtendedResourceSharing support; cannot enable GPU conversion path.");
        return false;
    }

    static bool loggedNv12Support = false;
    UINT nv12Support = 0;
    hr = device->CheckFormatSupport(DXGI_FORMAT_NV12, &nv12Support);
    if (FAILED(hr)) {
        LogHr("CheckFormatSupport(NV12)", hr);
        return false;
    }

    const UINT required = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET;
    if ((nv12Support & required) != required) {
        Log("NV12 texture support missing required TEXTURE2D/RENDER_TARGET bits; aborting GPU path.");
        return false;
    }

    if (!loggedNv12Support) {
        std::stringstream ss;
        ss << "NV12 format support bits=0x" << std::hex << nv12Support;
        Log(ss.str());
        loggedNv12Support = true;
    }

    return true;
}

void EnableMultithreadProtection(ID3D11DeviceContext *context, const char *label)
{
    if (!context)
        return;
    Log(std::string("Configuring multithread protection for ") + label + " context...");
    ComPtr<ID3D10Multithread> multithread;
    HRESULT hr = context->QueryInterface(IID_PPV_ARGS(&multithread));
    if (FAILED(hr)) {
        std::stringstream ss;
        ss << "Failed to enable multithread protection for " << label << " context (hr=0x" << std::hex << hr
           << ")";
        Log(ss.str());
        return;
    }
    multithread->SetMultithreadProtected(TRUE);
    std::stringstream ss;
    ss << "Enabled multithread protection for " << label << " context.";
    Log(ss.str());
}

HRESULT EnsureQsvDevice()
{
    if (g_qsvDevice && g_qsvImmediateContext)
        return S_OK;

    if (!g_pd3dDevice || !g_pImmediateContext)
        return E_POINTER;

    if (!g_captureAdapter || !AdapterIsIntel(g_captureAdapter.Get())) {
        Log("Intel capture adapter is required for this validation build.");
        return E_FAIL;
    }

    if (!VerifyIntelGpuCapabilities(g_pd3dDevice))
        return E_FAIL;

    g_pd3dDevice->AddRef();
    g_qsvDevice = g_pd3dDevice;
    g_pImmediateContext->AddRef();
    g_qsvImmediateContext = g_pImmediateContext;
    EnableMultithreadProtection(g_qsvImmediateContext, "intel-shared");
    Log("QSV reusing Intel capture device: " + DescribeAdapter(g_captureAdapter.Get()));
    g_enableGpuConversion = true;
    return S_OK;
}

std::string PathToUtf8(const std::filesystem::path &path)
{
    return WideToUtf8(path.wstring());
}

std::string DescribeTexture(const D3D11_TEXTURE2D_DESC &desc)
{
    std::stringstream ss;
    ss << desc.Width << "x" << desc.Height << " fmt=" << static_cast<int>(desc.Format)
       << " usage=" << desc.Usage;
    return ss.str();
}

std::string ChooseBitstreamExtension(const std::string &codecName)
{
    if (codecName == "AV1")
        return ".av1";
    if (codecName == "HEVC")
        return ".h265";
    if (codecName == "H264")
        return ".h264";
    return ".bin";
}

bool BeginBitstreamDump()
{
    if (g_bitstreamFile.is_open())
        g_bitstreamFile.close();

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    std::string codec = g_obsEncoder.ActiveCodecName();
    if (codec.empty())
        codec = "qsv";

    std::ostringstream name;
    name << "capture_" << codec << '_' << st.wYear << std::setfill('0') << std::setw(2) << st.wMonth
         << std::setw(2) << st.wDay << '_' << std::setw(2) << st.wHour << std::setw(2) << st.wMinute
         << std::setw(2) << st.wSecond << ChooseBitstreamExtension(codec);

    g_bitstreamPath = GetExecutableDirectory() / name.str();
    g_bitstreamFile.open(g_bitstreamPath, std::ios::binary);
    if (!g_bitstreamFile.is_open()) {
        Log("Failed to open bitstream output at " + PathToUtf8(g_bitstreamPath));
        return false;
    }

    Log("Writing raw bitstream to " + PathToUtf8(g_bitstreamPath));
    return true;
}

std::wstring GenerateTimestampedFilename(const std::wstring &baseName, const std::wstring &extension, 
                                         uint32_t width, uint32_t height, uint32_t dpi)
{
    SYSTEMTIME st = {};
    GetLocalTime(&st);

    std::wostringstream name;
    name << baseName << L'_' << st.wYear << std::setfill(L'0') << std::setw(2) << st.wMonth
         << std::setw(2) << st.wDay << L'_' << std::setw(2) << st.wHour << std::setw(2) << st.wMinute
         << std::setw(2) << st.wSecond;
    if (width > 0 && height > 0) {
        name << L'_' << width << L'x' << height;
    }
    if (dpi > 0) {
        name << L'_DPI' << dpi;
    }
    name << L'.' << extension;

    return name.str();
}

HRESULT InitDevice()
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        LogHr("CreateDXGIFactory1", hr);
        return hr;
    }

    ComPtr<IDXGIAdapter1> intelAdapter;
    ComPtr<IDXGIAdapter1> fallbackAdapter;

    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIAdapter1> candidate;
        if (FAILED(factory->EnumAdapters1(idx, &candidate)))
            break;
        DXGI_ADAPTER_DESC1 desc = {};
        candidate->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;
        Log("Found adapter: " + DescribeAdapter(candidate.Get()));
        if (desc.VendorId == kIntelVendorId && !intelAdapter) {
            intelAdapter = candidate;
            continue;
        }
        if (!fallbackAdapter)
            fallbackAdapter = candidate;
    }

    ComPtr<IDXGIAdapter1> adapter = intelAdapter ? intelAdapter : fallbackAdapter;
    if (!adapter) {
        Log("No hardware adapter available.");
        return E_FAIL;
    }

    g_captureAdapter = adapter;
    if (intelAdapter)
        g_intelAdapter = intelAdapter;

    Log("Capture adapter: " + DescribeAdapter(adapter.Get()));
    if (intelAdapter)
        Log("Intel adapter candidate: " + DescribeAdapter(intelAdapter.Get()));

    D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, requested,
                           _countof(requested), D3D11_SDK_VERSION, &g_pd3dDevice,
                           &actual, &g_pImmediateContext);
    if (FAILED(hr)) {
        LogHr("D3D11CreateDevice", hr);
        return hr;
    }

    EnableMultithreadProtection(g_pImmediateContext, "capture");

    return S_OK;
}

HRESULT ResizeSwapChainToOutput(UINT width, UINT height)
{
    if (!g_pSwapChain || !g_pd3dDevice || !g_pImmediateContext)
        return E_POINTER;
    if (!width || !height)
        return E_INVALIDARG;

    ID3D11RenderTargetView *nullViews[] = {nullptr};
    g_pImmediateContext->OMSetRenderTargets(1, nullViews, nullptr);

    SafeRelease(&g_pRenderTargetView);
    g_backBuffer.Reset();

    HRESULT hr = g_pSwapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
        LogHr("SwapChain::ResizeBuffers", hr);
        return hr;
    }

    hr = g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&g_backBuffer));
    if (FAILED(hr)) {
        LogHr("SwapChain::GetBuffer", hr);
        return hr;
    }

    hr = g_pd3dDevice->CreateRenderTargetView(g_backBuffer.Get(), nullptr, &g_pRenderTargetView);
    if (FAILED(hr)) {
        LogHr("CreateRenderTargetView", hr);
        return hr;
    }

    D3D11_VIEWPORT vp = {};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g_pImmediateContext->RSSetViewports(1, &vp);
    g_pImmediateContext->OMSetRenderTargets(1, &g_pRenderTargetView, nullptr);
    std::stringstream ss;
    ss << "Swap chain resized to " << width << "x" << height;
    Log(ss.str());
    return S_OK;
}

void BlitDesktopToBackBuffer(ID3D11Texture2D *source)
{
    if (!source)
        return;
    if (!g_backBuffer) {
        Log("Back buffer is null; skipping preview blit.");
        return;
    }

    D3D11_TEXTURE2D_DESC srcDesc = {};
    D3D11_TEXTURE2D_DESC dstDesc = {};
    source->GetDesc(&srcDesc);
    g_backBuffer->GetDesc(&dstDesc);

    if (srcDesc.Width != dstDesc.Width || srcDesc.Height != dstDesc.Height || srcDesc.Format != dstDesc.Format) {
        std::stringstream ss;
        ss << "Preview size mismatch src=" << DescribeTexture(srcDesc)
           << " dst=" << DescribeTexture(dstDesc) << ", resizing swap chain";
        Log(ss.str());
        if (FAILED(ResizeSwapChainToOutput(srcDesc.Width, srcDesc.Height)))
            return;
        g_backBuffer->GetDesc(&dstDesc);
    }

    UINT copyWidth = std::min(srcDesc.Width, dstDesc.Width);
    UINT copyHeight = std::min(srcDesc.Height, dstDesc.Height);
    if (!copyWidth || !copyHeight)
        return;

    D3D11_BOX box = {};
    box.right = copyWidth;
    box.bottom = copyHeight;
    box.back = 1;
    g_pImmediateContext->CopySubresourceRegion(g_backBuffer.Get(), 0, 0, 0, 0, source, 0, &box);
}

HRESULT InitDuplication()
{
    if (!g_pd3dDevice)
        return E_POINTER;

    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = g_pd3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(hr)) {
        LogHr("QueryInterface(IDXGIDevice)", hr);
        return hr;
    }

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) {
        LogHr("IDXGIDevice::GetAdapter", hr);
        return hr;
    }

    ComPtr<IDXGIOutput> output;
    hr = adapter->EnumOutputs(0, &output);
    if (FAILED(hr)) {
        LogHr("IDXGIAdapter::EnumOutputs", hr);
        return hr;
    }

    ComPtr<IDXGIOutput1> output1;
    hr = output->QueryInterface(IID_PPV_ARGS(&output1));
    if (FAILED(hr)) {
        LogHr("QueryInterface(IDXGIOutput1)", hr);
        return hr;
    }

    hr = output1->DuplicateOutput(g_pd3dDevice, &g_pDuplication);
    if (FAILED(hr)) {
        LogHr("DuplicateOutput", hr);
        return hr;
    }

    DXGI_OUTPUT_DESC desc = {};
    output->GetDesc(&desc);
    g_desktopWidth = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
    g_desktopHeight = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
    g_outputWidth = 1920;
    g_outputHeight = 1080;
    std::wstring wname(desc.DeviceName);
    Log("Duplication initialized for " + WideToUtf8(wname) + " desktop size=" + std::to_string(g_desktopWidth) + "x" +
        std::to_string(g_desktopHeight) + ", encoding at " + std::to_string(g_outputWidth) + "x" + std::to_string(g_outputHeight));

    return S_OK;
}

HRESULT InitQsvPipeline()
{
    if (!g_pd3dDevice)
        return E_POINTER;

    HRESULT hr = EnsureQsvDevice();
    if (FAILED(hr)) {
        Log("Failed to prepare Intel D3D11 device for QSV.");
        return hr;
    }

    QsvPortSetExternalD3D11Device(g_qsvDevice, g_qsvImmediateContext);
    g_enableGpuConversion = true;

    Log("Initializing encoder at " + std::to_string(g_outputWidth) + "x" + std::to_string(g_outputHeight));
    if (!g_obsEncoder.Initialize(g_outputWidth, g_outputHeight, g_targetFps, g_useP010, 8000, false)) {
        Log("ObsQsvEncoder initialization failed.");
        return E_FAIL;
    }

    g_qsvBitstream.clear();
    g_nextPts90k = 0;
    if (g_enableBitstreamDump && !BeginBitstreamDump())
        Log("Continuing without bitstream dump.");
    InitializeUdpStreamerIfConfigured();
    return S_OK;
}

bool EnsureFrameResources(UINT captureWidth, UINT captureHeight, UINT outputWidth, UINT outputHeight)
{
    if (!g_pd3dDevice)
        return false;

    if (!g_enableGpuConversion || !EnsureVideoProcessor(captureWidth, captureHeight, outputWidth, outputHeight)) {
        printf("Sender VideoProcessor input %d x %d output %d x %d\n", captureWidth, captureHeight, outputWidth, outputHeight);
        Log("Video processor unavailable; cannot prepare GPU conversion resources.");
        return false;
    }

    if (!g_encoderSurfaces.empty()) {
        D3D11_TEXTURE2D_DESC existing = {};
        g_encoderSurfaces[0].texture->GetDesc(&existing);
        if (existing.Width == outputWidth && existing.Height == outputHeight)
            return true;
        g_encoderSurfaces.clear();
        g_encoderSurfaceIndex = 0;
    }

    ID3D11Device *encoderDevice = g_qsvDevice ? g_qsvDevice : g_pd3dDevice;
    if (!encoderDevice) {
        Log("Encoder device is unavailable; cannot allocate NV12 surfaces.");
        return false;
    }

    if (!g_videoDevice || !g_videoEnumerator) {
        Log("Video processor interfaces missing after initialization.");
        return false;
    }

    UINT nv12FormatSupport = 0;
    HRESULT formatHr = encoderDevice->CheckFormatSupport(DXGI_FORMAT_NV12, &nv12FormatSupport);
    if (FAILED(formatHr)) {
        LogHr("CheckFormatSupport(NV12)", formatHr);
        return false;
    }
    {
        std::stringstream ss;
        ss << "NV12 CheckFormatSupport bits=0x" << std::hex << nv12FormatSupport;
        Log(ss.str());
    }

    struct BindCandidate {
        UINT flags;
        const char *label;
    };

    const BindCandidate candidates[] = {
        {D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DECODER, "RT|SRV|DECODER"},
        {D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "RT|SRV"},
        {D3D11_BIND_RENDER_TARGET, "RT"},
    };

    auto canUseCandidate = [&](UINT flags) {
        if ((flags & D3D11_BIND_SHADER_RESOURCE) != 0 && (nv12FormatSupport & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) == 0)
            return false;
        if ((flags & D3D11_BIND_DECODER) != 0 && (nv12FormatSupport & D3D11_FORMAT_SUPPORT_DECODER_OUTPUT) == 0)
            return false;
        return true;
    };

    static bool loggedOutputViewReady = false;

    for (const auto &candidate : candidates) {
        if (!canUseCandidate(candidate.flags)) {
            std::stringstream skip;
            skip << "Skipping NV12 bindFlags=0x" << std::hex << candidate.flags << " (" << candidate.label
                 << ") due to unsupported capabilities.";
            Log(skip.str());
            continue;
        }

        std::stringstream attempt;
        attempt << "Allocating NV12 surfaces with bindFlags=0x" << std::hex << candidate.flags << " (" << candidate.label
                << ")";
        Log(attempt.str());

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = outputWidth;
        desc.Height = outputHeight;
        desc.Format = DXGI_FORMAT_NV12;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = candidate.flags;
        desc.Usage = D3D11_USAGE_DEFAULT;

        constexpr size_t kSurfaceCount = 4;
        g_encoderSurfaces.resize(kSurfaceCount);
        bool allocationFailed = false;

        for (size_t i = 0; i < kSurfaceCount && !allocationFailed; ++i) {
            EncoderSurface &surface = g_encoderSurfaces[i];
            surface.outputView.Reset();
            HRESULT hr = encoderDevice->CreateTexture2D(&desc, nullptr, &surface.texture);
            if (FAILED(hr)) {
                LogHr("CreateTexture2D(NV12)", hr);
                allocationFailed = true;
                break;
            }

            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outDesc = {};
            outDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            outDesc.Texture2D.MipSlice = 0;
            hr = g_videoDevice->CreateVideoProcessorOutputView(surface.texture.Get(), g_videoEnumerator.Get(),
                                                               &outDesc, &surface.outputView);
            if (FAILED(hr)) {
                LogHr("CreateVideoProcessorOutputView", hr);
                allocationFailed = true;
                break;
            }
        }

        if (!allocationFailed) {
            if (!loggedOutputViewReady) {
                Log("Video processor output view ready for NV12 render targets.");
                loggedOutputViewReady = true;
            }
            Log("NV12 surface allocation succeeded.");
            g_encoderSurfaceIndex = 0;
            return true;
        }

        Log("NV12 allocation failed for current bind flags; trying next candidate if available.");
        g_encoderSurfaces.clear();
    }

    Log("Failed to allocate NV12 surfaces with all bind flag combinations.");
    return false;
}

bool PrepareEncoderInput(ID3D11Texture2D *src, ID3D11Texture2D **textureOut, double *conversionMs = nullptr)
{
    ScopedDurationRecorder conversionTimer(conversionMs);
    if (!textureOut)
        return false;
    *textureOut = nullptr;

    if (!src)
        return false;

    D3D11_TEXTURE2D_DESC desc = {};
    src->GetDesc(&desc);

    if (!EnsureFrameResources(desc.Width, desc.Height, g_outputWidth, g_outputHeight))
        return false;

    if (!g_enableGpuConversion || g_encoderSurfaces.empty()) {
        Log("GPU conversion resources unavailable; skipping frame.");
        return false;
    }

    EncoderSurface &surface = g_encoderSurfaces[g_encoderSurfaceIndex];
    if (!surface.texture || !surface.outputView) {
        Log("Encoder surface missing NV12 texture or output view.");
        return false;
    }

    if (!ConvertWithVideoProcessor(src, surface)) {
        Log("Video processor conversion failed; dropping frame for investigation.");
        return false;
    }

    g_encoderSurfaceIndex = (g_encoderSurfaceIndex + 1) % g_encoderSurfaces.size();
    *textureOut = surface.texture.Get();
    return true;
}

void PresentFrame()
{
    if (!g_pSwapChain)
        return;
    HRESULT hr = g_pSwapChain->Present(1, 0);
    if (FAILED(hr))
        LogHr("SwapChain::Present", hr);
}

void ProcessFrame()
{
    if (!g_pDuplication)
        return;

    static bool loggedDecodeStageInfo = false;
    if (!loggedDecodeStageInfo) {
        Log("Decode stage not implemented in current sample; decode timing entries will remain 0 ms.");
        loggedDecodeStageInfo = true;
    }

    FrameStageTimings timings;
    const auto frameStart = Clock::now();
    const auto captureStart = frameStart;
    const uint64_t captureTime = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();

    DXGI_OUTDUPL_FRAME_INFO info = {};
    ComPtr<IDXGIResource> desktopResource;
    HRESULT hr = g_pDuplication->AcquireNextFrame(16, &info, &desktopResource); 
    timings.captureMs = DurationMs(captureStart, Clock::now());
    static bool loggedTimeout = false;
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (!loggedTimeout) {
            Log("AcquireNextFrame timeout; waiting for desktop changes...");
            loggedTimeout = true;
        }
        return;
    }
    loggedTimeout = false;
    if (FAILED(hr)) {
        LogHr("AcquireNextFrame", hr);
        return;
    }

    ComPtr<ID3D11Texture2D> acquired;
    hr = desktopResource->QueryInterface(IID_PPV_ARGS(&acquired));
    if (FAILED(hr)) {
        LogHr("QueryInterface(ID3D11Texture2D)", hr);
        g_pDuplication->ReleaseFrame();
        return;
    }

    static bool loggedFirstFrame = false;
    if (!loggedFirstFrame) {
        D3D11_TEXTURE2D_DESC srcDesc = {};
        acquired->GetDesc(&srcDesc);
        std::stringstream ss;
        ss << "Acquired desktop frame " << DescribeTexture(srcDesc)
           << " accumulated=" << info.AccumulatedFrames;
        Log(ss.str());
        loggedFirstFrame = true;
    }

    ID3D11Texture2D *encoderTex = nullptr;
    const bool encoderReady = PrepareEncoderInput(acquired.Get(), &encoderTex, &timings.convertMs);

    bool encodedFrame = false;
    size_t encodedBytes = 0;
    uint64_t encodedFrameIndex = 0;
    if (encoderReady && g_obsEncoder.IsInitialized()) {
        const UINT fpsDiv = std::max(g_targetFps, 1u);
        const UINT64 ptsStep = std::max<UINT64>(1ull, 90000ull / fpsDiv);

        bool encoded = false;
        bool frameIsKey = false;
        const auto encodeStart = Clock::now();
        if (encoderTex) {
            encoded = g_obsEncoder.EncodeTexture(encoderTex, g_nextPts90k, g_qsvBitstream, &frameIsKey);
        } else {
            Log("Encoder texture unavailable despite GPU path being enabled.");
        }
        timings.encodeMs = DurationMs(encodeStart, Clock::now());

        if (encoded && !g_qsvBitstream.empty()) {
            encodedFrame = true;
            encodedBytes = g_qsvBitstream.size();
            encodedFrameIndex = g_nextPts90k / ptsStep;
            Log("Sender encoded frame " + std::to_string(encodedFrameIndex) + " at " + std::to_string(g_outputWidth) + "x" + std::to_string(g_outputHeight) + ", size " + std::to_string(encodedBytes) + " bytes");
            if (g_bitstreamFile.is_open()) {
                g_bitstreamFile.write(reinterpret_cast<const char *>(g_qsvBitstream.data()),
                                      static_cast<std::streamsize>(g_qsvBitstream.size()));
                g_bitstreamFile.flush();
            }
            if (g_udpStreamer) {
                const uint64_t encodeTime = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                g_udpStreamer->SendFrame(static_cast<uint32_t>(encodedFrameIndex), g_qsvBitstream.data(),
                                         g_qsvBitstream.size(), captureTime, encodeTime, frameIsKey);
            }
            g_qsvBitstream.clear();
        }
        g_nextPts90k += ptsStep;
    }

    const auto renderStart = Clock::now();
    g_pDuplication->ReleaseFrame();
    timings.renderMs = DurationMs(renderStart, Clock::now());

    timings.totalMs = DurationMs(frameStart, Clock::now());

    if (timings.captureMs > 20.0 || timings.convertMs > 10.0 || timings.encodeMs > 10.0 || timings.totalMs > 40.0) {
        std::stringstream slowLog;
        slowLog << "SLOW FRAME: capture=" << timings.captureMs << "ms convert=" << timings.convertMs 
                << "ms encode=" << timings.encodeMs << "ms total=" << timings.totalMs << "ms";
        Log(slowLog.str());
    }

    std::stringstream timingLog;
    timingLog << std::fixed << std::setprecision(3) << "Frame pipeline capture=" << timings.captureMs << "ms convert="
              << timings.convertMs << "ms encode=" << timings.encodeMs << "ms total=" << timings.totalMs << "ms";
    if (encodedFrame) {
        timingLog << " frame=" << encodedFrameIndex << " bytes=" << encodedBytes;
    } else {
        timingLog << " frame=n/a bytes=0";
    }
    timingLog << " | DPI=" << g_systemDpi << " | Resolution=" << g_outputWidth << "x" << g_outputHeight << " | Bitrate=8000kbps | Latency=" << timings.totalMs << "ms";
    timingLog << " (decode stage pending external consumer)";
    Log(timingLog.str());
}

void Cleanup()
{
    Log("Cleaning up...");
    g_obsEncoder.Shutdown();
    g_udpStreamer.reset();

    if (g_bitstreamFile.is_open()) {
        g_bitstreamFile.close();
        if (!g_bitstreamPath.empty())
            Log("Bitstream written to " + PathToUtf8(g_bitstreamPath));
    }

    g_backBuffer.Reset();
    g_captureAdapter.Reset();
    g_intelAdapter.Reset();
    g_encoderSurfaces.clear();
    g_videoProcessor.Reset();
    g_videoEnumerator.Reset();
    g_videoContext.Reset();
    g_videoDevice.Reset();
    g_videoProcessorWidth = 0;
    g_videoProcessorHeight = 0;
    g_enableGpuConversion = false;

    SafeRelease(&g_qsvImmediateContext);
    SafeRelease(&g_qsvDevice);

    SafeRelease(&g_pDuplication);
    SafeRelease(&g_pRenderTargetView);
    if (g_pImmediateContext)
        g_pImmediateContext->ClearState();
    SafeRelease(&g_pImmediateContext);
    SafeRelease(&g_pSwapChain);
    SafeRelease(&g_pd3dDevice);
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProc(hWnd, msg, wParam, lParam);
    }
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow)
{
    const AppRole role = DetermineAppRole();
    if (role == AppRole::Receiver) {
        Log("Program started (receiver role)");
        return RunReceiverApp(hInstance, nCmdShow);
    }

    Log("Program started (sender role)");
    g_systemDpi = GetDpiForSystem();
    Log("System DPI: " + std::to_string(g_systemDpi));
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    auto cleanupAndExit = [&](int code) {
        Cleanup();
        CoUninitialize();
        return code;
    };

    Log("Initializing device...");
    HRESULT hr = InitDevice();
    if (FAILED(hr)) {
        LogHr("InitDevice failed", hr);
        return cleanupAndExit(-2);
    }

    Log("Initializing duplication...");
    hr = InitDuplication();
    if (FAILED(hr)) {
        LogHr("InitDuplication failed", hr);
        return cleanupAndExit(-3);
    }

    Log("Initializing QSV pipeline...");
    hr = InitQsvPipeline();
    if (FAILED(hr)) {
        LogHr("InitQsvPipeline failed", hr);
    }

    Log("Initialization complete, starting capture loop");

    // Run indefinitely until interrupted
    while (true) {
        ProcessFrame();
        Sleep(1); // Minimal delay to prevent excessive CPU usage
    }

    return cleanupAndExit(0);
}
