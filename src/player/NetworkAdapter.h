#pragma once

#include "Common.h"
#include <Iphlpapi.h>

namespace app {

struct LocalInterface {
    std::wstring address;
    std::wstring name;
    std::wstring description;
};

std::vector<LocalInterface> GetLocalInterfaces();

class NetworkChangeMonitor final {
public:
    NetworkChangeMonitor() = default;
    ~NetworkChangeMonitor();
    NetworkChangeMonitor(const NetworkChangeMonitor&) = delete;
    NetworkChangeMonitor& operator=(const NetworkChangeMonitor&) = delete;

    bool Start(std::function<void()> onChange);
    void Stop();

private:
    static void WINAPI OnInterfaceChange(PVOID callerContext, PMIB_IPINTERFACE_ROW row,
                                         MIB_NOTIFICATION_TYPE notificationType);
    HANDLE handle_ = nullptr;
    std::function<void()> onChange_;
};

} // namespace app
