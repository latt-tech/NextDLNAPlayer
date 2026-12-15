#include "DlnaRenderer.h"

#include <algorithm>
#include <condition_variable>
#include <cctype>
#include <sstream>
#include <thread>
#include <vector>

#include <Iphlpapi.h>
#include <MMSystem.h>

namespace app {
namespace {
constexpr wchar_t kDeviceType[] = L"urn:schemas-upnp-org:device:MediaRenderer:1";
constexpr wchar_t kAvTransport[] = L"urn:schemas-upnp-org:service:AVTransport:1";
constexpr wchar_t kRenderingControl[] = L"urn:schemas-upnp-org:service:RenderingControl:1";
constexpr wchar_t kConnectionManager[] = L"urn:schemas-upnp-org:service:ConnectionManager:1";
constexpr wchar_t kAvtEventNamespace[] = L"urn:schemas-upnp-org:metadata-1-0/AVT/";
constexpr wchar_t kRcsEventNamespace[] = L"urn:schemas-upnp-org:metadata-1-0/RCS/";

struct Socket {
    SOCKET value = INVALID_SOCKET;
    Socket() = default;
    explicit Socket(SOCKET value) : value(value) {}
    ~Socket() {
        if (value != INVALID_SOCKET) closesocket(value);
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    SOCKET release() {
        const SOCKET result = value;
        value = INVALID_SOCKET;
        return result;
    }
};

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::string TrimAscii(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

bool SendAll(SOCKET socket, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const int count = send(socket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (count <= 0) return false;
        sent += static_cast<size_t>(count);
    }
    return true;
}

std::string HttpResponse(int status, std::string_view statusText, std::string_view contentType,
                         std::string_view body, std::string_view extraHeaders = {}, bool head = false) {
    std::string response = "HTTP/1.1 " + std::to_string(status) + " " + std::string(statusText) +
        "\r\nContent-Type: " + std::string(contentType) +
        "\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nConnection: close\r\nAccess-Control-Allow-Origin: *\r\n" + std::string(extraHeaders) +
        "\r\n";
    if (!head) response += body;
    return response;
}

std::string SoapFault(unsigned code, std::string_view description) {
    std::wstring xml = L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        L"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body><s:Fault>"
        L"<faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
        L"<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>";
    xml += std::to_wstring(code);
    xml += L"</errorCode><errorDescription>";
    xml += Utf8ToWide(description);
    xml += L"</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>";
    return WideToUtf8(xml);
}

std::wstring NormalizeUuid(std::wstring uuid) {
    uuid.erase(std::remove(uuid.begin(), uuid.end(), L'{'), uuid.end());
    uuid.erase(std::remove(uuid.begin(), uuid.end(), L'}'), uuid.end());
    return uuid;
}

std::wstring GetPreferredAddress() {
    Socket socket(::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (socket.value == INVALID_SOCKET) return {};
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &destination.sin_addr);
    if (connect(socket.value, reinterpret_cast<sockaddr*>(&destination), sizeof(destination)) != 0) return {};
    sockaddr_in local{};
    int length = sizeof(local);
    if (getsockname(socket.value, reinterpret_cast<sockaddr*>(&local), &length) != 0) return {};
    char address[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &local.sin_addr, address, sizeof(address))) return {};
    return Utf8ToWide(address);
}

struct LocalInterface {
    std::wstring address;
    std::wstring name;
    std::wstring description;
};

bool IsUsableIPv4(const in_addr& address) {
    const uint32_t host = ntohl(address.s_addr);
    if (host == 0 || (host >> 24) == 127 || (host >> 16) == 0xA9FE) return false;
    if ((host >> 28) >= 0x0E) return false;
    return true;
}

bool AdapterHasUsableIPv4(const IP_ADAPTER_ADDRESSES* adapter) {
    for (const auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
        if (!unicast->Address.lpSockaddr || unicast->Address.lpSockaddr->sa_family != AF_INET) continue;
        const auto* in = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
        if (IsUsableIPv4(in->sin_addr)) return true;
    }
    return false;
}

bool IsVirtualAdapter(const IP_ADAPTER_ADDRESSES* adapter) {
    MIB_IF_ROW2 row{};
    row.InterfaceLuid = adapter->Luid;
    if (GetIfEntry2(&row) != NO_ERROR || !row.InterfaceAndOperStatusFlags.HardwareInterface) return true;

    const std::string identity = Lower(WideToUtf8(adapter->FriendlyName) + " " +
                                      WideToUtf8(adapter->Description));
    // 虚拟网卡的硬件标志并不可靠（部分驱动会伪装成物理网卡），按常见 VPN/隧道名称再过滤一次。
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
        Log(L"GetAdaptersAddresses failed: " + std::to_wstring(status));
        break;
    }
    if (adapters) {
        for (const auto* adapter = adapters; adapter; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp || !AdapterHasUsableIPv4(adapter)) continue;
            if (IsVirtualAdapter(adapter)) {
                Log(L"Ignoring virtual network adapter: " + std::wstring(adapter->FriendlyName) + L" (" +
                    adapter->Description + L")");
                continue;
            }
            if ((adapter->Flags & (IP_ADAPTER_NO_MULTICAST | IP_ADAPTER_RECEIVE_ONLY)) != 0) {
                Log(L"Ignoring network adapter without multicast: " + std::wstring(adapter->FriendlyName));
                continue;
            }
            for (const auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
                if (!unicast->Address.lpSockaddr || unicast->Address.lpSockaddr->sa_family != AF_INET ||
                    unicast->DadState != IpDadStatePreferred) {
                    continue;
                }
                const auto* in = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                if (!IsUsableIPv4(in->sin_addr)) continue;
                char text[INET_ADDRSTRLEN]{};
                if (!inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text))) continue;
                const LocalInterface item{Utf8ToWide(text), adapter->FriendlyName, adapter->Description};
                const bool duplicate = std::any_of(result.begin(), result.end(), [&](const LocalInterface& existing) {
                    return existing.address == item.address;
                });
                if (duplicate) continue;
                result.push_back(item);
                Log(L"DLNA network interface: " + item.name + L" (" + item.description + L") " + item.address);
            }
        }
    }
    const std::wstring preferred = GetPreferredAddress();
    if (!preferred.empty()) {
        const auto preferredInterface = std::find_if(result.begin(), result.end(), [&](const LocalInterface& item) {
            return item.address == preferred;
        });
        if (preferredInterface != result.end()) std::rotate(result.begin(), preferredInterface, preferredInterface + 1);
    }
    if (result.empty()) Log(L"No usable physical IPv4 network adapter found for DLNA");
    return result;
}

struct HttpRequest {
    std::string method;
    std::string target;
    std::unordered_map<std::string, std::string> headers;
    std::string body;
};

bool ReceiveRequest(SOCKET socket, HttpRequest& request) {
    DWORD timeout = 5000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    std::string data;
    data.reserve(4096);
    size_t headerEnd = std::string::npos;
    while ((headerEnd = data.find("\r\n\r\n")) == std::string::npos) {
        if (data.size() > 64 * 1024) return false;
        char buffer[4096];
        const int received = recv(socket, buffer, sizeof(buffer), 0);
        if (received <= 0) return false;
        data.append(buffer, received);
    }
    const std::string headerBlock = data.substr(0, headerEnd);
    std::istringstream stream(headerBlock);
    std::string line;
    if (!std::getline(stream, line)) return false;
    std::istringstream firstLine(line);
    std::string version;
    firstLine >> request.method >> request.target >> version;
    if (request.method.empty() || request.target.empty()) return false;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        request.headers[Lower(TrimAscii(std::string_view(line).substr(0, colon)))] =
            TrimAscii(std::string_view(line).substr(colon + 1));
    }
    size_t contentLength = 0;
    if (const auto it = request.headers.find("content-length"); it != request.headers.end()) {
        try {
            contentLength = std::stoull(it->second);
        } catch (...) {
            return false;
        }
    }
    if (contentLength > 2 * 1024 * 1024) return false;
    request.body = data.substr(headerEnd + 4);
    while (request.body.size() < contentLength) {
        char buffer[8192];
        const int wanted = static_cast<int>((std::min)(sizeof(buffer), contentLength - request.body.size()));
        const int received = recv(socket, buffer, wanted, 0);
        if (received <= 0) return false;
        request.body.append(buffer, received);
    }
    request.body.resize(contentLength);
    return true;
}

std::wstring MakeScpd(std::wstring_view service) {
    std::wstring actions;
    std::wstring states;
    auto action = [&](const wchar_t* name, const wchar_t* arguments) {
        actions += L"<action><name>";
        actions += name;
        actions += L"</name>";
        if (arguments && *arguments) {
            actions += L"<argumentList>";
            actions += arguments;
            actions += L"</argumentList>";
        }
        actions += L"</action>";
    };
    auto argument = [](const wchar_t* name, const wchar_t* direction, const wchar_t* state) {
        std::wstring result = L"<argument><name>";
        result += name;
        result += L"</argument><direction>";
        result += direction;
        result += L"</direction><relatedStateVariable>";
        result += state;
        result += L"</relatedStateVariable></argument>";
        return result;
    };
    auto state = [&](const wchar_t* name, const wchar_t* type, bool events = false, const wchar_t* extra = L"") {
        states += L"<stateVariable sendEvents=\"";
        states += events ? L"yes" : L"no";
        states += L"\"><name>";
        states += name;
        states += L"</name><dataType>";
        states += type;
        states += L"</dataType>";
        states += extra;
        states += L"</stateVariable>";
    };

    if (service == kAvTransport) {
        const std::wstring inInstance = argument(L"InstanceID", L"in", L"A_ARG_TYPE_InstanceID");
        action(L"SetAVTransportURI", (inInstance + argument(L"CurrentURI", L"in", L"AVTransportURI") +
            argument(L"CurrentURIMetaData", L"in", L"AVTransportURIMetaData")).c_str());
        action(L"SetNextAVTransportURI", (inInstance + argument(L"NextURI", L"in", L"NextAVTransportURI") +
            argument(L"NextURIMetaData", L"in", L"NextAVTransportURIMetaData")).c_str());
        action(L"Play", (inInstance + argument(L"Speed", L"in", L"TransportPlaySpeed")).c_str());
        action(L"Pause", inInstance.c_str());
        action(L"Stop", inInstance.c_str());
        action(L"Seek", (inInstance + argument(L"Unit", L"in", L"A_ARG_TYPE_SeekMode") +
            argument(L"Target", L"in", L"A_ARG_TYPE_SeekTarget")).c_str());
        action(L"Next", inInstance.c_str());
        action(L"Previous", inInstance.c_str());
        action(L"GetTransportInfo", (inInstance + argument(L"CurrentTransportState", L"out", L"TransportState") +
            argument(L"CurrentTransportStatus", L"out", L"TransportStatus") +
            argument(L"CurrentSpeed", L"out", L"TransportPlaySpeed")).c_str());
        action(L"GetPositionInfo", (inInstance + argument(L"Track", L"out", L"CurrentTrack") +
            argument(L"TrackDuration", L"out", L"CurrentTrackDuration") +
            argument(L"TrackMetaData", L"out", L"CurrentTrackMetaData") +
            argument(L"TrackURI", L"out", L"CurrentTrackURI") +
            argument(L"RelTime", L"out", L"RelativeTimePosition") +
            argument(L"AbsTime", L"out", L"AbsoluteTimePosition") +
            argument(L"RelCount", L"out", L"RelativeCounterPosition") +
            argument(L"AbsCount", L"out", L"AbsoluteCounterPosition")).c_str());
        action(L"GetMediaInfo", (inInstance + argument(L"NrTracks", L"out", L"NumberOfTracks") +
            argument(L"MediaDuration", L"out", L"CurrentMediaDuration") +
            argument(L"CurrentURI", L"out", L"AVTransportURI") +
            argument(L"CurrentURIMetaData", L"out", L"AVTransportURIMetaData") +
            argument(L"NextURI", L"out", L"NextAVTransportURI") +
            argument(L"NextURIMetaData", L"out", L"NextAVTransportURIMetaData") +
            argument(L"PlayMedium", L"out", L"PlaybackStorageMedium") +
            argument(L"RecordMedium", L"out", L"RecordStorageMedium") +
            argument(L"WriteStatus", L"out", L"RecordMediumWriteStatus")).c_str());
        action(L"GetCurrentTransportActions", (inInstance + argument(L"Actions", L"out", L"CurrentTransportActions")).c_str());
        action(L"GetDeviceCapabilities", (inInstance + argument(L"PlayMedia", L"out", L"PossiblePlaybackStorageMedia") +
            argument(L"RecMedia", L"out", L"PossibleRecordStorageMedia") +
            argument(L"RecQualityModes", L"out", L"PossibleRecordQualityModes")).c_str());
        action(L"GetTransportSettings", (inInstance + argument(L"PlayMode", L"out", L"CurrentPlayMode") +
            argument(L"RecQualityMode", L"out", L"CurrentRecordQualityMode")).c_str());

        state(L"TransportState", L"string", true, L"<allowedValueList><allowedValue>STOPPED</allowedValue><allowedValue>PLAYING</allowedValue><allowedValue>PAUSED_PLAYBACK</allowedValue><allowedValue>TRANSITIONING</allowedValue><allowedValue>NO_MEDIA_PRESENT</allowedValue></allowedValueList>");
        state(L"TransportStatus", L"string", true);
        state(L"CurrentPlayMode", L"string", true, L"<defaultValue>NORMAL</defaultValue>");
        state(L"CurrentTransportActions", L"string", true);
        state(L"AVTransportURI", L"string", true);
        state(L"AVTransportURIMetaData", L"string", true);
        state(L"CurrentTrackURI", L"string", true);
        state(L"CurrentTrackMetaData", L"string", true);
        state(L"CurrentTrackDuration", L"string", true);
        state(L"CurrentMediaDuration", L"string", true);
        state(L"RelativeTimePosition", L"string");
        state(L"AbsoluteTimePosition", L"string");
        state(L"CurrentTrack", L"ui4", false, L"<defaultValue>0</defaultValue>");
        state(L"NumberOfTracks", L"ui4", false, L"<defaultValue>0</defaultValue><allowedValueRange><minimum>0</minimum><maximum>1</maximum></allowedValueRange>");
        state(L"NextAVTransportURI", L"string", true);
        state(L"NextAVTransportURIMetaData", L"string", true);
        state(L"TransportPlaySpeed", L"string", false, L"<defaultValue>1</defaultValue>");
        state(L"PlaybackStorageMedium", L"string", false, L"<defaultValue>NETWORK</defaultValue>");
        state(L"RecordStorageMedium", L"string", false, L"<defaultValue>NOT_IMPLEMENTED</defaultValue>");
        state(L"PossiblePlaybackStorageMedia", L"string", false, L"<defaultValue>NETWORK</defaultValue>");
        state(L"PossibleRecordStorageMedia", L"string", false, L"<defaultValue>NOT_IMPLEMENTED</defaultValue>");
        state(L"PossibleRecordQualityModes", L"string", false, L"<defaultValue>NOT_IMPLEMENTED</defaultValue>");
        state(L"RecordMediumWriteStatus", L"string", false, L"<defaultValue>NOT_IMPLEMENTED</defaultValue>");
        state(L"CurrentRecordQualityMode", L"string", false, L"<defaultValue>NOT_IMPLEMENTED</defaultValue>");
        state(L"LastChange", L"string", true);
        state(L"RelativeCounterPosition", L"i4", false, L"<defaultValue>0</defaultValue>");
        state(L"AbsoluteCounterPosition", L"i4", false, L"<defaultValue>0</defaultValue>");
    } else if (service == kRenderingControl) {
        const std::wstring inInstance = argument(L"InstanceID", L"in", L"A_ARG_TYPE_InstanceID");
        const std::wstring channel = argument(L"Channel", L"in", L"A_ARG_TYPE_Channel");
        action(L"GetVolume", (inInstance + channel + argument(L"CurrentVolume", L"out", L"Volume")).c_str());
        action(L"SetVolume", (inInstance + channel + argument(L"DesiredVolume", L"in", L"Volume")).c_str());
        action(L"GetMute", (inInstance + channel + argument(L"CurrentMute", L"out", L"Mute")).c_str());
        action(L"SetMute", (inInstance + channel + argument(L"DesiredMute", L"in", L"Mute")).c_str());
        action(L"ListPresets", (inInstance + argument(L"CurrentPresetNameList", L"out", L"PresetNameList")).c_str());
        action(L"SelectPreset", (inInstance + argument(L"PresetName", L"in", L"A_ARG_TYPE_PresetName")).c_str());
        state(L"Volume", L"ui2", true, L"<allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange>");
        state(L"Mute", L"boolean", true, L"<defaultValue>0</defaultValue>");
        state(L"PresetNameList", L"string", false, L"<defaultValue>FactoryDefaults</defaultValue>");
        state(L"LastChange", L"string", true);
    } else {
        action(L"GetProtocolInfo", (argument(L"Source", L"out", L"SourceProtocolInfo") +
            argument(L"Sink", L"out", L"SinkProtocolInfo")).c_str());
        action(L"GetCurrentConnectionIDs", argument(L"ConnectionIDs", L"out", L"CurrentConnectionIDs").c_str());
        action(L"GetCurrentConnectionInfo", (argument(L"ConnectionID", L"in", L"A_ARG_TYPE_ConnectionID") +
            argument(L"RcsID", L"out", L"A_ARG_TYPE_RcsID") + argument(L"AVTransportID", L"out", L"A_ARG_TYPE_AVTransportID") +
            argument(L"ProtocolInfo", L"out", L"A_ARG_TYPE_ProtocolInfo") + argument(L"PeerConnectionManager", L"out", L"A_ARG_TYPE_ConnectionManager") +
            argument(L"PeerConnectionID", L"out", L"A_ARG_TYPE_ConnectionID") + argument(L"Direction", L"out", L"A_ARG_TYPE_Direction") +
            argument(L"Status", L"out", L"A_ARG_TYPE_ConnectionStatus")).c_str());
        state(L"SourceProtocolInfo", L"string", true);
        state(L"SinkProtocolInfo", L"string", true);
        state(L"CurrentConnectionIDs", L"string", true);
    }
    if (service != kAvTransport && service != kRenderingControl) {
        state(L"A_ARG_TYPE_ProtocolInfo", L"string");
        state(L"A_ARG_TYPE_ConnectionID", L"i4");
        state(L"A_ARG_TYPE_RcsID", L"i4");
        state(L"A_ARG_TYPE_AVTransportID", L"ui4");
        state(L"A_ARG_TYPE_ConnectionManager", L"string");
        state(L"A_ARG_TYPE_Direction", L"string");
        state(L"A_ARG_TYPE_ConnectionStatus", L"string");
    }
    if (service == kAvTransport) {
        state(L"A_ARG_TYPE_SeekMode", L"string");
        state(L"A_ARG_TYPE_SeekTarget", L"string");
        state(L"A_ARG_TYPE_InstanceID", L"ui4");
    } else if (service == kRenderingControl) {
        state(L"A_ARG_TYPE_InstanceID", L"ui4");
        state(L"A_ARG_TYPE_Channel", L"string", false, L"<allowedValueList><allowedValue>Master</allowedValue></allowedValueList>");
        state(L"A_ARG_TYPE_PresetName", L"string");
    }
    return L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        L"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
        L"<actionList>" + actions + L"</actionList><serviceStateTable>" + states +
        L"</serviceStateTable></scpd>";
}

std::wstring TimeSeekTarget(std::wstring_view target) {
    std::wstring text(target);
    const auto semicolon = text.find(L";");
    if (semicolon != std::wstring::npos) text.resize(semicolon);
    return text;
}
} // namespace

struct DlnaRenderer::Impl {
    struct Subscription {
        std::wstring sid;
        std::wstring callback;
        std::wstring service;
        unsigned long sequence = 0;
        std::chrono::steady_clock::time_point expires;
    };
    struct ClientWorker {
        SOCKET socket = INVALID_SOCKET;
        std::atomic<bool> done{false};
        std::thread thread;
    };

    explicit Impl(DlnaCallbacks callbacks) : callbacks(std::move(callbacks)) {}
    ~Impl() { Stop(); }

    bool Start(const Settings& value, std::wstring* error) {
        Stop();
        settings = value;
        stopping = false;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            if (error) *error = L"WinSock 初始化失败。";
            return false;
        }
        winsockStarted = true;
        // 必须在 WSAStartup 之后探测本机地址，否则 socket 调用失败会退回 127.0.0.1
        const auto interfaces = GetLocalInterfaces();
        if (interfaces.empty()) {
            if (error) *error = L"未找到可用的物理网络适配器（已忽略虚拟网卡），DLNA 无法启动。";
            Stop();
            return false;
        }
        localAddresses.clear();
        localAddresses.reserve(interfaces.size());
        for (const auto& item : interfaces) localAddresses.push_back(item.address);
        localAddress = localAddresses.front();
        baseUrl = L"http://" + localAddress + L":" + std::to_wstring(settings.httpPort);
        uuid = NormalizeUuid(settings.deviceUuid);
        if (!BindHttpListeners(error)) {
            Stop();
            return false;
        }
        if (!InitializeSsdp(error)) {
            Stop();
            return false;
        }
        try {
            eventThread = std::thread([this] { EventLoop(); });
            httpThread = std::thread([this] { HttpLoop(); });
            ssdpThread = std::thread([this] { SsdpLoop(); });
        } catch (...) {
            if (error) *error = L"无法创建 DLNA 后台线程。";
            Stop();
            return false;
        }
        Log(L"DLNA renderer listening at " + baseUrl + L"/device.xml");
        return true;
    }

    void Stop() {
        stopping = true;
        eventCondition.notify_all();
        if (httpThread.joinable()) httpThread.join();
        for (const SOCKET socket : listenSockets) {
            shutdown(socket, SD_BOTH);
            closesocket(socket);
        }
        listenSockets.clear();
        {
            std::lock_guard lock(clientMutex);
            for (const SOCKET client : clientSockets) shutdown(client, SD_BOTH);
        }
        {
            std::unique_lock lock(clientMutex);
            clientCondition.wait(lock, [&] { return activeClients == 0; });
        }
        for (auto& worker : clientWorkers) {
            if (worker->thread.joinable()) worker->thread.join();
        }
        clientWorkers.clear();
        if (ssdpThread.joinable()) ssdpThread.join();
        if (!ssdpSockets.empty()) {
            Advertise(false);
            for (const SOCKET socket : ssdpSockets) {
                if (socket != INVALID_SOCKET) closesocket(socket);
            }
            ssdpSockets.clear();
        }
        if (eventThread.joinable()) eventThread.join();
        {
            std::lock_guard lock(subscriptionMutex);
            subscriptions.clear();
        }
        if (winsockStarted) {
            WSACleanup();
            winsockStarted = false;
        }
    }

    bool BindHttpListeners(std::wstring* error) {
        listenSockets.clear();
        for (const auto& addressText : localAddresses) {
            const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (socket == INVALID_SOCKET) {
                if (error) *error = L"无法创建 DLNA HTTP 监听套接字。";
                return false;
            }
            listenSockets.push_back(socket);
            BOOL reuse = TRUE;
            setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
            sockaddr_in endpoint{};
            endpoint.sin_family = AF_INET;
            endpoint.sin_port = htons(static_cast<u_short>(settings.httpPort));
            if (inet_pton(AF_INET, WideToUtf8(addressText).c_str(), &endpoint.sin_addr) != 1 ||
                bind(socket, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) == SOCKET_ERROR ||
                listen(socket, SOMAXCONN) == SOCKET_ERROR) {
                if (error) *error = L"DLNA 端口 " + std::to_wstring(settings.httpPort) +
                    L" 无法在物理地址 " + addressText + L" 上监听，请更换端口或检查网络适配器。";
                return false;
            }
        }
        return true;
    }

    void Notify() {
        {
            std::lock_guard lock(eventMutex);
            eventPending = true;
        }
        eventCondition.notify_one();
    }

    std::wstring DeviceDescription(const std::string& hostHeader) const {
        // 多网卡时按请求的 Host 生成 URLBase，避免固定使用某一块网卡的地址
        const std::wstring host = hostHeader.empty() ? localAddress + L":" + std::to_wstring(settings.httpPort)
                                                     : Utf8ToWide(hostHeader);
        return L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            L"<root xmlns=\"urn:schemas-upnp-org:device-1-0\" xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">"
            L"<specVersion><major>1</major><minor>0</minor></specVersion>"
            L"<URLBase>http://" + XmlEscape(host) + L"/</URLBase>"
            L"<device><dlna:X_DLNADOC>DMR-1.50</dlna:X_DLNADOC>"
            L"<deviceType>" + kDeviceType + L"</deviceType>"
            L"<friendlyName>" + XmlEscape(settings.friendlyName) + L"</friendlyName>"
            L"<manufacturer>NextDLNAPlayer</manufacturer><manufacturerURL>https://localhost/</manufacturerURL>"
            L"<modelDescription>Windows DLNA Media Renderer</modelDescription>"
            L"<modelName>NextDLNAPlayer</modelName><modelNumber>1.0</modelNumber>"
            L"<modelURL>https://localhost/</modelURL><serialNumber>" + XmlEscape(uuid) + L"</serialNumber>"
            L"<UDN>uuid:" + XmlEscape(uuid) + L"</UDN><UPC></UPC>"
            L"<presentationURL>/</presentationURL>"
            L"<serviceList>"
            L"<service><serviceType>" + kAvTransport + L"</serviceType><serviceId>urn:upnp-org:serviceId:AVTransport</serviceId><SCPDURL>/AVTransport/scpd.xml</SCPDURL><controlURL>/AVTransport/control</controlURL><eventSubURL>/AVTransport/event</eventSubURL></service>"
            L"<service><serviceType>" + kRenderingControl + L"</serviceType><serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId><SCPDURL>/RenderingControl/scpd.xml</SCPDURL><controlURL>/RenderingControl/control</controlURL><eventSubURL>/RenderingControl/event</eventSubURL></service>"
            L"<service><serviceType>" + kConnectionManager + L"</serviceType><serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId><SCPDURL>/ConnectionManager/scpd.xml</SCPDURL><controlURL>/ConnectionManager/control</controlURL><eventSubURL>/ConnectionManager/event</eventSubURL></service>"
            L"</serviceList></device></root>";
    }

    std::string HandleControl(std::wstring_view service, const HttpRequest& request) {
        auto soapAction = request.headers.find("soapaction");
        if (soapAction == request.headers.end()) {
            return HttpResponse(500, "Internal Server Error", "text/xml; charset=\"utf-8\"",
                                SoapFault(401, "Missing SOAPAction"));
        }
        std::string actionHeader = TrimAscii(soapAction->second);
        actionHeader.erase(std::remove(actionHeader.begin(), actionHeader.end(), '\"'), actionHeader.end());
        const auto hash = actionHeader.find('#');
        const std::wstring action = Utf8ToWide(hash == std::string::npos ? actionHeader : actionHeader.substr(hash + 1));
        const std::wstring xml = Utf8ToWide(request.body);
        const std::wstring instanceText = XmlElementText(xml, L"InstanceID");
        Log(L"SOAP " + std::wstring(service) + L" # " + action + L" body=" +
            std::to_wstring(request.body.size()) + L" bytes instance=" + instanceText);
        if (instanceText.empty()) {
            Log(L"SOAP body that failed to parse: " + Utf8ToWide(request.body.substr(0, 400)));
        }
        auto arg = [&](const wchar_t* name) { return XmlElementText(xml, name); };
        auto argumentTag = [](const wchar_t* name, std::wstring_view value, bool escape = true) {
            std::wstring result = L"<";
            result += name;
            result += L">";
            result += escape ? XmlEscape(value) : std::wstring(value);
            result += L"</";
            result += name;
            result += L">";
            return result;
        };
        auto respond = [&](std::wstring_view arguments) {
            return HttpResponse(200, "OK", "text/xml; charset=\"utf-8\"",
                                WideToUtf8(SoapEnvelope(action, service, arguments)),
                                "EXT:\r\n");
        };
        auto fault = [&](unsigned code, std::string_view text) {
            return HttpResponse(500, "Internal Server Error", "text/xml; charset=\"utf-8\"",
                                SoapFault(code, text), "EXT:\r\n");
        };
        if (XmlElementText(xml, L"InstanceID") != L"0" && !XmlElementText(xml, L"InstanceID").empty()) {
            return fault(718, "Invalid InstanceID");
        }
        const PlaybackSnapshot state = callbacks.snapshot ? callbacks.snapshot() : PlaybackSnapshot{};

        if (service == kAvTransport) {
            if (action == L"SetAVTransportURI") {
                const std::wstring uri = arg(L"CurrentURI");
                const std::wstring metadata = arg(L"CurrentURIMetaData");
                Log(L"SetAVTransportURI -> " + (uri.size() > 300 ? uri.substr(0, 300) + L"..." : uri));
                {
                    std::lock_guard lock(acceptedUriMutex);
                    acceptedUri = uri;
                }
                if (callbacks.setUri) callbacks.setUri(uri, metadata);
                return respond(L"");
            }
            if (action == L"SetNextAVTransportURI") return fault(712, "Next URI is not supported");
            if (action == L"Play") {
                bool hasMedia = !state.uri.empty();
                {
                    std::lock_guard lock(acceptedUriMutex);
                    hasMedia = hasMedia || !acceptedUri.empty();
                }
                if (!hasMedia) return fault(701, "No media");
                if (callbacks.play) callbacks.play();
                return respond(L"");
            }
            if (action == L"Pause") {
                if (!state.canPause) return fault(701, "Pause is not available");
                if (callbacks.pause) callbacks.pause();
                return respond(L"");
            }
            if (action == L"Stop") {
                if (callbacks.stop) callbacks.stop();
                return respond(L"");
            }
            if (action == L"Seek") {
                if (!state.canSeek) return fault(710, "Seek is not available");
                const std::wstring unit = arg(L"Unit");
                if (unit != L"REL_TIME" && unit != L"ABS_TIME") return fault(710, "Only time seek is supported");
                if (callbacks.seek) callbacks.seek(TimeSeekTarget(arg(L"Target")));
                return respond(L"");
            }
            if (action == L"Next" || action == L"Previous") return fault(711, "No playlist");
            if (action == L"GetTransportInfo") {
                return respond(argumentTag(L"CurrentTransportState", state.transportState) +
                               argumentTag(L"CurrentTransportStatus", state.transportStatus) +
                               argumentTag(L"CurrentSpeed", L"1"));
            }
            if (action == L"GetPositionInfo") {
                const std::wstring duration = state.duration > 0 ? SecondsToRelativeTime(state.duration) : L"00:00:00";
                const std::wstring position = state.duration > 0 ? SecondsToRelativeTime(state.position) : L"NOT_IMPLEMENTED";
                return respond(argumentTag(L"Track", state.uri.empty() ? L"0" : L"1") +
                               argumentTag(L"TrackDuration", duration) +
                               argumentTag(L"TrackMetaData", state.metadata) +
                               argumentTag(L"TrackURI", state.uri) +
                               argumentTag(L"RelTime", position) + argumentTag(L"AbsTime", position) +
                               argumentTag(L"RelCount", L"0") + argumentTag(L"AbsCount", L"0"));
            }
            if (action == L"GetMediaInfo") {
                return respond(argumentTag(L"NrTracks", state.uri.empty() ? L"0" : L"1") +
                               argumentTag(L"MediaDuration", state.duration > 0 ? SecondsToRelativeTime(state.duration) : L"00:00:00") +
                               argumentTag(L"CurrentURI", state.uri) + argumentTag(L"CurrentURIMetaData", state.metadata) +
                               argumentTag(L"NextURI", L"") + argumentTag(L"NextURIMetaData", L"") +
                               argumentTag(L"PlayMedium", L"NETWORK") + argumentTag(L"RecordMedium", L"NOT_IMPLEMENTED") +
                               argumentTag(L"WriteStatus", L"NOT_IMPLEMENTED"));
            }
            if (action == L"GetCurrentTransportActions") {
                std::wstring actions = state.uri.empty() ? L"" : L"Play,Stop";
                if (state.canPause) actions += L",Pause";
                if (state.canSeek) actions += L",Seek";
                return respond(argumentTag(L"Actions", actions));
            }
            if (action == L"GetDeviceCapabilities") {
                return respond(argumentTag(L"PlayMedia", L"NETWORK") + argumentTag(L"RecMedia", L"NOT_IMPLEMENTED") +
                               argumentTag(L"RecQualityModes", L"NOT_IMPLEMENTED"));
            }
            if (action == L"GetTransportSettings") {
                return respond(argumentTag(L"PlayMode", L"NORMAL") + argumentTag(L"RecQualityMode", L"NOT_IMPLEMENTED"));
            }
        } else if (service == kRenderingControl) {
            const std::wstring channel = arg(L"Channel");
            if (!channel.empty() && channel != L"Master") return fault(402, "Only Master channel is supported");
            if (action == L"GetVolume") return respond(argumentTag(L"CurrentVolume", std::to_wstring(state.volume)));
            if (action == L"SetVolume") {
                unsigned long volume = 0;
                try { volume = std::stoul(arg(L"DesiredVolume")); } catch (...) { return fault(402, "Invalid volume"); }
                if (volume > 100) return fault(402, "Invalid volume");
                if (callbacks.volume) callbacks.volume(static_cast<DWORD>(volume));
                return respond(L"");
            }
            if (action == L"GetMute") return respond(argumentTag(L"CurrentMute", state.muted ? L"1" : L"0"));
            if (action == L"SetMute") {
                const std::wstring mute = arg(L"DesiredMute");
                if (mute != L"0" && mute != L"1" && mute != L"true" && mute != L"false") {
                    return fault(402, "Invalid mute value");
                }
                if (callbacks.mute) callbacks.mute(mute == L"1" || mute == L"true");
                return respond(L"");
            }
            if (action == L"ListPresets") return respond(argumentTag(L"CurrentPresetNameList", L"FactoryDefaults"));
            if (action == L"SelectPreset") {
                if (arg(L"PresetName") != L"FactoryDefaults") return fault(402, "Unknown preset");
                if (callbacks.volume) callbacks.volume(80);
                if (callbacks.mute) callbacks.mute(false);
                return respond(L"");
            }
        } else if (service == kConnectionManager) {
            const std::wstring protocols = L"http-get:*:audio/*:*,http-get:*:video/*:*,http-get:*:image/*:*";
            if (action == L"GetProtocolInfo") {
                return respond(argumentTag(L"Source", L"") + argumentTag(L"Sink", protocols));
            }
            if (action == L"GetCurrentConnectionIDs") return respond(argumentTag(L"ConnectionIDs", L"0"));
            if (action == L"GetCurrentConnectionInfo") {
                if (arg(L"ConnectionID") != L"0") return fault(706, "Invalid connection ID");
                return respond(argumentTag(L"RcsID", L"0") + argumentTag(L"AVTransportID", L"0") +
                               argumentTag(L"ProtocolInfo", L"http-get:*:video/*:*") +
                               argumentTag(L"PeerConnectionManager", L"") + argumentTag(L"PeerConnectionID", L"-1") +
                               argumentTag(L"Direction", L"Input") + argumentTag(L"Status", L"OK"));
            }
        }
        return fault(401, "Invalid action");
    }

    std::wstring ServiceForEventPath(std::string_view target) const {
        if (target.find("/AVTransport/") != std::string_view::npos) return kAvTransport;
        if (target.find("/RenderingControl/") != std::string_view::npos) return kRenderingControl;
        return kConnectionManager;
    }

    std::wstring LastChange(std::wstring_view service) const {
        const PlaybackSnapshot state = callbacks.snapshot ? callbacks.snapshot() : PlaybackSnapshot{};
        std::wstring xml = L"<Event xmlns=\"";
        xml += service == kRenderingControl ? kRcsEventNamespace : kAvtEventNamespace;
        xml += L"\"><InstanceID val=\"0\">";
        auto value = [](const wchar_t* name, std::wstring_view content) {
            std::wstring result = L"<";
            result += name;
            result += L" val=\"";
            result += XmlEscape(content);
            result += L"\"/>";
            return result;
        };
        if (service == kRenderingControl) {
            xml += L"<Volume channel=\"Master\" val=\"" + std::to_wstring(state.volume) + L"\"/>";
            xml += L"<Mute channel=\"Master\" val=\"";
            xml += state.muted ? L"1" : L"0";
            xml += L"\"/>";
        } else {
            xml += value(L"TransportState", state.transportState);
            xml += value(L"TransportStatus", state.transportStatus);
            xml += value(L"CurrentPlayMode", L"NORMAL");
            xml += value(L"AVTransportURI", state.uri);
            xml += value(L"AVTransportURIMetaData", state.metadata);
            xml += value(L"CurrentTrackURI", state.uri);
            xml += value(L"CurrentTrackMetaData", state.metadata);
            xml += value(L"CurrentTrackDuration", state.duration > 0 ? SecondsToRelativeTime(state.duration) : L"00:00:00");
            xml += value(L"NumberOfTracks", state.uri.empty() ? L"0" : L"1");
            std::wstring actions = state.uri.empty() ? L"" : L"Play,Stop";
            if (state.canPause) actions += L",Pause";
            if (state.canSeek) actions += L",Seek";
            xml += value(L"CurrentTransportActions", actions);
        }
        xml += L"</InstanceID></Event>";
        return xml;
    }

    std::wstring EventBody(std::wstring_view service) const {
        if (service == kConnectionManager) {
            return L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                L"<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">"
                L"<e:property><SourceProtocolInfo></SourceProtocolInfo></e:property>"
                L"<e:property><SinkProtocolInfo>http-get:*:audio/*:*,http-get:*:video/*:*,http-get:*:image/*:*</SinkProtocolInfo></e:property>"
                L"<e:property><CurrentConnectionIDs>0</CurrentConnectionIDs></e:property></e:propertyset>";
        }
        const std::wstring lastChange = LastChange(service);
        return L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            L"<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\"><e:property><LastChange>" +
            XmlEscape(lastChange) + L"</LastChange></e:property></e:propertyset>";
    }

    std::string Subscribe(const HttpRequest& request, std::wstring_view service) {
        const auto sid = request.headers.find("sid");
        if (sid != request.headers.end()) {
            std::lock_guard lock(subscriptionMutex);
            const auto it = std::find_if(subscriptions.begin(), subscriptions.end(), [&](const Subscription& item) {
                return item.sid == Utf8ToWide(sid->second);
            });
            if (it == subscriptions.end()) return HttpResponse(412, "Precondition Failed", "text/plain", "");
            it->expires = std::chrono::steady_clock::now() + std::chrono::seconds(1800);
            return HttpResponse(200, "OK", "text/plain", "", "SID: " + sid->second + "\r\nTIMEOUT: Second-1800\r\n");
        }
        const auto callback = request.headers.find("callback");
        const auto nt = request.headers.find("nt");
        if (callback == request.headers.end() || nt == request.headers.end() || Lower(nt->second) != "upnp:event") {
            return HttpResponse(412, "Precondition Failed", "text/plain", "");
        }
        std::wstring callbackUrl = Utf8ToWide(callback->second);
        callbackUrl = Trim(callbackUrl);
        if (callbackUrl.size() >= 2 && callbackUrl.front() == L'<' && callbackUrl.back() == L'>') {
            callbackUrl = callbackUrl.substr(1, callbackUrl.size() - 2);
        }
        if (callbackUrl.empty() || callbackUrl.rfind(L"http://", 0) != 0) {
            return HttpResponse(412, "Precondition Failed", "text/plain", "");
        }
        GUID guid{};
        CoCreateGuid(&guid);
        wchar_t guidText[40]{};
        StringFromGUID2(guid, guidText, static_cast<int>(std::size(guidText)));
        Subscription subscription;
        subscription.sid = L"uuid:" + NormalizeUuid(guidText);
        subscription.callback = callbackUrl;
        subscription.service = service;
        subscription.expires = std::chrono::steady_clock::now() + std::chrono::seconds(1800);
        const std::string sidValue = WideToUtf8(subscription.sid);
        {
            std::lock_guard lock(subscriptionMutex);
            subscriptions.push_back(std::move(subscription));
        }
        Notify();
        return HttpResponse(200, "OK", "text/plain", "", "SID: " + sidValue + "\r\nTIMEOUT: Second-1800\r\n");
    }

    void Unsubscribe(const HttpRequest& request) {
        const auto sid = request.headers.find("sid");
        if (sid == request.headers.end()) return;
        std::lock_guard lock(subscriptionMutex);
        subscriptions.erase(std::remove_if(subscriptions.begin(), subscriptions.end(), [&](const Subscription& item) {
            return item.sid == Utf8ToWide(sid->second);
        }), subscriptions.end());
    }

    void SendEvent(const Subscription& subscription) {
        const std::string url = WideToUtf8(subscription.callback);
        if (url.rfind("http://", 0) != 0) return;
        const auto hostStart = size_t{7};
        const auto pathStart = url.find('/', hostStart);
        const std::string authority = url.substr(hostStart, pathStart == std::string::npos ? std::string::npos : pathStart - hostStart);
        const std::string path = pathStart == std::string::npos ? "/" : url.substr(pathStart);
        const auto colon = authority.rfind(':');
        const std::string host = colon == std::string::npos ? authority : authority.substr(0, colon);
        const std::string port = colon == std::string::npos ? "80" : authority.substr(colon + 1);
        Socket socket(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if (socket.value == INVALID_SOCKET) return;
        DWORD timeout = 2000;
        setsockopt(socket.value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(socket.value, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* result = nullptr;
        if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0) return;
        const bool connected = connect(socket.value, result->ai_addr, static_cast<int>(result->ai_addrlen)) == 0;
        freeaddrinfo(result);
        if (!connected) return;
        const std::string body = WideToUtf8(EventBody(subscription.service));
        std::string request = "NOTIFY " + path + " HTTP/1.1\r\nHost: " + authority +
            "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nNT: upnp:event\r\nNTS: upnp:propchange\r\nSID: " +
            WideToUtf8(subscription.sid) + "\r\nSEQ: " + std::to_string(subscription.sequence) +
            "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        SendAll(socket.value, request);
        char response[256];
        recv(socket.value, response, sizeof(response), 0);
    }

    void EventLoop() {
        while (!stopping) {
            std::unique_lock lock(eventMutex);
            eventCondition.wait(lock, [&] { return stopping || eventPending; });
            if (stopping) break;
            eventPending = false;
            lock.unlock();
            std::vector<Subscription> pending;
            {
                std::lock_guard subscriptionsLock(subscriptionMutex);
                const auto now = std::chrono::steady_clock::now();
                subscriptions.erase(std::remove_if(subscriptions.begin(), subscriptions.end(), [&](const Subscription& item) {
                    return item.expires <= now;
                }), subscriptions.end());
                pending = subscriptions;
            }
            for (auto& subscription : pending) {
                SendEvent(subscription);
                std::lock_guard subscriptionsLock(subscriptionMutex);
                const auto it = std::find_if(subscriptions.begin(), subscriptions.end(), [&](const Subscription& item) {
                    return item.sid == subscription.sid;
                });
                if (it != subscriptions.end()) ++it->sequence;
            }
        }
    }

    void Serve(SOCKET client) {
        HttpRequest request;
        if (!ReceiveRequest(client, request)) return;
        const bool head = request.method == "HEAD";
        if (request.method == "SUBSCRIBE") {
            SendAll(client, Subscribe(request, ServiceForEventPath(request.target)));
            return;
        }
        if (request.method == "UNSUBSCRIBE") {
            Unsubscribe(request);
            SendAll(client, HttpResponse(200, "OK", "text/plain", ""));
            return;
        }
        if (request.method != "GET" && request.method != "HEAD" && request.method != "POST") {
            SendAll(client, HttpResponse(405, "Method Not Allowed", "text/plain", "Method not allowed", "Allow: GET, HEAD, POST, SUBSCRIBE, UNSUBSCRIBE\r\n"));
            return;
        }
        std::string response;
        if ((request.method == "GET" || head) && (request.target == "/" || request.target == "/device.xml")) {
            const std::string body = WideToUtf8(DeviceDescription(request.headers.count("host") ? request.headers.at("host") : ""));
            response = HttpResponse(200, "OK", "text/xml; charset=\"utf-8\"", body, {}, head);
        } else if ((request.method == "GET" || head) && request.target.find("/scpd.xml") != std::string::npos) {
            const std::wstring service = ServiceForEventPath(request.target);
            const std::string body = WideToUtf8(MakeScpd(service));
            response = HttpResponse(200, "OK", "text/xml; charset=\"utf-8\"", body, {}, head);
        } else if (request.method == "POST" && request.target.find("/control") != std::string::npos) {
            response = HandleControl(ServiceForEventPath(request.target), request);
        } else if ((request.method == "GET" || head) && request.target == "/icon.png") {
            response = HttpResponse(404, "Not Found", "text/plain", "Not found", {}, head);
        } else {
            response = HttpResponse(404, "Not Found", "text/plain", "Not found", {}, head);
        }
        SendAll(client, response);
    }

    void ClientMain(SOCKET client, ClientWorker* worker) {
        Socket socket(client);
        try {
            Serve(client);
        } catch (...) {
            Log(L"DLNA client request failed with an exception");
        }
        {
            std::lock_guard lock(clientMutex);
            clientSockets.erase(std::remove(clientSockets.begin(), clientSockets.end(), client), clientSockets.end());
            --activeClients;
        }
        worker->done = true;
        clientCondition.notify_all();
    }

    void ReapClients() {
        auto it = clientWorkers.begin();
        while (it != clientWorkers.end()) {
            if ((*it)->done) {
                if ((*it)->thread.joinable()) (*it)->thread.join();
                it = clientWorkers.erase(it);
            } else {
                ++it;
            }
        }
    }

    void AcceptClient(SOCKET listenSocket) {
        sockaddr_in remote{};
        int length = sizeof(remote);
        const SOCKET client = accept(listenSocket, reinterpret_cast<sockaddr*>(&remote), &length);
        if (client == INVALID_SOCKET) return;
        auto worker = std::make_unique<ClientWorker>();
        worker->socket = client;
        ClientWorker* const rawWorker = worker.get();
        clientWorkers.push_back(std::move(worker));
        {
            std::lock_guard lock(clientMutex);
            clientSockets.push_back(client);
            ++activeClients;
        }
        try {
            rawWorker->thread = std::thread(&Impl::ClientMain, this, client, rawWorker);
        } catch (...) {
            {
                std::lock_guard lock(clientMutex);
                clientSockets.erase(std::remove(clientSockets.begin(), clientSockets.end(), client), clientSockets.end());
                --activeClients;
            }
            clientCondition.notify_all();
            clientWorkers.pop_back();
            closesocket(client);
        }
    }

    void HttpLoop() {
        while (!stopping) {
            ReapClients();
            if (listenSockets.empty()) break;
            std::vector<WSAPOLLFD> pollFds;
            pollFds.reserve(listenSockets.size());
            for (const SOCKET socket : listenSockets) {
                WSAPOLLFD entry{};
                entry.fd = socket;
                entry.events = POLLRDNORM;
                pollFds.push_back(entry);
            }
            const int ready = WSAPoll(pollFds.data(), static_cast<ULONG>(pollFds.size()), 250);
            if (ready == SOCKET_ERROR) {
                if (!stopping) Sleep(20);
                continue;
            }
            if (stopping) break;
            if (ready == 0) continue;
            for (const auto& entry : pollFds) {
                if ((entry.revents & (POLLRDNORM | POLLHUP | POLLERR)) != 0) AcceptClient(entry.fd);
            }
        }
    }

    std::string SsdpPacket(std::string_view start, std::string_view nt, std::string_view usn,
                           bool notify, bool alive, const std::wstring& ifaceAddress) const {
        const std::string location = WideToUtf8(L"http://" + ifaceAddress + L":" +
                                                std::to_wstring(settings.httpPort) + L"/device.xml");
        std::string packet(start);
        packet += "\r\nHOST: 239.255.255.250:1900\r\nCACHE-CONTROL: max-age=1800\r\n";
        if (notify) {
            packet += "LOCATION: " + location + "\r\nNT: " + std::string(nt) +
                "\r\nNTS: ssdp:" + (alive ? "alive" : "byebye") + "\r\nUSN: " + std::string(usn) +
                "\r\nSERVER: Windows/10 UPnP/1.1 NextDLNAPlayer/1.0\r\nBOOTID.UPNP.ORG: 1\r\nCONFIGID.UPNP.ORG: 1\r\n\r\n";
        } else {
            packet += "EXT:\r\nLOCATION: " + location + "\r\nST: " + std::string(nt) +
                "\r\nUSN: " + std::string(usn) + "\r\nSERVER: Windows/10 UPnP/1.1 NextDLNAPlayer/1.0\r\nBOOTID.UPNP.ORG: 1\r\nCONFIGID.UPNP.ORG: 1\r\n\r\n";
        }
        return packet;
    }

    void SendSsdp(SOCKET socket, std::string_view target, bool notify, bool alive,
                  const std::wstring& ifaceAddress, const sockaddr_in* destination = nullptr) {
        if (socket == INVALID_SOCKET) return;
        const std::string uuidText = "uuid:" + WideToUtf8(uuid);
        std::string usn = uuidText;
        if (target != "upnp:rootdevice" && target != uuidText) usn += "::" + std::string(target);
        else if (target == "upnp:rootdevice") usn += "::upnp:rootdevice";
        const std::string packet = SsdpPacket(notify ? "NOTIFY * HTTP/1.1" : "HTTP/1.1 200 OK", target, usn,
                                              notify, alive, ifaceAddress);
        // 组播报文必须从对应网卡发出，否则多网卡环境下只会走默认路由
        in_addr iface{};
        if (inet_pton(AF_INET, WideToUtf8(ifaceAddress).c_str(), &iface) == 1) {
            setsockopt(socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&iface), sizeof(iface));
        }
        sockaddr_in multicast{};
        multicast.sin_family = AF_INET;
        multicast.sin_port = htons(1900);
        inet_pton(AF_INET, "239.255.255.250", &multicast.sin_addr);
        const auto* to = destination ? destination : &multicast;
        sendto(socket, packet.data(), static_cast<int>(packet.size()), 0,
               reinterpret_cast<const sockaddr*>(to), sizeof(*to));
    }

    void Advertise(bool alive) {
        for (size_t index = 0; index < localAddresses.size() && index < ssdpSockets.size(); ++index) {
            const SOCKET socket = ssdpSockets[index];
            if (socket == INVALID_SOCKET) continue;
            const auto& address = localAddresses[index];
            SendSsdp(socket, "upnp:rootdevice", true, alive, address);
            SendSsdp(socket, "uuid:" + WideToUtf8(uuid), true, alive, address);
            SendSsdp(socket, WideToUtf8(kDeviceType), true, alive, address);
            SendSsdp(socket, WideToUtf8(kAvTransport), true, alive, address);
            SendSsdp(socket, WideToUtf8(kRenderingControl), true, alive, address);
            SendSsdp(socket, WideToUtf8(kConnectionManager), true, alive, address);
        }
    }

    bool InitializeSsdp(std::wstring* error) {
        ssdpSockets.assign(localAddresses.size(), INVALID_SOCKET);
        for (size_t index = 0; index < localAddresses.size(); ++index) {
            const auto& address = localAddresses[index];
            const SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (socket == INVALID_SOCKET) {
                if (error) *error = L"无法创建 SSDP 套接字。";
                return false;
            }
            ssdpSockets[index] = socket;
            BOOL reuse = TRUE;
            setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
            sockaddr_in bindAddress{};
            bindAddress.sin_family = AF_INET;
            bindAddress.sin_port = htons(1900);
            if (inet_pton(AF_INET, WideToUtf8(address).c_str(), &bindAddress.sin_addr) != 1) {
                if (error) *error = L"SSDP 无法解析物理地址 " + address + L"。";
                return false;
            }
            if (bind(socket, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) == SOCKET_ERROR) {
                const DWORD code = WSAGetLastError();
                if (error) *error = L"SSDP UDP 1900 端口在物理地址 " + address + L" 上绑定失败：" +
                    HresultText(HRESULT_FROM_WIN32(code));
                return false;
            }
            // 每块物理网卡使用独立套接字，只接收该网卡的组播，虚拟网卡不会被加入。
            ip_mreq membership{};
            inet_pton(AF_INET, "239.255.255.250", &membership.imr_multiaddr);
            membership.imr_interface = bindAddress.sin_addr;
            if (setsockopt(socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&membership),
                           sizeof(membership)) == SOCKET_ERROR) {
                const DWORD code = WSAGetLastError();
                if (error) *error = L"SSDP 组播初始化失败（" + address + L"）：" +
                    HresultText(HRESULT_FROM_WIN32(code));
                return false;
            }
            setsockopt(socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&membership.imr_interface),
                       sizeof(membership.imr_interface));
            DWORD ttl = 2;
            setsockopt(socket, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
        }
        return true;
    }

    void HandleSearchRequest(SOCKET socket, const std::wstring& ifaceAddress, const std::string& request,
                             const sockaddr_in& remote) {
        const std::string lowered = Lower(request);
        bool discoveryRequest = false;
        std::string searchTarget;
        std::istringstream lines(request);
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string name = Lower(TrimAscii(std::string_view(line).substr(0, colon)));
            const std::string value = TrimAscii(std::string_view(line).substr(colon + 1));
            if (name == "man" && Lower(value) == "\"ssdp:discover\"") discoveryRequest = true;
            if (name == "st") searchTarget = value;
        }
        if (lowered.rfind("m-search * http/1.1", 0) != 0 || !discoveryRequest || searchTarget.empty()) return;
        const std::string uuidText = "uuid:" + WideToUtf8(uuid);
        const bool all = searchTarget == "ssdp:all";
        if (all || searchTarget == "upnp:rootdevice") {
            SendSsdp(socket, "upnp:rootdevice", false, true, ifaceAddress, &remote);
        }
        if (all || searchTarget == uuidText) {
            SendSsdp(socket, uuidText, false, true, ifaceAddress, &remote);
        }
        const std::vector<std::string> types = {WideToUtf8(kDeviceType), WideToUtf8(kAvTransport),
                                                 WideToUtf8(kRenderingControl), WideToUtf8(kConnectionManager)};
        for (const auto& type : types) {
            if (all || searchTarget == type) SendSsdp(socket, type, false, true, ifaceAddress, &remote);
        }
    }

    void SsdpLoop() {
        Advertise(true);
        auto nextAdvertisement = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!stopping) {
            if (ssdpSockets.empty()) break;
            std::vector<WSAPOLLFD> pollFds;
            pollFds.reserve(ssdpSockets.size());
            for (const SOCKET socket : ssdpSockets) {
                WSAPOLLFD entry{};
                entry.fd = socket;
                entry.events = POLLRDNORM;
                pollFds.push_back(entry);
            }
            const int ready = WSAPoll(pollFds.data(), static_cast<ULONG>(pollFds.size()), 250);
            if (ready == SOCKET_ERROR) {
                if (!stopping) Sleep(20);
                continue;
            }
            if (stopping) break;
            for (size_t index = 0; ready > 0 && index < pollFds.size(); ++index) {
                if ((pollFds[index].revents & (POLLRDNORM | POLLHUP | POLLERR)) == 0) continue;
                char buffer[8192];
                sockaddr_in remote{};
                int remoteLength = sizeof(remote);
                const int received = recvfrom(ssdpSockets[index], buffer, sizeof(buffer) - 1, 0,
                                              reinterpret_cast<sockaddr*>(&remote), &remoteLength);
                if (received > 0 && index < localAddresses.size()) {
                    buffer[received] = '\0';
                    HandleSearchRequest(ssdpSockets[index], localAddresses[index],
                                        std::string(buffer, received), remote);
                }
            }
            if (std::chrono::steady_clock::now() >= nextAdvertisement) {
                Advertise(true);
                nextAdvertisement = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            }
        }
    }

    DlnaCallbacks callbacks;
    Settings settings;
    std::wstring localAddress;
    std::vector<std::wstring> localAddresses;
    std::wstring baseUrl;
    std::wstring uuid;
    WSADATA wsaData{};
    bool winsockStarted = false;
    std::atomic<bool> stopping{true};
    std::vector<SOCKET> listenSockets;
    std::vector<SOCKET> ssdpSockets;
    std::thread httpThread;
    std::thread ssdpThread;
    std::thread eventThread;
    std::mutex eventMutex;
    std::condition_variable eventCondition;
    bool eventPending = false;
    std::mutex subscriptionMutex;
    std::vector<Subscription> subscriptions;
    std::mutex clientMutex;
    std::condition_variable clientCondition;
    std::vector<SOCKET> clientSockets;
    std::vector<std::unique_ptr<ClientWorker>> clientWorkers;
    size_t activeClients = 0;
    std::mutex acceptedUriMutex;
    std::wstring acceptedUri;
};

DlnaRenderer::DlnaRenderer(DlnaCallbacks callbacks) : impl_(std::make_unique<Impl>(std::move(callbacks))) {}
DlnaRenderer::~DlnaRenderer() = default;
bool DlnaRenderer::Start(const Settings& settings, std::wstring* error) { return impl_->Start(settings, error); }
void DlnaRenderer::Stop() { impl_->Stop(); }
void DlnaRenderer::NotifyStateChanged() { impl_->Notify(); }

} // namespace app
