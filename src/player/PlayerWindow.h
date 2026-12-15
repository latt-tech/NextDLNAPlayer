#pragma once

#include "Common.h"
#include "DlnaRenderer.h"
#include "MediaEnginePlayer.h"

namespace app {

class PlayerWindow final {
public:
    PlayerWindow();
    ~PlayerWindow();
    bool Create(HINSTANCE instance, std::wstring* error);
    int Run();
    HWND hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

    void SetUri(std::wstring uri, std::wstring metadata);
    void Play();
    void Pause();
    void StopPlayback();
    void Seek(const std::wstring& target);
    void SetVolume(DWORD volume);
    void SetMuted(bool muted);
    PlaybackSnapshot Snapshot();
    void UpdateTitle();
    void ApplyDisplayMode(DisplayMode mode);
    void ShowPlayer();
    void SaveWindowedPlacement();
    void ReloadSettings();
    void UpdateSnapshotTimes();
    void SetTransportState(const std::wstring& state);
    void HandleEngineEvent(DWORD event, LPARAM param);
    void ShowPlaybackError(HRESULT hr);

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    Settings settings_;
    DisplayMode displayMode_ = DisplayMode::Windowed;
    WINDOWPLACEMENT windowedPlacement_{sizeof(WINDOWPLACEMENT)};
    Microsoft::WRL::ComPtr<MediaEnginePlayer> player_;
    std::unique_ptr<DlnaRenderer> dlna_;
    UINT settingsChangedMessage_ = 0;

    mutable std::mutex stateMutex_;
    std::wstring uri_;
    std::wstring loadedUri_;
    std::wstring metadata_;
    std::wstring title_;
    std::wstring transportState_ = L"NO_MEDIA_PRESENT";
    std::wstring transportStatus_ = L"OK";
    double duration_ = 0;
    double position_ = 0;
    DWORD volume_ = 80;
    bool muted_ = false;
    bool canSeek_ = false;
    bool errorVisible_ = false;
};

} // namespace app
