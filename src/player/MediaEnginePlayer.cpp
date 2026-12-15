#include "MediaEnginePlayer.h"

#include <mfidl.h>
#include <mferror.h>

#include <algorithm>

namespace app {
using Microsoft::WRL::ComPtr;

MediaEnginePlayer::MediaEnginePlayer() = default;

MediaEnginePlayer::~MediaEnginePlayer() {
    Shutdown();
}

HRESULT MediaEnginePlayer::Initialize(HWND videoWindow, HWND eventWindow) {
    if (engine_) return S_OK;
    videoWindow_ = videoWindow;
    eventWindow_ = eventWindow;
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return hr;
    mfStarted_ = true;
    hr = CreateDeviceAndSwapChain(videoWindow);
    if (FAILED(hr)) return hr;
    return CreateMediaEngine(eventWindow);
}

HRESULT MediaEnginePlayer::CreateDeviceAndSwapChain(HWND window) {
    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL actualLevel{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, featureLevels,
                                   static_cast<UINT>(std::size(featureLevels)), D3D11_SDK_VERSION,
                                   &device_, &actualLevel, &context_);
    if (FAILED(hr)) return hr;

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&multithread)))) {
        multithread->SetMultithreadProtected(TRUE);
    }
    hr = MFCreateDXGIDeviceManager(&d3dResetToken_, &dxgiManager_);
    if (FAILED(hr)) return hr;
    hr = dxgiManager_->ResetDevice(device_.Get(), d3dResetToken_);
    if (FAILED(hr)) return hr;

    RECT client{};
    GetClientRect(window, &client);
    width_ = static_cast<UINT>((std::max)(1, static_cast<int>(client.right - client.left)));
    height_ = static_cast<UINT>((std::max)(1, static_cast<int>(client.bottom - client.top)));

    DXGI_SWAP_CHAIN_DESC description{};
    description.BufferDesc.Width = width_;
    description.BufferDesc.Height = height_;
    description.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.BufferDesc.RefreshRate.Numerator = 0;
    description.BufferDesc.RefreshRate.Denominator = 1;
    description.BufferDesc.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
    description.BufferDesc.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.OutputWindow = window;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    description.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory> factory;
    hr = device_.As(&dxgiDevice);
    if (SUCCEEDED(hr)) hr = dxgiDevice->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateSwapChain(device_.Get(), &description, &swapChain_);
    if (SUCCEEDED(hr)) factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
    return hr;
}

HRESULT MediaEnginePlayer::CreateMediaEngine(HWND) {
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = MFCreateAttributes(&attributes, 3);
    if (FAILED(hr)) return hr;
    hr = attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, this);
    if (SUCCEEDED(hr)) hr = attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, dxgiManager_.Get());
    if (SUCCEEDED(hr)) {
        hr = attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    }
    if (FAILED(hr)) return hr;
    ComPtr<IMFMediaEngineClassFactory> factory;
    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    hr = factory->CreateInstance(0, attributes.Get(), &engine_);
    if (FAILED(hr)) return hr;
    engine_->SetAutoPlay(FALSE);
    engine_->SetVolume(volume_ / 100.0);
    engine_->SetMuted(muted_ ? TRUE : FALSE);
    return S_OK;
}

void MediaEnginePlayer::Shutdown() {
    if (swapChain_) {
        BOOL fullscreen = FALSE;
        if (SUCCEEDED(swapChain_->GetFullscreenState(&fullscreen, nullptr)) && fullscreen) {
            swapChain_->SetFullscreenState(FALSE, nullptr);
        }
    }
    if (engine_) {
        engine_->Shutdown();
        engine_.Reset();
    }
    swapChain_.Reset();
    dxgiManager_.Reset();
    context_.Reset();
    device_.Reset();
    if (mfStarted_) {
        MFShutdown();
        mfStarted_ = false;
    }
}

HRESULT MediaEnginePlayer::SetSource(const std::wstring& uri) {
    if (!engine_) return E_UNEXPECTED;
    engine_->Pause();
    const BSTR source = SysAllocString(uri.c_str());
    if (!source) return E_OUTOFMEMORY;
    const HRESULT hr = engine_->SetSource(source);
    SysFreeString(source);
    Log(L"MediaEngine::SetSource " + uri + L": " + HresultText(hr));
    if (FAILED(hr)) return hr;
    const HRESULT loadResult = engine_->Load();
    if (FAILED(loadResult)) LogError(L"MediaEngine::Load failed", loadResult);
    return loadResult;
}

HRESULT MediaEnginePlayer::Play() {
    return engine_ ? engine_->Play() : E_UNEXPECTED;
}

HRESULT MediaEnginePlayer::Pause() {
    return engine_ ? engine_->Pause() : E_UNEXPECTED;
}

void MediaEnginePlayer::Stop() {
    if (engine_) {
        engine_->Pause();
        if (engine_->GetReadyState() >= MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) {
            engine_->SetCurrentTime(0);
        }
    }
}

HRESULT MediaEnginePlayer::Seek(double seconds) {
    return engine_ ? engine_->SetCurrentTime((std::max)(0.0, seconds)) : E_UNEXPECTED;
}

HRESULT MediaEnginePlayer::SetVolume(DWORD volume) {
    volume_ = (std::min)(volume, 100ul);
    return engine_ ? engine_->SetVolume(volume_ / 100.0) : E_UNEXPECTED;
}

HRESULT MediaEnginePlayer::SetMuted(bool muted) {
    muted_ = muted;
    return engine_ ? engine_->SetMuted(muted ? TRUE : FALSE) : E_UNEXPECTED;
}

bool MediaEnginePlayer::IsPaused() const {
    return engine_ && engine_->IsPaused();
}

bool MediaEnginePlayer::IsEnded() const {
    return engine_ && engine_->IsEnded();
}

bool MediaEnginePlayer::IsSeeking() const {
    return engine_ && engine_->IsSeeking();
}

bool MediaEnginePlayer::HasVideo() const {
    return engine_ && engine_->HasVideo();
}

bool MediaEnginePlayer::HasAudio() const {
    return engine_ && engine_->HasAudio();
}

UINT MediaEnginePlayer::ReadyState() const {
    return engine_ ? static_cast<UINT>(engine_->GetReadyState()) : 0;
}

double MediaEnginePlayer::Duration() const {
    if (!engine_) return 0;
    const double duration = engine_->GetDuration();
    return std::isfinite(duration) && duration > 0 ? duration : 0;
}

double MediaEnginePlayer::Position() const {
    return engine_ ? (std::max)(0.0, engine_->GetCurrentTime()) : 0;
}

HRESULT MediaEnginePlayer::SetExclusiveFullscreen(bool enabled) {
    if (!swapChain_) return E_UNEXPECTED;
    return swapChain_->SetFullscreenState(enabled ? TRUE : FALSE, nullptr);
}

void MediaEnginePlayer::Resize(UINT width, UINT height) {
    width_ = (std::max)(width, 1u);
    height_ = (std::max)(height, 1u);
    resizePending_ = true;
}

void MediaEnginePlayer::RenderFrame() {
    if (!engine_ || !swapChain_ || !context_) return;
    const bool forceFrame = resizePending_;
    if (resizePending_) {
        resizePending_ = false;
        context_->ClearState();
        const HRESULT resizeResult = swapChain_->ResizeBuffers(0, width_, height_, DXGI_FORMAT_UNKNOWN,
                                                                DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
        if (FAILED(resizeResult)) {
            LogError(L"DXGI ResizeBuffers failed", resizeResult);
            return;
        }
    }
    LONGLONG presentationTime = 0;
    const HRESULT tick = engine_->OnVideoStreamTick(&presentationTime);
    if (tick != S_OK && tick != S_FALSE && !forceFrame) return;
    if (!engine_->HasVideo() || engine_->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) return;

    ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) return;
    ComPtr<ID3D11RenderTargetView> renderTarget;
    hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &renderTarget);
    if (FAILED(hr)) return;
    const FLOAT black[4] = {0, 0, 0, 1};
    context_->OMSetRenderTargets(1, renderTarget.GetAddressOf(), nullptr);
    context_->ClearRenderTargetView(renderTarget.Get(), black);

    const MFVideoNormalizedRect source{0.0f, 0.0f, 1.0f, 1.0f};
    RECT destination{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    const MFARGB border{0, 0, 0, 255};
    hr = engine_->TransferVideoFrame(backBuffer.Get(), &source, &destination, &border);
    if (FAILED(hr) && hr != MF_E_NOTACCEPTING) {
        LogError(L"TransferVideoFrame failed", hr);
        return;
    }
    hr = swapChain_->Present(1, 0);
    if (FAILED(hr)) LogError(L"DXGI Present failed", hr);
}

STDMETHODIMP MediaEnginePlayer::QueryInterface(REFIID iid, void** object) {
    if (!object) return E_POINTER;
    if (iid == IID_IUnknown || iid == IID_IMFMediaEngineNotify) {
        *object = static_cast<IMFMediaEngineNotify*>(this);
        AddRef();
        return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) MediaEnginePlayer::AddRef() {
    return ++refCount_;
}

STDMETHODIMP_(ULONG) MediaEnginePlayer::Release() {
    const ULONG count = --refCount_;
    if (count == 0) delete this;
    return count;
}

STDMETHODIMP MediaEnginePlayer::EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) {
    // ERROR 事件的 param2 才是真实 HRESULT，param1 只是错误分类
    const LPARAM payload = event == MF_MEDIA_ENGINE_EVENT_ERROR ? static_cast<LPARAM>(param2)
                                                                : static_cast<LPARAM>(param1);
    if (eventWindow_) PostMessageW(eventWindow_, kDmMediaEngineEvent, event, payload);
    return S_OK;
}

} // namespace app
