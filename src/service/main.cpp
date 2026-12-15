#include "Common.h"

#include <TlHelp32.h>
#include <UserEnv.h>
#include <WtsApi32.h>

#include <iostream>

namespace app {
namespace {
// 仅用于升级时移除旧品牌服务，避免它继续拉起旧版进程。
constexpr wchar_t kLegacyServiceName[] = L"MyDLNAPlayerService";
SERVICE_STATUS g_serviceStatus{};
SERVICE_STATUS_HANDLE g_serviceStatusHandle = nullptr;
HANDLE g_stopEvent = nullptr;

void ReportStatus(DWORD state, DWORD win32ExitCode = NO_ERROR, DWORD waitHint = 0) {
    static DWORD checkpoint = 1;
    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState = state;
    g_serviceStatus.dwWin32ExitCode = win32ExitCode;
    g_serviceStatus.dwWaitHint = waitHint;
    g_serviceStatus.dwControlsAccepted = state == SERVICE_START_PENDING ? 0 : SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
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

DWORD FindProcessInSession(const std::wstring& executablePath, DWORD sessionId) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry{sizeof(entry)};
    DWORD result = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
            if (!process) continue;
            DWORD processSession = MAXDWORD;
            std::wstring path(32768, L'\0');
            DWORD pathLength = static_cast<DWORD>(path.size());
            if (ProcessIdToSessionId(entry.th32ProcessID, &processSession) && processSession == sessionId &&
                QueryFullProcessImageNameW(process, 0, path.data(), &pathLength)) {
                path.resize(pathLength);
                if (SamePath(path, executablePath)) result = entry.th32ProcessID;
            }
            CloseHandle(process);
            if (result) break;
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

bool LaunchInSession(DWORD sessionId, const std::wstring& executablePath) {
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken)) {
        LogError(L"WTSQueryUserToken failed", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    HANDLE primaryToken = nullptr;
    BOOL duplicated = DuplicateTokenEx(userToken, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                                       TokenPrimary, &primaryToken);
    CloseHandle(userToken);
    if (!duplicated) {
        LogError(L"DuplicateTokenEx failed", HRESULT_FROM_WIN32(GetLastError()));
        return false;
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
    const BOOL created = CreateProcessAsUserW(primaryToken, executablePath.c_str(), command.data(), nullptr,
                                              nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | CREATE_DEFAULT_ERROR_MODE,
                                              environment, workingDirectory.c_str(), &startup, &process);
    const DWORD launchError = created ? ERROR_SUCCESS : GetLastError();
    if (environment) DestroyEnvironmentBlock(environment);
    CloseHandle(primaryToken);
    if (!created) {
        LogError(L"CreateProcessAsUser failed for " + executablePath, HRESULT_FROM_WIN32(launchError));
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    Log(L"Launched session " + std::to_wstring(sessionId) + L": " + executablePath);
    return true;
}

void TerminateManagedProcesses(const std::vector<std::wstring>& executablePaths) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W entry{sizeof(entry)};
    if (Process32FirstW(snapshot, &entry)) {
        do {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                                         FALSE, entry.th32ProcessID);
            if (!process) continue;
            std::wstring path(32768, L'\0');
            DWORD pathLength = static_cast<DWORD>(path.size());
            if (QueryFullProcessImageNameW(process, 0, path.data(), &pathLength)) {
                path.resize(pathLength);
                const bool managed = std::any_of(executablePaths.begin(), executablePaths.end(),
                    [&](const std::wstring& executable) { return SamePath(path, executable); });
                if (managed) {
                    TerminateProcess(process, 0);
                    WaitForSingleObject(process, 3000);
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

    void Run() {
        Log(L"NextDLNAPlayer service supervisor started");
        while (WaitForSingleObject(g_stopEvent, 0) == WAIT_TIMEOUT) {
            RefreshSessions();
            if (WaitForSingleObject(g_stopEvent, 5000) != WAIT_TIMEOUT) break;
        }
        TerminateManagedProcesses(executables_);
        Log(L"NextDLNAPlayer service supervisor stopped");
    }

private:
    void RefreshSessions() {
        WTS_SESSION_INFOW* sessions = nullptr;
        DWORD count = 0;
        if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
            LogError(L"WTSEnumerateSessions failed", HRESULT_FROM_WIN32(GetLastError()));
            return;
        }
        for (DWORD index = 0; index < count; ++index) {
            if (sessions[index].State != WTSActive || sessions[index].SessionId == 0) continue;
            for (const auto& executable : executables_) {
                if (!std::filesystem::exists(executable)) continue;
                if (!FindProcessInSession(executable, sessions[index].SessionId)) {
                    LaunchInSession(sessions[index].SessionId, executable);
                }
            }
        }
        WTSFreeMemory(sessions);
    }

    std::wstring directory_;
    std::vector<std::wstring> executables_;
};

void WINAPI ServiceMain(DWORD, wchar_t**) {
    g_serviceStatusHandle = RegisterServiceCtrlHandlerExW(kServiceName, &ServiceControlHandler, nullptr);
    if (!g_serviceStatusHandle) return;
    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 5000);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stopEvent) {
        ReportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }
    ReportStatus(SERVICE_RUNNING);
    try {
        Supervisor supervisor;
        supervisor.Run();
    } catch (const std::exception& error) {
        Log(L"Service exception: " + Utf8ToWide(error.what()));
    } catch (...) {
        Log(L"Unknown service exception");
    }
    CloseHandle(g_stopEvent);
    g_stopEvent = nullptr;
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
        Log(L"Failed to remove legacy service: " + std::to_wstring(error));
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
    SC_HANDLE service = CreateServiceW(manager, kServiceName, L"NextDLNAPlayer 后台守护服务",
        SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
        binary.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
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
        if (error == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            std::wcerr << L"请使用 --install 安装服务，或由 Windows 服务控制管理器启动。" << std::endl;
        }
        return 1;
    }
    return 0;
}
