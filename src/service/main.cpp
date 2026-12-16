#include "Common.h"

#include <TlHelp32.h>
#include <UserEnv.h>
#include <WtsApi32.h>

#include <iostream>
#include <map>

namespace app {
namespace {

// 仅用于升级时移除旧品牌服务，避免它继续拉起旧版进程。
constexpr wchar_t kLegacyServiceName[] = L"MyDLNAPlayerService";
SERVICE_STATUS g_serviceStatus{};
SERVICE_STATUS_HANDLE g_serviceStatusHandle = nullptr;
HANDLE g_stopEvent = nullptr;
HANDLE g_sessionChangeEvent = nullptr;

void ReportStatus(DWORD state, DWORD win32ExitCode = NO_ERROR, DWORD waitHint = 0) {
    static DWORD checkpoint = 1;
    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState = state;
    g_serviceStatus.dwWin32ExitCode = win32ExitCode;
    g_serviceStatus.dwWaitHint = waitHint;
    g_serviceStatus.dwControlsAccepted =
        state == SERVICE_START_PENDING
            ? 0
            : (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE);
    if (state == SERVICE_RUNNING || state == SERVICE_STOPPED) {
        g_serviceStatus.dwCheckPoint = 0;
    } else {
        g_serviceStatus.dwCheckPoint = checkpoint++;
    }
    if (g_serviceStatusHandle) SetServiceStatus(g_serviceStatusHandle, &g_serviceStatus);
}

DWORD WINAPI ServiceControlHandler(DWORD control, DWORD, void*, void*) {
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        ReportStatus(SERVICE_STOP_PENDING, NO_ERROR, 10000);
        if (g_stopEvent) SetEvent(g_stopEvent);
        return NO_ERROR;
    }
    if (control == SERVICE_CONTROL_SESSIONCHANGE) {
        if (g_sessionChangeEvent) SetEvent(g_sessionChangeEvent);
        return NO_ERROR;
    }
    if (control == SERVICE_CONTROL_INTERROGATE) {
        ReportStatus(g_serviceStatus.dwCurrentState);
        return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

bool SamePath(std::wstring_view left, std::wstring_view right) {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

HANDLE OpenExistingProcessInSession(const std::wstring& executablePath, DWORD sessionId, DWORD* outPid) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return nullptr;
    PROCESSENTRY32W entry{sizeof(entry)};
    HANDLE found = nullptr;
    if (Process32FirstW(snapshot, &entry)) {
        std::wstring path(32768, L'\0');
        do {
            DWORD processSession = MAXDWORD;
            if (!ProcessIdToSessionId(entry.th32ProcessID, &processSession) ||
                processSession != sessionId) {
                continue;
            }
            const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                               FALSE, entry.th32ProcessID);
            if (!process) continue;
            DWORD pathLength = static_cast<DWORD>(path.size());
            if (QueryFullProcessImageNameW(process, 0, path.data(), &pathLength) &&
                SamePath(std::wstring_view(path.data(), pathLength), executablePath)) {
                found = process;
                if (outPid) *outPid = entry.th32ProcessID;
                break;
            }
            CloseHandle(process);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

HANDLE LaunchInSession(DWORD sessionId, const std::wstring& executablePath, DWORD* outPid) {
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken)) {
        LogError(L"WTSQueryUserToken failed", HRESULT_FROM_WIN32(GetLastError()));
        return nullptr;
    }
    HANDLE primaryToken = nullptr;
    BOOL duplicated = DuplicateTokenEx(userToken, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                                       TokenPrimary, &primaryToken);
    CloseHandle(userToken);
    if (!duplicated) {
        LogError(L"DuplicateTokenEx failed", HRESULT_FROM_WIN32(GetLastError()));
        return nullptr;
    }

    void* environment = nullptr;
    if (!CreateEnvironmentBlock(&environment, primaryToken, FALSE)) {
        environment = nullptr;
        LogError(L"CreateEnvironmentBlock failed", HRESULT_FROM_WIN32(GetLastError()));
    }
    std::wstring command = L"\"" + executablePath + L"\" --service-managed";
    std::wstring workingDirectory = std::filesystem::path(executablePath).parent_path().wstring();
    STARTUPINFOW startup{sizeof(startup)};
    startup.lpDesktop = const_cast<wchar_t*>(L"winsta0\\default");
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessAsUserW(
        primaryToken, executablePath.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_DEFAULT_ERROR_MODE, environment,
        workingDirectory.c_str(), &startup, &process);
    const DWORD launchError = created ? ERROR_SUCCESS : GetLastError();
    if (environment) DestroyEnvironmentBlock(environment);
    CloseHandle(primaryToken);
    if (!created) {
        LogError(L"CreateProcessAsUser failed for " + executablePath, HRESULT_FROM_WIN32(launchError));
        return nullptr;
    }
    CloseHandle(process.hThread);
    if (outPid) *outPid = process.dwProcessId;
    Log(L"Launched session " + std::to_wstring(sessionId) + L" (pid " +
        std::to_wstring(process.dwProcessId) + L"): " + executablePath);
    return process.hProcess;
}

void RequestGracefulStopInSessions() {
    const UINT stopMsg = RegisterWindowMessageW(kGracefulStopMessage);
    if (stopMsg != 0) {
        PostMessageW(HWND_BROADCAST, stopMsg, 0, 0);
    }
}

void TerminateRemainingProcesses(const std::vector<std::wstring>& executablePaths) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W entry{sizeof(entry)};
    if (Process32FirstW(snapshot, &entry)) {
        std::wstring path(32768, L'\0');
        do {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                                         FALSE, entry.th32ProcessID);
            if (!process) continue;
            DWORD pathLength = static_cast<DWORD>(path.size());
            if (QueryFullProcessImageNameW(process, 0, path.data(), &pathLength)) {
                const std::wstring_view image(path.data(), pathLength);
                const bool managed = std::any_of(executablePaths.begin(), executablePaths.end(),
                                                 [&](const std::wstring& exe) { return SamePath(image, exe); });
                if (managed) {
                    TerminateProcess(process, 0);
                    WaitForSingleObject(process, 2000);
                }
            }
            CloseHandle(process);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
}

class Supervisor final {
public:
    Supervisor() : directory_(GetModuleDirectory()) {
        executables_ = {
            (std::filesystem::path(directory_) / L"NextDLNAPlayer.exe").wstring(),
            (std::filesystem::path(directory_) / L"NextDLNASettings.exe").wstring(),
        };
    }

    ~Supervisor() {
        for (auto& [key, entry] : tracked_) {
            if (entry.handle) CloseHandle(entry.handle);
        }
        tracked_.clear();
    }

    void Run() {
        Log(L"NextDLNAPlayer service supervisor started (event-driven)");
        while (WaitForSingleObject(g_stopEvent, 0) == WAIT_TIMEOUT) {
            ReapExitedChildren();
            EnsureActiveSessionProcesses();

            std::vector<HANDLE> waitHandles;
            waitHandles.reserve(2 + tracked_.size());
            waitHandles.push_back(g_stopEvent);
            waitHandles.push_back(g_sessionChangeEvent);
            for (const auto& [key, entry] : tracked_) {
                if (entry.handle && waitHandles.size() < MAXIMUM_WAIT_OBJECTS) {
                    waitHandles.push_back(entry.handle);
                }
            }

            const DWORD timeoutMs = ComputeNextWaitMs();
            const DWORD result = WaitForMultipleObjects(
                static_cast<DWORD>(waitHandles.size()), waitHandles.data(), FALSE, timeoutMs);
            if (result == WAIT_OBJECT_0) break;
        }

        GracefulShutdownChildren();
        Log(L"NextDLNAPlayer service supervisor stopped");
        FlushLog();
    }

private:
    struct TrackedKey {
        DWORD sessionId = 0;
        size_t exeIndex = 0;
        bool operator<(const TrackedKey& other) const {
            return std::tie(sessionId, exeIndex) < std::tie(other.sessionId, other.exeIndex);
        }
    };

    struct TrackedProcess {
        HANDLE handle = nullptr;
        DWORD pid = 0;
        unsigned rapidFailCount = 0;
        std::chrono::steady_clock::time_point lastLaunch{};
        std::chrono::steady_clock::time_point nextRetry{};
    };

    DWORD ComputeNextWaitMs() const {
        DWORD waitMs = 60000; // 60s 低频兜底检查；平时完全靠句柄事件零轮询唤醒
        const auto now = std::chrono::steady_clock::now();
        for (const auto& [key, entry] : tracked_) {
            if (!entry.handle && entry.nextRetry > now) {
                const auto remain =
                    std::chrono::duration_cast<std::chrono::milliseconds>(entry.nextRetry - now).count();
                waitMs = (std::min)(waitMs, static_cast<DWORD>((std::max)(100LL, remain)));
            }
        }
        return waitMs;
    }

    void ReapExitedChildren() {
        const auto now = std::chrono::steady_clock::now();
        for (auto& [key, entry] : tracked_) {
            if (!entry.handle) continue;
            if (WaitForSingleObject(entry.handle, 0) == WAIT_OBJECT_0) {
                DWORD exitCode = 0;
                GetExitCodeProcess(entry.handle, &exitCode);
                CloseHandle(entry.handle);
                entry.handle = nullptr;
                entry.pid = 0;

                const auto aliveMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - entry.lastLaunch).count();
                if (aliveMs < 3000) {
                    ++entry.rapidFailCount;
                    static constexpr unsigned kBackoffSec[] = {1, 2, 5, 15, 30};
                    const unsigned sec =
                        kBackoffSec[(std::min)(entry.rapidFailCount - 1,
                                               static_cast<unsigned>(std::size(kBackoffSec) - 1))];
                    entry.nextRetry = now + std::chrono::seconds(sec);
                    LogWarn(L"Managed process exited rapidly (code=" + std::to_wstring(exitCode) +
                            L"), backing off " + std::to_wstring(sec) + L"s");
                } else {
                    entry.rapidFailCount = 0;
                    entry.nextRetry = now;
                    Log(L"Managed process exited (code=" + std::to_wstring(exitCode) + L"), restarting");
                }
            }
        }
    }

    void EnsureActiveSessionProcesses() {
        WTS_SESSION_INFOW* sessions = nullptr;
        DWORD count = 0;
        if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
            LogError(L"WTSEnumerateSessions failed", HRESULT_FROM_WIN32(GetLastError()));
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        for (DWORD index = 0; index < count; ++index) {
            if (sessions[index].State != WTSActive || sessions[index].SessionId == 0) continue;
            const DWORD sessionId = sessions[index].SessionId;
            for (size_t exeIdx = 0; exeIdx < executables_.size(); ++exeIdx) {
                const auto& executable = executables_[exeIdx];
                if (!std::filesystem::exists(executable)) continue;
                const TrackedKey key{sessionId, exeIdx};
                auto& entry = tracked_[key];
                if (entry.handle) continue;
                if (now < entry.nextRetry) continue;

                // 先检查是否已有同路径进程在该会话中运行，避免重复拉起
                DWORD existingPid = 0;
                if (HANDLE existing = OpenExistingProcessInSession(executable, sessionId, &existingPid)) {
                    entry.handle = existing;
                    entry.pid = existingPid;
                    entry.lastLaunch = now;
                    continue;
                }

                DWORD pid = 0;
                if (HANDLE launched = LaunchInSession(sessionId, executable, &pid)) {
                    entry.handle = launched;
                    entry.pid = pid;
                    entry.lastLaunch = now;
                } else {
                    entry.nextRetry = now + std::chrono::seconds(5);
                }
            }
        }
        WTSFreeMemory(sessions);
    }

    void GracefulShutdownChildren() {
        RequestGracefulStopInSessions();
        std::vector<HANDLE> handles;
        for (const auto& [key, entry] : tracked_) {
            if (entry.handle) handles.push_back(entry.handle);
        }
        if (!handles.empty()) {
            WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), TRUE, 3000);
        }
        TerminateRemainingProcesses(executables_);
    }

    std::wstring directory_;
    std::vector<std::wstring> executables_;
    std::map<TrackedKey, TrackedProcess> tracked_;
};

void WINAPI ServiceMain(DWORD, wchar_t**) {
    g_serviceStatusHandle = RegisterServiceCtrlHandlerExW(kServiceName, &ServiceControlHandler, nullptr);
    if (!g_serviceStatusHandle) return;
    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 5000);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_sessionChangeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_stopEvent || !g_sessionChangeEvent) {
        if (g_stopEvent) CloseHandle(g_stopEvent);
        if (g_sessionChangeEvent) CloseHandle(g_sessionChangeEvent);
        g_stopEvent = nullptr;
        g_sessionChangeEvent = nullptr;
        ReportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }
    ReportStatus(SERVICE_RUNNING);
    try {
        Supervisor supervisor;
        supervisor.Run();
    } catch (const std::exception& error) {
        Log(L"Service exception: " + Utf8ToWide(error.what()), LogLevel::Error);
    } catch (...) {
        Log(L"Unknown service exception", LogLevel::Error);
    }
    CloseHandle(g_stopEvent);
    CloseHandle(g_sessionChangeEvent);
    g_stopEvent = nullptr;
    g_sessionChangeEvent = nullptr;
    FlushLog();
    ReportStatus(SERVICE_STOPPED);
}

std::wstring Quote(const std::wstring& value) {
    return L"\"" + value + L"\"";
}

void RemoveLegacyService(SC_HANDLE manager) {
    SC_HANDLE legacy = OpenServiceW(manager, kLegacyServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!legacy) return;
    SERVICE_STATUS status{};
    if (ControlService(legacy, SERVICE_CONTROL_STOP, &status)) {
        for (int attempt = 0; attempt < 30 && status.dwCurrentState != SERVICE_STOPPED; ++attempt) {
            Sleep(250);
            if (!QueryServiceStatus(legacy, &status)) break;
        }
    }
    const BOOL removed = DeleteService(legacy);
    const DWORD error = removed ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(legacy);
    if (removed) {
        std::wcout << L"已移除旧版 MyDLNAPlayer 服务。" << std::endl;
    } else if (error != ERROR_SERVICE_MARKED_FOR_DELETE) {
        LogWarn(L"Failed to remove legacy service: " + std::to_wstring(error));
    }
}

int InstallService() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
    if (!manager) {
        std::wcerr << L"无法打开服务管理器，请以管理员身份运行。错误 " << GetLastError() << std::endl;
        return 1;
    }
    RemoveLegacyService(manager);
    const std::wstring binary = Quote(GetModulePath());
    SC_HANDLE service = CreateServiceW(
        manager, kServiceName, L"NextDLNAPlayer 后台守护服务", SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, binary.c_str(),
        nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!service && GetLastError() == ERROR_SERVICE_EXISTS) {
        service = OpenServiceW(manager, kServiceName, SERVICE_ALL_ACCESS);
        if (service) {
            ChangeServiceConfigW(service, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
                                 binary.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        }
    }
    if (!service) {
        std::wcerr << L"创建服务失败，错误 " << GetLastError() << std::endl;
        CloseServiceHandle(manager);
        return 1;
    }
    SERVICE_DESCRIPTIONW description{const_cast<wchar_t*>(
        L"在每个活动用户会话中启动并守护 NextDLNAPlayer 播放器与设置托盘。")};
    ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description);
    SERVICE_FAILURE_ACTIONSW failureActions{};
    SC_ACTION actions[] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 10000}, {SC_ACTION_RESTART, 30000}};
    failureActions.dwResetPeriod = 86400;
    failureActions.cActions = static_cast<DWORD>(std::size(actions));
    failureActions.lpsaActions = actions;
    ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failureActions);
    const BOOL started = StartServiceW(service, 0, nullptr);
    const DWORD startError = started ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (!started && startError != ERROR_SERVICE_ALREADY_RUNNING) {
        std::wcerr << L"启动服务失败，错误 " << startError << std::endl;
        return 1;
    }
    std::wcout << L"NextDLNAPlayer 服务已安装并启动。" << std::endl;
    return 0;
}

int UninstallService() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) {
        std::wcerr << L"无法打开服务管理器，请以管理员身份运行。错误 " << GetLastError() << std::endl;
        return 1;
    }
    SC_HANDLE service = OpenServiceW(manager, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!service) {
        CloseServiceHandle(manager);
        std::wcout << L"服务不存在或已被卸载。" << std::endl;
        return 0;
    }
    SERVICE_STATUS status{};
    if (ControlService(service, SERVICE_CONTROL_STOP, &status)) {
        for (int attempt = 0; attempt < 30 && status.dwCurrentState != SERVICE_STOPPED; ++attempt) {
            Sleep(500);
            QueryServiceStatus(service, &status);
        }
    }
    const BOOL deleted = DeleteService(service);
    const DWORD error = deleted ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (!deleted && error != ERROR_SERVICE_MARKED_FOR_DELETE) {
        std::wcerr << L"删除服务失败，错误 " << error << std::endl;
        return 1;
    }
    std::wcout << L"NextDLNAPlayer 服务已停止并卸载。" << std::endl;
    return 0;
}

} // namespace
} // namespace app

int wmain(int argc, wchar_t** argv) {
    using namespace app;
    InitializeLog(L"service.log", true);
    if (argc > 1 && std::wstring_view(argv[1]) == L"--install") return InstallService();
    if (argc > 1 && std::wstring_view(argv[1]) == L"--uninstall") return UninstallService();
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<wchar_t*>(kServiceName), &ServiceMain},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        const DWORD error = GetLastError();
        LogError(L"StartServiceCtrlDispatcher failed", HRESULT_FROM_WIN32(error));
        FlushLog();
        if (error == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            std::wcerr << L"请使用 --install 安装服务，或由 Windows 服务控制管理器启动。" << std::endl;
        }
        return 1;
    }
    return 0;
}
