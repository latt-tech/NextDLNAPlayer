#pragma once

#include "Common.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfmediaengine.h>

namespace app {

class MediaEnginePlayer final : public IMFMediaEngineNotify {
public:
    MediaEnginePlayer();
    ~MediaEnginePlayer();

    HRESULT Initialize(HWND videoWindow, HWND eventWindow);
    void Shutdown();

    HRESULT SetSource(const std::wstring& uri);
    HRESULT Play();
    HRESULT Pause();
    void Stop();
    HRESULT Seek(double seconds);
    HRESULT SetVolume(DWORD volume);
    HRESULT SetMuted(bool muted);

    bool IsPaused() const;
    bool IsEnded() const;
    bool IsSeeking() const;
    bool HasVideo() const;
    bool HasAudio() const;
    UINT ReadyState() const;
    double Duration() const;
    double Position() const;
    DWORD Volume() const { return volume_; }
    bool Muted() const { return muted_; }
    HRESULT SetExclusiveFullscreen(bool enabled);
    void Resize(UINT width, UINT height);
    void RenderFrame(bool forcePresent = false);

    STDMETHODIMP QueryInterface(REFIID iid, void** object) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;
    STDMETHODIMP EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) override;

private:
    HRESULT CreateDeviceAndSwapChain(HWND window);
    HRESULT CreateSwapChainTargets();
    void ReleaseSwapChainTargets();
    HRESULT CreateMediaEngine(HWND eventWindow);
    HRESULT RecoverDevice();

    std::atomic<ULONG> refCount_{1};
    HWND videoWindow_ = nullptr;
    HWND eventWindow_ = nullptr;
    bool mfStarted_ = false;
    UINT d3dResetToken_ = 0;
    DWORD volume_ = 80;
    bool muted_ = false;
    bool resizePending_ = false;
    UINT width_ = 1;
    UINT height_ = 1;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> renderTarget_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    Microsoft::WRL::ComPtr<IMFMediaEngine> engine_;
};

} // namespace app
