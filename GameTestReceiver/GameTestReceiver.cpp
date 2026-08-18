#include <sdkddkver.h>
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER _WIN32_WINNT
#endif
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS

#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <shellapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <fstream>

#include "spdlog/spdlog.h"
#include "spdlog/sinks/basic_file_sink.h"
#include "spdlog/async.h"

#include <algorithm>
#include <exception>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstdint>
#include <cwchar>
#include <deque>
#include <functional>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "QsvFrameDecoder.h"
#include "UdpFrameServer.h"

#include "../TransportProtocol.h"

std::ofstream logFile;

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")

std::string WideToUtf8(const std::wstring &text);

namespace {
bool g_enableLogging = true;  // Set to true to enable logging

bool IsLoggingEnabled()
{
    return g_enableLogging;  // Always enable logging
}

} // namespace

void Log(const std::string &message)
{
    static auto logger = spdlog::basic_logger_mt<spdlog::async_factory>("receiver", "receiver_log.txt", true);
    logger->info(message);
}

using Microsoft::WRL::ComPtr;

constexpr UINT kIntelVendorId = 0x8086;

mfxU32 CodecFromWire(uint16_t id)
{
    switch (id) {
    case 0:
    case 3:
        return MFX_CODEC_AV1;
    case 2:
        return MFX_CODEC_HEVC;
    case 1:
        return MFX_CODEC_AVC;
    default:
        return 0;
    }
}

bool FrameIndexIsNewer(uint32_t lhs, uint32_t rhs)
{
    return static_cast<int32_t>(lhs - rhs) > 0;
}

int32_t FrameDelta(uint32_t newer, uint32_t older)
{
    return static_cast<int32_t>(newer - older);
}

struct UdpListenConfig {
    std::string address = "0.0.0.0";
    uint16_t port = 5000;
};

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

void EnableMultithreadProtection(ID3D11DeviceContext *context, const char *label)
{
    if (!context)
        return;
    Log(std::string("Configuring multithread protection for ") + label + " context...");
    ComPtr<ID3D10Multithread> multithread;
    HRESULT hr = context->QueryInterface(IID_PPV_ARGS(&multithread));
    if (FAILED(hr)) {
        std::stringstream ss;
        ss << "Failed to enable multithread protection for " << label << " context (hr=0x" << std::hex << hr << ")";
        Log(ss.str());
        return;
    }
    multithread->SetMultithreadProtected(TRUE);
    std::stringstream ss;
    ss << "Multithread protection enabled for " << label << " context";
    Log(ss.str());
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

std::optional<UdpListenConfig> ReadListenConfig()
{
    wchar_t *bind = _wgetenv(L"GAMETEST_RX_BIND");
    if (!bind)
        return std::nullopt;

    std::wstring raw(bind);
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

    UdpListenConfig cfg;
    cfg.address = WideToUtf8(host);
    cfg.port = static_cast<uint16_t>(portVal);
    return cfg;
}

bool RunDecodeTest(const std::string &inputFile);

namespace {
template <typename T> void SafeRelease(T **ptr)
{
    if (ptr && *ptr) {
        (*ptr)->Release();
        *ptr = nullptr;
    }
}

void EnsureConsole()
{
    static bool initialized = false;
    if (initialized)
        return;
    if (!IsLoggingEnabled())
        return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS))
        AllocConsole();
    FILE *fp = nullptr;
    freopen_s(&fp, "CONOUT$", "w", stdout);
    freopen_s(&fp, "CONOUT$", "w", stderr);
    initialized = true;
}

void DebugLog(const std::string &message)
{
}

void LogHr(const char *label, HRESULT hr)
{
    std::ostringstream oss;
    oss << label << " (hr=0x" << std::hex << hr << ")";
    DebugLog(oss.str());
}

std::vector<std::wstring> CollectCommandLineArgs()
{
    std::vector<std::wstring> args;
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
        return args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    LocalFree(argv);
    return args;
}

std::optional<uint16_t> ParsePortFromWide(const std::wstring &text)
{
    if (text.empty())
        return std::nullopt;
    int portVal = _wtoi(text.c_str());
    if (portVal <= 0 || portVal > 65535)
        return std::nullopt;
    return static_cast<uint16_t>(portVal);
}

std::optional<UdpListenConfig> ParseBindSpec(const std::wstring &spec)
{
    if (spec.empty())
        return std::nullopt;
    const size_t colon = spec.find(L':');
    if (colon == std::wstring::npos)
        return std::nullopt;
    std::wstring host = spec.substr(0, colon);
    std::wstring portText = spec.substr(colon + 1);
    if (host.empty() || portText.empty())
        return std::nullopt;
    auto portOpt = ParsePortFromWide(portText);
    if (!portOpt)
        return std::nullopt;
    UdpListenConfig cfg;
    cfg.address = WideToUtf8(host);
    cfg.port = *portOpt;
    return cfg;
}

std::optional<UdpListenConfig> TryParseBindFromArgs(const std::vector<std::wstring> &args)
{
    constexpr wchar_t kPrefix[] = L"--bind=";
    constexpr size_t kPrefixLen = (sizeof(kPrefix) / sizeof(kPrefix[0])) - 1;
    for (const auto &arg : args) {
        if (arg == L"--decode")
            continue;
        if (arg.rfind(kPrefix, 0) == 0) {
            return ParseBindSpec(arg.substr(kPrefixLen));
        }
    }
    return std::nullopt;
}

std::optional<UdpListenConfig> TryParseBindFromEnv()
{
    if (wchar_t *env = _wgetenv(L"GAMETEST_RX_BIND"))
        return ParseBindSpec(env);
    return std::nullopt;
}

UdpListenConfig PromptForUdpListenConfig()
{
    UdpListenConfig cfg;
    if (!IsLoggingEnabled())
        return cfg;
    EnsureConsole();
    DebugLog("Configure UDP listener (leave inputs blank to accept defaults).");
    std::cout << "Listen address [" << cfg.address << "]: ";
    std::string addrInput;
    std::getline(std::cin, addrInput);
    if (!addrInput.empty())
        cfg.address = addrInput;

    std::cout << "Listen port [" << cfg.port << "]: ";
    std::string portInput;
    std::getline(std::cin, portInput);
    if (!portInput.empty()) {
        try {
            int portVal = std::stoi(portInput);
            if (portVal > 0 && portVal <= 65535)
                cfg.port = static_cast<uint16_t>(portVal);
            else
                DebugLog("Invalid port specified; keeping default 5000.");
        } catch (const std::exception &)
        {
            DebugLog("Invalid port specified; keeping default 5000.");
        }
    }
    return cfg;
}

UdpListenConfig DetermineUdpListenConfig(const std::vector<std::wstring> &args)
{
    if (auto cli = TryParseBindFromArgs(args))
        return *cli;
    if (auto env = TryParseBindFromEnv())
        return *env;
    return PromptForUdpListenConfig();
}

struct ReceiverTuning {
    uint32_t warmupFrameCount = 0;
    uint32_t warmupBufferDepth = 2;
    uint32_t warmupStableMs = 250;
    uint32_t steadyMinBuffer = 2;
    uint32_t steadyMaxBuffer = 6;
    uint32_t pendingQueueLimit = 18;
    double longRenderThresholdMs = 30.0;
    size_t latencyWindow = 180;
    double liveLatencyBudgetMs = 70.0;
    size_t maxDecodeQueueDepth = 20;
};

namespace {

std::wstring ExtractConfigPathFromArgs(const std::vector<std::wstring> &args)
{
    constexpr wchar_t kPrefix[] = L"--config=";
    constexpr size_t kPrefixLen = (sizeof(kPrefix) / sizeof(kPrefix[0])) - 1;
    for (const auto &arg : args) {
        if (arg.rfind(kPrefix, 0) == 0)
            return arg.substr(kPrefixLen);
    }
    if (wchar_t *env = _wgetenv(L"GAMETEST_RX_CONFIG"))
        return env;
    return L"";
}

bool LoadTextFile(const std::wstring &path, std::string &contents)
{
    if (path.empty())
        return false;
    std::ifstream file(WideToUtf8(path));
    if (!file)
        return false;
    std::ostringstream ss;
    ss << file.rdbuf();
    contents = ss.str();
    return true;
}

std::optional<double> ExtractJsonNumber(const std::string &json, const std::string &key)
{
    const std::string needle = "\"" + key + "\"";
    auto pos = json.find(needle);
    if (pos == std::string::npos)
        return std::nullopt;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return std::nullopt;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos])))
        ++pos;
    size_t end = pos;
    while (end < json.size() && (std::isdigit(static_cast<unsigned char>(json[end])) || json[end] == '.'))
        ++end;
    if (end == pos)
        return std::nullopt;
    try {
        return std::stod(json.substr(pos, end - pos));
    } catch (...) {
        return std::nullopt;
    }
}

void ApplyJsonOverrides(const std::string &json, ReceiverTuning &tuning)
{
    if (auto value = ExtractJsonNumber(json, "warmupFrameCount"))
        tuning.warmupFrameCount = static_cast<uint32_t>(*value);
    if (auto value = ExtractJsonNumber(json, "warmupBufferDepth"))
        tuning.warmupBufferDepth = static_cast<uint32_t>(*value);
    if (auto value = ExtractJsonNumber(json, "warmupStableMs"))
        tuning.warmupStableMs = static_cast<uint32_t>(*value);
    if (auto value = ExtractJsonNumber(json, "steadyMinBuffer"))
        tuning.steadyMinBuffer = static_cast<uint32_t>(*value);
    if (auto value = ExtractJsonNumber(json, "steadyMaxBuffer"))
        tuning.steadyMaxBuffer = static_cast<uint32_t>(*value);
    if (auto value = ExtractJsonNumber(json, "pendingQueueLimit"))
        tuning.pendingQueueLimit = static_cast<uint32_t>(*value);
    if (auto value = ExtractJsonNumber(json, "longRenderThresholdMs"))
        tuning.longRenderThresholdMs = *value;
    if (auto value = ExtractJsonNumber(json, "latencyWindow"))
        tuning.latencyWindow = static_cast<size_t>(*value);
    if (auto value = ExtractJsonNumber(json, "liveLatencyBudgetMs"))
        tuning.liveLatencyBudgetMs = *value;
    if (auto value = ExtractJsonNumber(json, "maxDecodeQueueDepth"))
        tuning.maxDecodeQueueDepth = static_cast<size_t>(*value);
}

void ApplyNumericOverride(const std::wstring &arg, const wchar_t *prefix, uint32_t &target)
{
    const size_t prefixLen = wcslen(prefix);
    if (arg.rfind(prefix, 0) != 0)
        return;
    try {
        target = static_cast<uint32_t>(std::stoul(arg.substr(prefixLen)));
    } catch (...) {
        Log("Receiver tuning override ignored for prefix " + WideToUtf8(std::wstring(prefix)) + " (invalid value)");
    }
}

void ApplyNumericOverride(const std::wstring &arg, const wchar_t *prefix, double &target)
{
    const size_t prefixLen = wcslen(prefix);
    if (arg.rfind(prefix, 0) != 0)
        return;
    try {
        target = std::stod(arg.substr(prefixLen));
    } catch (...) {
        Log("Receiver tuning override ignored for prefix " + WideToUtf8(std::wstring(prefix)) + " (invalid value)");
    }
}

ReceiverTuning LoadReceiverTuning(const std::vector<std::wstring> &args)
{
    ReceiverTuning tuning;
    const std::wstring configPath = ExtractConfigPathFromArgs(args);
    if (!configPath.empty()) {
        std::string json;
        if (LoadTextFile(configPath, json)) {
            Log("Loaded receiver tuning JSON from " + WideToUtf8(configPath));
            ApplyJsonOverrides(json, tuning);
        } else {
            Log("Failed to open receiver tuning JSON at " + WideToUtf8(configPath));
        }
    }

    for (const auto &arg : args) {
        ApplyNumericOverride(arg, L"--warmupFrameCount=", tuning.warmupFrameCount);
        ApplyNumericOverride(arg, L"--warmupBufferDepth=", tuning.warmupBufferDepth);
        ApplyNumericOverride(arg, L"--warmupStableMs=", tuning.warmupStableMs);
        ApplyNumericOverride(arg, L"--steadyMinBuffer=", tuning.steadyMinBuffer);
        ApplyNumericOverride(arg, L"--steadyMaxBuffer=", tuning.steadyMaxBuffer);
        ApplyNumericOverride(arg, L"--pendingQueueLimit=", tuning.pendingQueueLimit);
        ApplyNumericOverride(arg, L"--longRenderMs=", tuning.longRenderThresholdMs);
        ApplyNumericOverride(arg, L"--liveLatencyMs=", tuning.liveLatencyBudgetMs);
        if (arg.rfind(L"--maxDecodeQueue=", 0) == 0) {
            try {
                tuning.maxDecodeQueueDepth = static_cast<size_t>(std::stoul(arg.substr(std::wcslen(L"--maxDecodeQueue="))));
            } catch (...) {
                Log("Receiver tuning override ignored for prefix --maxDecodeQueue= (invalid value)");
            }
        }
    }

    if (tuning.steadyMaxBuffer < tuning.steadyMinBuffer)
        tuning.steadyMaxBuffer = tuning.steadyMinBuffer;
    if (tuning.pendingQueueLimit < tuning.steadyMaxBuffer * 2)
        tuning.pendingQueueLimit = tuning.steadyMaxBuffer * 2;
    if (tuning.latencyWindow == 0)
        tuning.latencyWindow = 120;
    if (tuning.warmupBufferDepth == 0)
        tuning.warmupBufferDepth = 1;
    if (tuning.warmupBufferDepth > tuning.steadyMaxBuffer)
        tuning.warmupBufferDepth = tuning.steadyMaxBuffer;
    if (tuning.maxDecodeQueueDepth == 0)
        tuning.maxDecodeQueueDepth = 1;
    return tuning;
}

} // namespace

class VideoPresenter {
public:
    bool Initialize(HWND hwnd)
    {
        hwnd_ = hwnd;
        return createDeviceAndSwapChain();
    }

    ID3D11Device *GetDevice() const { return device_.Get(); }

    bool PrewarmVideoProcessor(UINT width, UINT height)
    {
        if (!EnsureSwapChainSize(width, height))
            return false;
        if (!ensureVideoProcessor(width, height, width, height))
            return false;
        videoProcessorPrimed_ = true;
        gpuRecoveryRequested_ = true;
        lastGpuReset_ = std::chrono::steady_clock::now();
        return true;
    }

    bool EnsureSwapChainSize(UINT width, UINT height)
    {
        if (!backBuffer_)
            return resizeSwapChain(width, height);
        D3D11_TEXTURE2D_DESC desc = {};
        backBuffer_->GetDesc(&desc);
        // Log("Current back buffer size: " + std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + ", requested: " + std::to_string(width) + "x" + std::to_string(height));
        if (desc.Width == width && desc.Height == height)
            return true;
        return resizeSwapChain(width, height);
    }

    bool ConvertNv12ToBackBuffer(ID3D11Texture2D *nv12Tex, UINT width, UINT height)
    {
        if (!nv12Tex)
            return false;
        // Log("Starting ConvertNv12ToBackBuffer for " + std::to_string(width) + "x" + std::to_string(height));
        // Log("Converting NV12 frame of size " + std::to_string(width) + "x" + std::to_string(height) + " to back buffer");
        // Limit output to 1920x1080 to fit the window
        const UINT outputWidth = std::min(width, 1920U);
        const UINT outputHeight = std::min(height, 1080U);
        if (!EnsureSwapChainSize(outputWidth, outputHeight))
            return false;
        if (!ensureVideoProcessor(width, height, outputWidth, outputHeight)) {
            Log("ensureVideoProcessor failed");
            return false;
        }
        // Log("ensureVideoProcessor succeeded");

    // Clear render target to black
    float clearColor[4] = {0, 0, 0, 1};
    context_->ClearRenderTargetView(renderTarget_.Get(), clearColor);

    ComPtr<ID3D11VideoProcessorInputView> inputView;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    HRESULT hr = videoDevice_->CreateVideoProcessorInputView(nv12Tex, videoEnumerator_.Get(), &inputDesc, &inputView);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessorInputView", hr);
        return false;
    }
// Log("CreateVideoProcessorInputView succeeded");

    if (!videoProcessorOutputView_) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        HRESULT hr = videoDevice_->CreateVideoProcessorOutputView(backBuffer_.Get(), videoEnumerator_.Get(), &outputDesc,
                                                          &videoProcessorOutputView_);
        if (FAILED(hr)) {
            LogHr("CreateVideoProcessorOutputView", hr);
            return false;
        }
    }
// Log("CreateVideoProcessorOutputView succeeded");

        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = inputView.Get();

        hr = videoContext_->VideoProcessorBlt(videoProcessor_.Get(), videoProcessorOutputView_.Get(), 0, 1, &stream);
        if (FAILED(hr)) {
            LogHr("VideoProcessorBlt", hr);
            return false;
        }
        // Log("VideoProcessorBlt succeeded");
        return true;
    }

    void PresentFrameWithTelemetry(std::chrono::high_resolution_clock::time_point convertStart,
                                   double alertThresholdMs, const std::string& overlayText = "")
    {
        if (!swapChain_)
            return;

        auto startOverlay = std::chrono::high_resolution_clock::now();
        // Draw overlay text
        if (!overlayText.empty() && d2dRenderTarget_) {
            d2dRenderTarget_->BeginDraw();
            // d2dRenderTarget_->Clear(D2D1::ColorF(D2D1::ColorF::Black, 0.0f)); // Transparent

            ComPtr<ID2D1SolidColorBrush> brush;
            d2dRenderTarget_->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &brush);

            std::wstring wtext(overlayText.begin(), overlayText.end());
            D2D1_RECT_F layoutRect = D2D1::RectF(10.0f, 10.0f, 800.0f, 200.0f);
            d2dRenderTarget_->DrawText(wtext.c_str(), static_cast<UINT32>(wtext.size()), textFormat_.Get(), layoutRect, brush.Get());

            HRESULT hr = d2dRenderTarget_->EndDraw();
            if (FAILED(hr)) {
                LogHr("D2D EndDraw", hr);
            }
        }

        auto startPresent = std::chrono::high_resolution_clock::now();
        const UINT syncInterval = allowTearing_ ? 0 : 1;
        const UINT presentFlags = allowTearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0;
        HRESULT hr = swapChain_->Present(syncInterval, presentFlags);
        if (FAILED(hr))
            LogHr("IDXGISwapChain::Present", hr);
        
        const auto end = std::chrono::high_resolution_clock::now();
        
        double convertMs = std::chrono::duration_cast<std::chrono::microseconds>(startOverlay - convertStart).count() / 1000.0;
        double overlayMs = std::chrono::duration_cast<std::chrono::microseconds>(startPresent - startOverlay).count() / 1000.0;
        double presentMs = std::chrono::duration_cast<std::chrono::microseconds>(end - startPresent).count() / 1000.0;
        const double totalMs = convertMs + overlayMs + presentMs;

        static int presentCount = 0;
        presentCount++;
        if (presentCount % 60 == 0) {
             std::stringstream ss;
             ss << "Present stats: Total=" << totalMs << "ms (Convert=" << convertMs 
                << "ms Overlay=" << overlayMs << "ms Present=" << presentMs << "ms) allowTearing=" << allowTearing_;
             Log(ss.str());
        }
        if (totalMs > alertThresholdMs) {
            gpuRecoveryRequested_ = true;
            std::stringstream ss;
            ss << "VideoPresenter slow present " << totalMs << "ms (threshold=" << alertThresholdMs << "ms)";
            Log(ss.str());
        }
    }

    void PresentWarmupScreen(const std::string &message)
    {
        (void)message;
        if (!swapChain_ || !renderTarget_)
            return;
        float clear[4] = {0, 0, 0, 1};
        context_->ClearRenderTargetView(renderTarget_.Get(), clear);
        const UINT syncInterval = allowTearing_ ? 0 : 1;
        const UINT presentFlags = allowTearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0;
        HRESULT hr = swapChain_->Present(syncInterval, presentFlags);
        if (FAILED(hr))
            LogHr("IDXGISwapChain::Present", hr);
    }

    bool ConsumeGpuResetFlag()
    {
        if (!gpuRecoveryRequested_)
            return false;
        gpuRecoveryRequested_ = false;
        return true;
    }

    void Cleanup()
    {
        videoProcessor_.Reset();
        videoEnumerator_.Reset();
        videoContext_.Reset();
        videoDevice_.Reset();
        backBuffer_.Reset();
        renderTarget_.Reset();
        if (context_)
            context_->ClearState();
        swapChain_.Reset();
        context_.Reset();
        device_.Reset();
        hwnd_ = nullptr;
        videoProcessorWidth_ = 0;
        videoProcessorHeight_ = 0;
        videoProcessorOutputWidth_ = 0;
        videoProcessorOutputHeight_ = 0;
    }

private:
    bool createDeviceAndSwapChain()
    {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
        flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

        DXGI_SWAP_CHAIN_DESC desc = {};
        desc.BufferCount = 2;
        desc.BufferDesc.Width = 1920;
        desc.BufferDesc.Height = 1080;
        desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.OutputWindow = hwnd_;
        desc.SampleDesc.Count = 1;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        Log("Creating swap chain with initial size 1920x1080");

        ComPtr<IDXGIFactory6> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            DebugLog("CreateDXGIFactory1 failed");
            LogHr("CreateDXGIFactory1", hr);
            return false;
        }

        ComPtr<IDXGIAdapter1> intelAdapter = FindIntelAdapter();
        ComPtr<IDXGIAdapter1> fallbackAdapter;

        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> candidate;
            if (factory->EnumAdapters1(idx, &candidate) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_ADAPTER_DESC1 desc1 = {};
            if (FAILED(candidate->GetDesc1(&desc1)))
                continue;
            if (desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                continue;
            DebugLog("Found adapter: " + DescribeAdapter(candidate.Get()));
            if (desc1.VendorId == kIntelVendorId && !intelAdapter)
                intelAdapter = candidate;
            else if (!fallbackAdapter)
                fallbackAdapter = candidate;
        }

        ComPtr<IDXGIAdapter1> adapter = intelAdapter ? intelAdapter : fallbackAdapter;
        if (!adapter) {
            DebugLog("No hardware adapter available.");
            return false;
        }

        D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_11_0;

        BOOL tearingSupported = FALSE;
        ComPtr<IDXGIFactory5> factory5;
        if (SUCCEEDED(factory.As(&factory5))) {
            factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearingSupported, sizeof(tearingSupported));
        }
        allowTearing_ = tearingSupported == TRUE;
        if (allowTearing_)
            desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

        hr = D3D11CreateDeviceAndSwapChain(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, requested,
                                           _countof(requested), D3D11_SDK_VERSION, &desc, &swapChain_, &device_, &actual,
                                           &context_);
        if (FAILED(hr)) {
            LogHr("D3D11CreateDeviceAndSwapChain", hr);
            return false;
        }

        EnableMultithreadProtection(context_.Get(), "receiver");

        hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_));
        if (FAILED(hr)) {
            LogHr("IDXGISwapChain::GetBuffer", hr);
            return false;
        }

        hr = device_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &renderTarget_);
        if (FAILED(hr)) {
            LogHr("ID3D11Device::CreateRenderTargetView", hr);
            return false;
        }

        context_->OMSetRenderTargets(1, renderTarget_.GetAddressOf(), nullptr);

        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<float>(desc.BufferDesc.Width);
        vp.Height = static_cast<float>(desc.BufferDesc.Height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);

        if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice_)))) {
            DebugLog("Failed to acquire ID3D11VideoDevice");
            return false;
        }
        if (FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext_)))) {
            DebugLog("Failed to acquire ID3D11VideoContext");
            return false;
        }

        // Initialize D2D for text overlay
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf());
        if (FAILED(hr)) {
            LogHr("D2D1CreateFactory", hr);
            return false;
        }

        hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf()));
        if (FAILED(hr)) {
            LogHr("DWriteCreateFactory", hr);
            return false;
        }

        hr = dwriteFactory_->CreateTextFormat(L"Arial", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"en-us", &textFormat_);
        if (FAILED(hr)) {
            LogHr("CreateTextFormat", hr);
            return false;
        }

        return true;
    }

    bool resizeSwapChain(UINT width, UINT height)
    {
        if (!swapChain_)
            return false;

        Log("Resizing swap chain to " + std::to_string(width) + "x" + std::to_string(height));
        d2dRenderTarget_.Reset(); // Release D2D target before resizing buffers
        renderTarget_.Reset();
        backBuffer_.Reset();
        videoProcessorOutputView_.Reset(); // Release video processor output view which holds back buffer ref
        context_->ClearState(); // Clear context state to release any bound resources
        context_->Flush(); // Ensure commands are executed

        const UINT resizeFlags = allowTearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        HRESULT hr = swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, resizeFlags);
        if (FAILED(hr)) {
            LogHr("IDXGISwapChain::ResizeBuffers", hr);
            return false;
        }

        hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_));
        if (FAILED(hr)) {
            LogHr("IDXGISwapChain::GetBuffer", hr);
            return false;
        }

        hr = device_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &renderTarget_);
        if (FAILED(hr)) {
            LogHr("ID3D11Device::CreateRenderTargetView", hr);
            return false;
        }

        context_->OMSetRenderTargets(1, renderTarget_.GetAddressOf(), nullptr);

        // Create D2D render target
        ComPtr<IDXGISurface> dxgiSurface;
        hr = backBuffer_.As(&dxgiSurface);
        if (SUCCEEDED(hr)) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f
            );
            hr = d2dFactory_->CreateDxgiSurfaceRenderTarget(dxgiSurface.Get(), &props, &d2dRenderTarget_);
            if (FAILED(hr)) {
                LogHr("CreateDxgiSurfaceRenderTarget", hr);
            }
        }

        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<float>(width);
        vp.Height = static_cast<float>(height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);

        videoProcessor_.Reset();
        videoEnumerator_.Reset();
        videoProcessorOutputView_.Reset();
        videoProcessorWidth_ = 0;
        videoProcessorHeight_ = 0;
        videoProcessorOutputWidth_ = 0;
        videoProcessorOutputHeight_ = 0;
        gpuRecoveryRequested_ = true;
        lastResizeTime_ = std::chrono::steady_clock::now();
        return true;
    }

    bool ensureVideoProcessor(UINT inputWidth, UINT inputHeight, UINT outputWidth, UINT outputHeight)
    {
        if (!device_ || !videoDevice_ || !videoContext_)
            return false;
        if (videoProcessor_ && videoProcessorWidth_ == inputWidth && videoProcessorHeight_ == inputHeight &&
            videoProcessorOutputWidth_ == outputWidth && videoProcessorOutputHeight_ == outputHeight)
            return true;

        Log("ensureVideoProcessor recreating with input " + std::to_string(inputWidth) + "x" + std::to_string(inputHeight) + " output " + std::to_string(outputWidth) + "x" + std::to_string(outputHeight));

        videoProcessor_.Reset();
        videoEnumerator_.Reset();
        videoProcessorOutputView_.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
        contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        contentDesc.InputWidth = inputWidth;
        contentDesc.InputHeight = inputHeight;
        contentDesc.OutputWidth = outputWidth;
        contentDesc.OutputHeight = outputHeight;
        contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&contentDesc, &videoEnumerator_);
        if (FAILED(hr)) {
            LogHr("CreateVideoProcessorEnumerator", hr);
            return false;
        }

        // Check format support
        UINT nv12Flags = 0;
        hr = videoEnumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &nv12Flags);
        if (FAILED(hr) || (nv12Flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0) {
            Log("Video processor does not support NV12 input");
            return false;
        }

        UINT bgraFlags = 0;
        hr = videoEnumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &bgraFlags);
        if (FAILED(hr) || (bgraFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0) {
            Log("Video processor does not support BGRA output");
            return false;
        }

        hr = videoDevice_->CreateVideoProcessor(videoEnumerator_.Get(), 0, &videoProcessor_);
        if (FAILED(hr)) {
            LogHr("CreateVideoProcessor", hr);
            return false;
        }

        videoProcessorWidth_ = inputWidth;
        videoProcessorHeight_ = inputHeight;
        videoProcessorOutputWidth_ = outputWidth;
        videoProcessorOutputHeight_ = outputHeight;
        // Log("ensureVideoProcessor succeeded");
        videoProcessorPrimed_ = true;
        gpuRecoveryRequested_ = true;
        lastGpuReset_ = std::chrono::steady_clock::now();
        return true;
    }

    HWND hwnd_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain> swapChain_;
    ComPtr<ID3D11RenderTargetView> renderTarget_;
    ComPtr<ID3D11Texture2D> backBuffer_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> videoEnumerator_;
    ComPtr<ID3D11VideoProcessor> videoProcessor_;
    ComPtr<ID3D11VideoProcessorOutputView> videoProcessorOutputView_;
    UINT videoProcessorWidth_ = 0;
    UINT videoProcessorHeight_ = 0;
    UINT videoProcessorOutputWidth_ = 0;
    UINT videoProcessorOutputHeight_ = 0;
    bool gpuRecoveryRequested_ = false;
    bool videoProcessorPrimed_ = false;
    std::chrono::steady_clock::time_point lastResizeTime_{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastGpuReset_{std::chrono::steady_clock::now()};
    bool allowTearing_ = false;
    ComPtr<ID2D1Factory> d2dFactory_;
    ComPtr<ID2D1RenderTarget> d2dRenderTarget_;
    ComPtr<IDWriteFactory> dwriteFactory_;
    ComPtr<IDWriteTextFormat> textFormat_;
};
} // namespace

struct PendingFrame {
    uint16_t codecId = 0;
    uint16_t flags = 0;
    uint32_t frameIndex = 0;
    std::vector<uint8_t> payload;
    uint64_t captureTime = 0;
    uint64_t encodeTime = 0;
    uint64_t receiveTime = 0;
    bool late = false;
    uint32_t checksum = 0;

    bool IsKeyFrame() const { return transport::IsKeyFrame(flags); }
};

struct FrameTimestamps {
    uint32_t frameIndex;
    uint64_t captureTime;
    uint64_t encodeTime;
    uint64_t receiveTime;
    bool keyframe = false;
    bool late = false;
    uint32_t checksum = 0;
};

enum class PipelineState { Booting, Warmup, Live };

const char *PipelineStateName(PipelineState state)
{
    switch (state) {
    case PipelineState::Booting:
        return "booting";
    case PipelineState::Warmup:
        return "warmup";
    case PipelineState::Live:
        return "live";
    default:
        return "unknown";
    }
}

class ReceiverApp {
public:
    ReceiverApp(HINSTANCE instance, UdpListenConfig listenConfig, ReceiverTuning tuning)
        : hInstance_(instance)
        , listenConfig_(std::move(listenConfig))
        , tuning_(std::move(tuning))
    {
    }

    ~ReceiverApp() { Shutdown(); }

    bool Initialize()
    {
        Log("ReceiverApp::Initialize enter");
        maxPendingFrames_ = tuning_.pendingQueueLimit;
        decoder_.SetReadyDepthTargets(tuning_.steadyMinBuffer, tuning_.steadyMaxBuffer);
        std::stringstream initLog;
        initLog << "ReceiverApp::Initialize listen=" << listenConfig_.address << ':' << listenConfig_.port;
        Log(initLog.str());
        if (!CreateMainWindow())
        {
            DWORD err = GetLastError();
            std::stringstream ss;
            ss << "CreateMainWindow failed err=" << err;
            Log(ss.str());
            return false;
        }
        Log("Main window created");
        Log("ReceiverApp::Initialize CreateMainWindow succeeded");
        if (!presenter_.Initialize(hwnd_))
        {
            Log("VideoPresenter initialization failed");
            return false;
        }
        Log("VideoPresenter ready");

        if (presenter_.EnsureSwapChainSize(1920, 1080)) {
            swapChainReady_ = true;
            LogWarmupEvent("swap_chain_ready");
        }

        if (presenter_.PrewarmVideoProcessor(1920, 1080)) {
            videoProcessorPrimed_ = true;
            LogWarmupEvent("video_processor_prewarm");
        }
        presenter_.PresentWarmupScreen("warming up");

        // perfLogFile_.open("receiver_perf.csv");
        // if (perfLogFile_.is_open()) {
        //     perfLogFile_ << "FrameIndex,CaptureTime,EncodeTime,ReceiveTime,RenderTime,PresentTime,CapToEnc(ms),EncToRecv(ms),RecvToRender(ms),RecvToPresent(ms),Total(ms)\n";
        // } else {
        //     Log("Failed to open receiver_perf.csv for writing");
        // }

        auto callback = [this](uint16_t codec,
                               uint32_t frameIdx,
                               uint16_t flags,
                               std::vector<uint8_t> &&bytes,
                               uint64_t captureTime,
                               uint64_t encodeTime,
                               bool late,
                               uint32_t checksum) {
            EnqueueFrame(codec, frameIdx, flags, std::move(bytes), captureTime, encodeTime, late, checksum);
        };
        std::stringstream ss;
        ss << "Starting UDP server on " << listenConfig_.address << ':' << listenConfig_.port;
        Log(ss.str());
        udpServer = UdpFrameServer::Create(listenConfig_.address, listenConfig_.port, callback);
        if (!udpServer) {
            Log("Failed to create UDP server on " + listenConfig_.address + ". Retrying with 0.0.0.0");
            udpServer = UdpFrameServer::Create("0.0.0.0", listenConfig_.port, callback);
            if (!udpServer) {
                Log("Failed to create UDP server on 0.0.0.0");
                return false;
            }
        }
        if (!udpServer->Start()) {
            Log("Failed to start UDP server (bind failed?)");
            return false;
        }
        
        ShowWindow(hwnd_, SW_SHOWDEFAULT);
        UpdateWindow(hwnd_);
        EnterWarmup("post_init");
        pumpThread_ = std::thread(&ReceiverApp::PumpLoop, this);
        SetThreadPriority(pumpThread_.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);

        stopDecodeOutput_ = false;
        decodeOutputThread_ = std::thread(&ReceiverApp::DecodeOutputLoop, this);
        SetThreadPriority(decodeOutputThread_.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
        
        return true;
    }

    void PumpLoop()
    {
        while (!stopPump_) {
            std::unique_lock<std::mutex> lock(cvMutex_);
            cv_.wait(lock, [this] { return !frameQueue_.empty() || stopPump_; });
            if (stopPump_) break;
            PumpIncomingFrames();
        }
    }

    void EmitPeriodicStatus(bool force = false)
    {
        auto now = std::chrono::steady_clock::now();
        if (!force && (now - lastStatusLog_) < std::chrono::seconds(1))
            return;

        lastStatusLog_ = now;
        std::stringstream ss;
        ss << "Status: Queue=" << frameQueue_.size() 
           << " Presented=" << framesPresented_.load()
           << " Dropped=" << framesDroppedQueueLimit_.load();
        Log(ss.str());
    }

    int Run()
    {
       
        MSG msg = {};
        bool firstIteration = true;
        
        while (msg.message != WM_QUIT) {
            if (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                
                DispatchMessage(&msg);
                continue;
            }
            
               
            DrainDecoder();
              
            EmitPeriodicStatus();
            firstIteration = false;
            // Increase sleep time to reduce CPU usage when idle
            // std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        
        std::stringstream exitLog;
        exitLog << "ReceiverApp run loop exiting msg=0x" << std::hex << msg.message << " wParam=" << msg.wParam;
        Log(exitLog.str());
        Shutdown();
        return static_cast<int>(msg.wParam);
    }

    void Shutdown()
    {
        
        EmitPeriodicStatus(true);
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            frameQueue_.clear();
            awaitingKeyframe_.store(true, std::memory_order_relaxed);
            hasSubmittedFrame_ = false;
            lastSubmittedFrameIndex_ = 0;
        }
        // if (perfLogFile_.is_open()) {
        //     perfLogFile_.close();
        // }
        if (udpServer) {
            udpServer->Stop();
            udpServer.reset();
        }
        stopPump_ = true;
        cv_.notify_one();
        if (pumpThread_.joinable()) {
            pumpThread_.join();
        }
        stopDecodeOutput_ = true;
        if (decodeOutputThread_.joinable()) {
            decodeOutputThread_.join();
        }
        decoder_.Shutdown();
        decoderInitialized_ = false;
        decoderCodecId_ = 0;
        presenter_.Cleanup();
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        if (!windowClass_.empty()) {
            UnregisterClass(windowClass_.c_str(), hInstance_);
            windowClass_.clear();
        }
       
    }

private:
    bool CreateMainWindow()
    {
        windowClass_ = L"GameTestReceiverWindow";
        WNDCLASSEX wc = {sizeof(WNDCLASSEX)};
        wc.style = CS_CLASSDC;
        wc.lpfnWndProc = &ReceiverApp::WndProc;
        wc.hInstance = hInstance_;
        wc.lpszClassName = windowClass_.c_str();
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassEx(&wc);

        RECT rc = {0, 0, 1920, 1080};  // Changed from 1280x720 to 1920x1080 to match desired resolution
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        int width = rc.right - rc.left;
        int height = rc.bottom - rc.top;

        Log("Creating main window with client size 1920x1080, adjusted size " + std::to_string(width) + "x" + std::to_string(height));

        hwnd_ = CreateWindow(windowClass_.c_str(), L"GameTest Receiver", WS_OVERLAPPEDWINDOW, 200, 200, width, height,
                     nullptr, nullptr, hInstance_, this);
        return hwnd_ != nullptr;
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        ReceiverApp *self = reinterpret_cast<ReceiverApp *>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto *cs = reinterpret_cast<CREATESTRUCT *>(lParam);
            self = reinterpret_cast<ReceiverApp *>(cs->lpCreateParams);
            SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else if (msg == WM_SIZE && wParam != SIZE_MINIMIZED && self) {
            UINT width = LOWORD(lParam);
            UINT height = HIWORD(lParam);
            Log("Window resized to " + std::to_string(width) + "x" + std::to_string(height));
            self->presenter_.EnsureSwapChainSize(width, height);
        }

        switch (msg) {
        case WM_CLOSE:
            Log("Receiver window received WM_CLOSE; destroying window.");
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            Log("Receiver window WM_DESTROY; posting WM_QUIT.");
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProc(hwnd, msg, wParam, lParam);
        }
    }

    void TrimQueueLocked()
    {
        while (frameQueue_.size() > maxPendingFrames_) {
            frameQueue_.pop_front();
            framesDroppedQueueLimit_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void DropUntilNextKeyframeLocked()
    {
        while (!frameQueue_.empty() && !frameQueue_.front().IsKeyFrame()) {
            frameQueue_.pop_front();
            framesDroppedBeforeKeyframe_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void ForceCatchUp(uint32_t frameIdx, const std::string& reason)
    {
        Log("Forcing catch-up: " + reason + " at frame " + std::to_string(frameIdx));
        std::lock_guard<std::mutex> lock(queueMutex_);
        frameQueue_.clear();
        awaitingKeyframe_.store(true, std::memory_order_relaxed);
        framesDroppedCatchUp_.fetch_add(1, std::memory_order_relaxed);
        EnterWarmup(reason);
    }

    void EnqueueFrame(uint16_t codecId,
                      uint32_t frameIdx,
                      uint16_t flags,
                      std::vector<uint8_t> &&payload,
                      uint64_t captureTime,
                      uint64_t encodeTime,
                      bool late,
                      uint32_t checksum)
    {
        static std::chrono::steady_clock::time_point lastLogTime = std::chrono::steady_clock::now();
        static int framesReceivedSinceLastLog = 0;
        framesReceivedSinceLastLog++;
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - lastLogTime).count() >= 1) {
            Log("Received FPS: " + std::to_string(framesReceivedSinceLastLog));
            framesReceivedSinceLastLog = 0;
            lastLogTime = now;
        }

        const uint64_t receiveTime = std::chrono::duration_cast<std::chrono::microseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count();
        PendingFrame pending{codecId, flags, frameIdx, std::move(payload), captureTime, encodeTime, receiveTime, late, checksum};
        const size_t payloadBytes = pending.payload.size();
        const bool keyframe = pending.IsKeyFrame();
        size_t queueDepth = 0;

        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (awaitingKeyframe_.load(std::memory_order_relaxed) && !keyframe) {
                framesDroppedBeforeKeyframe_.fetch_add(1, std::memory_order_relaxed);
                Log("Dropped frame " + std::to_string(frameIdx) + " reason: awaiting keyframe");
                return;
            }

            if (hasSubmittedFrame_ && !FrameIndexIsNewer(frameIdx, lastSubmittedFrameIndex_)) {
                framesDroppedOutOfOrder_.fetch_add(1, std::memory_order_relaxed);
                Log("Dropped frame " + std::to_string(frameIdx) + " reason: out of order, last submitted: " + std::to_string(lastSubmittedFrameIndex_));
                return;
            }

            if (FrameExistsLocked(frameIdx)) {
                framesDroppedDuplicate_.fetch_add(1, std::memory_order_relaxed);
                Log("Dropped frame " + std::to_string(frameIdx) + " reason: duplicate");
                return;
            }

            frameQueue_.push_back(std::move(pending));
            framesEnqueued_.fetch_add(1, std::memory_order_relaxed);
            TrimQueueLocked();
            queueDepth = frameQueue_.size();
        }
        cv_.notify_one();

        std::stringstream ss;
        ss << "Enqueued frame " << frameIdx;
        if (keyframe)
            ss << " [K]";
        ss << " (codec=" << codecId << ", bytes=" << payloadBytes << ") queueDepth=" << queueDepth;
        // Log(ss.str());
    }

    void PumpIncomingFrames()
    {
        auto startTime = std::chrono::high_resolution_clock::now();
        // Log("PumpIncomingFrames start");  // Commented out to reduce CPU usage
        std::deque<PendingFrame> local;
        size_t queueSizeBefore;
        size_t queueSizeAfter;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            queueSizeBefore = frameQueue_.size();
            size_t takeCount;
            if (queueSizeBefore <= 60) {
                takeCount = queueSizeBefore;  // Process all when shallow
            } else {
                takeCount = 1;  // Skip to latest when deep
            }
            // Log("PumpIncomingFrames: queueSize=" + std::to_string(queueSizeBefore) + ", takeCount=" + std::to_string(takeCount));
            if (takeCount == 1 && queueSizeBefore > 1) {
                // Skip to latest when deep to minimize latency
                local.push_back(std::move(frameQueue_.back()));
                frameQueue_.clear();
            } else {
                for (size_t i = 0; i < takeCount; ++i) {
                    local.push_back(std::move(frameQueue_.front()));
                    frameQueue_.pop_front();
                }
            }
            queueSizeAfter = frameQueue_.size();
        }
        if (local.empty())
            return;

        framesDequeued_.fetch_add(local.size(), std::memory_order_relaxed);

        for (auto &frame : local) {
            const bool pipelineLive = pipelineState_ == PipelineState::Live;
            if (pipelineLive && tuning_.liveLatencyBudgetMs > 0.0) {
                const uint64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count();
                const double ageMs = static_cast<double>(nowUs - frame.receiveTime) / 1000.0;
                if (ageMs > tuning_.liveLatencyBudgetMs && !frame.IsKeyFrame()) {
                    framesDroppedLatencyBudget_.fetch_add(1, std::memory_order_relaxed);
                    Log("Dropped frame " + std::to_string(frame.frameIndex) +
                        " pre-decode; age=" + std::to_string(ageMs) + "ms > budget=" +
                        std::to_string(tuning_.liveLatencyBudgetMs) + "ms (non-keyframe)");
                    continue;
                }
            }

            if (pipelineLive && tuning_.maxDecodeQueueDepth > 0 &&
                decodingQueue_.size() >= tuning_.maxDecodeQueueDepth) {
                framesDroppedLatencyBudget_.fetch_add(1, std::memory_order_relaxed);
                Log("Receiver decode queue depth=" + std::to_string(decodingQueue_.size()) +
                    " exceeds limit " + std::to_string(tuning_.maxDecodeQueueDepth) +
                    "; forcing catch-up");
                ForceCatchUp(frame.frameIndex, "decode_queue_depth");
                continue;
            }
            if (!decoderInitialized_) {
                if (!InitializeDecoderForCodec(frame.codecId)) {
                    decoderSubmitFailures_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }

            if (hasSubmittedFrame_) {
                const int32_t delta = FrameDelta(frame.frameIndex, lastSubmittedFrameIndex_);
                if (delta > static_cast<int32_t>(kMaxFrameDrift)) {
                    ForceCatchUp(frame.frameIndex, "frame_gap");
                }
            }

            if (awaitingKeyframe_.load(std::memory_order_relaxed) && !frame.IsKeyFrame()) {
                framesDroppedBeforeKeyframe_.fetch_add(1, std::memory_order_relaxed);
                Log("Skipped frame " + std::to_string(frame.frameIndex) + " reason: awaiting keyframe");
                continue;
            }

            if (frame.payload.empty()) {
                decoderSubmitFailures_.fetch_add(1, std::memory_order_relaxed);
                Log("Skipped frame " + std::to_string(frame.frameIndex) + " reason: empty payload");
                continue;
            }

            const uint8_t *payloadPtr = frame.payload.data();
            if (!payloadPtr) {
                decoderSubmitFailures_.fetch_add(1, std::memory_order_relaxed);
                Log("Skipped frame " + std::to_string(frame.frameIndex) + " reason: invalid payload pointer");
                continue;
            }

            if (pipelineState_ == PipelineState::Live || pipelineState_ == PipelineState::Warmup) {
                std::lock_guard<std::mutex> lock(decodingQueueMutex_);
                decodingQueue_.push_back({frame.frameIndex,
                                         frame.captureTime,
                                         frame.encodeTime,
                                         frame.receiveTime,
                                         frame.IsKeyFrame(),
                                         frame.late,
                                         frame.checksum});
            }

            const bool submitted = decoder_.SubmitFrame(payloadPtr, frame.payload.size());
            if (submitted) {
                framesSubmitted_.fetch_add(1, std::memory_order_relaxed);
                // Log("Submitted frame " + std::to_string(frame.frameIndex) + " for decoding");

                if (frame.IsKeyFrame())
                    awaitingKeyframe_.store(false, std::memory_order_relaxed);
                if (frame.IsKeyFrame() && pipelineState_ != PipelineState::Live)
                    ++warmupKeyframesDecoded_;

                {
                    std::lock_guard<std::mutex> lock(queueMutex_);
                    hasSubmittedFrame_ = true;
                    lastSubmittedFrameIndex_ = frame.frameIndex;
                    TrimQueueLocked();
                }
            } else {
                if (pipelineState_ == PipelineState::Live || pipelineState_ == PipelineState::Warmup) {
                    std::lock_guard<std::mutex> lock(decodingQueueMutex_);
                    if (!decodingQueue_.empty() && decodingQueue_.back().frameIndex == frame.frameIndex) {
                        decodingQueue_.pop_back();
                    }
                }

                decoderSubmitFailures_.fetch_add(1, std::memory_order_relaxed);
                Log("Failed to submit frame " + std::to_string(frame.frameIndex) + " for decoding");
                if (frame.IsKeyFrame()) {
                    std::lock_guard<std::mutex> lock(queueMutex_);
                    awaitingKeyframe_.store(true, std::memory_order_relaxed);
                    DropUntilNextKeyframeLocked();
                }
            }
        }

        // Log("PumpIncomingFrames end, processed " + std::to_string(local.size()) + " frames, queue size before: " + std::to_string(queueSizeBefore) + ", after: " + std::to_string(queueSizeAfter));
        auto endTime = std::chrono::high_resolution_clock::now();
        auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime);
        // Log("PumpIncomingFrames duration: " + std::to_string(duration.count()) + " ms");  // Commented out to reduce CPU usage
         
    }

    void DecodeOutputLoop()
    {
        while (!stopDecodeOutput_) {
            if (!decoderInitialized_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            QsvFrameDecoder::DecodedSurface surface;
            if (decoder_.AcquireSurface(surface)) {
                FrameTimestamps ts = {};
                {
                    std::lock_guard<std::mutex> lock(decodingQueueMutex_);
                    if (!decodingQueue_.empty()) {
                        ts = decodingQueue_.front();
                        decodingQueue_.pop_front();
                    }
                }

                std::lock_guard<std::mutex> lock(renderSlotMutex_);
                
                // Jitter Buffer: Allow up to 4 frames. If full, drop oldest.
                if (renderQueue_.size() >= 4) {
                    RenderSlot& old = renderQueue_.front();
                    decoder_.ReleaseSurface(old.surface.surface);
                    renderQueue_.pop_front();
                    framesDroppedLatencyBudget_.fetch_add(1, std::memory_order_relaxed);
                }

                RenderSlot slot;
                slot.surface = surface;
                slot.ts = ts;
                slot.isNew = true;
                renderQueue_.push_back(slot);
            } else {
                // No surface ready. Sleep briefly to avoid spinning.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }

    void DrainDecoder()
    {
        auto startTime = std::chrono::high_resolution_clock::now();
        if (!decoderInitialized_)
            return;

        UpdatePipelineState();

        // Check Render Slot
        QsvFrameDecoder::DecodedSurface surfaceToRender = {};
        FrameTimestamps ts = {};
        bool hasNewFrame = false;

        {
            std::lock_guard<std::mutex> lock(renderSlotMutex_);
            if (!renderQueue_.empty()) {
                RenderSlot& slot = renderQueue_.front();
                surfaceToRender = slot.surface;
                ts = slot.ts;
                renderQueue_.pop_front();
                hasNewFrame = true;
                
                // Release the OLD texture that was on screen
                if (lastRenderedSurface_.surface) {
                     decoder_.ReleaseSurface(lastRenderedSurface_.surface);
                }
                lastRenderedSurface_ = surfaceToRender; // Keep track to release later
            }
        }

        if (hasNewFrame) {
            // Render surfaceToRender
            lastRenderedFrameIndex_ = ts.frameIndex;
            lastRenderedTexture_ = surfaceToRender.texture;
            lastRenderedWidth_ = surfaceToRender.width;
            lastRenderedHeight_ = surfaceToRender.height;

            const uint64_t renderTime = std::chrono::duration_cast<std::chrono::microseconds>(
                                            std::chrono::steady_clock::now().time_since_epoch())
                                            .count();
            const uint64_t presentTime = std::chrono::duration_cast<std::chrono::microseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count();

            double capToEnc = (ts.encodeTime - ts.captureTime) / 1000.0;
            double encToRecv = (double)((int64_t)ts.receiveTime - (int64_t)ts.encodeTime) / 1000.0;
            double recvToRender = (renderTime - ts.receiveTime) / 1000.0;
            double recvToPresent = (presentTime - ts.receiveTime) / 1000.0;
            double total = (renderTime - ts.captureTime) / 1000.0;
            RecordLatencySample(recvToPresent);

            std::stringstream ss;
            ss << "Frame " << ts.frameIndex << " state=" << PipelineStateName(pipelineState_)
               << (ts.keyframe ? " [K]" : "") << (ts.late ? " [late]" : "") << " Latency: "
               << "Cap->Enc=" << capToEnc << "ms "
               << "Enc->Recv=" << encToRecv << "ms "
               << "Recv->Render=" << recvToRender << "ms "
               << "Recv->Present=" << recvToPresent << "ms "
               << "Total=" << total << "ms checksum=0x" << std::hex << ts.checksum << std::dec;
            // Log(ss.str());

            // Build overlay text
            std::stringstream overlaySs;
            overlaySs << "Frame: " << ts.frameIndex << " | Recv->Present: " << recvToPresent << "ms\n";
            overlaySs << "Cap->Enc: " << capToEnc << "ms | Enc->Recv: " << encToRecv << "ms\n";
            double elapsedSec = static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - startTime_).count());
            double fps = framesPresented_.load() / std::max(1.0, elapsedSec);
            overlaySs << "Total: ~" << (capToEnc + recvToPresent) << "ms | FPS: " << fps << "\n";
            overlaySs << "Underflow: " << jitterUnderflows_.load() << " | Latency Drops: " << framesDroppedLatencyBudget_.load();

            auto convertStart = std::chrono::high_resolution_clock::now();
            if (presenter_.ConvertNv12ToBackBuffer(surfaceToRender.texture.Get(), surfaceToRender.width, surfaceToRender.height)) {
                 presenter_.PresentFrameWithTelemetry(convertStart, tuning_.longRenderThresholdMs, overlaySs.str());
                 framesPresented_.fetch_add(1, std::memory_order_relaxed);
                 lastSubmittedFrameIndex_ = ts.frameIndex;
            }
        }
    }

    void EnterWarmup(const std::string &reason)
    {
        const auto now = std::chrono::steady_clock::now();
        pipelineState_ = PipelineState::Warmup;
        warmupStateStart_ = now;
        warmupDryRunComplete_ = false;
        warmupKeyframesDecoded_ = 0;
        bufferStableSince_ = std::chrono::steady_clock::time_point::min();
        videoProcessorPrimed_ = false;
        decodingQueue_.clear();
        decoder_.Flush();
        const UINT targetWidth = lastPresentedWidth_ ? lastPresentedWidth_ : 1920;
        const UINT targetHeight = lastPresentedHeight_ ? lastPresentedHeight_ : 1080;
        videoProcessorPrimed_ = presenter_.PrewarmVideoProcessor(targetWidth, targetHeight);
        if (!videoProcessorPrimed_)
            Log("VideoPresenter prewarm failed during warmup entry");
        presenter_.ConsumeGpuResetFlag();
        LogWarmupEvent(std::string("enter:") + reason);
        presenter_.PresentWarmupScreen("warming up");
    }

    void LogWarmupEvent(const std::string &label)
    {
        if (warmupStateStart_ == std::chrono::steady_clock::time_point::min())
            warmupStateStart_ = std::chrono::steady_clock::now();
        const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - warmupStateStart_)
                               .count();
        std::stringstream ss;
        ss << "[Warmup] t=" << delta << "ms step=" << label;
        Log(ss.str());
    }

    void UpdatePipelineState()
    {
        if (presenter_.ConsumeGpuResetFlag())
            EnterWarmup("gpu_reset");

        if (pipelineState_ == PipelineState::Booting && swapChainReady_)
            EnterWarmup("boot_ready");

        if (pipelineState_ == PipelineState::Warmup && WarmupConditionsSatisfied()) {
            pipelineState_ = PipelineState::Live;
            std::stringstream ss;
            ss << "Pipeline transitioned to Live after "
               << std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - warmupStateStart_)
                      .count()
               << "ms";
            Log(ss.str());
        }
    }

    bool WarmupConditionsSatisfied()
    {
        static std::chrono::steady_clock::time_point lastLog = std::chrono::steady_clock::time_point::min();
        bool shouldLog = (std::chrono::steady_clock::now() - lastLog) > std::chrono::seconds(1);

        if (!swapChainReady_) {
            if (shouldLog) { Log("Warmup wait: swapChainReady_ is false"); lastLog = std::chrono::steady_clock::now(); }
            return false;
        }
        if (!videoProcessorPrimed_) {
            if (shouldLog) { Log("Warmup wait: videoProcessorPrimed_ is false"); lastLog = std::chrono::steady_clock::now(); }
            return false;
        }
        
        // Aggressive warmup exit: As long as we have decoded at least one keyframe and have a surface ready (dry run), go live.
        if (warmupKeyframesDecoded_ > 0 && warmupDryRunComplete_) {
            return true;
        }

        if (shouldLog) { 
            Log("Warmup wait: keyframes=" + std::to_string(warmupKeyframesDecoded_) + 
                " dryRun=" + (warmupDryRunComplete_ ? "yes" : "no")); 
            lastLog = std::chrono::steady_clock::now(); 
        }
        return false;
    }



    void UpdateBufferStability(size_t readyDepth)
    {
        if (pipelineState_ != PipelineState::Warmup)
            return;
        if (readyDepth >= tuning_.warmupBufferDepth) {
            if (bufferStableSince_ == std::chrono::steady_clock::time_point::min())
                bufferStableSince_ = std::chrono::steady_clock::now();
        } else {
            bufferStableSince_ = std::chrono::steady_clock::time_point::min();
        }
    }

    void RenderWarmupScreen()
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastWarmupScreen_ < std::chrono::milliseconds(32))
            return;
        presenter_.PresentWarmupScreen("warming up");
        lastWarmupScreen_ = now;
    }

    void RecordLatencySample(double recvToPresentMs)
    {
        latencySamplesMs_.push_back(recvToPresentMs);
        while (latencySamplesMs_.size() > tuning_.latencyWindow)
            latencySamplesMs_.pop_front();
    }

    double LatencyPercentile(double percentile) const
    {
        if (latencySamplesMs_.empty())
            return 0.0;
        std::vector<double> sorted(latencySamplesMs_.begin(), latencySamplesMs_.end());
        std::sort(sorted.begin(), sorted.end());
        const double rank = percentile * (sorted.size() - 1);
        const size_t idx = static_cast<size_t>(rank);
        return sorted[idx];
    }

    bool InitializeDecoderForCodec(uint16_t wireCodecId)
    {
        if (decoderInitialized_)
            return true;

        const mfxU32 codec = CodecFromWire(wireCodecId);
        if (!codec) {
            std::stringstream ss;
            ss << "Receiver: unsupported codec id " << wireCodecId << "; dropping frame";
            Log(ss.str());
            return false;
        }

        if (!decoder_.Initialize(presenter_.GetDevice(), codec)) {
            std::stringstream ss;
            ss << "Receiver: decoder init failed for codec id " << wireCodecId;
            Log(ss.str());
            return false;
        }

        decoderInitialized_ = true;
        decoderCodecId_ = codec;
        awaitingKeyframe_.store(true, std::memory_order_relaxed);

        std::stringstream ss;
        ss << "Receiver decoder initialized for codec id " << wireCodecId << " (mfx=0x" << std::hex << codec
           << std::dec << ")";
        Log(ss.str());
        return true;
    }

    bool FrameExistsLocked(uint32_t frameIdx) const
    {
        return std::any_of(frameQueue_.begin(), frameQueue_.end(), [frameIdx](const PendingFrame &frame) {
            return frame.frameIndex == frameIdx;
        });
    }
    static constexpr uint32_t kMaxFrameDrift = 120;  // Reduced from 240 to drop old frames faster

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    std::wstring windowClass_;
    std::unique_ptr<UdpFrameServer> udpServer;
    UdpListenConfig listenConfig_;
    ReceiverTuning tuning_;
    std::mutex queueMutex_;
    std::deque<PendingFrame> frameQueue_;
    std::mutex decodingQueueMutex_;
    std::deque<FrameTimestamps> decodingQueue_;
    QsvFrameDecoder decoder_;
    bool decoderInitialized_ = false;
    mfxU32 decoderCodecId_ = 0;
    VideoPresenter presenter_;
    std::atomic<bool> awaitingKeyframe_{true};
    bool hasSubmittedFrame_ = false;
    uint32_t lastSubmittedFrameIndex_ = 0;
    uint32_t lastRenderedFrameIndex_ = 0;
    std::atomic<uint64_t> framesEnqueued_{0};
    std::atomic<uint64_t> framesDequeued_{0};
    std::atomic<uint64_t> framesSubmitted_{0};
    std::atomic<uint64_t> decoderSubmitFailures_{0};
    std::atomic<uint64_t> framesPresentAttempts_{0};
    std::atomic<uint64_t> framesPresented_{0};
    std::atomic<uint64_t> presentationFailures_{0};
    std::atomic<uint64_t> framesDroppedBeforeKeyframe_{0};
    std::atomic<uint64_t> framesDroppedQueueLimit_{0};
    std::atomic<uint64_t> framesDroppedOutOfOrder_{0};
    std::atomic<uint64_t> framesDroppedDuplicate_{0};
    std::atomic<uint64_t> framesDroppedCatchUp_{0};
    std::atomic<uint64_t> framesDroppedLatencyBudget_{0};
    ComPtr<ID3D11Texture2D> lastRenderedTexture_;
    UINT lastRenderedWidth_ = 0;
    UINT lastRenderedHeight_ = 0;
    std::chrono::steady_clock::time_point lastStatusLog_{std::chrono::steady_clock::time_point::min()};
    UINT lastPresentedWidth_ = 0;
    UINT lastPresentedHeight_ = 0;
    std::ofstream perfLogFile_;
    PipelineState pipelineState_ = PipelineState::Booting;
    bool swapChainReady_ = false;
    bool warmupDryRunComplete_ = false;
    uint32_t warmupKeyframesDecoded_ = 0;
    std::chrono::steady_clock::time_point warmupStateStart_{std::chrono::steady_clock::time_point::min()};
    std::chrono::steady_clock::time_point bufferStableSince_{std::chrono::steady_clock::time_point::min()};
    std::chrono::steady_clock::time_point lastWarmupScreen_{std::chrono::steady_clock::time_point::min()};
    std::deque<double> latencySamplesMs_;
    std::atomic<uint64_t> jitterUnderflows_{0};
    std::atomic<uint64_t> jitterDrops_{0};
    size_t maxPendingFrames_ = 0;
    UdpFrameServer::Stats lastUdpStats_{};
    bool videoProcessorPrimed_ = false;
    std::chrono::steady_clock::time_point startTime_{std::chrono::steady_clock::now()};
    std::thread pumpThread_;
    std::condition_variable cv_;
    std::mutex cvMutex_;
    bool stopPump_ = false;

    // Render-Driven Architecture
    struct RenderSlot {
        QsvFrameDecoder::DecodedSurface surface;
        FrameTimestamps ts;
        bool isNew = false;
    };
    std::deque<RenderSlot> renderQueue_;
    std::mutex renderSlotMutex_;
    std::thread decodeOutputThread_;
    std::atomic<bool> stopDecodeOutput_{false};
    QsvFrameDecoder::DecodedSurface lastRenderedSurface_;
};

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
     
    logFile.open("receiver_log.txt", std::ios::out | std::ios::app);
    if (!logFile.is_open()) {
        MessageBox(NULL, L"Failed to open receiver_log.txt", L"Error", MB_OK);
        return -1;
    }
    EnsureConsole();
    
    // Set High Priority for the process
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    
    Log("Program started");
    auto args = CollectCommandLineArgs();
    ReceiverTuning tuning = LoadReceiverTuning(args);
    const bool decodeMode = std::find(args.begin(), args.end(), std::wstring(L"--decode")) != args.end();
    if (decodeMode) {
        std::string inputFile = "C:\\Codes\\Codes\\Codes\\x64\\Debug\\capture_AV1_20251216_175943.av1";
        return RunDecodeTest(inputFile) ? 0 : 1;
    }

    UdpListenConfig listenConfig = DetermineUdpListenConfig(args);
    ReceiverApp app(hInstance, std::move(listenConfig), tuning);
    if (!app.Initialize()) {
        MessageBox(NULL, L"Failed to initialize ReceiverApp", L"Error", MB_OK);
        return -1;
    }
    return app.Run();
}

bool RunDecodeTest(const std::string &inputFile)
{
    MessageBoxA(NULL, ("Starting AV1 decode test with file: " + inputFile).c_str(), "Test", MB_OK);

    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &d3dDevice, &featureLevel, &d3dContext);
    if (FAILED(hr)) {
        MessageBoxA(NULL, "Failed to create D3D11 device", "Error", MB_OK);
        return false;
    }

    mfxLoader loader = MFXLoad();
    if (!loader) {
        MessageBoxA(NULL, "Failed to load VPL", "Error", MB_OK);
        return false;
    }

    mfxConfig config = MFXCreateConfig(loader);
    if (!config) {
        MessageBoxA(NULL, "Failed to create config", "Error", MB_OK);
        MFXUnload(loader);
        return false;
    }
    mfxVariant variant = {};
    variant.Type = MFX_VARIANT_TYPE_U32;
    variant.Data.U32 = MFX_IMPL_TYPE_HARDWARE;
    mfxStatus configSts = MFXSetConfigFilterProperty(config, (mfxU8 *)"mfxImplDescription.Impl", variant);
    if (configSts != MFX_ERR_NONE) {
        MessageBoxA(NULL, "Failed to set hardware config", "Error", MB_OK);
    }

    mfxSession session = nullptr;
    mfxStatus sts = MFXCreateSession(loader, 0, &session);
    if (sts != MFX_ERR_NONE) {
        MessageBoxA(NULL, "Failed to create session", "Error", MB_OK);
        MFXUnload(loader);
        return false;
    }

    sts = MFXVideoCORE_SetHandle(session, MFX_HANDLE_D3D11_DEVICE, d3dDevice.Get());
    if (sts != MFX_ERR_NONE) {
        MessageBoxA(NULL, "Failed to set D3D11 handle", "Error", MB_OK);
        MFXClose(session);
        MFXUnload(loader);
        return false;
    }

    mfxVideoParam params = {};
    params.mfx.CodecId = MFX_CODEC_AV1;
    params.IOPattern = MFX_IOPATTERN_OUT_VIDEO_MEMORY;
    sts = MFXVideoDECODE_Init(session, &params);
    if (sts != MFX_ERR_NONE) {
        std::string msg = "Failed to init decoder: " + std::to_string(sts);
        if (sts == MFX_ERR_UNSUPPORTED)
            msg += " AV1 hardware decoding not supported";
        MessageBoxA(NULL, msg.c_str(), "Error", MB_OK);
        MFXClose(session);
        MFXUnload(loader);
        return false;
    }

    MessageBoxA(NULL, "AV1 decoder initialized successfully!", "Success", MB_OK);
    MFXVideoDECODE_Close(session);
    MFXClose(session);
    MFXUnload(loader);
    return true;
}

int main()
{
    logFile.open("receiver_log.txt", std::ios::out | std::ios::app);
    if (!logFile.is_open()) {
        return -1;
    }
    EnsureConsole();
    Log("Program started");
    auto listenConfig = ReadListenConfig();
    if (!listenConfig) {
        Log("Failed to read listen config");
        return -1;
    }

    auto args = CollectCommandLineArgs();
    ReceiverTuning tuning = LoadReceiverTuning(args);
    ReceiverApp app(GetModuleHandle(nullptr), *listenConfig, tuning);
    if (!app.Initialize()) {
        return -1;
    }
    int result = app.Run();
    return result;
}
