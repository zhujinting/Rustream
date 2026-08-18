#include <sdkddkver.h>
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER _WIN32_WINNT
#endif
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <cwchar>

#include "../GameTestReceiver/QsvFrameDecoder.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

void Log(const std::string &message)
{
    static std::ofstream logStream("DecodeTool\\decode_run.log", std::ios::out | std::ios::app);
    if (logStream.is_open()) {
        logStream << message << std::endl;
        logStream.flush();
    }
    OutputDebugStringA((message + "\n").c_str());
    std::cout << message << std::endl;
}

namespace {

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

void EnsureConsole()
{
    static bool attached = false;
    if (attached)
        return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS))
        AllocConsole();
    FILE *fp = nullptr;
    freopen_s(&fp, "CONOUT$", "w", stdout);
    freopen_s(&fp, "CONOUT$", "w", stderr);
    attached = true;
}

void EnableMultithreadProtection(ID3D11DeviceContext *context)
{
    if (!context)
        return;
    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&multithread)))) {
        multithread->SetMultithreadProtected(TRUE);
        Log("Multithread protection enabled for decoder context");
    }
}

class FileDecodeApp {
public:
    explicit FileDecodeApp(std::wstring inputPath)
        : inputPath_(std::move(inputPath))
    {
        chunkBuffer_.resize(1 << 20);
    }

    bool Initialize(HINSTANCE instance)
    {
        EnsureConsole();
        hInstance_ = instance;
        if (!CreateMainWindow())
            return false;
        if (!CreateDeviceAndSwapChain())
            return false;
        EnableMultithreadProtection(context_.Get());
        if (!decoder_.Initialize(device_.Get(), MFX_CODEC_AV1)) {
            Log("Failed to initialize QSV decoder");
            return false;
        }
        if (!OpenInput())
            return false;
        ShowWindow(hwnd_, SW_SHOWDEFAULT);
        UpdateWindow(hwnd_);
        return true;
    }

    int Run()
    {
        MSG msg = {};
        while (msg.message != WM_QUIT) {
            while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT)
                    break;
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
            if (msg.message == WM_QUIT)
                break;

            if (!inputFinished_)
                PumpFileChunk();
            else if (!flushTriggered_) {
                decoder_.Flush();
                flushTriggered_ = true;
                Log("Decoder flush triggered.");
            }

            DrainDecoder();

            if (inputFinished_ && flushTriggered_ && !decoder_.HasReadySurface()) {
                if (!decodeCompleteLogged_) {
                    std::stringstream done;
                    done << "Decoding finished after " << framesPresented_ << " presented frames; close the window to exit.";
                    Log(done.str());
                    decodeCompleteLogged_ = true;
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        Shutdown();
        return static_cast<int>(msg.wParam);
    }

private:
    bool CreateMainWindow()
    {
        windowClass_ = L"OfflineDecodeWindow";
        WNDCLASSEX wc = {sizeof(WNDCLASSEX)};
        wc.style = CS_CLASSDC;
        wc.lpfnWndProc = &FileDecodeApp::WndProc;
        wc.hInstance = hInstance_;
        wc.lpszClassName = windowClass_.c_str();
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.cbWndExtra = sizeof(LONG_PTR);
        RegisterClassEx(&wc);
        hwnd_ = CreateWindow(windowClass_.c_str(), L"Offline Decode Player", WS_OVERLAPPEDWINDOW, 200, 200, 1280, 720,
                             nullptr, nullptr, hInstance_, this);
        return hwnd_ != nullptr;
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE) {
            auto *cs = reinterpret_cast<CREATESTRUCT *>(lParam);
            SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto *self = reinterpret_cast<FileDecodeApp *>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
        switch (msg) {
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            if (self && wParam != SIZE_MINIMIZED)
                self->EnsureSwapChainSize(LOWORD(lParam), HIWORD(lParam));
            break;
        default:
            break;
        }
        return DefWindowProc(hwnd, msg, wParam, lParam);
    }

    bool CreateDeviceAndSwapChain()
    {
        DXGI_SWAP_CHAIN_DESC desc = {};
        desc.BufferCount = 2;
        desc.BufferDesc.Width = 1280;
        desc.BufferDesc.Height = 720;
        desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.OutputWindow = hwnd_;
        desc.SampleDesc.Count = 1;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#if defined(_DEBUG)
        flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

        ComPtr<IDXGIFactory6> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            Log("CreateDXGIFactory1 failed");
            return false;
        }

        ComPtr<IDXGIAdapter1> adapter;
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> candidate;
            if (factory->EnumAdapters1(idx, &candidate) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_ADAPTER_DESC1 desc1 = {};
            if (FAILED(candidate->GetDesc1(&desc1)))
                continue;
            if (desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                continue;
            adapter = candidate;
            Log("Selected adapter for decode: " + DescribeAdapter(desc1));
            break;
        }

        D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_11_0;

        hr = D3D11CreateDeviceAndSwapChain(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, requested,
                                           _countof(requested), D3D11_SDK_VERSION, &desc, &swapChain_, &device_, &actual,
                                           &context_);
        if (FAILED(hr)) {
            Log("D3D11CreateDeviceAndSwapChain failed");
            return false;
        }

        hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_));
        if (FAILED(hr))
            return false;
        hr = device_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &renderTarget_);
        if (FAILED(hr))
            return false;
        context_->OMSetRenderTargets(1, renderTarget_.GetAddressOf(), nullptr);

        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<float>(desc.BufferDesc.Width);
        vp.Height = static_cast<float>(desc.BufferDesc.Height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);

        if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice_))))
            return false;
        if (FAILED(context_->QueryInterface(IID_PPV_ARGS(&videoContext_))))
            return false;
        return true;
    }

    static std::string DescribeAdapter(const DXGI_ADAPTER_DESC1 &desc)
    {
        std::wstring name(desc.Description);
        std::stringstream ss;
        ss << WideToUtf8(name) << " vendor=0x" << std::hex << desc.VendorId << " device=0x" << desc.DeviceId;
        return ss.str();
    }

    bool EnsureSwapChainSize(UINT width, UINT height)
    {
        if (!swapChain_)
            return false;
        renderTarget_.Reset();
        backBuffer_.Reset();
        HRESULT hr = swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        if (FAILED(hr))
            return false;
        hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_));
        if (FAILED(hr))
            return false;
        hr = device_->CreateRenderTargetView(backBuffer_.Get(), nullptr, &renderTarget_);
        if (FAILED(hr))
            return false;
        context_->OMSetRenderTargets(1, renderTarget_.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<float>(width);
        vp.Height = static_cast<float>(height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);
        videoProcessor_.Reset();
        videoEnumerator_.Reset();
        videoProcessorWidth_ = 0;
        videoProcessorHeight_ = 0;
        return true;
    }

    bool EnsureVideoProcessor(UINT width, UINT height)
    {
        if (videoProcessor_ && videoProcessorWidth_ == width && videoProcessorHeight_ == height)
            return true;

        videoProcessor_.Reset();
        videoEnumerator_.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
        contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        contentDesc.InputWidth = width;
        contentDesc.InputHeight = height;
        contentDesc.OutputWidth = width;
        contentDesc.OutputHeight = height;
        contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(videoDevice_->CreateVideoProcessorEnumerator(&contentDesc, &videoEnumerator_)))
            return false;
        if (FAILED(videoDevice_->CreateVideoProcessor(videoEnumerator_.Get(), 0, &videoProcessor_)))
            return false;
        videoProcessorWidth_ = width;
        videoProcessorHeight_ = height;
        return true;
    }

    bool ConvertNv12ToBackBuffer(ID3D11Texture2D *nv12Tex, UINT width, UINT height)
    {
        if (!nv12Tex || !EnsureSwapChainSize(width, height) || !EnsureVideoProcessor(width, height))
            return false;

        ComPtr<ID3D11VideoProcessorInputView> inputView;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
        inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        HRESULT hr =
            videoDevice_->CreateVideoProcessorInputView(nv12Tex, videoEnumerator_.Get(), &inputDesc, &inputView);
        if (FAILED(hr)) {
            std::stringstream ss;
            ss << "CreateVideoProcessorInputView failed hr=0x" << std::hex << hr;
            Log(ss.str());
            return false;
        }

        ComPtr<ID3D11VideoProcessorOutputView> outputView;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(videoDevice_->CreateVideoProcessorOutputView(backBuffer_.Get(), videoEnumerator_.Get(), &outputDesc,
                                                                &outputView)))
            return false;

        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = inputView.Get();
        hr = videoContext_->VideoProcessorBlt(videoProcessor_.Get(), outputView.Get(), 0, 1, &stream);
        if (FAILED(hr)) {
            std::stringstream ss;
            ss << "VideoProcessorBlt failed hr=0x" << std::hex << hr;
            Log(ss.str());
            return false;
        }
        return true;
    }

    void PresentFrame()
    {
        if (swapChain_)
            swapChain_->Present(1, 0);
    }

    void CleanupDevice()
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
    }

    void Shutdown()
    {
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
        if (inputStream_.is_open())
            inputStream_.close();
    }

    bool OpenInput()
    {
        if (!std::filesystem::exists(inputPath_)) {
            Log("Input file not found: " + WideToUtf8(inputPath_));
            return false;
        }
        inputStream_.open(inputPath_, std::ios::binary);
        if (!inputStream_) {
            Log("Failed to open input file");
            return false;
        }
        std::stringstream ss;
        ss << "Decoding file: " << WideToUtf8(inputPath_);
        Log(ss.str());
        return true;
    }

    void PumpFileChunk()
    {
        if (!inputStream_.good()) {
            inputFinished_ = true;
            return;
        }
        inputStream_.read(reinterpret_cast<char *>(chunkBuffer_.data()), static_cast<std::streamsize>(chunkBuffer_.size()));
        std::streamsize readBytes = inputStream_.gcount();
        if (readBytes <= 0) {
            inputFinished_ = true;
            Log("Reached end of input file.");
            return;
        }

        const size_t submitBytes = static_cast<size_t>(readBytes);
        std::stringstream ss;
        ss << "Submitting " << submitBytes << " bytes to decoder.";
        Log(ss.str());
        if (!decoder_.SubmitFrame(chunkBuffer_.data(), submitBytes)) {
            Log("SubmitFrame failed; stopping decode loop.");
            inputFinished_ = true;
        }
    }

    void DrainDecoder()
    {
        int surfacesAcquired = 0;
        while (true) {
            QsvFrameDecoder::DecodedSurface surface;
            if (!decoder_.AcquireSurface(surface)) {
                if (surfacesAcquired == 0) {
                    Log("No surfaces available from decoder.");
                }
                break;
            }
            surfacesAcquired++;
            if (surface.texture && ConvertNv12ToBackBuffer(surface.texture.Get(), surface.width, surface.height)) {
                PresentFrame();
                ++framesPresented_;
                if (framesPresented_ == 1 || (framesPresented_ % 30) == 0) {
                    std::stringstream ss;
                    ss << "Presented frame #" << framesPresented_ << " (" << surface.width << "x" << surface.height << ")";
                    Log(ss.str());
                }
            } else {
                Log("Failed to convert decoded surface to back buffer");
            }
            decoder_.ReleaseSurface(surface.surface);
        }
        if (surfacesAcquired > 0) {
            std::stringstream ss;
            ss << "Drained " << surfacesAcquired << " surfaces from decoder.";
            Log(ss.str());
        }
    }

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    std::wstring windowClass_;
    std::wstring inputPath_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain> swapChain_;
    ComPtr<ID3D11RenderTargetView> renderTarget_;
    ComPtr<ID3D11Texture2D> backBuffer_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoProcessorEnumerator> videoEnumerator_;
    ComPtr<ID3D11VideoProcessor> videoProcessor_;
    UINT videoProcessorWidth_ = 0;
    UINT videoProcessorHeight_ = 0;

    std::ifstream inputStream_;
    std::vector<uint8_t> chunkBuffer_;
    bool inputFinished_ = false;
    bool flushTriggered_ = false;
    bool decodeCompleteLogged_ = false;
    size_t framesPresented_ = 0;

    QsvFrameDecoder decoder_;
};

} // namespace

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int)
{
    int argc;
    LPWSTR* argv = CommandLineToArgvW(lpCmdLine, &argc);
    std::wstring inputPath;
    if (argc > 0) {
        inputPath = argv[0];
    } else {
        inputPath = L"C:\\Codes\\Codes\\Codes\\GameTest\\x64\\Release\\capture_AV1_20251217_203016.av1";
    }
    LocalFree(argv);
    FileDecodeApp app(inputPath);
    if (!app.Initialize(hInstance))
        return -1;
    return app.Run();
}
