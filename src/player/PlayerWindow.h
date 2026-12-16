#pragma once

#include "Common.h"
#include "DlnaRenderer.h"
#include "ChromecastRenderer.h"
#include "MediaEnginePlayer.h"

namespace app {

// 标记当前哪个协议在控制播放器，实现单播放源互斥
enum class ActiveProtocol : int {
    None = 0,
    Dlna = 1,
    Chromecast = 2
};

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

    void SetUri(std::wstring uri, std::wstring metadata, ActiveProtocol protocol = ActiveProtocol::None);
    void SetNextUri(std::wstring uri, std::wstring metadata);
    void Play(bool fromRemote = false, ActiveProtocol protocol = ActiveProtocol::None);
    void Pause(ActiveProtocol protocol = ActiveProtocol::None);
    void StopPlayback(ActiveProtocol protocol = ActiveProtocol::None);
    void Seek(const std::wstring& target, ActiveProtocol protocol = ActiveProtocol::None);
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
    void UpdateExecutionState();
    void UpdateRenderTimerState();
    void ScheduleAudioSettingsSave();

    // 协议互斥控制
    void EnsureProtocolExclusive(ActiveProtocol incoming);
    void NotifyBothRenderersStateChanged();

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    Settings settings_;
    DisplayMode displayMode_ = DisplayMode::Windowed;
    WINDOWPLACEMENT windowedPlacement_{sizeof(WINDOWPLACEMENT)};
    Microsoft::WRL::ComPtr<MediaEnginePlayer> player_;
    std::unique_ptr<DlnaRenderer> dlna_;
    std::unique_ptr<ChromecastRenderer> chromecast_;
    UINT settingsChangedMessage_ = 0;
    UINT gracefulStopMessage_ = 0;
    ActiveProtocol activeProtocol_ = ActiveProtocol::None;

    mutable std::mutex stateMutex_;
    std::wstring uri_;
    std::wstring loadedUri_;
    std::wstring metadata_;
    std::wstring nextUri_;
    std::wstring nextMetadata_;
    std::wstring title_;
    std::wstring artist_;
    std::wstring transportState_ = L"NO_MEDIA_PRESENT";
    std::wstring transportStatus_ = L"OK";
    double duration_ = 0;
    double position_ = 0;
    DWORD volume_ = 80;
    bool muted_ = false;
    bool canSeek_ = false;
    bool suppressInitialRemotePlay_ = false;
    std::chrono::steady_clock::time_point lastSetUriTime_{};
    bool renderTimerActive_ = false;
    bool audioSavePending_ = false;
    bool keepAwakeActive_ = false;
};

} // namespace app
