#include "PlayerWindow.h"

#include <ShellScalingApi.h>

namespace app {
namespace {

using PendingUri = std::pair<std::wstring, std::wstring>;
constexpr UINT_PTR kRenderTimer = 1;
constexpr UINT_PTR kStateTimer = 2;
constexpr UINT_PTR kAudioSaveTimer = 3;

// Chromecast 专用 Windows 消息（WM_APP + 20 ~ 26），避开 DLNA 的 WM_APP + 1 ~ +10
constexpr UINT kCcSetUri = WM_APP + 20;
constexpr UINT kCcPlay = WM_APP + 21;
constexpr UINT kCcPause = WM_APP + 22;
constexpr UINT kCcStop = WM_APP + 23;
constexpr UINT kCcSeek = WM_APP + 24;
constexpr UINT kCcVolume = WM_APP + 25;
constexpr UINT kCcMute = WM_APP + 26;

std::wstring StateText(const std::wstring& state) {
    if (state == L"PLAYING") return L"正在播放";
    if (state == L"PAUSED_PLAYBACK") return L"已暂停";
    if (state == L"TRANSITIONING") return L"正在加载";
    if (state == L"STOPPED") return L"已停止";
    return L"等待投屏";
}

} // namespace

PlayerWindow::PlayerWindow() = default;

PlayerWindow::~PlayerWindow() {
    if (keepAwakeActive_) {
        SetThreadExecutionState(ES_CONTINUOUS);
        keepAwakeActive_ = false;
    }
    if (audioSavePending_) {
        SaveAudioSettings(volume_, muted_);
        audioSavePending_ = false;
    }
    if (dlna_) dlna_->Stop();
    if (chromecast_) chromecast_->Stop();
    if (player_) player_->Shutdown();
    FlushLog();
}

bool PlayerWindow::Create(HINSTANCE instance, std::wstring* error) {
    instance_ = instance;
    settings_ = LoadSettings();
    volume_ = settings_.volume;
    muted_ = settings_.muted;
    settingsChangedMessage_ = RegisterWindowMessageW(kSettingsChangedMessage);
    gracefulStopMessage_ = RegisterWindowMessageW(kGracefulStopMessage);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_DBLCLKS;
    windowClass.hInstance = instance_;
    windowClass.lpfnWndProc = &PlayerWindow::WindowProc;
    windowClass.lpszClassName = kPlayerWindowClass;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hIconSm = windowClass.hIcon;
    windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        if (error) *error = L"无法注册播放器窗口类。";
        return false;
    }

    hwnd_ = CreateWindowExW(0, kPlayerWindowClass, settings_.friendlyName.c_str(), WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, 960, 600, nullptr, nullptr, instance_, this);
    if (!hwnd_) {
        if (error) *error = L"无法创建播放器窗口。";
        return false;
    }
    GetWindowPlacement(hwnd_, &windowedPlacement_);

    player_.Attach(new MediaEnginePlayer());
    HRESULT hr = player_->Initialize(hwnd_, hwnd_);
    if (FAILED(hr)) {
        if (error) *error = L"Media Foundation / D3D11 初始化失败：" + HresultText(hr);
        return false;
    }
    player_->SetVolume(volume_);
    player_->SetMuted(muted_);

    DlnaCallbacks callbacks;
    callbacks.setUri = [this](std::wstring uri, std::wstring metadata) {
        PostMessageW(hwnd_, kDmSetUri, 0,
                     reinterpret_cast<LPARAM>(new PendingUri{std::move(uri), std::move(metadata)}));
    };
    callbacks.setNextUri = [this](std::wstring uri, std::wstring metadata) {
        PostMessageW(hwnd_, kDmSetNextUri, 0,
                     reinterpret_cast<LPARAM>(new PendingUri{std::move(uri), std::move(metadata)}));
    };
    callbacks.play = [this] { PostMessageW(hwnd_, kDmPlay, 1, 0); };
    callbacks.pause = [this] { PostMessageW(hwnd_, kDmPause, 0, 0); };
    callbacks.stop = [this] { PostMessageW(hwnd_, kDmStop, 0, 0); };
    callbacks.seek = [this](std::wstring target) {
        PostMessageW(hwnd_, kDmSeek, 0, reinterpret_cast<LPARAM>(new std::wstring(std::move(target))));
    };
    callbacks.volume = [this](DWORD volume) { PostMessageW(hwnd_, kDmVolume, volume, 0); };
    callbacks.mute = [this](bool mute) { PostMessageW(hwnd_, kDmMute, mute ? 1 : 0, 0); };
    callbacks.snapshot = [this] { return Snapshot(); };
    dlna_ = std::make_unique<DlnaRenderer>(std::move(callbacks));

    std::wstring networkError;
    if (!dlna_->Start(settings_, &networkError)) {
        LogWarn(L"DLNA start warning: " + networkError);
    }

    // Chromecast 渲染器（使用独立的 Windows 消息以标记来源）
    DlnaCallbacks ccCallbacks;
    ccCallbacks.setUri = [this](std::wstring uri, std::wstring metadata) {
        PostMessageW(hwnd_, kCcSetUri, 0, reinterpret_cast<LPARAM>(new PendingUri{std::move(uri), std::move(metadata)}));
    };
    ccCallbacks.play = [this] { PostMessageW(hwnd_, kCcPlay, 0, 0); };
    ccCallbacks.pause = [this] { PostMessageW(hwnd_, kCcPause, 0, 0); };
    ccCallbacks.stop = [this] { PostMessageW(hwnd_, kCcStop, 0, 0); };
    ccCallbacks.seek = [this](std::wstring target) {
        PostMessageW(hwnd_, kCcSeek, 0, reinterpret_cast<LPARAM>(new std::wstring(std::move(target))));
    };
    ccCallbacks.volume = [this](DWORD volume) { PostMessageW(hwnd_, kCcVolume, volume, 0); };
    ccCallbacks.mute = [this](bool mute) { PostMessageW(hwnd_, kCcMute, mute ? 1 : 0, 0); };
    ccCallbacks.snapshot = [this] { return Snapshot(); };
    chromecast_ = std::make_unique<ChromecastRenderer>(std::move(ccCallbacks));
    std::wstring ccError;
    if (!chromecast_->Start(settings_, &ccError)) {
        Log(ccError);
        MessageBoxW(hwnd_, (ccError + L"\r\nChromecast 接收器启动失败；DLNA 仍可使用。").c_str(),
                    kProductName, MB_OK | MB_ICONWARNING);
    }

    SetTimer(hwnd_, kRenderTimer, 16, nullptr);
    SetTimer(hwnd_, kStateTimer, 250, nullptr);
    UpdateTitle();
    return true;
}

int PlayerWindow::Run() {
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}

LRESULT CALLBACK PlayerWindow::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    PlayerWindow* self = reinterpret_cast<PlayerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<PlayerWindow*>(create->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (self) return self->HandleMessage(message, wParam, lParam);
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT PlayerWindow::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == settingsChangedMessage_) {
        ReloadSettings();
        return 0;
    }
    if (message == gracefulStopMessage_) {
        Log(L"Received graceful stop signal");
        DestroyWindow(hwnd_);
        return 0;
    }
    switch (message) {
    // ===== DLNA 消息 =====
    case kDmSetUri: {
        std::unique_ptr<PendingUri> pending(reinterpret_cast<PendingUri*>(lParam));
        if (pending) {
            EnsureProtocolExclusive(ActiveProtocol::Dlna);
            SetUri(std::move(pending->first), std::move(pending->second), ActiveProtocol::Dlna);
        }
        return 0;
    }
    case kDmSetNextUri: {
        std::unique_ptr<PendingUri> pending(reinterpret_cast<PendingUri*>(lParam));
        if (pending) SetNextUri(std::move(pending->first), std::move(pending->second));
        return 0;
    }
    case kDmPlay: Play(wParam != 0, ActiveProtocol::Dlna); return 0;
    case kDmPause: Pause(ActiveProtocol::Dlna); return 0;
    case kDmStop: StopPlayback(ActiveProtocol::Dlna);
    case kDmSeek: {
        std::unique_ptr<std::wstring> target(reinterpret_cast<std::wstring*>(lParam));
        if (target) Seek(*target, ActiveProtocol::Dlna);
        return 0;
    }
    case kDmVolume: SetVolume(static_cast<DWORD>(wParam)); return 0;
    case kDmMute: SetMuted(wParam != 0); return 0;

    // ===== Chromecast 消息 =====
    case kCcSetUri: {
        std::unique_ptr<PendingUri> pending(reinterpret_cast<PendingUri*>(lParam));
        if (pending) {
            EnsureProtocolExclusive(ActiveProtocol::Chromecast);
            SetUri(std::move(pending->first), std::move(pending->second), ActiveProtocol::Chromecast);
        }
        return 0;
    }
    case kCcPlay: Play(false, ActiveProtocol::Chromecast); return 0;
    case kCcPause: Pause(ActiveProtocol::Chromecast); return 0;
    case kCcStop: StopPlayback(ActiveProtocol::Chromecast); return 0;
    case kCcSeek: {
        std::unique_ptr<std::wstring> target(reinterpret_cast<std::wstring*>(lParam));
        if (target) Seek(*target, ActiveProtocol::Chromecast);
        return 0;
    }
    case kCcVolume: SetVolume(static_cast<DWORD>(wParam)); return 0;
    case kCcMute: SetMuted(wParam != 0); return 0;

    case kDmMediaEngineEvent: HandleEngineEvent(static_cast<DWORD>(wParam), lParam); return 0;
    case WM_TIMER:
        if (wParam == kRenderTimer && IsWindowVisible(hwnd_)) player_->RenderFrame();
        if (wParam == kStateTimer) UpdateSnapshotTimes();
        if (wParam == kAudioSaveTimer) {
            KillTimer(hwnd_, kAudioSaveTimer);
            audioSavePending_ = false;
            SaveAudioSettings(volume_, muted_);
        }
        return 0;
    case WM_SIZE:
        if (player_) player_->Resize(LOWORD(lParam), HIWORD(lParam));
        return 0;
    case WM_DISPLAYCHANGE:
        if (IsWindowVisible(hwnd_)) ApplyDisplayMode(displayMode_);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        BeginPaint(hwnd_, &paint);
        if (player_) player_->RenderFrame(true);
        EndPaint(hwnd_, &paint);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR:
        if (displayMode_ != DisplayMode::Windowed && LOWORD(lParam) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_LBUTTONDBLCLK:
        ApplyDisplayMode(displayMode_ == DisplayMode::Windowed ? DisplayMode::Fullscreen : DisplayMode::Windowed);
        return 0;
    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const int offset = delta > 0 ? 5 : -5;
        SetVolume(static_cast<DWORD>(std::clamp(static_cast<int>(volume_) + offset, 0, 100)));
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            if (displayMode_ != DisplayMode::Windowed) ApplyDisplayMode(DisplayMode::Windowed);
            else StopPlayback();
            return 0;
        }
        if (wParam == VK_F11) {
            ApplyDisplayMode(displayMode_ == DisplayMode::Fullscreen ? DisplayMode::Windowed : DisplayMode::Fullscreen);
            return 0;
        }
        if (wParam == VK_F12) {
            ApplyDisplayMode(displayMode_ == DisplayMode::Exclusive ? DisplayMode::Windowed : DisplayMode::Exclusive);
            return 0;
        }
        if (wParam == VK_SPACE) {
            if (player_->IsPaused()) Play(false); else Pause();
            return 0;
        }
        if (wParam == VK_LEFT || wParam == VK_RIGHT) {
            const double offset = wParam == VK_LEFT ? -5.0 : 5.0;
            const double target = (std::max)(0.0, player_->Position() + offset);
            player_->Seek(target);
            UpdateSnapshotTimes();
            return 0;
        }
        if (wParam == VK_UP || wParam == VK_DOWN) {
            const int offset = wParam == VK_UP ? 5 : -5;
            SetVolume(static_cast<DWORD>(std::clamp(static_cast<int>(volume_) + offset, 0, 100)));
            return 0;
        }
        if (wParam == 'M') {
            SetMuted(!muted_);
            return 0;
        }
        break;
    case WM_CLOSE:
        StopPlayback();
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_DESTROY:
        KillTimer(hwnd_, kRenderTimer);
        KillTimer(hwnd_, kStateTimer);
        KillTimer(hwnd_, kAudioSaveTimer);
        renderTimerActive_ = false;
        if (keepAwakeActive_) {
            SetThreadExecutionState(ES_CONTINUOUS);
            keepAwakeActive_ = false;
        }
        if (audioSavePending_) {
            SaveAudioSettings(volume_, muted_);
            audioSavePending_ = false;
        }
        if (dlna_) dlna_->Stop();
        if (chromecast_) chromecast_->Stop();
        if (player_) player_->Shutdown();
        FlushLog();
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

void PlayerWindow::SetUri(std::wstring uri, std::wstring metadata, ActiveProtocol protocol) {
    uri = Trim(uri);
    Log(L"SetURI: " + uri + L" (metadata " + std::to_wstring(metadata.size()) + L" chars, protocol=" +
        std::to_wstring(static_cast<int>(protocol)) + L")");
    player_->Stop();
    {
        std::lock_guard lock(stateMutex_);
        uri_ = uri;
        metadata_ = std::move(metadata);
        loadedUri_.clear();
        const MediaMetadata parsed = ParseDidlMetadata(metadata_);
        title_ = !parsed.title.empty() ? parsed.title : uri_;
        artist_ = parsed.artist;
        transportStatus_ = L"OK";
        transportState_ = uri_.empty() ? L"NO_MEDIA_PRESENT" : L"STOPPED";
        duration_ = 0;
        position_ = 0;
        canSeek_ = false;
    }
    UpdateTitle();
    NotifyBothRenderersStateChanged();
    if (uri.empty()) {
        StopPlayback();
        return;
    }
    lastSetUriTime_ = std::chrono::steady_clock::now();
    suppressInitialRemotePlay_ = !settings_.autoPlay;

    const HRESULT hr = player_->SetSource(uri);
    if (FAILED(hr)) {
        LogError(L"SetSource failed", hr);
        ShowPlaybackError(hr);
        return;
    }
    {
        std::lock_guard lock(stateMutex_);
        loadedUri_ = uri_;
    }
    Log(L"SetSource OK, autoPlay=" + std::to_wstring(settings_.autoPlay ? 1 : 0));
    if (settings_.autoPlay) {
        ShowPlayer();
        Play(false);
    } else {
        SetTransportState(L"PAUSED_PLAYBACK");
    }
}

void PlayerWindow::SetNextUri(std::wstring uri, std::wstring metadata) {
    std::lock_guard lock(stateMutex_);
    nextUri_ = Trim(uri);
    nextMetadata_ = std::move(metadata);
}

void PlayerWindow::Play(bool fromRemote, ActiveProtocol protocol) {
    if (fromRemote && suppressInitialRemotePlay_) {
        suppressInitialRemotePlay_ = false;
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - lastSetUriTime_)
                                   .count();
        if (elapsedMs < 2000) {
            Log(L"Suppressed initial remote Play because autoPlay is disabled");
            SetTransportState(L"PAUSED_PLAYBACK");
            return;
        }
    }
    suppressInitialRemotePlay_ = false;
    // 协议互斥：DLNA 或 Chromecast 先到先得
    if (protocol != ActiveProtocol::None && protocol != activeProtocol_) {
        // 已经在 EnsureProtocolExclusive 中处理过了，这里无需重复
    }

    std::wstring uri;
    std::wstring loaded;
    {
        std::lock_guard lock(stateMutex_);
        uri = uri_;
        loaded = loadedUri_;
    }
    if (uri.empty()) return;
    if (loaded != uri) {
        ShowPlayer();
        const HRESULT hr = player_->SetSource(uri);
        if (FAILED(hr)) {
            ShowPlaybackError(hr);
            return;
        }
        std::lock_guard lock(stateMutex_);
        loadedUri_ = uri;
    }
    ShowPlayer();
    const HRESULT hr = player_->Play();
    Log(L"Play requested: " + HresultText(hr) + L" readyState=" +
        std::to_wstring(player_->ReadyState()) + L" video=" + std::to_wstring(player_->HasVideo() ? 1 : 0) +
        L" audio=" + std::to_wstring(player_->HasAudio() ? 1 : 0));
    if (FAILED(hr)) {
        ShowPlaybackError(hr);
        return;
    }
    SetTransportState(L"TRANSITIONING");
}

void PlayerWindow::Pause(ActiveProtocol protocol) {
    Log(L"Pause requested");
    const HRESULT hr = player_->Pause();
    if (FAILED(hr)) ShowPlaybackError(hr);
}

void PlayerWindow::StopPlayback(ActiveProtocol protocol) {
    Log(L"Stop requested");
    suppressInitialRemotePlay_ = false;
    if (player_) player_->Stop();
    if (displayMode_ == DisplayMode::Exclusive && player_) player_->SetExclusiveFullscreen(false);
    {
        std::lock_guard lock(stateMutex_);
        transportState_ = uri_.empty() ? L"NO_MEDIA_PRESENT" : L"STOPPED";
        transportStatus_ = L"OK";
        position_ = 0;
    }
    ShowWindow(hwnd_, SW_HIDE);
    UpdateExecutionState();
    UpdateRenderTimerState();
    UpdateTitle();
    NotifyBothRenderersStateChanged();
}

void PlayerWindow::Seek(const std::wstring& target, ActiveProtocol protocol) {
    const double seconds = RelativeTimeToSeconds(target);
    const HRESULT hr = player_->Seek(seconds);
    if (FAILED(hr)) ShowPlaybackError(hr);
    UpdateSnapshotTimes();
}

void PlayerWindow::SetVolume(DWORD volume) {
    volume = (std::min)(volume, 100ul);
    player_->SetVolume(volume);
    {
        std::lock_guard lock(stateMutex_);
        volume_ = volume;
        settings_.volume = volume;
    }
    ScheduleAudioSettingsSave();
    NotifyBothRenderersStateChanged();
}

void PlayerWindow::SetMuted(bool muted) {
    player_->SetMuted(muted);
    {
        std::lock_guard lock(stateMutex_);
        muted_ = muted;
        settings_.muted = muted;
    }
    ScheduleAudioSettingsSave();
    NotifyBothRenderersStateChanged();
}

void PlayerWindow::ScheduleAudioSettingsSave() {
    audioSavePending_ = true;
    SetTimer(hwnd_, kAudioSaveTimer, 500, nullptr);
}

PlaybackSnapshot PlayerWindow::Snapshot() {
    std::lock_guard lock(stateMutex_);
    PlaybackSnapshot snapshot;
    snapshot.transportState = transportState_;
    snapshot.transportStatus = transportStatus_;
    snapshot.uri = uri_;
    snapshot.metadata = metadata_;
    snapshot.nextUri = nextUri_;
    snapshot.nextMetadata = nextMetadata_;
    snapshot.title = title_;
    snapshot.artist = artist_;
    snapshot.duration = duration_;
    snapshot.position = position_;
    snapshot.volume = volume_;
    snapshot.muted = muted_;
    snapshot.canPlay = !uri_.empty();
    snapshot.canPause = transportState_ == L"PLAYING";
    snapshot.canSeek = canSeek_ && transportState_ != L"NO_MEDIA_PRESENT";
    return snapshot;
}

void PlayerWindow::UpdateExecutionState() {
    std::wstring state;
    {
        std::lock_guard lock(stateMutex_);
        state = transportState_;
    }
    const bool needAwake = IsWindowVisible(hwnd_) && (state == L"PLAYING" || state == L"TRANSITIONING");
    if (needAwake != keepAwakeActive_) {
        SetThreadExecutionState(needAwake ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
                                          : ES_CONTINUOUS);
        keepAwakeActive_ = needAwake;
    }
}

void PlayerWindow::UpdateRenderTimerState() {
    const bool visible = IsWindowVisible(hwnd_) != FALSE;
    std::wstring state;
    {
        std::lock_guard lock(stateMutex_);
        state = transportState_;
    }
    const bool needTimer = visible && (state == L"PLAYING" || state == L"TRANSITIONING");
    if (needTimer && !renderTimerActive_) {
        SetTimer(hwnd_, kRenderTimer, 16, nullptr);
        renderTimerActive_ = true;
    } else if (!needTimer && renderTimerActive_) {
        KillTimer(hwnd_, kRenderTimer);
        renderTimerActive_ = false;
    }
}

void PlayerWindow::UpdateTitle() {
    std::wstring title;
    std::wstring state;
    {
        std::lock_guard lock(stateMutex_);
        title = title_;
        state = transportState_;
    }
    std::wstring text = settings_.friendlyName;
    if (!title.empty()) text += L" - " + title;
    text += L" [" + StateText(state) + L"]";
    SetWindowTextW(hwnd_, text.c_str());
}

void PlayerWindow::SaveWindowedPlacement() {
    if (displayMode_ == DisplayMode::Windowed) GetWindowPlacement(hwnd_, &windowedPlacement_);
}

void PlayerWindow::ApplyDisplayMode(DisplayMode mode) {
    SaveWindowedPlacement();
    if (displayMode_ == DisplayMode::Exclusive && mode != DisplayMode::Exclusive) {
        player_->SetExclusiveFullscreen(false);
    }
    const HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    GetMonitorInfoW(monitor, &monitorInfo);
    const RECT bounds = monitorInfo.rcMonitor;

    if (mode == DisplayMode::Windowed) {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        SetWindowPlacement(hwnd_, &windowedPlacement_);
    } else {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd_, HWND_TOPMOST, bounds.left, bounds.top, bounds.right - bounds.left,
                     bounds.bottom - bounds.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        player_->Resize(bounds.right - bounds.left, bounds.bottom - bounds.top);
        if (mode == DisplayMode::Exclusive) {
            displayMode_ = mode;
            const HRESULT hr = player_->SetExclusiveFullscreen(true);
            if (FAILED(hr)) {
                LogError(L"Exclusive fullscreen failed", hr);
                displayMode_ = DisplayMode::Fullscreen;
            }
        }
    }
    displayMode_ = (mode == DisplayMode::Exclusive && displayMode_ == DisplayMode::Fullscreen)
                       ? DisplayMode::Fullscreen
                       : mode;
    SetForegroundWindow(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void PlayerWindow::ShowPlayer() {
    if (!IsWindowVisible(hwnd_)) {
        ShowWindow(hwnd_, SW_SHOWDEFAULT);
        ApplyDisplayMode(settings_.displayMode);
    }
    SetForegroundWindow(hwnd_);
    UpdateExecutionState();
    UpdateRenderTimerState();
}

void PlayerWindow::ReloadSettings() {
    const Settings previous = settings_;
    Settings updated = LoadSettings();
    updated.volume = volume_;
    updated.muted = muted_;
    settings_ = updated;
    if (previous.httpPort != settings_.httpPort || previous.friendlyName != settings_.friendlyName ||
        previous.deviceUuid != settings_.deviceUuid) {
        std::wstring error;
        if (!dlna_->Start(settings_, &error)) {
            LogWarn(L"Reload DLNA failed: " + error);
        }
        // Chromecast 也需要重启（mDNS 和 eureka_info 依赖 friendlyName/uuid）
        std::wstring ccError;
        if (!chromecast_->Start(settings_, &ccError)) {
            Log(ccError);
        }
    }
    if (IsWindowVisible(hwnd_) && previous.displayMode != settings_.displayMode) {
        ApplyDisplayMode(settings_.displayMode);
    }
    UpdateTitle();
}

void PlayerWindow::UpdateSnapshotTimes() {
    if (!player_) return;
    bool changed = false;
    {
        std::lock_guard lock(stateMutex_);
        const double duration = player_->Duration();
        const double position = player_->Position();
        changed = static_cast<unsigned long long>(duration_) != static_cast<unsigned long long>(duration);
        duration_ = duration;
        position_ = position;
    }
    if (changed) NotifyBothRenderersStateChanged();
}

void PlayerWindow::SetTransportState(const std::wstring& state) {
    {
        std::lock_guard lock(stateMutex_);
        transportState_ = state;
    }
    UpdateTitle();
    UpdateExecutionState();
    UpdateRenderTimerState();
    NotifyBothRenderersStateChanged();
}

void PlayerWindow::HandleEngineEvent(DWORD event, LPARAM param) {
    switch (event) {
    case MF_MEDIA_ENGINE_EVENT_LOADSTART:
        Log(L"Engine: LOADSTART");
        SetTransportState(L"TRANSITIONING");
        break;
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
        Log(L"Engine: LOADEDMETADATA/DURATIONCHANGE duration=" + std::to_wstring(player_->Duration()) +
            L" video=" + std::to_wstring(player_->HasVideo() ? 1 : 0) +
            L" audio=" + std::to_wstring(player_->HasAudio() ? 1 : 0) +
            L" readyState=" + std::to_wstring(player_->ReadyState()));
        UpdateSnapshotTimes();
        {
            std::lock_guard lock(stateMutex_);
            canSeek_ = duration_ > 0;
        }
        NotifyBothRenderersStateChanged();
        break;
    case MF_MEDIA_ENGINE_EVENT_PLAYING:
        Log(L"Engine: PLAYING");
        SetTransportState(L"PLAYING");
        break;
    case MF_MEDIA_ENGINE_EVENT_PAUSE:
        Log(L"Engine: PAUSE");
        if (Snapshot().transportState != L"STOPPED") SetTransportState(L"PAUSED_PLAYBACK");
        break;
    case MF_MEDIA_ENGINE_EVENT_SEEKED:
    case MF_MEDIA_ENGINE_EVENT_TIMEUPDATE:
        UpdateSnapshotTimes();
        break;
    case MF_MEDIA_ENGINE_EVENT_ENDED: {
        Log(L"Engine: ENDED");
        UpdateSnapshotTimes();
        std::wstring queuedUri;
        std::wstring queuedMeta;
        {
            std::lock_guard lock(stateMutex_);
            if (!nextUri_.empty()) {
                queuedUri = std::move(nextUri_);
                queuedMeta = std::move(nextMetadata_);
                nextUri_.clear();
                nextMetadata_.clear();
            }
        }
        if (!queuedUri.empty()) {
            Log(L"Auto-advancing to queued NextAVTransportURI");
            SetUri(std::move(queuedUri), std::move(queuedMeta));
        } else {
            SetTransportState(L"STOPPED");
        }
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_ERROR:
        LogError(L"Engine: ERROR", static_cast<HRESULT>(param));
        ShowPlaybackError(static_cast<HRESULT>(param));
        break;
    default:
        LogDebug(L"Engine: event " + std::to_wstring(event) + L" param=" + std::to_wstring(param));
        break;
    }
}

void PlayerWindow::ShowPlaybackError(HRESULT hr) {
    {
        std::lock_guard lock(stateMutex_);
        transportState_ = L"STOPPED";
        transportStatus_ = L"ERROR_OCCURRED";
    }
    UpdateTitle();
    UpdateExecutionState();
    UpdateRenderTimerState();
    NotifyBothRenderersStateChanged();
    LogError(L"Playback failed", hr);
}

void PlayerWindow::EnsureProtocolExclusive(ActiveProtocol incoming) {
    // 当新协议进来时，如果已有其他协议在控制，则先停止当前播放
    // 实现"同时只能播放一个输入"的互斥逻辑
    if (incoming == ActiveProtocol::None) return;
    if (activeProtocol_ == incoming) return;

    if (activeProtocol_ != ActiveProtocol::None) {
        Log(L"Protocol switch: " + std::to_wstring(static_cast<int>(activeProtocol_)) +
            L" -> " + std::to_wstring(static_cast<int>(incoming)) +
            L"，停止当前播放以实现单输入互斥");
        // 停止当前播放（仅清除 URI，不关闭窗口）
        if (player_) player_->Stop();
        {
            std::lock_guard lock(stateMutex_);
            transportState_ = uri_.empty() ? L"NO_MEDIA_PRESENT" : L"STOPPED";
            transportStatus_ = L"OK";
            position_ = 0;
        }
    }
    activeProtocol_ = incoming;
}

void PlayerWindow::NotifyBothRenderersStateChanged() {
    if (dlna_) dlna_->NotifyStateChanged();
    if (chromecast_) chromecast_->NotifyStateChanged();
}

} // namespace app
