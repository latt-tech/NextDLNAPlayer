#include "DlnaRenderer.h"
#include "DlnaProtocol.h"
#include "NetworkAdapter.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <sstream>
#include <thread>
#include <vector>

namespace app {
namespace {

constexpr size_t kHttpWorkerCount = 4;
constexpr size_t kMaxPendingClients = 64;
constexpr unsigned kMaxKeepAliveRequests = 32;
constexpr int kEventConnectTimeoutMs = 1500;
constexpr unsigned kMaxSubscriptionFailures = 3;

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

bool SendAll(SOCKET socket, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const int count = send(socket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (count <= 0) return false;
        sent += static_cast<size_t>(count);
    }
    return true;
}

bool ConnectWithTimeout(SOCKET sock, const sockaddr* addr, int addrLen, int timeoutMs) {
    u_long nonBlocking = 1;
    if (ioctlsocket(sock, FIONBIO, &nonBlocking) != 0) return false;

    const int rc = connect(sock, addr, addrLen);
    bool connected = (rc == 0);
    if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
        WSAPOLLFD pfd{};
        pfd.fd = sock;
        pfd.events = POLLWRNORM;
        const int ready = WSAPoll(&pfd, 1, timeoutMs);
        if (ready > 0 && (pfd.revents & POLLWRNORM) != 0 &&
            (pfd.revents & (POLLERR | POLLHUP)) == 0) {
            int soError = 0;
            int len = sizeof(soError);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &len) == 0 &&
                soError == 0) {
                connected = true;
            }
        }
    }

    nonBlocking = 0;
    ioctlsocket(sock, FIONBIO, &nonBlocking);
    return connected;
}

bool ReceiveRequest(SOCKET socket, std::string& buffer, HttpRequest& request) {
    DWORD timeout = 5000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));

    size_t headerEnd = std::string::npos;
    while ((headerEnd = buffer.find("\r\n\r\n")) == std::string::npos) {
        if (buffer.size() > 64 * 1024) return false;
        char chunk[4096];
        const int received = recv(socket, chunk, sizeof(chunk), 0);
        if (received <= 0) return false;
        buffer.append(chunk, static_cast<size_t>(received));
    }

    if (!ParseHttpRequestHeaders(std::string_view(buffer).substr(0, headerEnd), request)) {
        return false;
    }

    const size_t bodyOffset = headerEnd + 4;
    const auto teIt = request.headers.find("transfer-encoding");
    const bool isChunked =
        teIt != request.headers.end() && LowerAscii(teIt->second).find("chunked") != std::string::npos;

    if (isChunked) {
        std::string rawBody = buffer.substr(bodyOffset);
        buffer.clear();
        std::string decoded;
        bool complete = false;
        while (true) {
            if (!DecodeChunkedBody(rawBody, decoded, complete)) return false;
            if (complete) break;
            if (rawBody.size() > 2 * 1024 * 1024) return false;
            char chunk[8192];
            const int received = recv(socket, chunk, sizeof(chunk), 0);
            if (received <= 0) return false;
            rawBody.append(chunk, static_cast<size_t>(received));
        }
        request.body = std::move(decoded);
        request.keepAlive = false; // chunked boundary tracking not needed for reuse
        return true;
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

    const size_t totalNeeded = bodyOffset + contentLength;
    while (buffer.size() < totalNeeded) {
        char chunk[8192];
        const int wanted =
            static_cast<int>((std::min)(sizeof(chunk), totalNeeded - buffer.size()));
        const int received = recv(socket, chunk, wanted, 0);
        if (received <= 0) return false;
        buffer.append(chunk, static_cast<size_t>(received));
    }

    request.body.assign(buffer.data() + bodyOffset, contentLength);
    buffer.erase(0, totalNeeded);
    return true;
}

bool IsHighFrequencyAction(std::wstring_view action) {
    return action == L"GetPositionInfo" || action == L"GetTransportInfo" ||
           action == L"GetMediaInfo" || action == L"GetVolume" || action == L"GetMute" ||
           action == L"GetCurrentTransportActions";
}

} // namespace

struct DlnaRenderer::Impl {
    struct Subscription {
        std::wstring sid;
        std::vector<std::wstring> callbacks;
        std::wstring service;
        uint32_t sequence = 0;
        unsigned consecutiveFailures = 0;
        std::chrono::steady_clock::time_point expires;
    };

    explicit Impl(DlnaCallbacks callbacks) : callbacks(std::move(callbacks)) {}
    ~Impl() { Stop(); }

    bool Start(const Settings& value, std::wstring* error) {
        Stop();
        settings = value;
        uuid = NormalizeUuid(settings.deviceUuid);
        ++bootId;
        stopping = false;

        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            if (error) *error = L"WinSock 初始化失败。";
            return false;
        }
        winsockStarted = true;

        std::wstring bindError;
        if (!StartNetworkSession(&bindError)) {
            if (error) *error = bindError;
            Stop();
            return false;
        }

        // 监听网卡变更，支持开机后延迟联网、Wi-Fi 切换、休眠唤醒后自动重绑
        networkMonitor.Start([this] {
            {
                std::lock_guard lock(networkMutex);
                networkChangePending = true;
                networkChangeDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
            }
            networkCondition.notify_one();
        });

        try {
            networkWatchThread = std::thread([this] { NetworkWatchLoop(); });
        } catch (...) {
            if (error) *error = L"无法创建网络监控线程。";
            Stop();
            return false;
        }
        return true;
    }

    void Stop() {
        stopping = true;
        networkMonitor.Stop();
        networkCondition.notify_all();
        if (networkWatchThread.joinable()) networkWatchThread.join();
        StopNetworkSession();
        if (winsockStarted) {
            WSACleanup();
            winsockStarted = false;
        }
    }

    bool IsListening() const {
        return listening.load(std::memory_order_relaxed);
    }

    std::vector<std::wstring> ActiveAddresses() const {
        std::lock_guard lock(addressMutex);
        return localAddresses;
    }

    void Notify() {
        {
            std::lock_guard lock(eventMutex);
            eventPending = true;
        }
        eventCondition.notify_one();
    }

private:
    bool StartNetworkSession(std::wstring* error) {
        sessionStopping = false;
        const auto interfaces = GetLocalInterfaces();
        {
            std::lock_guard lock(addressMutex);
            localAddresses.clear();
            localAddresses.reserve(interfaces.size());
            for (const auto& item : interfaces) localAddresses.push_back(item.address);
            localAddress = localAddresses.empty() ? L"" : localAddresses.front();
        }
        if (interfaces.empty()) {
            listening.store(false, std::memory_order_relaxed);
            LogWarn(L"当前无可用物理网络适配器，DLNA 将在网络就绪后自动启动。");
            return true;
        }

        baseUrl = L"http://" + localAddress + L":" + std::to_wstring(settings.httpPort);
        if (!BindHttpListeners(error)) {
            StopNetworkSession();
            return false;
        }
        if (!InitializeSsdp(error)) {
            StopNetworkSession();
            return false;
        }

        try {
            workerThreads.reserve(kHttpWorkerCount);
            for (size_t i = 0; i < kHttpWorkerCount; ++i) {
                workerThreads.emplace_back([this] { HttpWorkerLoop(); });
            }
            eventThread = std::thread([this] { EventLoop(); });
            httpThread = std::thread([this] { HttpLoop(); });
            ssdpThread = std::thread([this] { SsdpLoop(); });
        } catch (...) {
            if (error) *error = L"无法创建 DLNA 后台线程。";
            StopNetworkSession();
            return false;
        }

        listening.store(true, std::memory_order_relaxed);
        Log(L"DLNA renderer listening at " + baseUrl + L"/device.xml");
        return true;
    }

    void StopNetworkSession() {
        sessionStopping = true;
        listening.store(false, std::memory_order_relaxed);
        eventCondition.notify_all();
        queueCondition.notify_all();

        if (httpThread.joinable()) httpThread.join();
        for (const SOCKET socket : listenSockets) {
            shutdown(socket, SD_BOTH);
            closesocket(socket);
        }
        listenSockets.clear();

        {
            std::lock_guard lock(queueMutex);
            while (!pendingClients.empty()) {
                closesocket(pendingClients.front());
                pendingClients.pop_front();
            }
            for (const SOCKET client : activeClientSockets) {
                shutdown(client, SD_BOTH);
            }
        }
        queueCondition.notify_all();
        for (auto& worker : workerThreads) {
            if (worker.joinable()) worker.join();
        }
        workerThreads.clear();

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
    }

    void NetworkWatchLoop() {
        while (!stopping) {
            std::unique_lock lock(networkMutex);
            if (!networkChangePending) {
                networkCondition.wait_for(lock, std::chrono::seconds(30),
                                          [&] { return stopping || networkChangePending; });
            } else {
                networkCondition.wait_until(lock, networkChangeDeadline,
                                            [&] { return stopping.load(); });
            }
            if (stopping) break;

            const bool forcedCheck = !listening.load(std::memory_order_relaxed);
            if (!networkChangePending && !forcedCheck) continue;
            if (networkChangePending && std::chrono::steady_clock::now() < networkChangeDeadline) {
                continue;
            }
            networkChangePending = false;
            lock.unlock();

            const auto interfaces = GetLocalInterfaces();
            std::vector<std::wstring> newAddresses;
            newAddresses.reserve(interfaces.size());
            for (const auto& item : interfaces) newAddresses.push_back(item.address);

            bool changed = false;
            {
                std::lock_guard addrLock(addressMutex);
                changed = (newAddresses != localAddresses) ||
                          (!newAddresses.empty() && !listening.load(std::memory_order_relaxed));
            }
            if (!changed) continue;

            Log(L"Network interfaces changed, reloading DLNA listeners...");
            StopNetworkSession();
            if (stopping) break;
            ++bootId;
            std::wstring err;
            if (!StartNetworkSession(&err) && !err.empty()) {
                LogWarn(L"DLNA reload after network change failed: " + err);
            }
        }
    }

    bool BindHttpListeners(std::wstring* error) {
        listenSockets.clear();
        std::vector<std::wstring> addresses;
        {
            std::lock_guard lock(addressMutex);
            addresses = localAddresses;
        }
        for (const auto& addressText : addresses) {
            const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (socket == INVALID_SOCKET) {
                if (error) *error = L"无法创建 DLNA HTTP 监听套接字。";
                return false;
            }
            listenSockets.push_back(socket);
            BOOL reuse = TRUE;
            setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
                       sizeof(reuse));
            sockaddr_in endpoint{};
            endpoint.sin_family = AF_INET;
            endpoint.sin_port = htons(static_cast<u_short>(settings.httpPort));
            if (inet_pton(AF_INET, WideToUtf8(addressText).c_str(), &endpoint.sin_addr) != 1 ||
                bind(socket, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) == SOCKET_ERROR ||
                listen(socket, SOMAXCONN) == SOCKET_ERROR) {
                if (error) {
                    *error = L"DLNA 端口 " + std::to_wstring(settings.httpPort) +
                             L" 无法在物理地址 " + addressText + L" 上监听，请更换端口或检查网络适配器。";
                }
                return false;
            }
        }
        return true;
    }

    std::wstring DeviceDescription(const std::string& hostHeader) const {
        std::wstring fallbackHost;
        {
            std::lock_guard lock(addressMutex);
            fallbackHost = localAddress + L":" + std::to_wstring(settings.httpPort);
        }
        const std::wstring host = hostHeader.empty() ? fallbackHost : Utf8ToWide(hostHeader);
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

    std::string HandleControl(std::wstring_view service, const HttpRequest& request, bool keepAlive) {
        auto soapAction = request.headers.find("soapaction");
        if (soapAction == request.headers.end()) {
            return HttpResponse(500, "Internal Server Error", "text/xml; charset=\"utf-8\"",
                                SoapFault(401, "Missing SOAPAction"), "EXT:\r\n", false, keepAlive);
        }
        std::string actionHeader = TrimAscii(soapAction->second);
        actionHeader.erase(std::remove(actionHeader.begin(), actionHeader.end(), '\"'), actionHeader.end());
        const auto hash = actionHeader.find('#');
        const std::wstring action =
            Utf8ToWide(hash == std::string::npos ? actionHeader : actionHeader.substr(hash + 1));

        // 单次扫描提取当前 SOAP 请求可能用到的所有参数
        const std::wstring xml = Utf8ToWide(request.body);
        const auto fields = XmlParseElements(
            xml, {L"InstanceID", L"CurrentURI", L"CurrentURIMetaData", L"NextURI",
                  L"NextURIMetaData", L"Unit", L"Target", L"Channel", L"DesiredVolume",
                  L"DesiredMute", L"PresetName", L"ConnectionID"});

        auto arg = [&](const wchar_t* name) -> std::wstring {
            const auto it = fields.find(name);
            return it != fields.end() ? it->second : L"";
        };

        const std::wstring instanceText = arg(L"InstanceID");
        const LogLevel logLevel = IsHighFrequencyAction(action) ? LogLevel::Debug : LogLevel::Info;
        Log(L"SOAP " + std::wstring(service) + L" # " + action + L" body=" +
                std::to_wstring(request.body.size()) + L" bytes instance=" + instanceText,
            logLevel);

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
                                "EXT:\r\n", false, keepAlive);
        };
        auto fault = [&](unsigned code, std::string_view text) {
            return HttpResponse(500, "Internal Server Error", "text/xml; charset=\"utf-8\"",
                                SoapFault(code, text), "EXT:\r\n", false, keepAlive);
        };

        if (!instanceText.empty() && instanceText != L"0") {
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
            if (action == L"SetNextAVTransportURI") {
                const std::wstring nextUri = arg(L"NextURI");
                const std::wstring nextMeta = arg(L"NextURIMetaData");
                Log(L"SetNextAVTransportURI -> " +
                    (nextUri.size() > 300 ? nextUri.substr(0, 300) + L"..." : nextUri));
                if (callbacks.setNextUri) callbacks.setNextUri(nextUri, nextMeta);
                return respond(L"");
            }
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
                if (unit != L"REL_TIME" && unit != L"ABS_TIME") {
                    return fault(710, "Only time seek is supported");
                }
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
                const std::wstring duration =
                    state.duration > 0 ? SecondsToRelativeTime(state.duration) : L"00:00:00";
                const std::wstring position =
                    state.position > 0 || state.duration > 0 ? SecondsToRelativeTime(state.position)
                                                             : L"00:00:00";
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
                               argumentTag(L"CurrentURI", state.uri) +
                               argumentTag(L"CurrentURIMetaData", state.metadata) +
                               argumentTag(L"NextURI", state.nextUri) +
                               argumentTag(L"NextURIMetaData", state.nextMetadata) +
                               argumentTag(L"PlayMedium", L"NETWORK") +
                               argumentTag(L"RecordMedium", L"NOT_IMPLEMENTED") +
                               argumentTag(L"WriteStatus", L"NOT_IMPLEMENTED"));
            }
            if (action == L"GetCurrentTransportActions") {
                std::wstring actions = state.uri.empty() ? L"" : L"Play,Stop";
                if (state.canPause) actions += L",Pause";
                if (state.canSeek) actions += L",Seek";
                return respond(argumentTag(L"Actions", actions));
            }
            if (action == L"GetDeviceCapabilities") {
                return respond(argumentTag(L"PlayMedia", L"NETWORK") +
                               argumentTag(L"RecMedia", L"NOT_IMPLEMENTED") +
                               argumentTag(L"RecQualityModes", L"NOT_IMPLEMENTED"));
            }
            if (action == L"GetTransportSettings") {
                return respond(argumentTag(L"PlayMode", L"NORMAL") +
                               argumentTag(L"RecQualityMode", L"NOT_IMPLEMENTED"));
            }
        } else if (service == kRenderingControl) {
            const std::wstring channel = arg(L"Channel");
            if (!channel.empty() && channel != L"Master") {
                return fault(402, "Only Master channel is supported");
            }
            if (action == L"GetVolume") {
                return respond(argumentTag(L"CurrentVolume", std::to_wstring(state.volume)));
            }
            if (action == L"SetVolume") {
                unsigned long volume = 0;
                try {
                    volume = std::stoul(arg(L"DesiredVolume"));
                } catch (...) {
                    return fault(402, "Invalid volume");
                }
                if (volume > 100) return fault(402, "Invalid volume");
                if (callbacks.volume) callbacks.volume(static_cast<DWORD>(volume));
                return respond(L"");
            }
            if (action == L"GetMute") {
                return respond(argumentTag(L"CurrentMute", state.muted ? L"1" : L"0"));
            }
            if (action == L"SetMute") {
                const std::wstring mute = arg(L"DesiredMute");
                if (mute != L"0" && mute != L"1" && mute != L"true" && mute != L"false") {
                    return fault(402, "Invalid mute value");
                }
                if (callbacks.mute) callbacks.mute(mute == L"1" || mute == L"true");
                return respond(L"");
            }
            if (action == L"ListPresets") {
                return respond(argumentTag(L"CurrentPresetNameList", L"FactoryDefaults"));
            }
            if (action == L"SelectPreset") {
                if (arg(L"PresetName") != L"FactoryDefaults") return fault(402, "Unknown preset");
                if (callbacks.volume) callbacks.volume(80);
                if (callbacks.mute) callbacks.mute(false);
                return respond(L"");
            }
        } else if (service == kConnectionManager) {
            if (action == L"GetProtocolInfo") {
                return respond(argumentTag(L"Source", L"") + argumentTag(L"Sink", kSinkProtocolInfo));
            }
            if (action == L"GetCurrentConnectionIDs") {
                return respond(argumentTag(L"ConnectionIDs", L"0"));
            }
            if (action == L"GetCurrentConnectionInfo") {
                if (arg(L"ConnectionID") != L"0") return fault(706, "Invalid connection ID");
                return respond(argumentTag(L"RcsID", L"0") + argumentTag(L"AVTransportID", L"0") +
                               argumentTag(L"ProtocolInfo", L"http-get:*:video/*:*") +
                               argumentTag(L"PeerConnectionManager", L"") +
                               argumentTag(L"PeerConnectionID", L"-1") +
                               argumentTag(L"Direction", L"Input") + argumentTag(L"Status", L"OK"));
            }
        }
        return fault(401, "Invalid action");
    }

    std::wstring ServiceForEventPath(std::string_view target) const {
        const std::string lower = LowerAscii(std::string(target));
        if (lower.find("/avtransport/") != std::string::npos) return kAvTransport;
        if (lower.find("/renderingcontrol/") != std::string::npos) return kRenderingControl;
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
            xml += value(L"NextAVTransportURI", state.nextUri);
            xml += value(L"NextAVTransportURIMetaData", state.nextMetadata);
            xml += value(L"CurrentTrackURI", state.uri);
            xml += value(L"CurrentTrackMetaData", state.metadata);
            xml += value(L"CurrentTrackDuration",
                         state.duration > 0 ? SecondsToRelativeTime(state.duration) : L"00:00:00");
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
                L"<e:property><SinkProtocolInfo>" + XmlEscape(kSinkProtocolInfo) +
                L"</SinkProtocolInfo></e:property>"
                L"<e:property><CurrentConnectionIDs>0</CurrentConnectionIDs></e:property></e:propertyset>";
        }
        const std::wstring lastChange = LastChange(service);
        return L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            L"<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\"><e:property><LastChange>" +
            XmlEscape(lastChange) + L"</LastChange></e:property></e:propertyset>";
    }

    std::string Subscribe(const HttpRequest& request, std::wstring_view service, bool keepAlive) {
        const auto timeoutIt = request.headers.find("timeout");
        const unsigned timeoutSec =
            timeoutIt != request.headers.end() ? ParseGenaTimeoutSeconds(timeoutIt->second) : 1800;

        const auto sid = request.headers.find("sid");
        if (sid != request.headers.end()) {
            std::lock_guard lock(subscriptionMutex);
            const auto it = std::find_if(subscriptions.begin(), subscriptions.end(),
                                         [&](const Subscription& item) {
                                             return item.sid == Utf8ToWide(sid->second);
                                         });
            if (it == subscriptions.end()) {
                return HttpResponse(412, "Precondition Failed", "text/plain", "", {}, false, keepAlive);
            }
            it->expires = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
            it->consecutiveFailures = 0;
            return HttpResponse(200, "OK", "text/plain", "",
                                "SID: " + sid->second + "\r\nTIMEOUT: Second-" +
                                    std::to_string(timeoutSec) + "\r\n",
                                false, keepAlive);
        }

        const auto callback = request.headers.find("callback");
        const auto nt = request.headers.find("nt");
        if (callback == request.headers.end() || nt == request.headers.end() ||
            LowerAscii(nt->second) != "upnp:event") {
            return HttpResponse(412, "Precondition Failed", "text/plain", "", {}, false, keepAlive);
        }
        auto callbackUrls = ParseGenaCallbackUrls(Utf8ToWide(callback->second));
        if (callbackUrls.empty()) {
            return HttpResponse(412, "Precondition Failed", "text/plain", "", {}, false, keepAlive);
        }

        GUID guid{};
        CoCreateGuid(&guid);
        wchar_t guidText[40]{};
        StringFromGUID2(guid, guidText, static_cast<int>(std::size(guidText)));
        Subscription subscription;
        subscription.sid = L"uuid:" + NormalizeUuid(guidText);
        subscription.callbacks = std::move(callbackUrls);
        subscription.service = service;
        subscription.expires = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
        const std::string sidValue = WideToUtf8(subscription.sid);
        {
            std::lock_guard lock(subscriptionMutex);
            subscriptions.push_back(std::move(subscription));
        }
        Notify();
        return HttpResponse(200, "OK", "text/plain", "",
                            "SID: " + sidValue + "\r\nTIMEOUT: Second-" +
                                std::to_string(timeoutSec) + "\r\n",
                            false, keepAlive);
    }

    void Unsubscribe(const HttpRequest& request) {
        const auto sid = request.headers.find("sid");
        if (sid == request.headers.end()) return;
        std::lock_guard lock(subscriptionMutex);
        subscriptions.erase(std::remove_if(subscriptions.begin(), subscriptions.end(),
                                           [&](const Subscription& item) {
                                               return item.sid == Utf8ToWide(sid->second);
                                           }),
                            subscriptions.end());
    }

    bool SendEventToUrl(const Subscription& subscription, const std::wstring& callbackUrl,
                        const std::string& body) {
        const std::string url = WideToUtf8(callbackUrl);
        if (url.rfind("http://", 0) != 0) return false;
        const size_t hostStart = 7;
        const auto pathStart = url.find('/', hostStart);
        const std::string authority = url.substr(
            hostStart, pathStart == std::string::npos ? std::string::npos : pathStart - hostStart);
        const std::string path = pathStart == std::string::npos ? "/" : url.substr(pathStart);
        const auto colon = authority.rfind(':');
        const std::string host = colon == std::string::npos ? authority : authority.substr(0, colon);
        const std::string port = colon == std::string::npos ? "80" : authority.substr(colon + 1);

        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* result = nullptr;
        if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0 || !result) return false;

        Socket socket(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if (socket.value == INVALID_SOCKET) {
            freeaddrinfo(result);
            return false;
        }
        const bool connected = ConnectWithTimeout(
            socket.value, result->ai_addr, static_cast<int>(result->ai_addrlen), kEventConnectTimeoutMs);
        freeaddrinfo(result);
        if (!connected) return false;

        DWORD timeout = 2000;
        setsockopt(socket.value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
                   sizeof(timeout));
        setsockopt(socket.value, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout),
                   sizeof(timeout));

        std::string request = "NOTIFY " + path + " HTTP/1.1\r\nHost: " + authority +
            "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nNT: upnp:event\r\nNTS: upnp:propchange\r\nSID: " +
            WideToUtf8(subscription.sid) + "\r\nSEQ: " + std::to_string(subscription.sequence) +
            "\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\nConnection: close\r\n\r\n" + body;
        if (!SendAll(socket.value, request)) return false;
        char response[256];
        const int received = recv(socket.value, response, sizeof(response), 0);
        return received > 0;
    }

    bool SendEvent(const Subscription& subscription) {
        const std::string body = WideToUtf8(EventBody(subscription.service));
        for (const auto& callbackUrl : subscription.callbacks) {
            if (sessionStopping) return false;
            if (SendEventToUrl(subscription, callbackUrl, body)) return true;
        }
        return false;
    }

    void EventLoop() {
        while (!sessionStopping) {
            std::unique_lock lock(eventMutex);
            eventCondition.wait(lock, [&] { return sessionStopping || eventPending; });
            if (sessionStopping) break;
            eventPending = false;
            lock.unlock();

            std::vector<Subscription> pending;
            {
                std::lock_guard subscriptionsLock(subscriptionMutex);
                const auto now = std::chrono::steady_clock::now();
                subscriptions.erase(std::remove_if(subscriptions.begin(), subscriptions.end(),
                                                   [&](const Subscription& item) {
                                                       return item.expires <= now;
                                                   }),
                                    subscriptions.end());
                pending = subscriptions;
            }
            for (const auto& subscription : pending) {
                if (sessionStopping) break;
                const bool ok = SendEvent(subscription);
                std::lock_guard subscriptionsLock(subscriptionMutex);
                const auto it = std::find_if(subscriptions.begin(), subscriptions.end(),
                                             [&](const Subscription& item) {
                                                 return item.sid == subscription.sid;
                                             });
                if (it == subscriptions.end()) continue;
                if (ok) {
                    it->consecutiveFailures = 0;
                    it->sequence = (it->sequence == UINT32_MAX) ? 1u : (it->sequence + 1u);
                } else {
                    ++it->consecutiveFailures;
                    if (it->consecutiveFailures >= kMaxSubscriptionFailures) {
                        LogDebug(L"Removing unreachable GENA subscription " + it->sid);
                        subscriptions.erase(it);
                    }
                }
            }
        }
    }

    bool ServeOne(SOCKET client, std::string& readBuffer, bool allowKeepAlive) {
        HttpRequest request;
        if (!ReceiveRequest(client, readBuffer, request)) return false;
        const bool keepAlive = allowKeepAlive && request.keepAlive;
        const bool head = request.method == "HEAD";

        std::string response;
        if (request.method == "SUBSCRIBE") {
            response = Subscribe(request, ServiceForEventPath(request.target), keepAlive);
        } else if (request.method == "UNSUBSCRIBE") {
            Unsubscribe(request);
            response = HttpResponse(200, "OK", "text/plain", "", {}, false, keepAlive);
        } else if (request.method != "GET" && request.method != "HEAD" && request.method != "POST") {
            response = HttpResponse(405, "Method Not Allowed", "text/plain", "Method not allowed",
                                    "Allow: GET, HEAD, POST, SUBSCRIBE, UNSUBSCRIBE\r\n", false,
                                    keepAlive);
        } else {
            const std::string lowerTarget = LowerAscii(request.target);
            if ((request.method == "GET" || head) &&
                (lowerTarget == "/" || lowerTarget == "/device.xml")) {
                const auto hostIt = request.headers.find("host");
                const std::string body =
                    WideToUtf8(DeviceDescription(hostIt != request.headers.end() ? hostIt->second : ""));
                response = HttpResponse(200, "OK", "text/xml; charset=\"utf-8\"", body, {}, head,
                                        keepAlive);
            } else if ((request.method == "GET" || head) &&
                       lowerTarget.find("/scpd.xml") != std::string::npos) {
                const std::wstring service = ServiceForEventPath(request.target);
                const std::string body = WideToUtf8(MakeScpd(service));
                response = HttpResponse(200, "OK", "text/xml; charset=\"utf-8\"", body, {}, head,
                                        keepAlive);
            } else if (request.method == "POST" &&
                       lowerTarget.find("/control") != std::string::npos) {
                response = HandleControl(ServiceForEventPath(request.target), request, keepAlive);
            } else {
                response = HttpResponse(404, "Not Found", "text/plain", "Not found", {}, head,
                                        keepAlive);
            }
        }
        return SendAll(client, response) && keepAlive;
    }

    void HttpWorkerLoop() {
        while (true) {
            SOCKET client = INVALID_SOCKET;
            {
                std::unique_lock lock(queueMutex);
                queueCondition.wait(lock, [&] { return sessionStopping || !pendingClients.empty(); });
                if (sessionStopping && pendingClients.empty()) break;
                client = pendingClients.front();
                pendingClients.pop_front();
                activeClientSockets.push_back(client);
            }
            {
                Socket owned(client);
                try {
                    std::string readBuffer;
                    readBuffer.reserve(4096);
                    for (unsigned count = 0; count < kMaxKeepAliveRequests && !sessionStopping; ++count) {
                        const bool allowKeepAlive = (count + 1 < kMaxKeepAliveRequests);
                        if (!ServeOne(client, readBuffer, allowKeepAlive)) break;
                    }
                } catch (...) {
                    LogWarn(L"DLNA client request failed with an exception");
                }
            }
            {
                std::lock_guard lock(queueMutex);
                activeClientSockets.erase(
                    std::remove(activeClientSockets.begin(), activeClientSockets.end(), client),
                    activeClientSockets.end());
            }
        }
    }

    void AcceptClient(SOCKET listenSocket) {
        sockaddr_in remote{};
        int length = sizeof(remote);
        const SOCKET client = accept(listenSocket, reinterpret_cast<sockaddr*>(&remote), &length);
        if (client == INVALID_SOCKET) return;
        {
            std::lock_guard lock(queueMutex);
            if (sessionStopping || pendingClients.size() >= kMaxPendingClients) {
                closesocket(client);
                return;
            }
            pendingClients.push_back(client);
        }
        queueCondition.notify_one();
    }

    void HttpLoop() {
        while (!sessionStopping) {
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
                if (!sessionStopping) Sleep(20);
                continue;
            }
            if (sessionStopping || ready == 0) continue;
            for (const auto& entry : pollFds) {
                if ((entry.revents & (POLLRDNORM | POLLHUP | POLLERR)) != 0) {
                    AcceptClient(entry.fd);
                }
            }
        }
    }

    std::string SsdpPacket(std::string_view start, std::string_view nt, std::string_view usn,
                           bool notify, bool alive, const std::wstring& ifaceAddress) const {
        const std::string location = WideToUtf8(L"http://" + ifaceAddress + L":" +
                                                std::to_wstring(settings.httpPort) + L"/device.xml");
        const std::string boot = std::to_string(bootId.load(std::memory_order_relaxed));
        std::string packet(start);
        packet += "\r\nHOST: 239.255.255.250:1900\r\nCACHE-CONTROL: max-age=1800\r\n";
        if (notify) {
            packet += "LOCATION: " + location + "\r\nNT: " + std::string(nt) +
                "\r\nNTS: ssdp:" + (alive ? "alive" : "byebye") + "\r\nUSN: " + std::string(usn) +
                "\r\nSERVER: Windows/10 UPnP/1.1 NextDLNAPlayer/1.0\r\nBOOTID.UPNP.ORG: " + boot +
                "\r\nCONFIGID.UPNP.ORG: 1\r\n\r\n";
        } else {
            packet += "EXT:\r\nLOCATION: " + location + "\r\nST: " + std::string(nt) +
                "\r\nUSN: " + std::string(usn) +
                "\r\nSERVER: Windows/10 UPnP/1.1 NextDLNAPlayer/1.0\r\nBOOTID.UPNP.ORG: " + boot +
                "\r\nCONFIGID.UPNP.ORG: 1\r\n\r\n";
        }
        return packet;
    }

    void SendSsdp(SOCKET socket, std::string_view target, bool notify, bool alive,
                  const std::wstring& ifaceAddress, const sockaddr_in* destination = nullptr) {
        if (socket == INVALID_SOCKET) return;
        const std::string uuidText = "uuid:" + WideToUtf8(uuid);
        std::string usn = uuidText;
        if (target != "upnp:rootdevice" && target != uuidText) {
            usn += "::" + std::string(target);
        } else if (target == "upnp:rootdevice") {
            usn += "::upnp:rootdevice";
        }
        const std::string packet = SsdpPacket(notify ? "NOTIFY * HTTP/1.1" : "HTTP/1.1 200 OK",
                                              target, usn, notify, alive, ifaceAddress);
        in_addr iface{};
        if (inet_pton(AF_INET, WideToUtf8(ifaceAddress).c_str(), &iface) == 1) {
            setsockopt(socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&iface),
                       sizeof(iface));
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
        std::vector<std::wstring> addresses;
        {
            std::lock_guard lock(addressMutex);
            addresses = localAddresses;
        }
        for (size_t index = 0; index < addresses.size() && index < ssdpSockets.size(); ++index) {
            const SOCKET socket = ssdpSockets[index];
            if (socket == INVALID_SOCKET) continue;
            const auto& address = addresses[index];
            SendSsdp(socket, "upnp:rootdevice", true, alive, address);
            SendSsdp(socket, "uuid:" + WideToUtf8(uuid), true, alive, address);
            SendSsdp(socket, WideToUtf8(kDeviceType), true, alive, address);
            SendSsdp(socket, WideToUtf8(kAvTransport), true, alive, address);
            SendSsdp(socket, WideToUtf8(kRenderingControl), true, alive, address);
            SendSsdp(socket, WideToUtf8(kConnectionManager), true, alive, address);
        }
    }

    bool InitializeSsdp(std::wstring* error) {
        std::vector<std::wstring> addresses;
        {
            std::lock_guard lock(addressMutex);
            addresses = localAddresses;
        }
        ssdpSockets.assign(addresses.size(), INVALID_SOCKET);
        for (size_t index = 0; index < addresses.size(); ++index) {
            const auto& address = addresses[index];
            const SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (socket == INVALID_SOCKET) {
                if (error) *error = L"无法创建 SSDP 套接字。";
                return false;
            }
            ssdpSockets[index] = socket;
            BOOL reuse = TRUE;
            setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
                       sizeof(reuse));
            sockaddr_in bindAddress{};
            bindAddress.sin_family = AF_INET;
            bindAddress.sin_port = htons(1900);
            if (inet_pton(AF_INET, WideToUtf8(address).c_str(), &bindAddress.sin_addr) != 1) {
                if (error) *error = L"SSDP 无法解析物理地址 " + address + L"。";
                return false;
            }
            if (bind(socket, reinterpret_cast<sockaddr*>(&bindAddress), sizeof(bindAddress)) == SOCKET_ERROR) {
                const DWORD code = WSAGetLastError();
                if (error) {
                    *error = L"SSDP UDP 1900 端口在物理地址 " + address + L" 上绑定失败：" +
                             HresultText(HRESULT_FROM_WIN32(code));
                }
                return false;
            }
            ip_mreq membership{};
            inet_pton(AF_INET, "239.255.255.250", &membership.imr_multiaddr);
            membership.imr_interface = bindAddress.sin_addr;
            if (setsockopt(socket, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                           reinterpret_cast<const char*>(&membership), sizeof(membership)) == SOCKET_ERROR) {
                const DWORD code = WSAGetLastError();
                if (error) {
                    *error = L"SSDP 组播初始化失败（" + address + L"）：" +
                             HresultText(HRESULT_FROM_WIN32(code));
                }
                return false;
            }
            setsockopt(socket, IPPROTO_IP, IP_MULTICAST_IF,
                       reinterpret_cast<const char*>(&membership.imr_interface),
                       sizeof(membership.imr_interface));
            DWORD ttl = 2;
            setsockopt(socket, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl),
                       sizeof(ttl));
        }
        return true;
    }

    void HandleSearchRequest(SOCKET socket, const std::wstring& ifaceAddress, const std::string& request,
                             const sockaddr_in& remote) {
        const std::string lowered = LowerAscii(request);
        bool discoveryRequest = false;
        std::string searchTarget;
        std::istringstream lines(request);
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string name = LowerAscii(TrimAscii(std::string_view(line).substr(0, colon)));
            const std::string value = TrimAscii(std::string_view(line).substr(colon + 1));
            if (name == "man" && LowerAscii(value) == "\"ssdp:discover\"") discoveryRequest = true;
            if (name == "st") searchTarget = value;
        }
        if (lowered.rfind("m-search * http/1.1", 0) != 0 || !discoveryRequest || searchTarget.empty()) {
            return;
        }
        const std::string stLower = LowerAscii(searchTarget);
        const std::string uuidText = "uuid:" + WideToUtf8(uuid);
        const bool all = (stLower == "ssdp:all");
        if (all || stLower == "upnp:rootdevice") {
            SendSsdp(socket, "upnp:rootdevice", false, true, ifaceAddress, &remote);
        }
        if (all || stLower == LowerAscii(uuidText)) {
            SendSsdp(socket, uuidText, false, true, ifaceAddress, &remote);
        }
        const std::vector<std::string> types = {
            WideToUtf8(kDeviceType), WideToUtf8(kAvTransport),
            WideToUtf8(kRenderingControl), WideToUtf8(kConnectionManager),
        };
        for (const auto& type : types) {
            if (all || stLower == LowerAscii(type)) {
                SendSsdp(socket, type, false, true, ifaceAddress, &remote);
            }
        }
        if (stLower == LowerAscii(WideToUtf8(kDeviceTypeV2))) {
            SendSsdp(socket, WideToUtf8(kDeviceType), false, true, ifaceAddress, &remote);
        }
    }

    void SsdpLoop() {
        // 按 UPnP 规范启动时双发通告降低 UDP 丢包概率
        Advertise(true);
        if (!sessionStopping) {
            Sleep(150);
            if (!sessionStopping) Advertise(true);
        }
        auto nextAdvertisement = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!sessionStopping) {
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
                if (!sessionStopping) Sleep(20);
                continue;
            }
            if (sessionStopping) break;
            std::vector<std::wstring> addresses;
            {
                std::lock_guard lock(addressMutex);
                addresses = localAddresses;
            }
            for (size_t index = 0; ready > 0 && index < pollFds.size(); ++index) {
                if ((pollFds[index].revents & (POLLRDNORM | POLLHUP | POLLERR)) == 0) continue;
                char buffer[8192];
                sockaddr_in remote{};
                int remoteLength = sizeof(remote);
                const int received = recvfrom(ssdpSockets[index], buffer, sizeof(buffer) - 1, 0,
                                              reinterpret_cast<sockaddr*>(&remote), &remoteLength);
                if (received > 0 && index < addresses.size()) {
                    buffer[received] = '\0';
                    HandleSearchRequest(ssdpSockets[index], addresses[index],
                                        std::string(buffer, static_cast<size_t>(received)), remote);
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
    mutable std::mutex addressMutex;
    std::wstring localAddress;
    std::vector<std::wstring> localAddresses;
    std::wstring baseUrl;
    std::wstring uuid;
    std::atomic<uint32_t> bootId{0};
    WSADATA wsaData{};
    bool winsockStarted = false;
    std::atomic<bool> stopping{true};
    std::atomic<bool> sessionStopping{true};
    std::atomic<bool> listening{false};

    NetworkChangeMonitor networkMonitor;
    std::thread networkWatchThread;
    std::mutex networkMutex;
    std::condition_variable networkCondition;
    bool networkChangePending = false;
    std::chrono::steady_clock::time_point networkChangeDeadline{};

    std::vector<SOCKET> listenSockets;
    std::vector<SOCKET> ssdpSockets;
    std::thread httpThread;
    std::thread ssdpThread;
    std::thread eventThread;
    std::vector<std::thread> workerThreads;

    std::mutex eventMutex;
    std::condition_variable eventCondition;
    bool eventPending = false;
    std::mutex subscriptionMutex;
    std::vector<Subscription> subscriptions;

    std::mutex queueMutex;
    std::condition_variable queueCondition;
    std::deque<SOCKET> pendingClients;
    std::vector<SOCKET> activeClientSockets;

    std::mutex acceptedUriMutex;
    std::wstring acceptedUri;
};

DlnaRenderer::DlnaRenderer(DlnaCallbacks callbacks)
    : impl_(std::make_unique<Impl>(std::move(callbacks))) {}
DlnaRenderer::~DlnaRenderer() = default;
bool DlnaRenderer::Start(const Settings& settings, std::wstring* error) {
    return impl_->Start(settings, error);
}
void DlnaRenderer::Stop() { impl_->Stop(); }
void DlnaRenderer::NotifyStateChanged() { impl_->Notify(); }
bool DlnaRenderer::IsListening() const { return impl_->IsListening(); }
std::vector<std::wstring> DlnaRenderer::ActiveAddresses() const { return impl_->ActiveAddresses(); }

} // namespace app
