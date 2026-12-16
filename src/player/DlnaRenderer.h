#pragma once

#include "Common.h"

namespace app {

struct PlaybackSnapshot {
    std::wstring transportState = L"STOPPED";
    std::wstring transportStatus = L"OK";
    std::wstring uri;
    std::wstring metadata;
    std::wstring nextUri;
    std::wstring nextMetadata;
    std::wstring title;
    std::wstring artist;
    double duration = 0;
    double position = 0;
    DWORD volume = 80;
    bool muted = false;
    bool canPlay = false;
    bool canPause = false;
    bool canSeek = false;
};

struct DlnaCallbacks {
    std::function<void(std::wstring, std::wstring)> setUri;
    std::function<void(std::wstring, std::wstring)> setNextUri;
    std::function<void()> play;
    std::function<void()> pause;
    std::function<void()> stop;
    std::function<void(std::wstring)> seek;
    std::function<void(DWORD)> volume;
    std::function<void(bool)> mute;
    std::function<PlaybackSnapshot()> snapshot;
};

class DlnaRenderer final {
public:
    explicit DlnaRenderer(DlnaCallbacks callbacks);
    ~DlnaRenderer();
    DlnaRenderer(const DlnaRenderer&) = delete;
    DlnaRenderer& operator=(const DlnaRenderer&) = delete;

    bool Start(const Settings& settings, std::wstring* error = nullptr);
    void Stop();
    void NotifyStateChanged();
    bool IsListening() const;
    std::vector<std::wstring> ActiveAddresses() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app
