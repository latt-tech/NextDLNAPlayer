#include "NetworkAdapter.h"

#include <Iphlpapi.h>
#include <algorithm>
#include <cctype>

namespace app {
namespace {

struct ScopedUdpSocket {
    SOCKET value = INVALID_SOCKET;
    explicit ScopedUdpSocket(SOCKET s) : value(s) {}
    ~ScopedUdpSocket() {
        if (value != INVALID_SOCKET) closesocket(value);
    }
    ScopedUdpSocket(const ScopedUdpSocket&) = delete;
    ScopedUdpSocket& operator=(const ScopedUdpSocket&) = delete;
};

std::string LowerAsciiLocal(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::wstring GetPreferredAddress() {
    ScopedUdpSocket sock(::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (sock.value == INVALID_SOCKET) return {};
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &destination.sin_addr);
    if (connect(sock.value, reinterpret_cast<sockaddr*>(&destination), sizeof(destination)) != 0) {
        return {};
    }
    sockaddr_in local{};
    int length = sizeof(local);
    if (getsockname(sock.value, reinterpret_cast<sockaddr*>(&local), &length) != 0) return {};
    char address[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &local.sin_addr, address, sizeof(address))) return {};
    return Utf8ToWide(address);
}

bool IsUsableIPv4(const in_addr& address) {
    const uint32_t host = ntohl(address.s_addr);
    if (host == 0 || (host >> 24) == 127 || (host >> 16) == 0xA9FE) return false;
    if ((host >> 28) >= 0x0E) return false;
    return true;
}

bool AdapterHasUsableIPv4(const IP_ADAPTER_ADDRESSES* adapter) {
    for (const auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
        if (!unicast->Address.lpSockaddr || unicast->Address.lpSockaddr->sa_family != AF_INET) {
            continue;
        }
        const auto* in = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
        if (IsUsableIPv4(in->sin_addr)) return true;
    }
    return false;
}

bool IsVirtualAdapter(const IP_ADAPTER_ADDRESSES* adapter) {
    MIB_IF_ROW2 row{};
    row.InterfaceLuid = adapter->Luid;
    if (GetIfEntry2(&row) != NO_ERROR || !row.InterfaceAndOperStatusFlags.HardwareInterface) {
        return true;
    }

    const std::string identity = LowerAsciiLocal(WideToUtf8(adapter->FriendlyName) + " " +
                                                 WideToUtf8(adapter->Description));
    static constexpr const char* kVirtualKeywords[] = {
        "tailscale", "cloudflare", "warp", "radmin", "wireguard", "wintun",
        "tap-windows", "tap-", "openvpn", "vpn", "zerotier", "hamachi", "easytier",
        "oray", "vmware", "virtualbox", "vbox", "vethernet", "hyper-v", "docker",
        "wsl", "teredo", "6to4", "ip-https", "isatap", "npcap", "loopback",
        "wan miniport", "wi-fi direct", "kernel debug", "bluetooth", "tunnel",
        "anyconnect", "sangfor", "fortinet", "globalprotect", "pulse secure",
        "sonicwall", "softether"
    };
    for (const char* keyword : kVirtualKeywords) {
        if (identity.find(keyword) != std::string::npos) return true;
    }
    switch (adapter->IfType) {
    case IF_TYPE_SOFTWARE_LOOPBACK:
    case IF_TYPE_PPP:
    case IF_TYPE_TUNNEL:
    case IF_TYPE_PROP_VIRTUAL:
    case IF_TYPE_PROP_MULTIPLEXOR:
        return true;
    default:
        return false;
    }
}

} // namespace

std::vector<LocalInterface> GetLocalInterfaces() {
    std::vector<LocalInterface> result;
    constexpr ULONG kAdapterFlags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                    GAA_FLAG_SKIP_DNS_SERVER;
    std::vector<BYTE> buffer(16 * 1024);
    PIP_ADAPTER_ADDRESSES adapters = nullptr;
    for (;;) {
        ULONG size = static_cast<ULONG>(buffer.size());
        adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
        const ULONG status = GetAdaptersAddresses(AF_INET, kAdapterFlags, nullptr, adapters, &size);
        if (status == ERROR_SUCCESS) break;
        if (status == ERROR_BUFFER_OVERFLOW && size > buffer.size() && size <= 1024 * 1024) {
            buffer.resize(size);
            continue;
        }
        adapters = nullptr;
        LogWarn(L"GetAdaptersAddresses failed: " + std::to_wstring(status));
        break;
    }
    if (adapters) {
        for (const auto* adapter = adapters; adapter; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp || !AdapterHasUsableIPv4(adapter)) continue;
            if (IsVirtualAdapter(adapter)) {
                LogDebug(L"Ignoring virtual network adapter: " + std::wstring(adapter->FriendlyName) +
                         L" (" + adapter->Description + L")");
                continue;
            }
            if ((adapter->Flags & (IP_ADAPTER_NO_MULTICAST | IP_ADAPTER_RECEIVE_ONLY)) != 0) {
                LogDebug(L"Ignoring adapter without multicast: " + std::wstring(adapter->FriendlyName));
                continue;
            }
            for (const auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
                if (!unicast->Address.lpSockaddr ||
                    unicast->Address.lpSockaddr->sa_family != AF_INET ||
                    unicast->DadState != IpDadStatePreferred) {
                    continue;
                }
                const auto* in = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                if (!IsUsableIPv4(in->sin_addr)) continue;
                char text[INET_ADDRSTRLEN]{};
                if (!inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text))) continue;
                const LocalInterface item{Utf8ToWide(text), adapter->FriendlyName, adapter->Description};
                const bool duplicate = std::any_of(result.begin(), result.end(),
                                                   [&](const LocalInterface& existing) {
                                                       return existing.address == item.address;
                                                   });
                if (duplicate) continue;
                result.push_back(item);
                Log(L"DLNA network interface: " + item.name + L" (" + item.description + L") " +
                    item.address);
            }
        }
    }
    const std::wstring preferred = GetPreferredAddress();
    if (!preferred.empty()) {
        const auto preferredInterface =
            std::find_if(result.begin(), result.end(),
                         [&](const LocalInterface& item) { return item.address == preferred; });
        if (preferredInterface != result.end()) {
            std::rotate(result.begin(), preferredInterface, preferredInterface + 1);
        }
    }
    if (result.empty()) {
        LogWarn(L"No usable physical IPv4 network adapter found for DLNA");
    }
    return result;
}

NetworkChangeMonitor::~NetworkChangeMonitor() {
    Stop();
}

bool NetworkChangeMonitor::Start(std::function<void()> onChange) {
    Stop();
    onChange_ = std::move(onChange);
    const NETIO_STATUS status = NotifyIpInterfaceChange(AF_INET, &NetworkChangeMonitor::OnInterfaceChange,
                                                        this, FALSE, &handle_);
    if (status != NO_ERROR) {
        LogWarn(L"NotifyIpInterfaceChange failed: " + std::to_wstring(status));
        handle_ = nullptr;
        return false;
    }
    return true;
}

void NetworkChangeMonitor::Stop() {
    if (handle_) {
        CancelMibChangeNotify2(handle_);
        handle_ = nullptr;
    }
    onChange_ = nullptr;
}

void WINAPI NetworkChangeMonitor::OnInterfaceChange(PVOID callerContext, PMIB_IPINTERFACE_ROW,
                                                    MIB_NOTIFICATION_TYPE) {
    auto* self = static_cast<NetworkChangeMonitor*>(callerContext);
    if (self && self->onChange_) {
        self->onChange_();
    }
}

} // namespace app
