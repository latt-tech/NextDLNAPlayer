#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <wrl/client.h>

namespace app {

inline constexpr wchar_t kProductName[] = L"NextDLNAPlayer";
inline constexpr wchar_t kServiceName[] = L"NextDLNAPlayerService";
inline constexpr wchar_t kPlayerWindowClass[] = L"NextDLNAPlayer.PlayerWindow";
inline constexpr wchar_t kSettingsWindowClass[] = L"NextDLNAPlayer.SettingsHost";
inline constexpr wchar_t kSettingsChangedMessage[] = L"NextDLNAPlayer.SettingsChanged";
inline constexpr wchar_t kGracefulStopMessage[] = L"NextDLNAPlayer.GracefulStop";
inline constexpr wchar_t kPlayerSingleInstanceMutex[] = L"Local\\NextDLNAPlayer.Player";
inline constexpr wchar_t kSettingsSingleInstanceMutex[] = L"Local\\NextDLNAPlayer.Settings";

// Posted to the player window; lParam owns the command's heap-allocated payload where applicable.
inline constexpr UINT kDmSetUri = WM_APP + 1;
inline constexpr UINT kDmPlay = WM_APP + 2;
inline constexpr UINT kDmPause = WM_APP + 3;
inline constexpr UINT kDmStop = WM_APP + 4;
inline constexpr UINT kDmSeek = WM_APP + 5;
inline constexpr UINT kDmVolume = WM_APP + 6;
inline constexpr UINT kDmMute = WM_APP + 7;
inline constexpr UINT kDmMediaEngineEvent = WM_APP + 8;
inline constexpr UINT kDmRenderFrame = WM_APP + 9;
inline constexpr UINT kDmSetNextUri = WM_APP + 10;

enum class DisplayMode : DWORD {
    Windowed = 0,
    Fullscreen = 1,
    Exclusive = 2,
};

enum class LogLevel : int {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

struct Settings {
    std::wstring friendlyName = L"Next DLNA Player";
    DWORD httpPort = 49200;
    DisplayMode displayMode = DisplayMode::Windowed;
    bool autoPlay = true;
    DWORD volume = 80;
    bool muted = false;
    std::wstring deviceUuid;
};

struct MediaMetadata {
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring albumArtUri;
};

Settings LoadSettings();
bool SaveSettings(const Settings& settings, std::wstring* error = nullptr);
bool SaveAudioSettings(DWORD volume, bool muted);
std::wstring GetModulePath();
std::wstring GetModuleDirectory();
std::wstring Utf8ToWide(std::string_view value);
std::string WideToUtf8(std::wstring_view value);
std::wstring Trim(std::wstring_view value);
std::wstring XmlEscape(std::wstring_view value);
std::wstring XmlElementText(std::wstring_view xml, std::wstring_view localName);
std::unordered_map<std::wstring, std::wstring> XmlParseElements(
    std::wstring_view xml, const std::vector<std::wstring_view>& localNames);
MediaMetadata ParseDidlMetadata(std::wstring_view didl);
std::wstring SecondsToRelativeTime(double seconds);
double RelativeTimeToSeconds(std::wstring_view value);
RECT ComputeLetterboxRect(UINT videoWidth, UINT videoHeight, UINT targetWidth, UINT targetHeight);

void InitializeLog(std::wstring_view fileName, bool systemLog = false,
                   LogLevel minLevel = LogLevel::Info);
void SetLogLevel(LogLevel level);
void Log(std::wstring_view message, LogLevel level = LogLevel::Info);
void LogDebug(std::wstring_view message);
void LogWarn(std::wstring_view message);
void LogError(std::wstring_view operation, HRESULT hr);
void FlushLog();
std::wstring GetLogDirectory(bool systemLog = false);
std::wstring HresultText(HRESULT hr);

class SingleInstance final {
public:
    explicit SingleInstance(const wchar_t* name) {
        handle_ = CreateMutexW(nullptr, TRUE, name);
        alreadyRunning_ = !handle_ || GetLastError() == ERROR_ALREADY_EXISTS;
    }
    ~SingleInstance() {
        if (handle_) {
            ReleaseMutex(handle_);
            CloseHandle(handle_);
        }
    }
    SingleInstance(const SingleInstance&) = delete;
    SingleInstance& operator=(const SingleInstance&) = delete;
    bool alreadyRunning() const { return alreadyRunning_; }

private:
    HANDLE handle_ = nullptr;
    bool alreadyRunning_ = false;
};

inline std::wstring SoapEnvelope(std::wstring_view action, std::wstring_view serviceType,
                                 std::wstring_view arguments) {
    std::wstring body = L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        L"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        L"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        L"<s:Body><u:";
    body += action;
    body += L"Response xmlns:u=\"";
    body += serviceType;
    body += L"\">";
    body += arguments;
    body += L"</u:";
    body += action;
    body += L"Response></s:Body></s:Envelope>";
    return body;
}

} // namespace app
