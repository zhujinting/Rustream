#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "ReceiverApp.h"
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <deque>
#include <iomanip>
#include <functional>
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

#pragma comment(lib, "Ws2_32.lib")

using Microsoft::WRL::ComPtr;

extern void Log(const std::string &message);
extern void LogHr(const char *label, HRESULT hr);

namespace receiver {
namespace {
constexpr UINT kIntelVendorId = 0x8086;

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

std::string DescribeLuid(const LUID &luid)
{
    std::ostringstream ss;
    ss << "0x" << std::hex << std::setfill('0') << std::setw(8) << static_cast<uint32_t>(luid.HighPart)
       << std::setw(8) << static_cast<uint32_t>(luid.LowPart);
    return ss.str();
}

template <typename T> void SafeRelease(T **ptr)
{
    if (ptr && *ptr) {
        (*ptr)->Release();
        *ptr = nullptr;
    }
}

ID3D11Device *g_device = nullptr;
ID3D11DeviceContext *g_context = nullptr;
IDXGISwapChain *g_swapChain = nullptr;
ID3D11RenderTargetView *g_renderTarget = nullptr;
ComPtr<ID3D11Texture2D> g_backBuffer;
ComPtr<ID3D11VideoDevice> g_videoDevice;
ComPtr<ID3D11VideoContext> g_videoContext;
ComPtr<ID3D11VideoProcessorEnumerator> g_videoEnumerator;
ComPtr<ID3D11VideoProcessor> g_videoProcessor;
UINT g_videoProcessorWidth = 0;
UINT g_videoProcessorHeight = 0;

constexpr uint32_t kMagic = 0x55445031;
constexpr size_t kMaxPacketBytes = 2048;

#pragma pack(push, 1)
struct PacketHeader {
    uint32_t magic;
    uint32_t frameIndex;
    uint16_t chunkIndex;
    uint16_t chunkCount;
    uint32_t payloadBytes;
    uint16_t codecId;
    uint16_t flags;
};
#pragma pack(pop)

struct FrameAssembly {
    uint32_t frameIndex = 0;
    uint16_t chunkCount = 0;
    uint16_t codecId = 0;
    std::vector<std::vector<uint8_t>> chunks;
    std::vector<bool> received;
    uint16_t receivedCount = 0;
    std::chrono::steady_clock::time_point lastUpdate;
};

struct ListenConfig {
    std::string address = "0.0.0.0";
    uint16_t port = 5000;
};

std::optional<ListenConfig> ReadListenConfig()
{
    ListenConfig cfg;
    if (wchar_t *env = _wgetenv(L"GAMETEST_UDP_LISTEN")) {
        std::wstring raw(env);
        if (raw.empty())
            return cfg;
        const size_t colon = raw.find(L':');
        if (colon == std::wstring::npos)
            return std::nullopt;
        std::wstring host = raw.substr(0, colon);
        std::wstring portStr = raw.substr(colon + 1);
        int portVal = _wtoi(portStr.c_str());
        if (portVal <= 0 || portVal > 65535)
            return std::nullopt;
        cfg.address.assign(host.begin(), host.end());
        cfg.port = static_cast<uint16_t>(portVal);
    }
    return cfg;
}

bool CreateDeviceAndSwapChain(HWND hwnd)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    DXGI_SWAP_CHAIN_DESC desc = {};
    desc.BufferCount = 2;
    desc.BufferDesc.Width = 1280;
    desc.BufferDesc.Height = 720;
    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = hwnd;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        LogHr("CreateDXGIFactory1", hr);
        return false;
    }

    // Check for tearing support
    BOOL tearingSupported = FALSE;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory.As(&factory5))) {
        factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearingSupported, sizeof(tearingSupported));
    }
    if (tearingSupported) {
        desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    if (FAILED(hr)) {
        LogHr("CreateDXGIFactory1", hr);
        return false;
    }

    ComPtr<IDXGIAdapter1> intelAdapter;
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
        std::string adapterText = DescribeAdapter(candidate.Get());
        std::string luidText = DescribeLuid(desc1.AdapterLuid);
        Log("Receiver detected adapter: " + adapterText + " LUID=" + luidText);
        if (desc1.VendorId == kIntelVendorId && !intelAdapter) {
            intelAdapter = candidate;
            Log("Receiver stored Intel adapter candidate LUID=" + luidText);
        } else if (!fallbackAdapter) {
            fallbackAdapter = candidate;
            Log("Receiver stored fallback adapter LUID=" + luidText);
        }
    }

    ComPtr<IDXGIAdapter1> chosenAdapter = intelAdapter ? intelAdapter : fallbackAdapter;
    if (!chosenAdapter) {
        Log("Receiver failed to find a hardware DXGI adapter for D3D11 initialization.");
        return false;
    }

    DXGI_ADAPTER_DESC1 chosenDesc = {};
    chosenAdapter->GetDesc1(&chosenDesc);
    Log("Receiver using adapter: " + DescribeAdapter(chosenAdapter.Get()) + " LUID=" + DescribeLuid(chosenDesc.AdapterLuid) +
        (chosenDesc.VendorId == kIntelVendorId ? " (intel-preferred)" : " (fallback)"));

    D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_11_0;

    hr = D3D11CreateDeviceAndSwapChain(chosenAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, requested,
                                       _countof(requested), D3D11_SDK_VERSION, &desc, &g_swapChain, &g_device, &actual,
                                       &g_context);
    if (FAILED(hr)) {
        LogHr("D3D11CreateDeviceAndSwapChain", hr);
        return false;
    }

    hr = g_swapChain->GetBuffer(0, IID_PPV_ARGS(&g_backBuffer));
    if (FAILED(hr)) {
        LogHr("IDXGISwapChain::GetBuffer", hr);
        return false;
    }

    hr = g_device->CreateRenderTargetView(g_backBuffer.Get(), nullptr, &g_renderTarget);
    if (FAILED(hr)) {
        LogHr("ID3D11Device::CreateRenderTargetView", hr);
        return false;
    }

    g_context->OMSetRenderTargets(1, &g_renderTarget, nullptr);

    D3D11_VIEWPORT vp = {};
    vp.Width = static_cast<float>(desc.BufferDesc.Width);
    vp.Height = static_cast<float>(desc.BufferDesc.Height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g_context->RSSetViewports(1, &vp);

    if (FAILED(g_device->QueryInterface(IID_PPV_ARGS(&g_videoDevice)))) {
        Log("Receiver failed to acquire ID3D11VideoDevice");
        return false;
    }
    if (FAILED(g_context->QueryInterface(IID_PPV_ARGS(&g_videoContext)))) {
        Log("Receiver failed to acquire ID3D11VideoContext");
        return false;
    }

    return true;
}

bool ResizeSwapChain(UINT width, UINT height)
{
    if (!g_swapChain)
        return false;

    SafeRelease(&g_renderTarget);
    g_backBuffer.Reset();

    HRESULT hr = g_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
        LogHr("IDXGISwapChain::ResizeBuffers", hr);
        return false;
    }

    hr = g_swapChain->GetBuffer(0, IID_PPV_ARGS(&g_backBuffer));
    if (FAILED(hr)) {
        LogHr("IDXGISwapChain::GetBuffer", hr);
        return false;
    }

    hr = g_device->CreateRenderTargetView(g_backBuffer.Get(), nullptr, &g_renderTarget);
    if (FAILED(hr)) {
        LogHr("ID3D11Device::CreateRenderTargetView", hr);
        return false;
    }

    g_context->OMSetRenderTargets(1, &g_renderTarget, nullptr);

    D3D11_VIEWPORT vp = {};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g_context->RSSetViewports(1, &vp);

    g_videoProcessor.Reset();
    g_videoEnumerator.Reset();
    g_videoProcessorWidth = 0;
    g_videoProcessorHeight = 0;

    return true;
}

bool EnsureSwapChainSize(UINT width, UINT height)
{
    if (!g_backBuffer)
        return ResizeSwapChain(width, height);
    D3D11_TEXTURE2D_DESC desc = {};
    g_backBuffer->GetDesc(&desc);
    if (desc.Width == width && desc.Height == height)
        return true;
    return ResizeSwapChain(width, height);
}

bool EnsureVideoProcessor(UINT width, UINT height)
{
    if (!g_device || !g_videoDevice || !g_videoContext)
        return false;
    if (g_videoProcessor && g_videoProcessorWidth == width && g_videoProcessorHeight == height)
        return true;

    g_videoProcessor.Reset();
    g_videoEnumerator.Reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputWidth = width;
    contentDesc.InputHeight = height;
    contentDesc.OutputWidth = width;
    contentDesc.OutputHeight = height;
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = g_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &g_videoEnumerator);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessorEnumerator", hr);
        return false;
    }

    hr = g_videoDevice->CreateVideoProcessor(g_videoEnumerator.Get(), 0, &g_videoProcessor);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessor", hr);
        return false;
    }

    g_videoProcessorWidth = width;
    g_videoProcessorHeight = height;
    return true;
}

bool ConvertNv12ToBackBuffer(ID3D11Texture2D *nv12Tex, UINT width, UINT height)
{
    Log("Surface " + std::to_string(width) + " x " + std::to_string(height));
    if (!nv12Tex || !g_backBuffer)
        return false;
    if (!EnsureSwapChainSize(width, height))
        return false;
    if (!EnsureVideoProcessor(width, height))
        return false;

    ComPtr<ID3D11VideoProcessorInputView> inputView;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    HRESULT hr = g_videoDevice->CreateVideoProcessorInputView(nv12Tex, g_videoEnumerator.Get(), &inputDesc, &inputView);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessorInputView", hr);
        return false;
    }

    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
    outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    hr = g_videoDevice->CreateVideoProcessorOutputView(g_backBuffer.Get(), g_videoEnumerator.Get(), &outputDesc,
                                                       &outputView);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessorOutputView", hr);
        return false;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();

    hr = g_videoContext->VideoProcessorBlt(g_videoProcessor.Get(), outputView.Get(), 0, 1, &stream);
    if (FAILED(hr)) {
        LogHr("VideoProcessorBlt", hr);
        return false;
    }

    return true;
}

void PresentFrame()
{
    if (!g_swapChain)
        return;
    HRESULT hr = g_swapChain->Present(1, 0);
    if (FAILED(hr))
        LogHr("IDXGISwapChain::Present", hr);
}

void CleanupDevice()
{
    g_videoProcessor.Reset();
    g_videoEnumerator.Reset();
    g_videoContext.Reset();
    g_videoDevice.Reset();
    g_backBuffer.Reset();
    SafeRelease(&g_renderTarget);
    if (g_context)
        g_context->ClearState();
    SafeRelease(&g_swapChain);
    SafeRelease(&g_context);
    SafeRelease(&g_device);
}

class UdpFrameServer {
public:
    using FrameCallback = std::function<void(uint16_t codecId, uint32_t frameIndex, std::vector<uint8_t> &&data)>;

    ~UdpFrameServer() { Stop(); }

    bool Start(FrameCallback callback)
    {
        if (running_.load())
            return false;

        auto cfg = ReadListenConfig();
        if (!cfg) {
            Log("Invalid GAMETEST_UDP_LISTEN; expected ip:port");
            return false;
        }

        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            Log("WSAStartup failed");
            return false;
        }
        wsaInitialized_ = true;

        socket_ = socket(AF_INET, SOCK_DGRAM, 0);
        if (socket_ == INVALID_SOCKET) {
            Log("socket() failed");
            WSACleanup();
            wsaInitialized_ = false;
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(cfg->port);
        if (inet_pton(AF_INET, cfg->address.c_str(), &addr.sin_addr) != 1) {
            Log("inet_pton failed for listener address");
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
            WSACleanup();
            wsaInitialized_ = false;
            return false;
        }

        if (bind(socket_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            Log("bind() failed");
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
            WSACleanup();
            wsaInitialized_ = false;
            return false;
        }

        callback_ = std::move(callback);
        running_.store(true);
        thread_ = std::thread(&UdpFrameServer::ThreadProc, this);
        std::ostringstream oss;
        oss << "Listening on " << cfg->address << ':' << cfg->port;
        Log(oss.str());
        return true;
    }

    void Stop()
    {
        running_.store(false);
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
        }
        if (thread_.joinable())
            thread_.join();
        if (wsaInitialized_) {
            WSACleanup();
            wsaInitialized_ = false;
        }
    }

private:
    void ThreadProc()
    {
        std::vector<uint8_t> buffer(kMaxPacketBytes);
        while (running_.load()) {
            sockaddr_in remote{};
            int remoteLen = sizeof(remote);
            int bytes = recvfrom(socket_, reinterpret_cast<char *>(buffer.data()), static_cast<int>(buffer.size()), 0,
                                 reinterpret_cast<sockaddr *>(&remote), &remoteLen);
            if (bytes == SOCKET_ERROR) {
                int err = WSAGetLastError();
                if (!running_.load() && (err == WSAEINTR || err == WSAENOTSOCK))
                    break;
                if (err == WSAEINTR)
                    continue;
                std::ostringstream oss;
                oss << "recvfrom failed err=" << err;
                Log(oss.str());
                break;
            }
            if (bytes < static_cast<int>(sizeof(PacketHeader)))
                continue;
            HandlePacket(buffer.data(), static_cast<size_t>(bytes));
            CleanupExpiredFrames();
        }
    }

    void HandlePacket(const uint8_t *data, size_t length)
    {
        const PacketHeader *netHeader = reinterpret_cast<const PacketHeader *>(data);
        if (ntohl(netHeader->magic) != kMagic)
            return;

        PacketHeader header = {};
        header.frameIndex = ntohl(netHeader->frameIndex);
        header.chunkIndex = ntohs(netHeader->chunkIndex);
        header.chunkCount = ntohs(netHeader->chunkCount);
        header.payloadBytes = ntohl(netHeader->payloadBytes);
        header.codecId = ntohs(netHeader->codecId);

        if (header.chunkCount == 0 || header.chunkIndex >= header.chunkCount)
            return;

        const size_t headerSize = sizeof(PacketHeader);
        if (length < headerSize + header.payloadBytes)
            return;

        std::unique_lock<std::mutex> lock(mutex_);
        auto &assembly = frames_[header.frameIndex];
        if (assembly.received.empty()) {
            assembly.frameIndex = header.frameIndex;
            assembly.chunkCount = header.chunkCount;
            assembly.codecId = header.codecId;
            assembly.chunks.resize(header.chunkCount);
            assembly.received.assign(header.chunkCount, false);
        }

        if (header.chunkCount != assembly.chunkCount)
            return;
        if (assembly.received[header.chunkIndex])
            return;

        auto &chunk = assembly.chunks[header.chunkIndex];
        chunk.assign(data + headerSize, data + headerSize + header.payloadBytes);
        assembly.received[header.chunkIndex] = true;
        assembly.receivedCount++;
        assembly.lastUpdate = std::chrono::steady_clock::now();

        if (assembly.receivedCount == assembly.chunkCount) {
            auto payload = AssembleFrame(assembly);
            uint16_t codec = assembly.codecId;
            uint32_t index = assembly.frameIndex;
            frames_.erase(header.frameIndex);
            lock.unlock();
            if (callback_)
                callback_(codec, index, std::move(payload));
        }
    }

    std::vector<uint8_t> AssembleFrame(const FrameAssembly &assembly)
    {
        size_t total = 0;
        for (const auto &chunk : assembly.chunks)
            total += chunk.size();
        std::vector<uint8_t> frame;
        frame.reserve(total);
        for (const auto &chunk : assembly.chunks)
            frame.insert(frame.end(), chunk.begin(), chunk.end());
        return frame;
    }

    void CleanupExpiredFrames()
    {
        const auto now = std::chrono::steady_clock::now();
        const auto timeout = std::chrono::seconds(2);
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = frames_.begin(); it != frames_.end();) {
            if (it->second.receivedCount == 0)
                it->second.lastUpdate = now;
            if (now - it->second.lastUpdate > timeout) {
                std::ostringstream oss;
                oss << "Discarding incomplete frame " << it->first;
                Log(oss.str());
                it = frames_.erase(it);
            } else {
                ++it;
            }
        }
    }

    SOCKET socket_ = INVALID_SOCKET;
    std::thread thread_;
    std::atomic<bool> running_{false};
    FrameCallback callback_;
    bool wsaInitialized_ = false;
    std::mutex mutex_;
    std::unordered_map<uint32_t, FrameAssembly> frames_;
};

mfxU32 CodecFromWire(uint16_t id)
{
    switch (id) {
    case 1:
        return MFX_CODEC_AVC;
    case 2:
        return MFX_CODEC_HEVC;
    case 3:
        return MFX_CODEC_AV1;
    default:
        return 0;
    }
}

struct PendingFrame {
    uint16_t codecId = 0;
    uint32_t frameIndex = 0;
    std::vector<uint8_t> payload;
};

class ReceiverApp {
public:
    explicit ReceiverApp(HINSTANCE instance)
        : hInstance_(instance)
    {
    }

    ~ReceiverApp() { Shutdown(); }

    bool Initialize()
    {
        if (!CreateMainWindow())
            return false;
        if (!CreateDeviceAndSwapChain(hwnd_))
            return false;
        udpServer_ = std::make_unique<UdpFrameServer>();
        auto callback = [this](uint16_t codec, uint32_t frameIdx, std::vector<uint8_t> &&bytes) {
            EnqueueFrame(codec, frameIdx, std::move(bytes));
        };
        if (!udpServer_->Start(callback))
            return false;
        ShowWindow(hwnd_, SW_SHOWDEFAULT);
        UpdateWindow(hwnd_);
        return true;
    }

    int Run()
    {
        MSG msg = {};
        while (msg.message != WM_QUIT) {
            if (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
                continue;
            }
            PumpIncomingFrames();
            DrainDecoder();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Shutdown();
        return static_cast<int>(msg.wParam);
    }

private:
    void Shutdown()
    {
        if (udpServer_) {
            udpServer_->Stop();
            udpServer_.reset();
        }
        decoder_.Shutdown();
        CleanupDevice();
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        if (!windowClass_.empty()) {
            UnregisterClass(windowClass_.c_str(), hInstance_);
            windowClass_.clear();
        }
    }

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

        RECT wr = {0, 0, 3840, 2400};
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        int windowWidth = wr.right - wr.left;
        int windowHeight = wr.bottom - wr.top;

        hwnd_ = CreateWindow(windowClass_.c_str(), L"GameTest Receiver", WS_OVERLAPPEDWINDOW, 200, 200, windowWidth, windowHeight,
                             nullptr, nullptr, hInstance_, this);
        return hwnd_ != nullptr;
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE) {
            auto *cs = reinterpret_cast<CREATESTRUCT *>(lParam);
            auto *self = reinterpret_cast<ReceiverApp *>(cs->lpCreateParams);
            SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else if (msg == WM_SIZE && wParam != SIZE_MINIMIZED && g_swapChain) {
            const UINT width = LOWORD(lParam);
            const UINT height = HIWORD(lParam);
            EnsureSwapChainSize(width, height);
        }

        switch (msg) {
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProc(hwnd, msg, wParam, lParam);
        }
    }

    void EnqueueFrame(uint16_t codecId, uint32_t frameIdx, std::vector<uint8_t> &&payload)
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        frameQueue_.push_back(PendingFrame{codecId, frameIdx, std::move(payload)});
    }

    void PumpIncomingFrames()
    {
        std::deque<PendingFrame> local;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (frameQueue_.empty())
                return;
            local.swap(frameQueue_);
        }

        for (auto &frame : local) {
            if (!decoderInitialized_) {
                mfxU32 codec = CodecFromWire(frame.codecId ? frame.codecId : 3);
                if (!codec) {
                    Log("Receiver got unsupported codec id; dropping frame");
                    continue;
                }
                if (!decoder_.Initialize(g_device, codec)) {
                    Log("Receiver failed to initialize QSV decoder");
                    return;
                }
                decoderInitialized_ = true;
                std::ostringstream oss;
                oss << "Receiver decoder initialized for codecId=" << codec;
                Log(oss.str());
            }
            decoder_.SubmitFrame(frame.payload.data(), frame.payload.size());
        }
    }

    void DrainDecoder()
    {
        if (!decoderInitialized_)
            return;

        bool presented = false;
        while (true) {
            QsvFrameDecoder::DecodedSurface surface;
            if (!decoder_.AcquireSurface(surface))
                break;
            if (surface.texture) {
                if (ConvertNv12ToBackBuffer(surface.texture.Get(), surface.width, surface.height)) {
                    PresentFrame();
                    presented = true;
                }
            }
            decoder_.ReleaseSurface(surface.surface);
        }

        if (!presented)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    std::wstring windowClass_;
    std::unique_ptr<UdpFrameServer> udpServer_;
    std::mutex queueMutex_;
    std::deque<PendingFrame> frameQueue_;
    QsvFrameDecoder decoder_;
    bool decoderInitialized_ = false;
};
} // namespace
} // namespace receiver

int RunReceiverApp(HINSTANCE instance, int nCmdShow)
{
    (void)nCmdShow; // Receiver always uses SW_SHOWDEFAULT internally
    receiver::ReceiverApp app(instance);
    if (!app.Initialize())
        return -1;
    return app.Run();
}
