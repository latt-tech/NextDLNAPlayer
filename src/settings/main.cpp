#include "Common.h"
#include "resource.h"

#include <CommCtrl.h>
#include <ShellAPI.h>

namespace app {
namespace {
constexpr UINT kTrayMessage = WM_APP + 200;
constexpr UINT kTrayIconId = 1;

class SettingsHost final {
public:
    bool Create(HINSTANCE instance) {
        instance_ = instance;
        taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
        settingsChangedMessage_ = RegisterWindowMessageW(kSettingsChangedMessage);
        gracefulStopMessage_ = RegisterWindowMessageW(kGracefulStopMessage);
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.hInstance = instance_;
        windowClass.lpfnWndProc = &SettingsHost::WindowProc;
        windowClass.lpszClassName = kSettingsWindowClass;
        windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
        host_ = CreateWindowExW(0, kSettingsWindowClass, L"NextDLNAPlayer 设置托盘", WS_OVERLAPPED,
                                0, 0, 0, 0, nullptr, nullptr, instance_, this);
        if (!host_) return false;
        dialog_ = CreateDialogParamW(instance_, MAKEINTRESOURCEW(IDD_SETTINGS), host_, &SettingsHost::DialogProc,
                                     reinterpret_cast<LPARAM>(this));
        if (!dialog_) return false;
        AddTrayIcon();
        return true;
    }

    int Run() {
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (!IsWindowVisible(dialog_) || !IsDialogMessageW(dialog_, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        return static_cast<int>(message.wParam);
    }

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
        SettingsHost* self = reinterpret_cast<SettingsHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<SettingsHost*>(create->lpCreateParams);
            self->host_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self) return self->HandleMessage(message, wParam, lParam);
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == taskbarCreatedMessage_) {
            trayAdded_ = false;
            AddTrayIcon(true);
            return 0;
        }
        if (message == gracefulStopMessage_) {
            DestroyWindow(host_);
            return 0;
        }
        switch (message) {
        case kTrayMessage:
            if (lParam == WM_LBUTTONDBLCLK || lParam == WM_LBUTTONUP) OpenSettings();
            if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) ShowTrayMenu();
            return 0;
        case WM_COMMAND:
            if (LOWORD(wParam) == ID_TRAY_OPEN) OpenSettings();
            return 0;
        case WM_CLOSE:
            return 0; // The tray host is intentionally service-managed.
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_DESTROY:
            RemoveTrayIcon();
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(host_, message, wParam, lParam);
        }
    }

    static INT_PTR CALLBACK DialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
        SettingsHost* self = reinterpret_cast<SettingsHost*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (message == WM_INITDIALOG) {
            self = reinterpret_cast<SettingsHost*>(lParam);
            self->dialog_ = dialog;
            SetWindowLongPtrW(dialog, DWLP_USER, static_cast<LONG_PTR>(lParam));
            self->InitializeDialog();
            return TRUE;
        }
        if (!self) return FALSE;
        switch (message) {
        case WM_COMMAND:
            if (LOWORD(wParam) == IDC_APPLY && HIWORD(wParam) == BN_CLICKED) {
                self->ApplySettings();
                return TRUE;
            }
            if (LOWORD(wParam) == IDCANCEL) {
                ShowWindow(dialog, SW_HIDE);
                return TRUE;
            }
            break;
        case WM_CLOSE:
            ShowWindow(dialog, SW_HIDE);
            return TRUE;
        default:
            break;
        }
        return FALSE;
    }

    void InitializeDialog() {
        SendDlgItemMessageW(dialog_, IDC_FRIENDLY_NAME, EM_SETLIMITTEXT, 64, 0);
        SendDlgItemMessageW(dialog_, IDC_PORT_SPIN, UDM_SETRANGE32, 1024, 65535);
        const HWND combo = GetDlgItem(dialog_, IDC_DISPLAY_MODE);
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"普通窗口"));
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"无边框全屏"));
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"独占全屏"));
        LoadDialogValues();
        RECT workArea{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        RECT window{};
        GetWindowRect(dialog_, &window);
        const int width = window.right - window.left;
        const int height = window.bottom - window.top;
        SetWindowPos(dialog_, nullptr, workArea.left + (workArea.right - workArea.left - width) / 2,
                     workArea.top + (workArea.bottom - workArea.top - height) / 2, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER);
    }

    void LoadDialogValues() {
        const Settings settings = LoadSettings();
        SetDlgItemTextW(dialog_, IDC_FRIENDLY_NAME, settings.friendlyName.c_str());
        SetDlgItemInt(dialog_, IDC_HTTP_PORT, settings.httpPort, FALSE);
        SendDlgItemMessageW(dialog_, IDC_AUTO_PLAY, BM_SETCHECK, settings.autoPlay ? BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(dialog_, IDC_DISPLAY_MODE, CB_SETCURSEL, static_cast<WPARAM>(settings.displayMode), 0);
        SetDlgItemTextW(dialog_, IDC_STATUS, L"");
    }

    void OpenSettings() {
        if (!dialog_) return;
        LoadDialogValues();
        ShowWindow(dialog_, SW_SHOWNORMAL);
        if (IsIconic(dialog_)) ShowWindow(dialog_, SW_RESTORE);
        SetForegroundWindow(dialog_);
    }

    void ApplySettings() {
        Settings settings = LoadSettings();
        wchar_t name[65]{};
        GetDlgItemTextW(dialog_, IDC_FRIENDLY_NAME, name, static_cast<int>(std::size(name)));
        settings.friendlyName = Trim(name);
        BOOL validPort = FALSE;
        settings.httpPort = GetDlgItemInt(dialog_, IDC_HTTP_PORT, &validPort, FALSE);
        const auto mode = SendDlgItemMessageW(dialog_, IDC_DISPLAY_MODE, CB_GETCURSEL, 0, 0);
        settings.displayMode = mode == CB_ERR ? DisplayMode::Windowed : static_cast<DisplayMode>(mode);
        settings.autoPlay = SendDlgItemMessageW(dialog_, IDC_AUTO_PLAY, BM_GETCHECK, 0, 0) == BST_CHECKED;
        if (settings.friendlyName.empty()) {
            MessageBoxW(dialog_, L"设备名称不能为空。", kProductName, MB_OK | MB_ICONWARNING);
            return;
        }
        if (!validPort || settings.httpPort < 1024 || settings.httpPort > 65535) {
            MessageBoxW(dialog_, L"HTTP 端口必须在 1024 到 65535 之间。", kProductName, MB_OK | MB_ICONWARNING);
            return;
        }
        std::wstring error;
        if (!SaveSettings(settings, &error)) {
            MessageBoxW(dialog_, error.c_str(), kProductName, MB_OK | MB_ICONERROR);
            return;
        }
        SetDlgItemTextW(dialog_, IDC_STATUS, L"设置已应用，DLNA 监听器已刷新。");
        AddTrayIcon(false);
        if (const HWND player = FindWindowW(kPlayerWindowClass, nullptr)) {
            PostMessageW(player, settingsChangedMessage_, 0, 0);
        } else {
            PostMessageW(HWND_BROADCAST, settingsChangedMessage_, 0, 0);
        }
    }

    void AddTrayIcon(bool forceAdd = true) {
        const Settings settings = LoadSettings();
        NOTIFYICONDATAW data{sizeof(data)};
        data.hWnd = host_;
        data.uID = kTrayIconId;
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        data.uCallbackMessage = kTrayMessage;
        data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        const std::wstring tip = settings.friendlyName + L" - 后台运行中";
        wcscpy_s(data.szTip, tip.c_str());
        if (!forceAdd && trayAdded_ && Shell_NotifyIconW(NIM_MODIFY, &data)) {
            return;
        }
        Shell_NotifyIconW(NIM_DELETE, &data);
        trayAdded_ = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    }

    void RemoveTrayIcon() {
        NOTIFYICONDATAW data{sizeof(data)};
        data.hWnd = host_;
        data.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &data);
        trayAdded_ = false;
    }

    void ShowTrayMenu() {
        POINT point{};
        GetCursorPos(&point);
        const HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING | MF_DEFAULT, ID_TRAY_OPEN, L"打开设置");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"由 Windows 服务守护，保持后台运行");
        SetForegroundWindow(host_);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0, host_, nullptr);
        DestroyMenu(menu);
        PostMessageW(host_, WM_NULL, 0, 0);
    }

    HINSTANCE instance_ = nullptr;
    HWND host_ = nullptr;
    HWND dialog_ = nullptr;
    UINT taskbarCreatedMessage_ = 0;
    UINT settingsChangedMessage_ = 0;
    UINT gracefulStopMessage_ = 0;
    bool trayAdded_ = false;
};
} // namespace
} // namespace app

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    using namespace app;
    HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);
    InitializeLog(L"settings.log");
    SingleInstance singleInstance(kSettingsSingleInstanceMutex);
    if (singleInstance.alreadyRunning()) {
        if (const HWND existing = FindWindowW(kSettingsWindowClass, nullptr)) {
            PostMessageW(existing, WM_COMMAND, ID_TRAY_OPEN, 0);
        }
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES | ICC_UPDOWN_CLASS};
    InitCommonControlsEx(&controls);

    SettingsHost host;
    if (!host.Create(instance)) {
        MessageBoxW(nullptr, L"设置托盘初始化失败。", kProductName, MB_OK | MB_ICONERROR);
        CoUninitialize();
        return 1;
    }
    const int result = host.Run();
    FlushLog();
    CoUninitialize();
    return result;
}
