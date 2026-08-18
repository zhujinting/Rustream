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

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "../GameTest/ObsQsvEncoder.h"
#include "../GameTest/qsv_port/common_directx11.h"
#include "../GameTestReceiver/QsvFrameDecoder.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

namespace {

void EnsureConsole()
{
    static bool initialized = false;
    if (initialized)
        return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS))
        AllocConsole();
    FILE *dummy = nullptr;
    freopen_s(&dummy, "CONOUT$", "w", stdout);
    freopen_s(&dummy, "CONOUT$", "w", stderr);
    initialized = true;
}

void Log(const std::string &message)
{
    EnsureConsole();
    std::cout << message << std::endl;
}

void LogHr(const char *label, HRESULT hr)
{
    std::ostringstream ss;
    ss << label << " failed: hr=0x" << std::hex << hr;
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

template <typename T> void SafeRelease(T **ptr)
{
    if (ptr && *ptr) {
        (*ptr)->Release();
        *ptr = nullptr;
    }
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
    double decodeMs = 0.0;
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

struct EncoderSurface {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
};

class GameLoopApp {
public:
    bool Initialize(HINSTANCE instance, int nCmdShow);
    int Run();

private:
    bool CreateMainWindow(HINSTANCE instance, int nCmdShow);
    bool InitDeviceResources();
    bool InitDuplication();
    bool InitEncoder();
    bool InitDecoder();
    bool EnsureEncoderResources(UINT width, UINT height);
    bool EnsureEncodeVideoProcessor(UINT width, UINT height);
    bool EnsurePresentPipeline(UINT width, UINT height);
    bool ConvertToNv12(ID3D11Texture2D *src, ID3D11Texture2D **nv12Out);
    bool ProcessFrame();
    void DrainDecoder(FrameStageTimings &timings);
    void PresentDecodedSurface(QsvFrameDecoder::DecodedSurface &surface);
    void LogFrameStats(const FrameStageTimings &timings, uint64_t frameIndex, size_t bytes) const;
    void Cleanup();

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

private:
    HWND hwnd_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain> swapChain_;
    ComPtr<ID3D11RenderTargetView> renderTarget_;
    ComPtr<ID3D11Texture2D> backBuffer_;

    ComPtr<IDXGIOutputDuplication> duplication_;
    UINT outputWidth_ = 0;
    UINT outputHeight_ = 0;

    ObsQsvEncoder encoder_;
    QsvFrameDecoder decoder_;

    std::vector<EncoderSurface> encoderSurfaces_;
    size_t encoderSurfaceIndex_ = 0;

    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> encodeEnumerator_;
    ComPtr<ID3D11VideoProcessor> encodeProcessor_;

    ComPtr<ID3D11VideoProcessorEnumerator> presentEnumerator_;
    ComPtr<ID3D11VideoProcessor> presentProcessor_;

    std::vector<uint8_t> bitstream_;
    uint64_t nextPts90k_ = 0;
    uint64_t lastFrameIndex_ = 0;
    UINT targetFps_ = 60;
};

bool GameLoopApp::CreateMainWindow(HINSTANCE instance, int nCmdShow)
{
    WNDCLASSEX wc = {sizeof(WNDCLASSEX)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
        GameLoopApp *self = reinterpret_cast<GameLoopApp *>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto *cs = reinterpret_cast<CREATESTRUCT *>(lParam);
            SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProc(hwnd, msg, wParam, lParam);
        }
        if (self)
            return self->HandleMessage(hwnd, msg, wParam, lParam);
        return DefWindowProc(hwnd, msg, wParam, lParam);
    };
    wc.hInstance = instance;
    wc.lpszClassName = L"GameLoopTestWindow";

    if (!RegisterClassEx(&wc))
        return false;

    hwnd_ = CreateWindow(wc.lpszClassName,
                         L"GameLoopTest",
                         WS_OVERLAPPEDWINDOW,
                         CW_USEDEFAULT,
                         CW_USEDEFAULT,
                         1280,
                         720,
                         nullptr,
                         nullptr,
                         instance,
                         this);
    if (!hwnd_)
        return false;

    ShowWindow(hwnd_, nCmdShow);
    return true;
}

bool GameLoopApp::InitDeviceResources()
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        LogHr("CreateDXGIFactory1", hr);
        return false;
    }

    ComPtr<IDXGIAdapter1> chosenAdapter;
    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(idx, &candidate) == DXGI_ERROR_NOT_FOUND)
            break;
        DXGI_ADAPTER_DESC1 desc = {};
        candidate->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;
        if (!chosenAdapter || desc.VendorId == 0x8086)
            chosenAdapter = candidate;
        Log("Adapter candidate: " + DescribeAdapter(candidate.Get()));
    }

    if (!chosenAdapter) {
        Log("Failed to locate hardware adapter.");
        return false;
    }

    DXGI_SWAP_CHAIN_DESC swapDesc = {};
    swapDesc.BufferCount = 2;
    swapDesc.BufferDesc.Width = 1280;
    swapDesc.BufferDesc.Height = 720;
    swapDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.OutputWindow = hwnd_;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.Windowed = TRUE;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_11_0;

    hr = D3D11CreateDeviceAndSwapChain(chosenAdapter.Get(),
                                       D3D_DRIVER_TYPE_UNKNOWN,
                                       nullptr,
                                       flags,
                                       requested,
                                       _countof(requested),
                                       D3D11_SDK_VERSION,
                                       &swapDesc,
                                       &swapChain_,
                                       &device_,
                                       &actual,
                                       &context_);
    if (FAILED(hr)) {
        LogHr("D3D11CreateDeviceAndSwapChain", hr);
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) {
        LogHr("IDXGISwapChain::GetBuffer", hr);
        return false;
    }
    backBuffer_ = backBuffer;

    hr = device_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &renderTarget_);
    if (FAILED(hr)) {
        LogHr("ID3D11Device::CreateRenderTargetView", hr);
        return false;
    }

    D3D11_VIEWPORT vp = {};
    vp.Width = 1280.0f;
    vp.Height = 720.0f;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);

    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice_)))) {
        Log("Failed to QueryInterface ID3D11VideoDevice");
        return false;
    }
    if (FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext_)))) {
        Log("Failed to QueryInterface ID3D11VideoContext");
        return false;
    }

    return true;
}

bool GameLoopApp::InitDuplication()
{
    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = device_->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
    if (FAILED(hr)) {
        LogHr("QueryInterface(IDXGIDevice)", hr);
        return false;
    }

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) {
        LogHr("IDXGIDevice::GetAdapter", hr);
        return false;
    }

    ComPtr<IDXGIOutput> output;
    hr = adapter->EnumOutputs(0, &output);
    if (FAILED(hr)) {
        LogHr("IDXGIAdapter::EnumOutputs", hr);
        return false;
    }

    ComPtr<IDXGIOutput1> output1;
    hr = output->QueryInterface(IID_PPV_ARGS(&output1));
    if (FAILED(hr)) {
        LogHr("QueryInterface(IDXGIOutput1)", hr);
        return false;
    }

    hr = output1->DuplicateOutput(device_.Get(), &duplication_);
    if (FAILED(hr)) {
        LogHr("IDXGIOutput1::DuplicateOutput", hr);
        return false;
    }

    DXGI_OUTPUT_DESC desc = {};
    output->GetDesc(&desc);
    outputWidth_ = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
    outputHeight_ = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;

    std::wstringstream wname;
    wname << desc.DeviceName;
    Log("Duplication ready for " + WideToUtf8(wname.str()) + " " + std::to_string(outputWidth_) + "x" +
        std::to_string(outputHeight_));

    return true;
}

bool GameLoopApp::InitEncoder()
{
    if (!encoder_.Initialize(outputWidth_, outputHeight_, targetFps_, false, 8000, false)) {
        Log("ObsQsvEncoder initialization failed.");
        return false;
    }

    QsvPortSetExternalD3D11Device(device_.Get(), context_.Get());
    return true;
}

bool GameLoopApp::InitDecoder()
{
    if (!decoder_.Initialize(device_.Get(), MFX_CODEC_AV1)) {
        Log("Decoder initialization failed.");
        return false;
    }
    return true;
}

bool GameLoopApp::EnsureEncodeVideoProcessor(UINT width, UINT height)
{
    if (encodeProcessor_ && encodeEnumerator_) {
        if (width == outputWidth_ && height == outputHeight_)
            return true;
    }

    encodeProcessor_.Reset();
    encodeEnumerator_.Reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputWidth = width;
    contentDesc.InputHeight = height;
    contentDesc.OutputWidth = width;
    contentDesc.OutputHeight = height;
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&contentDesc, &encodeEnumerator_);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessorEnumerator", hr);
        return false;
    }

    hr = videoDevice_->CreateVideoProcessor(encodeEnumerator_.Get(), 0, &encodeProcessor_);
    if (FAILED(hr)) {
        LogHr("CreateVideoProcessor", hr);
        return false;
    }

    return true;
}

bool GameLoopApp::EnsureEncoderResources(UINT width, UINT height)
{
    if (!encoderSurfaces_.empty()) {
        D3D11_TEXTURE2D_DESC desc = {};
        encoderSurfaces_[0].texture->GetDesc(&desc);
        if (desc.Width == width && desc.Height == height)
            return true;
        encoderSurfaces_.clear();
        encoderSurfaceIndex_ = 0;
    }

    if (!EnsureEncodeVideoProcessor(width, height))
        return false;

    D3D11_TEXTURE2D_DESC nv12Desc = {};
    nv12Desc.Width = width;
    nv12Desc.Height = height;
    nv12Desc.MipLevels = 1;
    nv12Desc.ArraySize = 1;
    nv12Desc.Format = DXGI_FORMAT_NV12;
    nv12Desc.SampleDesc.Count = 1;
    nv12Desc.Usage = D3D11_USAGE_DEFAULT;
    nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DECODER;

    encoderSurfaces_.resize(4);
    for (auto &surface : encoderSurfaces_) {
        if (FAILED(device_->CreateTexture2D(&nv12Desc, nullptr, &surface.texture))) {
            Log("Failed to create NV12 surface for encoder.");
            return false;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc = {};
        ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(videoDevice_->CreateVideoProcessorOutputView(surface.texture.Get(),
                                                                encodeEnumerator_.Get(),
                                                                &ovDesc,
                                                                &surface.outputView))) {
            Log("Failed to create output view for encoder surface.");
            return false;
        }
    }

    return true;
}

bool GameLoopApp::ConvertToNv12(ID3D11Texture2D *src, ID3D11Texture2D **nv12Out)
{
    if (!src || !nv12Out)
        return false;
    *nv12Out = nullptr;

    D3D11_TEXTURE2D_DESC srcDesc = {};
    src->GetDesc(&srcDesc);
    if (!EnsureEncoderResources(srcDesc.Width, srcDesc.Height))
        return false;

    EncoderSurface &surface = encoderSurfaces_[encoderSurfaceIndex_];
    encoderSurfaceIndex_ = (encoderSurfaceIndex_ + 1) % encoderSurfaces_.size();

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;

    ComPtr<ID3D11VideoProcessorInputView> inputView;
    if (FAILED(videoDevice_->CreateVideoProcessorInputView(src,
                                                           encodeEnumerator_.Get(),
                                                           &inputDesc,
                                                           &inputView))) {
        Log("Failed to create video processor input view for capture texture.");
        return false;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();

    if (FAILED(videoContext_->VideoProcessorBlt(encodeProcessor_.Get(),
                                                surface.outputView.Get(),
                                                0,
                                                1,
                                                &stream))) {
        Log("VideoProcessorBlt failed during capture conversion.");
        return false;
    }

    *nv12Out = surface.texture.Get();
    return true;
}

bool GameLoopApp::EnsurePresentPipeline(UINT width, UINT height)
{
    if (presentProcessor_ && presentEnumerator_) {
        D3D11_TEXTURE2D_DESC desc = {};
        backBuffer_->GetDesc(&desc);
        if (desc.Width == width && desc.Height == height)
            return true;
    }

    SafeRelease(renderTarget_.GetAddressOf());
    backBuffer_.Reset();
    if (FAILED(swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
        Log("Failed to resize swap chain.");
        return false;
    }
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_)))) {
        Log("Failed to fetch swap chain buffer after resize.");
        return false;
    }
    if (FAILED(device_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &renderTarget_))) {
        Log("Failed to recreate render target view after resize.");
        return false;
    }
    D3D11_VIEWPORT vp = {};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);

    presentProcessor_.Reset();
    presentEnumerator_.Reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
    contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDesc.InputWidth = width;
    contentDesc.InputHeight = height;
    contentDesc.OutputWidth = width;
    contentDesc.OutputHeight = height;
    contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    if (FAILED(videoDevice_->CreateVideoProcessorEnumerator(&contentDesc, &presentEnumerator_))) {
        Log("Failed to create playback enumerator.");
        return false;
    }
    if (FAILED(videoDevice_->CreateVideoProcessor(presentEnumerator_.Get(), 0, &presentProcessor_))) {
        Log("Failed to create playback processor.");
        return false;
    }
    return true;
}

void GameLoopApp::PresentDecodedSurface(QsvFrameDecoder::DecodedSurface &surface)
{
    if (!surface.texture)
        return;

    if (!EnsurePresentPipeline(surface.width, surface.height))
        return;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
    inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;

    ComPtr<ID3D11VideoProcessorInputView> inputView;
    if (FAILED(videoDevice_->CreateVideoProcessorInputView(surface.texture.Get(),
                                                           presentEnumerator_.Get(),
                                                           &inputDesc,
                                                           &inputView))) {
        Log("Failed to create input view for playback conversion.");
        return;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
    outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;

    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    if (FAILED(videoDevice_->CreateVideoProcessorOutputView(backBuffer_.Get(),
                                                            presentEnumerator_.Get(),
                                                            &outputDesc,
                                                            &outputView))) {
        Log("Failed to create output view for playback conversion.");
        return;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();

    if (FAILED(videoContext_->VideoProcessorBlt(presentProcessor_.Get(), outputView.Get(), 0, 1, &stream))) {
        Log("VideoProcessorBlt failed while presenting decoded surface.");
        return;
    }

    swapChain_->Present(1, 0);
}

void GameLoopApp::DrainDecoder(FrameStageTimings &timings)
{
    const auto decodeStart = Clock::now();
    while (decoder_.HasReadySurface()) {
        QsvFrameDecoder::DecodedSurface surface;
        if (!decoder_.AcquireSurface(surface))
            break;
        PresentDecodedSurface(surface);
        decoder_.ReleaseSurface(surface.surface);
    }
    timings.decodeMs = DurationMs(decodeStart, Clock::now());
}

void GameLoopApp::LogFrameStats(const FrameStageTimings &timings, uint64_t frameIndex, size_t bytes) const
{
    std::stringstream ss;
    ss << std::fixed << std::setprecision(3)
       << "Frame pipeline capture=" << timings.captureMs << "ms convert=" << timings.convertMs
       << "ms encode=" << timings.encodeMs << "ms decode=" << timings.decodeMs << "ms render=" << timings.renderMs
       << "ms total=" << timings.totalMs << "ms frame=" << frameIndex << " bytes=" << bytes;
    Log(ss.str());
}

bool GameLoopApp::ProcessFrame()
{
    if (!duplication_)
        return false;

    FrameStageTimings timings;
    const auto frameStart = Clock::now();

    DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
    ComPtr<IDXGIResource> resource;
    const auto captureStart = Clock::now();
    HRESULT hr = duplication_->AcquireNextFrame(16, &frameInfo, &resource);
    timings.captureMs = DurationMs(captureStart, Clock::now());
    if (hr == DXGI_ERROR_WAIT_TIMEOUT)
        return true;
    if (FAILED(hr)) {
        LogHr("IDXGIOutputDuplication::AcquireNextFrame", hr);
        return false;
    }

    ComPtr<ID3D11Texture2D> captured;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&captured)))) {
        duplication_->ReleaseFrame();
        return false;
    }

    ID3D11Texture2D *nv12Tex = nullptr;
    if (!ConvertToNv12(captured.Get(), &nv12Tex)) {
        duplication_->ReleaseFrame();
        return true;
    }

    bool encodedFrame = false;
    size_t encodedBytes = 0;
    uint64_t frameIndex = lastFrameIndex_;

    if (nv12Tex && encoder_.IsInitialized()) {
        const UINT fpsDiv = std::max(targetFps_, 1u);
        const UINT64 ptsStep = std::max<UINT64>(1ull, 90000ull / fpsDiv);

        const auto encodeStart = Clock::now();
        bitstream_.clear();
        if (encoder_.EncodeTexture(nv12Tex, nextPts90k_, bitstream_)) {
            encodedFrame = !bitstream_.empty();
            if (encodedFrame) {
                encodedBytes = bitstream_.size();
                frameIndex = nextPts90k_ / ptsStep;
                decoder_.SubmitFrame(bitstream_.data(), bitstream_.size());
                DrainDecoder(timings);
            }
        }
        timings.encodeMs = DurationMs(encodeStart, Clock::now());
        nextPts90k_ += ptsStep;
        lastFrameIndex_ = frameIndex;
    }

    duplication_->ReleaseFrame();

    timings.totalMs = DurationMs(frameStart, Clock::now());
    LogFrameStats(timings, frameIndex, encodedBytes);
    return true;
}

void GameLoopApp::Cleanup()
{
    decoder_.Shutdown();
    encoder_.Shutdown();

    encoderSurfaces_.clear();
    encodeProcessor_.Reset();
    encodeEnumerator_.Reset();
    presentProcessor_.Reset();
    presentEnumerator_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();

    duplication_.Reset();
    renderTarget_.Reset();
    backBuffer_.Reset();
    swapChain_.Reset();
    context_.Reset();
    device_.Reset();
}

LRESULT GameLoopApp::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProc(hwnd, msg, wParam, lParam);
    }
}

bool GameLoopApp::Initialize(HINSTANCE instance, int nCmdShow)
{
    if (!CreateMainWindow(instance, nCmdShow))
        return false;
    if (!InitDeviceResources())
        return false;
    if (!InitDuplication())
        return false;
    if (!InitEncoder())
        return false;
    if (!InitDecoder())
        return false;
    return true;
}

int GameLoopApp::Run()
{
    MSG msg = {};
    while (msg.message != WM_QUIT) {
        if (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            continue;
        }

        if (!ProcessFrame())
            Sleep(1);
    }

    Cleanup();
    return static_cast<int>(msg.wParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow)
{
    EnsureConsole();
    Log("GameLoopTest starting");
    GameLoopApp app;
    if (!app.Initialize(hInstance, nCmdShow)) {
        Log("Initialization failed.");
        return -1;
    }
    return app.Run();
}
