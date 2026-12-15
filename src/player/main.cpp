#include "Common.h"
#include "PlayerWindow.h"

#include <ShellAPI.h>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    using namespace app;
    HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);
    InitializeLog(L"player.log");
    SingleInstance singleInstance(kPlayerSingleInstanceMutex);
    if (singleInstance.alreadyRunning()) return 0;

    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(comResult)) return 1;
    using SetDpiContext = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (const auto user32 = GetModuleHandleW(L"user32.dll")) {
        if (const auto setDpi = reinterpret_cast<SetDpiContext>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"))) {
            setDpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }

    PlayerWindow window;
    std::wstring error;
    if (!window.Create(instance, &error)) {
        LogError(L"Player initialization failed", E_FAIL);
        MessageBoxW(nullptr, error.c_str(), kProductName, MB_OK | MB_ICONERROR);
        CoUninitialize();
        return 1;
    }
    const int result = window.Run();
    CoUninitialize();
    return result;
}
