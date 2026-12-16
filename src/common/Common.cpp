#include "Common.h"

#include <ShlObj.h>
#include <combaseapi.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace app {
namespace {
constexpr wchar_t kRegistryPath[] = L"Software\\NextDLNAPlayer";
// 仅用于从旧品牌升级时接管已有配置；新配置始终写入 kRegistryPath。
constexpr wchar_t kLegacyRegistryPath[] = L"Software\\MyDLNAPlayer";
constexpr uintmax_t kMaxLogBytes = 2 * 1024 * 1024;

std::mutex g_logMutex;
std::filesystem::path g_logPath;
std::ofstream g_logStream;
uintmax_t g_logBytes = 0;
std::atomic<int> g_logMinLevel{static_cast<int>(LogLevel::Info)};

const char* LevelTag(LogLevel level) {
    switch (level) {
    case LogLevel::Debug: return "[DBG] ";
    case LogLevel::Info:  return "[INF] ";
    case LogLevel::Warn:  return "[WRN] ";
    case LogLevel::Error: return "[ERR] ";
    }
    return "[INF] ";
}

void RotateLogIfNeededLocked() {
    if (g_logPath.empty()) return;
    if (g_logBytes < kMaxLogBytes) return;
    if (g_logStream.is_open()) {
        g_logStream.flush();
        g_logStream.close();
    }
    std::error_code ec;
    const std::filesystem::path backup = g_logPath.wstring() + L".old";
    std::filesystem::remove(backup, ec);
    std::filesystem::rename(g_logPath, backup, ec);
    g_logBytes = 0;
}

void EnsureLogOpenLocked() {
    if (g_logPath.empty()) return;
    RotateLogIfNeededLocked();
    if (!g_logStream.is_open()) {
        g_logStream.open(g_logPath, std::ios::app | std::ios::binary);
        std::error_code ec;
        g_logBytes = std::filesystem::exists(g_logPath, ec) ? std::filesystem::file_size(g_logPath, ec) : 0;
    }
}

DWORD ReadDword(HKEY key, const wchar_t* name, DWORD fallback) {
    DWORD value = fallback;
    DWORD size = sizeof(value);
    const auto status = RegGetValueW(key, nullptr, name, RRF_RT_REG_DWORD, nullptr, &value, &size);
    return status == ERROR_SUCCESS ? value : fallback;
}

std::wstring ReadString(HKEY key, const wchar_t* name, const std::wstring& fallback) {
    DWORD bytes = 0;
    if (RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes < sizeof(wchar_t)) {
        return fallback;
    }
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, value.data(), &bytes) != ERROR_SUCCESS) {
        return fallback;
    }
    // RegGetValueW 探测长度会多报，按实际写入长度收缩后去掉所有结尾 NUL
    value.resize(std::min(value.size(), static_cast<size_t>(bytes / sizeof(wchar_t))));
    while (!value.empty() && value.back() == L'\0') {
        value.pop_back();
    }
    return value;
}

std::wstring NewGuid() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) {
        return L"5a53a11e-c9a8-43de-b5cc-df62b0f774f1";
    }
    wchar_t buffer[40]{};
    StringFromGUID2(guid, buffer, static_cast<int>(std::size(buffer)));
    return buffer;
}

void ClampAndValidate(Settings& settings) {
    if (settings.friendlyName.empty()) {
        settings.friendlyName = L"Next DLNA Player";
    }
    if (settings.friendlyName.size() > 64) {
        settings.friendlyName.resize(64);
    }
    if (settings.httpPort < 1024 || settings.httpPort > 65535) {
        settings.httpPort = 49200;
    }
    if (static_cast<DWORD>(settings.displayMode) > static_cast<DWORD>(DisplayMode::Exclusive)) {
        settings.displayMode = DisplayMode::Windowed;
    }
    settings.volume = (std::min)(settings.volume, 100ul);
}

void ReadSettings(HKEY key, Settings& settings) {
    settings.friendlyName = ReadString(key, L"FriendlyName", settings.friendlyName);
    settings.httpPort = ReadDword(key, L"HttpPort", settings.httpPort);
    settings.displayMode = static_cast<DisplayMode>(ReadDword(key, L"DisplayMode", 0));
    settings.autoPlay = ReadDword(key, L"AutoPlay", 1) != 0;
    settings.volume = ReadDword(key, L"Volume", settings.volume);
    settings.muted = ReadDword(key, L"Muted", 0) != 0;
    settings.deviceUuid = ReadString(key, L"DeviceUuid", L"");
}
} // namespace

Settings LoadSettings() {
    Settings settings;
    HKEY key = nullptr;
    bool migrated = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        ReadSettings(key, settings);
        RegCloseKey(key);
    } else if (RegOpenKeyExW(HKEY_CURRENT_USER, kLegacyRegistryPath, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        // 产品改名后首次启动时复制旧配置（包含自定义设备名和 UDN），避免设备重新配对。
        ReadSettings(key, settings);
        RegCloseKey(key);
        migrated = true;
    }
    ClampAndValidate(settings);
    const bool needsUuid = settings.deviceUuid.empty();
    if (needsUuid) {
        settings.deviceUuid = NewGuid();
    }
    if (migrated) {
        SaveSettings(settings);
    } else if (needsUuid) {
        HKEY writable = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0, KEY_SET_VALUE,
                            nullptr, &writable, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(writable, L"DeviceUuid", 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(settings.deviceUuid.c_str()),
                           static_cast<DWORD>((settings.deviceUuid.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(writable);
        }
    }
    return settings;
}

bool SaveSettings(const Settings& input, std::wstring* error) {
    Settings settings = input;
    ClampAndValidate(settings);
    HKEY key = nullptr;
    const auto status = RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0,
                                       KEY_SET_VALUE, nullptr, &key, nullptr);
    if (status != ERROR_SUCCESS) {
        if (error) *error = L"无法打开配置注册表项。";
        return false;
    }
    auto setDword = [&](const wchar_t* name, DWORD value) {
        return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value),
                              sizeof(value)) == ERROR_SUCCESS;
    };
    auto setString = [&](const wchar_t* name, const std::wstring& value) {
        return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                              static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    };
    const bool ok = setString(L"FriendlyName", settings.friendlyName) &&
                    setDword(L"HttpPort", settings.httpPort) &&
                    setDword(L"DisplayMode", static_cast<DWORD>(settings.displayMode)) &&
                    setDword(L"AutoPlay", settings.autoPlay ? 1 : 0) &&
                    setDword(L"Volume", settings.volume) &&
                    setDword(L"Muted", settings.muted ? 1 : 0) &&
                    setString(L"DeviceUuid", settings.deviceUuid);
    RegCloseKey(key);
    if (!ok && error) *error = L"写入配置失败。";
    return ok;
}

bool SaveAudioSettings(DWORD volume, bool muted) {
    volume = (std::min)(volume, 100ul);
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryPath, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD muteVal = muted ? 1 : 0;
    const bool ok =
        RegSetValueExW(key, L"Volume", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&volume),
                       sizeof(volume)) == ERROR_SUCCESS &&
        RegSetValueExW(key, L"Muted", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&muteVal),
                       sizeof(muteVal)) == ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}

std::wstring GetModulePath() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length);
    return path;
}

std::wstring GetModuleDirectory() {
    return std::filesystem::path(GetModulePath()).parent_path().wstring();
}

std::wstring Utf8ToWide(std::string_view value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                        static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) return L"";
    std::wstring result(size, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                        result.data(), size);
    return result;
}

std::string WideToUtf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                        result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring Trim(std::wstring_view value) {
    const auto first = value.find_first_not_of(L" \t\r\n");
    if (first == std::wstring_view::npos) return L"";
    const auto last = value.find_last_not_of(L" \t\r\n");
    return std::wstring(value.substr(first, last - first + 1));
}

std::wstring XmlEscape(std::wstring_view value) {
    std::wstring result;
    result.reserve(value.size());
    for (const wchar_t ch : value) {
        switch (ch) {
        case L'&': result += L"&amp;"; break;
        case L'<': result += L"&lt;"; break;
        case L'>': result += L"&gt;"; break;
        case L'\"': result += L"&quot;"; break;
        case L'\'': result += L"&apos;"; break;
        default: result += ch; break;
        }
    }
    return result;
}

std::wstring SecondsToRelativeTime(double seconds) {
    if (seconds < 0 || !std::isfinite(seconds)) seconds = 0;
    const auto total = static_cast<unsigned long long>(seconds + 0.5);
    const auto hours = total / 3600;
    const auto minutes = (total % 3600) / 60;
    const auto secs = total % 60;
    wchar_t result[64]{};
    swprintf_s(result, L"%02llu:%02llu:%02llu", hours, minutes, secs);
    return result;
}

double RelativeTimeToSeconds(std::wstring_view value) {
    std::wstring text = Trim(value);
    if (text.empty()) return 0.0;
    if (text.front() == L'+') text.erase(0, 1);
    if (text.empty() || text.front() == L'-') return 0.0;

    // 兼容 HH:MM:SS.fff / HH:MM:SS / MM:SS.fff / MM:SS
    unsigned h = 0, m = 0;
    double s = 0.0;
    if (swscanf_s(text.c_str(), L"%u:%u:%lf", &h, &m, &s) == 3) {
        if (!std::isfinite(s) || s < 0.0) return 0.0;
        return h * 3600.0 + m * 60.0 + s;
    }
    if (swscanf_s(text.c_str(), L"%u:%lf", &m, &s) == 2) {
        if (!std::isfinite(s) || s < 0.0) return 0.0;
        return m * 60.0 + s;
    }
    return 0.0;
}

RECT ComputeLetterboxRect(UINT videoWidth, UINT videoHeight, UINT targetWidth, UINT targetHeight) {
    if (targetWidth == 0 || targetHeight == 0) {
        return RECT{0, 0, 0, 0};
    }
    if (videoWidth == 0 || videoHeight == 0) {
        return RECT{0, 0, static_cast<LONG>(targetWidth), static_cast<LONG>(targetHeight)};
    }
    const double videoAspect = static_cast<double>(videoWidth) / static_cast<double>(videoHeight);
    const double targetAspect = static_cast<double>(targetWidth) / static_cast<double>(targetHeight);
    LONG dstWidth = static_cast<LONG>(targetWidth);
    LONG dstHeight = static_cast<LONG>(targetHeight);
    if (videoAspect > targetAspect) {
        dstHeight = (std::max)(1L, static_cast<LONG>(std::llround(targetWidth / videoAspect)));
    } else if (videoAspect < targetAspect) {
        dstWidth = (std::max)(1L, static_cast<LONG>(std::llround(targetHeight * videoAspect)));
    }
    const LONG left = (static_cast<LONG>(targetWidth) - dstWidth) / 2;
    const LONG top = (static_cast<LONG>(targetHeight) - dstHeight) / 2;
    return RECT{left, top, left + dstWidth, top + dstHeight};
}

std::wstring GetLogDirectory(bool systemLog) {
    wchar_t folder[MAX_PATH]{};
    const int csidl = systemLog ? CSIDL_COMMON_APPDATA : CSIDL_LOCAL_APPDATA;
    if (FAILED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, folder))) return {};
    return (std::filesystem::path(folder) / L"NextDLNAPlayer" / L"Logs").wstring();
}

void InitializeLog(std::wstring_view fileName, bool systemLog, LogLevel minLevel) {
    const std::wstring dir = GetLogDirectory(systemLog);
    if (dir.empty()) return;
    std::lock_guard lock(g_logMutex);
    if (g_logStream.is_open()) {
        g_logStream.flush();
        g_logStream.close();
    }
    g_logMinLevel.store(static_cast<int>(minLevel), std::memory_order_relaxed);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    g_logPath = std::filesystem::path(dir) / fileName;
    g_logBytes = std::filesystem::exists(g_logPath, ec) ? std::filesystem::file_size(g_logPath, ec) : 0;
    RotateLogIfNeededLocked();
    EnsureLogOpenLocked();
}

void SetLogLevel(LogLevel level) {
    g_logMinLevel.store(static_cast<int>(level), std::memory_order_relaxed);
}

void Log(std::wstring_view message, LogLevel level) {
    if (static_cast<int>(level) < g_logMinLevel.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_logMutex);
    EnsureLogOpenLocked();
    if (!g_logStream.is_open()) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char timestamp[64]{};
    sprintf_s(timestamp, "%04u-%02u-%02u %02u:%02u:%02u.%03u ", now.wYear, now.wMonth, now.wDay,
              now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    const std::string line = std::string(timestamp) + LevelTag(level) + WideToUtf8(message) + "\r\n";
    g_logStream.write(line.data(), static_cast<std::streamsize>(line.size()));
    g_logBytes += line.size();
    if (level >= LogLevel::Warn) {
        g_logStream.flush();
    }
}

void LogDebug(std::wstring_view message) {
    Log(message, LogLevel::Debug);
}

void LogWarn(std::wstring_view message) {
    Log(message, LogLevel::Warn);
}

void FlushLog() {
    std::lock_guard lock(g_logMutex);
    if (g_logStream.is_open()) g_logStream.flush();
}

std::wstring HresultText(HRESULT hr) {
    wchar_t* buffer = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, hr, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                   reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring result = buffer ? Trim(buffer) : L"未知错误";
    if (buffer) LocalFree(buffer);
    wchar_t code[32]{};
    swprintf_s(code, L" (0x%08lX)", static_cast<unsigned long>(hr));
    return result + code;
}

void LogError(std::wstring_view operation, HRESULT hr) {
    Log(std::wstring(operation) + L": " + HresultText(hr), LogLevel::Error);
}

} // namespace app
