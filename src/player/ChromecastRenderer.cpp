#include "ChromecastRenderer.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <regex>
#include <sstream>
#include <thread>
#include <vector>
#include <random>
#include <bcrypt.h>
#include <WinCrypt.h>

#include <Iphlpapi.h>
#include <MMSystem.h>

namespace app {
namespace {

constexpr DWORD kChromecastPort = 8009;
constexpr wchar_t kDialDeviceType[] = L"urn:dial-multiscreen-org:device:dial:1";
constexpr const char* kCastMediaNs = "urn:x-cast:com.google.cast.media";
constexpr const char* kCastConnectionNs = "urn:x-cast:com.google.cast.tp.connection";
constexpr const char* kCastApplicationNs = "urn:x-cast:com.google.cast";
constexpr const char* kCastDeviceInfoNs = "urn:x-cast:com.google.cast.device";
constexpr const char* kYoutubeMdxNs = "urn:x-cast:com.google.youtube.mdx";

constexpr const char* kYoutubeAppId = "com.google.youtube";

// ===== 字符串工具 =====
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
        "\r\nConnection: keep-alive\r\nAccess-Control-Allow-Origin: *\r\n";
    if (!extraHeaders.empty()) response += std::string(extraHeaders) + "\r\n";
    if (!head) response += body;
    return response;
}
std::string BuildJsonString(const std::string& s) {
    std::string escaped;
    escaped.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '"': escaped += "\\\""; break;
        case '\\': escaped += "\\\\"; break;
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        case '\t': escaped += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                escaped += buf;
            } else escaped += c;
        }
    }
    return "\"" + escaped + "\"";
}

// ===== YouTube URL 解析 =====
std::string ExtractYoutubeVideoId(const std::string& url) {
    std::smatch match;
    if (std::regex_search(url, match, std::regex(R"(youtube\.com/watch\?v=([A-Za-z0-9_-]{11}))"))) {
        return match[1];
    }
    if (std::regex_search(url, match, std::regex(R"(youtu\.be/([A-Za-z0-9_-]{11}))"))) {
        return match[1];
    }
    if (std::regex_search(url, match, std::regex(R"(youtube\.com/embed/([A-Za-z0-9_-]{11}))"))) {
        return match[1];
    }
    if (std::regex_search(url, match, std::regex(R"(v=([A-Za-z0-9_-]{11}))"))) {
        return match[1];
    }
    return {};
}

// ===== JSON 解析 =====
struct SimpleJson {
    std::unordered_map<std::string, std::string> strings;
    std::unordered_map<std::string, double> numbers;

    std::string GetString(const std::string& key, const std::string& def = "") const {
        auto it = strings.find(key);
        if (it != strings.end()) return it->second;
        auto nit = numbers.find(key);
        if (nit != numbers.end()) {
            if (nit->second == static_cast<long long>(nit->second)) return std::to_string(static_cast<long long>(nit->second));
            return std::to_string(nit->second);
        }
        return def;
    }
    double GetNumber(const std::string& key, double def = 0) const {
        auto it = numbers.find(key);
        if (it != numbers.end()) return it->second;
        auto sit = strings.find(key);
        if (sit != strings.end()) { try { return std::stod(sit->second); } catch (...) {} }
        return def;
    }
    bool GetBool(const std::string& key, bool def = false) const {
        auto it = strings.find(key);
        if (it != strings.end()) return it->second == "true" || it->second == "1";
        auto nit = numbers.find(key);
        if (nit != numbers.end()) return nit->second != 0;
        return def;
    }
    bool Has(const std::string& key) const {
        return strings.count(key) || numbers.count(key);
    }
};
SimpleJson ParseSimpleJson(std::string_view json) {
    SimpleJson result;
    size_t i = 0;
    while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
    if (i >= json.size() || json[i] != '{') return result;
    ++i;
    while (i < json.size()) {
        while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
        if (i >= json.size() || json[i] == '}') break;
        if (json[i] == ',') { ++i; continue; }
        if (json[i] != '"') { ++i; continue; }
        ++i;
        std::string key;
        while (i < json.size() && json[i] != '"') {
            if (json[i] == '\\' && i + 1 < json.size()) { key += json[i + 1]; i += 2; }
            else { key += json[i]; ++i; }
        }
        ++i;
        while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
        if (i >= json.size() || json[i] != ':') break;
        ++i;
        while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
        if (i >= json.size()) break;
        if (json[i] == '"') {
            ++i; std::string value;
            while (i < json.size() && json[i] != '"') {
                if (json[i] == '\\' && i + 1 < json.size()) { value += json[i + 1]; i += 2; }
                else { value += json[i]; ++i; }
            }
            ++i; result.strings[key] = value;
        } else if (json[i] == '{' || json[i] == '[') {
            char open = json[i]; char close = open == '{' ? '}' : ']';
            int depth = 1; ++i;
            while (i < json.size() && depth > 0) {
                if (json[i] == '"') { ++i; while (i < json.size() && json[i] != '"') { if (json[i] == '\\') ++i; ++i; } }
                else if (json[i] == open) ++depth;
                else if (json[i] == close) --depth;
                ++i;
            }
            result.strings[key] = "";
        } else {
            size_t start = i;
            while (i < json.size() && json[i] != ',' && json[i] != '}' && json[i] != '"' && json[i] != '{' && json[i] != '[') ++i;
            std::string value(json.substr(start, i - start));
            try { result.numbers[key] = std::stod(value); } catch (...) { result.strings[key] = value; }
        }
    }
    return result;
}

// ===== WebSocket =====
std::string ComputeWebSocketAccept(std::string_view key) {
    static constexpr char kGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::string concat(key); concat += kGuid;
    BCRYPT_ALG_HANDLE algo = nullptr;
    if (BCryptOpenAlgorithmProvider(&algo, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) return {};
    DWORD hashLen = 0; DWORD resultLen = 0;
    if (BCryptGetProperty(algo, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &resultLen, 0) != 0) {
        BCryptCloseAlgorithmProvider(algo, 0); return {};
    }
    std::vector<BYTE> hash(hashLen); BCRYPT_HASH_HANDLE hashHandle = nullptr;
    if (BCryptCreateHash(algo, &hashHandle, nullptr, 0, nullptr, 0, 0) != 0 ||
        BCryptHashData(hashHandle, reinterpret_cast<const PUCHAR>(concat.data()), static_cast<ULONG>(concat.size()), 0) != 0 ||
        BCryptFinishHash(hashHandle, hash.data(), hashLen, 0) != 0) {
        if (hashHandle) BCryptDestroyHash(hashHandle);
        BCryptCloseAlgorithmProvider(algo, 0); return {};
    }
    BCryptDestroyHash(hashHandle); BCryptCloseAlgorithmProvider(algo, 0);
    ULONG encodedLen = 0;
    CryptBinaryToStringW(hash.data(), hashLen, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &encodedLen);
    std::wstring encoded(encodedLen - 1, L'\0');
    CryptBinaryToStringW(hash.data(), hashLen, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, encoded.data(), &encodedLen);
    return WideToUtf8(std::wstring_view(encoded));
}
struct WsFrame { bool fin = false; bool text = false; std::string payload; };
bool ReceiveWsFrame(SOCKET socket, WsFrame& frame) {
    DWORD timeout = 30000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    BYTE header[2];
    int received = recv(socket, reinterpret_cast<char*>(header), 2, 0);
    if (received < 2) return false;
    frame.fin = (header[0] & 0x80) != 0;
    BYTE opcode = header[0] & 0x0F;
    frame.text = (opcode == 0x01);
    const bool masked = (header[1] & 0x80) != 0;
    uint64_t payloadLen = header[1] & 0x7F;
    if (opcode == 0x08) return true;
    if (payloadLen == 126) { BYTE ext[2]; if (recv(socket, reinterpret_cast<char*>(ext), 2, 0) < 2) return false;
        payloadLen = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
    } else if (payloadLen == 127) {
        BYTE ext[8]; if (recv(socket, reinterpret_cast<char*>(ext), 8, 0) < 8) return false;
        payloadLen = 0; for (int i = 0; i < 8; ++i) payloadLen = (payloadLen << 8) | ext[i];
    }
    BYTE maskKey[4] = {0, 0, 0, 0};
    if (masked) { if (recv(socket, reinterpret_cast<char*>(maskKey), 4, 0) < 4) return false; }
    if (payloadLen > 32 * 1024 * 1024) return false;
    frame.payload.resize(static_cast<size_t>(payloadLen));
    size_t total = 0;
    while (total < payloadLen) {
        int chunk = static_cast<int>(std::min<size_t>(8192, payloadLen - total));
        int got = recv(socket, frame.payload.data() + total, chunk, 0);
        if (got <= 0) return false;
        total += got;
    }
    if (masked) for (size_t i = 0; i < frame.payload.size(); ++i) frame.payload[i] ^= maskKey[i % 4];
    return true;
}
bool SendWsFrame(SOCKET socket, std::string_view payload) {
    std::vector<BYTE> frame;
    frame.push_back(0x01 | 0x80);
    if (payload.size() < 126) frame.push_back(static_cast<BYTE>(payload.size()));
    else if (payload.size() < 65536) { frame.push_back(126); frame.push_back(static_cast<BYTE>((payload.size() >> 8) & 0xFF)); frame.push_back(static_cast<BYTE>(payload.size() & 0xFF)); }
    else { frame.push_back(127); for (int i = 7; i >= 0; --i) frame.push_back(static_cast<BYTE>((payload.size() >> (8 * i)) & 0xFF)); }
    frame.insert(frame.end(), payload.begin(), payload.end());
    return SendAll(socket, std::string_view(reinterpret_cast<const char*>(frame.data()), frame.size()));
}

// ===== HTTP 请求 =====
struct HttpRequest {
    std::string method;
    std::string target;
    std::unordered_map<std::string, std::string> headers;
    std::string body;
};
bool ReceiveHttpRequest(SOCKET socket, HttpRequest& request) {
    DWORD timeout = 10000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    std::string data;
    size_t headerEnd = std::string::npos;
    while ((headerEnd = data.find("\r\n\r\n")) == std::string::npos) {
        if (data.size() > 64 * 1024) return false;
        char buffer[4096];
        int received = recv(socket, buffer, sizeof(buffer), 0);
        if (received <= 0) return false;
        data.append(buffer, received);
    }
    std::istringstream stream(data.substr(0, headerEnd));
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
    if (auto it = request.headers.find("content-length"); it != request.headers.end()) {
        try { contentLength = std::stoull(it->second); } catch (...) { return false; }
    }
    if (contentLength > 8 * 1024 * 1024) return false;
    request.body = data.substr(headerEnd + 4);
    while (request.body.size() < contentLength) {
        char buffer[8192];
        int wanted = static_cast<int>(std::min<size_t>(sizeof(buffer), contentLength - request.body.size()));
        int received = recv(socket, buffer, wanted, 0);
        if (received <= 0) return false;
        request.body.append(buffer, received);
    }
    request.body.resize(contentLength);
    return true;
}

// ===== 网络辅助 =====
struct LocalInterface { std::wstring address; std::wstring name; };
bool IsUsableIPv4(const in_addr& address) {
    const uint32_t host = ntohl(address.s_addr);
    if (host == 0 || (host >> 24) == 127 || (host >> 16) == 0xA9FE) return false;
    if ((host >> 28) >= 0x0E) return false;
    return true;
}
bool AdapterHasUsableIPv4(const IP_ADAPTER_ADDRESSES* adapter) {
    for (const auto* u = adapter->FirstUnicastAddress; u; u = u->Next) {
        if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
        const auto* in = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
        if (IsUsableIPv4(in->sin_addr)) return true;
    }
    return false;
}
bool IsVirtualAdapter(const IP_ADAPTER_ADDRESSES* adapter) {
    MIB_IF_ROW2 row{}; row.InterfaceLuid = adapter->Luid;
    if (GetIfEntry2(&row) != NO_ERROR || !row.InterfaceAndOperStatusFlags.HardwareInterface) return true;
    return false;
}
std::vector<LocalInterface> GetLocalInterfaces() {
    std::vector<LocalInterface> result;
    constexpr ULONG kFlags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    std::vector<BYTE> buffer(16 * 1024);
    PIP_ADAPTER_ADDRESSES adapters = nullptr;
    for (;;) {
        ULONG size = static_cast<ULONG>(buffer.size());
        adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
        ULONG status = GetAdaptersAddresses(AF_INET, kFlags, nullptr, adapters, &size);
        if (status == ERROR_SUCCESS) break;
        if (status == ERROR_BUFFER_OVERFLOW && size > buffer.size() && size <= 1024 * 1024) { buffer.resize(size); continue; }
        break;
    }
    if (adapters) {
        for (const auto* adapter = adapters; adapter; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp || !AdapterHasUsableIPv4(adapter) || IsVirtualAdapter(adapter)) continue;
            if ((adapter->Flags & (IP_ADAPTER_NO_MULTICAST | IP_ADAPTER_RECEIVE_ONLY)) != 0) continue;
            for (const auto* u = adapter->FirstUnicastAddress; u; u = u->Next) {
                if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET || u->DadState != IpDadStatePreferred) continue;
                const auto* in = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
                if (!IsUsableIPv4(in->sin_addr)) continue;
                char text[INET_ADDRSTRLEN]{};
                if (!inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text))) continue;
                result.push_back({Utf8ToWide(text), adapter->FriendlyName});
            }
        }
    }
    return result;
}

// DIAL SSDP 设备类型（某些设备用 UPnP 发现 DIAL）
constexpr wchar_t kSsdpDialDeviceType[] = L"urn:dial-multiscreen-org:device:dial:1";

std::wstring NormalizeUuid(std::wstring uuid) {
    uuid.erase(std::remove(uuid.begin(), uuid.end(), L'{'), uuid.end());
    uuid.erase(std::remove(uuid.begin(), uuid.end(), L'}'), uuid.end());
    return uuid;
}

} // namespace

// ==================== 实现主体 ====================
struct ChromecastRenderer::Impl {
    // 当前运行的应用状态
    struct RunningApp {
        std::string appId;
        std::string sessionId;
        std::wstring sourceUri;  // YouTube 视频或媒体流
    };

    explicit Impl(DlnaCallbacks c) : callbacks(std::move(c)) {}
    ~Impl() { Stop(); }

    bool Start(const Settings& value, std::wstring* error) {
        Stop();
        settings = value;
        stopping = false;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) { if (error) *error = L"WinSock 初始化失败"; return false; }
        winsockStarted = true;
        const auto interfaces = GetLocalInterfaces();
        if (interfaces.empty()) { if (error) *error = L"Chromecast 未找到可用的物理网络适配器"; Stop(); return false; }
        localAddresses.clear();
        for (const auto& item : interfaces) localAddresses.push_back(item.address);
        localAddress = localAddresses.front();
        uuid = NormalizeUuid(settings.deviceUuid);
        if (uuid.empty()) {
            GUID guid{}; CoCreateGuid(&guid);
            wchar_t guidText[40]{}; StringFromGUID2(guid, guidText, static_cast<int>(std::size(guidText)));
            uuid = NormalizeUuid(guidText);
        }
        friendlyNameUtf8_ = WideToUtf8(settings.friendlyName);
        modelNameUtf8_ = "NextDLNAPlayer Chromecast";

        if (!BindHttpListeners(error)) { Stop(); return false; }
        if (!BindMdnsListener(error)) { Stop(); return false; }

        try {
            httpThread = std::thread([this] { HttpLoop(); });
            mdnsThread = std::thread([this] { MdnsLoop(); });
        } catch (...) {
            if (error) *error = L"无法创建 Chromecast 后台线程"; Stop(); return false;
        }
        Log(L"Chromecast + DIAL renderer on port " + std::to_wstring(kChromecastPort) +
            L", UUID=" + uuid);
        return true;
    }

    void Stop() {
        stopping = true;
        if (httpThread.joinable()) httpThread.join();
        for (SOCKET s : listenSockets) { shutdown(s, SD_BOTH); closesocket(s); }
        listenSockets.clear();
        if (mdnsThread.joinable()) mdnsThread.join();
        if (mdnsSocket != INVALID_SOCKET) { closesocket(mdnsSocket); mdnsSocket = INVALID_SOCKET; }
        for (auto& client : wsClients) {
            if (client.second.socket != INVALID_SOCKET) shutdown(client.second.socket, SD_BOTH);
            if (client.second.thread.joinable()) client.second.thread.join();
        }
        wsClients.clear();
        if (winsockStarted) { WSACleanup(); winsockStarted = false; }
    }

    void NotifyStateChanged() {
        std::lock_guard lock(wsMutex);
        for (auto& [id, client] : wsClients) {
            if (client.socket != INVALID_SOCKET) SendMediaStatus(client.socket);
        }
    }

    // ===== 绑定监听 =====
    bool BindHttpListeners(std::wstring* error) {
        listenSockets.clear();
        for (const auto& addr : localAddresses) {
            SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) { if (error) *error = L"无法创建 Chromecast HTTP 套接字"; return false; }
            listenSockets.push_back(s);
            BOOL reuse = TRUE;
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
            sockaddr_in ep{};
            ep.sin_family = AF_INET;
            ep.sin_port = htons(static_cast<u_short>(kChromecastPort));
            if (inet_pton(AF_INET, WideToUtf8(addr).c_str(), &ep.sin_addr) != 1 ||
                bind(s, reinterpret_cast<sockaddr*>(&ep), sizeof(ep)) == SOCKET_ERROR ||
                listen(s, SOMAXCONN) == SOCKET_ERROR) {
                if (error) *error = L"Chromecast 端口 8009 无法绑定到 " + addr; return false;
            }
        }
        return true;
    }
    bool BindMdnsListener(std::wstring* error) {
        mdnsSocket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (mdnsSocket == INVALID_SOCKET) { if (error) *error = L"无法创建 mDNS 套接字"; return false; }
        BOOL reuse = TRUE;
        setsockopt(mdnsSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        sockaddr_in bindAddr{};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_port = htons(5353);
        bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(mdnsSocket, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) == SOCKET_ERROR) {
            if (error) *error = L"mDNS UDP 5353 端口绑定失败"; mdnsSocket = INVALID_SOCKET; return false;
        }
        ip_mreq membership{};
        inet_pton(AF_INET, "224.0.0.251", &membership.imr_multiaddr);
        membership.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(mdnsSocket, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&membership), sizeof(membership)) == SOCKET_ERROR) {
            mdnsSocket = INVALID_SOCKET; return false;
        }
        DWORD ttl = 2;
        setsockopt(mdnsSocket, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
        return true;
    }

    // ===== mDNS 响应 =====
    void HandleMdnsQuery(SOCKET socket, const sockaddr_in& remote, const std::string& queryData) {
        if (queryData.find("_googlecast._tcp") == std::string::npos) return;
        std::string response;
        response.reserve(512);
        response += '\x00'; response += '\x00';       // TXN ID
        response += '\x84'; response += '\x00';       // Flags: Response + AA
        response += '\x00'; response += '\x01';       // Questions
        response += '\x00'; response += '\x04';       // Answer RR: PTR + TXT + SRV + A
        response += '\x00'; response += '\x01';       // Authority RR
        response += '\x00'; response += '\x00';       // Additional RR

        // Question echo
        response += "_googlecast\x04_tcp\x05local\x00";
        response += '\x00'; response += '\x0C'; response += '\x00'; response += '\x01';

        std::string instanceName = WideToUtf8(uuid);

        // Answer 1: PTR
        response += "_googlecast\x04_tcp\x05local\x00";
        response += '\x00'; response += '\x0C'; response += '\x00'; response += '\x01';
        response += '\x00'; response += '\x00'; response += '\x07'; response += '\x08';
        response += '\x00'; response += static_cast<char>(instanceName.size() + 9);
        response += '\x09'; // pointer marker
        response += instanceName;
        response += "\x09_\x05tcp\x05local\x00";

        // Answer 2: TXT
        response += '\x09'; response += instanceName; response += '\x00';
        response += '\x00'; response += '\x10'; response += '\x00'; response += '\x01';
        response += '\x00'; response += '\x00'; response += '\x07'; response += '\x08';
        std::string txt;
        txt += "fn=" + friendlyNameUtf8_; txt += '\x00';
        txt += "md=" + modelNameUtf8_; txt += '\x00';
        txt += "id=" + WideToUtf8(uuid); txt += '\x00';
        txt += "ca=27206"; txt += '\x00'; // capabilities: video_out, audio_out, udp, cast_receiver, dial(20723 + 6483)
        txt += "st=0"; txt += '\x00';
        txt += "rs=0";
        response += '\x00'; response += static_cast<char>(txt.size());
        response += txt;

        // Answer 3: SRV
        response += '\x09'; response += instanceName; response += '\x00';
        response += '\x00'; response += '\x21'; response += '\x00'; response += '\x01';
        response += '\x00'; response += '\x00'; response += '\x07'; response += '\x08';
        response += '\x00'; response += '\x15';
        response += '\x00'; response += '\x00'; // priority
        response += '\x00'; response += '\x00'; // weight
        response += '\x03'; response += static_cast<char>(kChromecastPort);
        response += '\x0C';
        response += WideToUtf8(localAddress);
        response += '\x00';

        // Authority: A record
        response += WideToUtf8(localAddress) + "\x00";
        response += '\x00'; response += '\x01'; response += '\x00'; response += '\x01';
        response += '\x00'; response += '\x00'; response += '\x07'; response += '\x08';
        response += '\x00'; response += '\x04';
        in_addr addr{}; inet_pton(AF_INET, WideToUtf8(localAddress).c_str(), &addr);
        response.append(reinterpret_cast<char*>(&addr), 4);

        sendto(socket, response.data(), static_cast<int>(response.size()), 0,
               reinterpret_cast<const sockaddr*>(&remote), sizeof(remote));
    }

    void MdnsLoop() {
        while (!stopping) {
            char buffer[4096]; sockaddr_in remote{}; int remoteLen = sizeof(remote);
            DWORD timeout = 1000;
            setsockopt(mdnsSocket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            int received = recvfrom(mdnsSocket, buffer, sizeof(buffer) - 1, 0,
                                    reinterpret_cast<sockaddr*>(&remote), &remoteLen);
            if (received > 0 && !stopping) {
                buffer[received] = '\0';
                HandleMdnsQuery(mdnsSocket, remote, std::string(buffer, received));
            }
        }
    }

    // ===== Chromecast eureka_info =====
    std::string GetEurekaInfo() const {
        PlaybackSnapshot state = callbacks.snapshot ? callbacks.snapshot() : PlaybackSnapshot{};
        std::string host = WideToUtf8(localAddress) + ":" + std::to_string(static_cast<int>(kChromecastPort));
        std::string json;
        json += "{";
        json += "\"name\":" + BuildJsonString(friendlyNameUtf8_) + ",";
        json += "\"model_name\":" + BuildJsonString(modelNameUtf8_) + ",";
        json += "\"model_description\":" + BuildJsonString("Windows Cast Receiver") + ",";
        json += "\"manufacturer\":" + BuildJsonString("NextDLNAPlayer") + ",";
        json += "\"firmware_version\":" + BuildJsonString("1.0.0") + ",";
        json += "\"serial_number\":" + BuildJsonString(WideToUtf8(uuid)) + ",";
        json += "\"uuid\":" + BuildJsonString(WideToUtf8(uuid)) + ",";
        json += "\"capabilities\":{";
        json += "\"video_out\":true,\"audio_out\":true,\"udp_port\":0,";
        json += "\"name\":" + BuildJsonString(friendlyNameUtf8_) + ",";
        json += "\"model_name\":" + BuildJsonString(modelNameUtf8_);
        json += "},";
        json += "\"volume\":{";
        json += "\"level\":" + std::to_string(static_cast<double>(state.volume) / 100.0) + ",";
        json += "\"muted\":" + std::string(state.muted ? "true" : "false") + ",";
        json += "\"stepInterval\":0.05,\"type\":\"cast\"";
        json += "},";
        json += "\"is_active_input\":false,\"is_standby\":true,";
        json += "\"aux_state\":\"\",";
        json += "\"setup_state\":{\"configured\":true},";
        json += "\"ssdp_udn\":" + BuildJsonString("uuid:" + WideToUtf8(uuid));
        json += "}";
        return json;
    }

    // ===== DIAL dd.xml 设备描述 =====
    std::string GetDialDeviceDescription() const {
        std::string host = WideToUtf8(localAddress) + ":" + std::to_string(static_cast<int>(kChromecastPort));
        std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
        xml += "<root xmlns=\"urn:schemas-upnp-org:device-1-0\" xmlns:dial=\"urn:dial-multiscreen-org:schemas:dial\">";
        xml += "<specVersion><major>1</major><minor>0</minor></specVersion>";
        xml += "<URLBase>http://" + host + "/</URLBase>";
        xml += "<device>";
        xml += "<deviceType>urn:dial-multiscreen-org:device:dial:1</deviceType>";
        xml += "<friendlyName>" + friendlyNameUtf8_ + "</friendlyName>";
        xml += "<manufacturer>NextDLNAPlayer</manufacturer>";
        xml += "<manufacturerURL>http://localhost/</manufacturerURL>";
        xml += "<modelDescription>Windows DIAL / Cast Receiver</modelDescription>";
        xml += "<modelName>" + modelNameUtf8_ + "</modelName>";
        xml += "<modelNumber>1.0</modelNumber>";
        xml += "<UDN>uuid:" + WideToUtf8(uuid) + "</UDN>";
        xml += "<dial:DialVer>2.1</dial:DialVer>";
        xml += "<dial:AppURI>/apps</dial:AppURI>";
        xml += "<dial:OptService/>";
        xml += "</device></root>";
        return xml;
    }

    // ===== DIAL /apps 端点 =====
    std::string GetDialAppsList() const {
        std::string xml = "<?xml version=\"1.0\"?>";
        xml += "<apps xmlns=\"urn:dial-multiscreen-org:schemas:dial\">";
        xml += "<app id=\"" + std::string(kYoutubeAppId) + "\"><name>YouTube</name></app>";
        xml += "<app id=\"com.google.android.apps.youtube.tv\"><name>YouTube TV</name></app>";
        xml += "</apps>";
        return xml;
    }

    std::string GetDialAppState(const std::string& appId) {
        std::string state = "stopped";
        std::string source;
        {
            std::lock_guard lock(appMutex_);
            if (runningApp_ && runningApp_->appId == appId) {
                state = "running";
                source = WideToUtf8(runningApp_->sourceUri);
            }
        }
        std::string xml = "<?xml version=\"1.0\"?>";
        xml += "<app xmlns=\"urn:dial-multiscreen-org:schemas:dial\" id=\"" + appId + "\" dialVersion=\"2.1\">";
        xml += "<name>" + appId + "</name>";
        xml += "<state>" + state + "</state>";
        if (state == "running") {
            // DIAL 的 extraData 是 XML 嵌套
            xml += "<link rel=\"run\" href=\"run\" method=\"POST\"/>";
            xml += "<source>" + source + "</source>";
        }
        xml += "</app>";
        return xml;
    }

    // ===== HTTP 路由 =====
    std::string HandleHttpRequest(const HttpRequest& request) {
        auto pathOnly = [&]() -> std::string {
            auto q = request.target.find('?');
            return q == std::string::npos ? request.target : request.target.substr(0, q);
        };
        auto path = pathOnly();

        // Chromecast setup 端点
        if (path == "/setup/eureka_info" || path == "/setup/config_state" || path == "/setup/optical_state") {
            if (request.method == "GET") return HttpResponse(200, "OK", "application/json", GetEurekaInfo());
            return HttpResponse(200, "OK", "application/json", "{}");
        }
        if (path.find("/setup/") == 0) {
            return HttpResponse(200, "OK", "application/json", "{}");
        }
        // DIAL 设备描述符
        if (path == "/dd.xml" || path.find("/ssdp/device-desc") != std::string::npos) {
            return HttpResponse(200, "OK", "application/xml", GetDialDeviceDescription());
        }
        // DIAL /apps — 列出所有支持的应用
        if (path == "/apps") {
            if (request.method == "GET") return HttpResponse(200, "OK", "application/xml", GetDialAppsList());
            return HttpResponse(405, "Method Not Allowed", "text/plain", "");
        }
        // DIAL /apps/<appId> — 应用状态/启动/停止
        if (path.find("/apps/") == 0) {
            std::string appId = path.substr(6);
            if (appId.empty()) return HttpResponse(404, "Not Found", "text/plain", "");
            if (request.method == "GET") {
                return HttpResponse(200, "OK", "application/xml", GetDialAppState(appId));
            }
            if (request.method == "POST") {
                // DIAL RUN — 从 body 解析 media source 或从 query 提取
                std::string source;
                // 先看 body（XML 格式 <av:source>...</av:source>）
                size_t srcPos = request.body.find("<av:source>");
                if (srcPos != std::string::npos) {
                    auto endPos = request.body.find("</av:source>", srcPos);
                    if (endPos != std::string::npos) source = request.body.substr(srcPos + 11, endPos - srcPos - 11);
                }
                // 再看 query 参数 URL 编码
                if (source.empty() && request.target.find("URL=") != std::string::npos) {
                    size_t urlPos = request.target.find("URL=") + 4;
                    size_t endPos = request.target.find('&', urlPos);
                    if (endPos == std::string::npos) endPos = request.target.size();
                    source = request.target.substr(urlPos, endPos - urlPos);
                }
                Log(L"DIAL RUN app=" + Utf8ToWide(appId) + L" source=" + Utf8ToWide(source));
                HandleDialRun(appId, source);
                // 启动后立即返回 running 状态 + 后续查询可看到
                return HttpResponse(201, "Created", "application/xml", GetDialAppState(appId),
                                    "Location: /apps/" + appId + "\r\n");
            }
            if (request.method == "DELETE") {
                HandleDialStop(appId);
                return HttpResponse(200, "OK", "application/xml", GetDialAppState(appId));
            }
            return HttpResponse(405, "Method Not Allowed", "text/plain", "");
        }
        if (path == "/" || path.find("/connection-manager") != std::string::npos) {
            // 返回 eureka_info 作为默认响应
            return HttpResponse(200, "OK", "application/json", GetEurekaInfo());
        }
        return HttpResponse(404, "Not Found", "text/plain", "Not Found");
    }

    // ===== DIAL RUN/STOP 处理 =====
    void HandleDialRun(const std::string& appId, const std::string& source) {
        std::wstring sourceUri;
        // 从 source 提取视频 URL 或 videoId
        std::string urlSource = source;
        // 如果 body 里是 youtube URL，我们直接播放
        auto videoId = ExtractYoutubeVideoId(source);
        if (!videoId.empty()) {
            // DIAL source 可能是 v=VIDEO_ID 或完整 URL
            // 我们把它转换成 youtube URL 让播放器直接加载
            sourceUri = Utf8ToWide(source);
        } else if (!source.empty()) {
            sourceUri = Utf8ToWide(source);
        }

        {
            std::lock_guard lock(appMutex_);
            runningApp_ = std::make_unique<RunningApp>();
            runningApp_->appId = appId;
            // sourceUri 可能是 YouTube URL 或 普通视频 URL
            if (!source.empty()) runningApp_->sourceUri = Utf8ToWide(source);
        }

        if (callbacks.setUri) {
            callbacks.setUri(sourceUri, L"");
        }
        if (callbacks.play) {
            callbacks.play();
        }
    }

    void HandleDialStop(const std::string& appId) {
        {
            std::lock_guard lock(appMutex_);
            if (!runningApp_ || runningApp_->appId != appId) return;
            runningApp_.reset();
        }
        if (callbacks.stop) callbacks.stop();
    }

    // ===== HTTP 服务循环 =====
    void ServeHttp(SOCKET client, const std::string& clientIp) {
        HttpRequest request;
        if (!ReceiveHttpRequest(client, request)) return;

        // 检查 WebSocket 升级请求
        if (request.method == "GET") {
            auto upgrade = request.headers.find("upgrade");
            auto connection = request.headers.find("connection");
            auto wsKey = request.headers.find("sec-websocket-key");
            if (upgrade != request.headers.end() && connection != request.headers.end() && wsKey != request.headers.end()) {
                if (Lower(upgrade->second) == "websocket" &&
                    Lower(connection->second).find("upgrade") != std::string::npos) {
                    std::string accept = ComputeWebSocketAccept(wsKey->second);
                    std::string response = "HTTP/1.1 101 Switching Protocols\r\n";
                    response += "Upgrade: websocket\r\nConnection: Upgrade\r\n";
                    response += "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
                    if (!SendAll(client, response)) return;
                    Log(L"Cast WebSocket from " + Utf8ToWide(clientIp));
                    HandleWebSocket(client);
                    return;
                }
            }
        }

        auto it = request.headers.find("host");
        request.headers["host"] = it != request.headers.end() ? it->second : WideToUtf8(localAddress);
        std::string response = HandleHttpRequest(request);
        SendAll(client, response);
    }

    void AcceptClient(SOCKET listenSocket) {
        sockaddr_in remote{}; int length = sizeof(remote);
        SOCKET client = accept(listenSocket, reinterpret_cast<sockaddr*>(&remote), &length);
        if (client == INVALID_SOCKET) return;
        char ip[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &remote.sin_addr, ip, sizeof(ip));
        DWORD timeout = 15000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        ServeHttp(client, ip);
        shutdown(client, SD_BOTH);
        closesocket(client);
    }

    void HttpLoop() {
        while (!stopping) {
            if (listenSockets.empty()) break;
            std::vector<WSAPOLLFD> pollFds;
            pollFds.reserve(listenSockets.size());
            for (SOCKET s : listenSockets) { WSAPOLLFD e{}; e.fd = s; e.events = POLLRDNORM; pollFds.push_back(e); }
            int ready = WSAPoll(pollFds.data(), static_cast<ULONG>(pollFds.size()), 250);
            if (ready == SOCKET_ERROR) { if (!stopping) Sleep(20); continue; }
            if (stopping || ready == 0) continue;
            for (const auto& e : pollFds) {
                if ((e.revents & (POLLRDNORM | POLLHUP | POLLERR)) != 0) AcceptClient(e.fd);
            }
        }
    }

    // ===== Cast V2 WebSocket 处理 =====
    bool SendWsBinaryFrame(SOCKET socket, const std::string& castFrame) {
        // Chromecast V2 binary frame:
        // 4 bytes length (BE) + 1 byte protocol version + 1 byte message type + payload
        std::vector<BYTE> frame;
        uint32_t length = static_cast<uint32_t>(castFrame.size());
        frame.push_back((length >> 24) & 0xFF);
        frame.push_back((length >> 16) & 0xFF);
        frame.push_back((length >> 8) & 0xFF);
        frame.push_back(length & 0xFF);
        frame.push_back(0);  // protocol version
        frame.push_back(1);  // message type = JSON
        frame.insert(frame.end(), castFrame.begin(), castFrame.end());
        return SendWsFrame(socket, std::string_view(reinterpret_cast<const char*>(frame.data()), frame.size()));
    }

    std::string BuildCastPayload(const std::string& ns, const std::string& json) {
        // Chromecast V2 JSON payload 格式:
        // ns\0payload  (以 null 分隔)
        std::string result = ns;
        result.push_back('\0');
        result += json;
        return result;
    }

    bool SendCastJson(SOCKET socket, const std::string& ns, const std::string& json) {
        return SendWsBinaryFrame(socket, BuildCastPayload(ns, json));
    }

    // 构造 MEDIA_STATUS JSON 响应
    std::string BuildMediaStatusJson() const {
        PlaybackSnapshot state = callbacks.snapshot ? callbacks.snapshot() : PlaybackSnapshot{};
        std::string mediaState;
        if (state.transportState == L"PLAYING") mediaState = "PLAYING";
        else if (state.transportState == L"PAUSED_PLAYBACK") mediaState = "PAUSED";
        else if (state.transportState == L"TRANSITIONING") mediaState = "BUFFERING";
        else mediaState = "IDLE";

        std::string mediaUri = WideToUtf8(state.uri);
        std::string videoId;
        if (mediaUri.find("youtube") != std::string::npos) {
            videoId = ExtractYoutubeVideoId(mediaUri);
        }

        std::string status = "{";
        status += "\"mediaSessionId\":" + std::to_string(mediaSessionId_) + ",";
        status += "\"playbackRate\":" + std::string(mediaState == "PLAYING" ? "1" : "0") + ",";
        status += "\"playerState\":" + BuildJsonString(mediaState) + ",";
        status += "\"volume\":{";
        status += "\"level\":" + std::to_string(static_cast<double>(state.volume) / 100.0) + ",";
        status += "\"muted\":" + std::string(state.muted ? "true" : "false") + ",";
        status += "\"stepInterval\":0.05},";
        status += "\"currentTime\":" + std::to_string(state.position) + ",";
        status += "\"supportedMediaCommands\":4117,";
        if (!mediaUri.empty()) {
            status += "\"media\":{";
            if (!videoId.empty()) {
                status += "\"videoId\":" + BuildJsonString(videoId) + ",";
                status += "\"contentId\":" + BuildJsonString(videoId) + ",";
                status += "\"contentType\":\"video/mp4\",";
                status += "\"streamType\":\"BUFFERED\",";
                status += "\"metadata\":{";
                status += "\"metadataType\":0,";
                status += "\"title\":" + BuildJsonString(WideToUtf8(state.title));
                status += "}";
            } else {
                status += "\"contentId\":" + BuildJsonString(mediaUri) + ",";
                status += "\"contentType\":\"video/*\",";
                status += "\"streamType\":\"BUFFERED\",";
                status += "\"metadata\":{";
                status += "\"metadataType\":0,";
                status += "\"title\":" + BuildJsonString(WideToUtf8(state.title));
                status += "}";
            }
            if (state.duration > 0) status += ",\"duration\":" + std::to_string(state.duration);
            status += "},";
        }
        status += "\"activeTrackIds\":[],";
        status += "\"breakReason\":null,";
        status += "\"liveSeekableRange\":null,";
        status += "\"breakClipId\":null,";
        status += "\"entity\":null,";
        status += "\"itemId\":null";
        status += "}";
        return status;
    }

    bool SendMediaStatus(SOCKET socket) {
        if (socket == INVALID_SOCKET) return false;
        std::string payload = "{\"type\":\"MEDIA_STATUS\",\"status\":[";
        payload += BuildMediaStatusJson();
        payload += "],\"activePlayerStateIds\":[],\"customData\":null,\"seq\":1}";
        return SendCastJson(socket, kCastMediaNs, payload);
    }

    void ProcessCastMessage(SOCKET socket, const std::string& ns, const std::string& payload) {
        SimpleJson json = ParseSimpleJson(payload);
        std::string type = json.GetString("type");
        Log(L"Cast ns=" + Utf8ToWide(ns) + L" type=" + Utf8ToWide(type));

        if (ns == kCastConnectionNs) {
            if (type == "CONNECT") {
                clientSourceId_ = json.GetString("sourceId");
                clientDestinationId_ = json.GetString("destinationId");
                // 发送 CONNECTED 确认
                std::string resp = "{\"type\":\"CONNECTED\",\"sourceId\":";
                resp += BuildJsonString(clientDestinationId_);
                resp += ",\"destinationId\":" + BuildJsonString(clientSourceId_) + "}";
                SendCastJson(socket, ns, resp);
                // 同步一次状态
                SendMediaStatus(socket);
            }
        } else if (ns == kCastApplicationNs) {
            if (type == "LAUNCH") {
                std::string appId = json.GetString("appId");
                Log(L"CAST LAUNCH app=" + Utf8ToWide(appId));
                std::lock_guard lock(appMutex_);
                runningApp_ = std::make_unique<RunningApp>();
                runningApp_->appId = appId;
            } else if (type == "GET_STATUS") {
                std::string status = "{\"type\":\"RECEIVER_STATUS\",\"status\":{";
                bool hasApp = false;
                {
                    std::lock_guard lock(appMutex_);
                    if (runningApp_) {
                        hasApp = true;
                        status += "\"applications\":[{\"appId\":" + BuildJsonString(runningApp_->appId) + ",";
                        status += "\"displayName\":" + BuildJsonString(runningApp_->appId) + ",";
                        status += "\"statusText\":\"Now Casting\",\"transportId\":\"transport-1\"}]";
                    }
                }
                if (!hasApp) status += "\"applications\":[]";
                status += "}}";
                SendCastJson(socket, ns, status);
            } else if (type == "CLOSE" || type == "STOP") {
                {
                    std::lock_guard lock(appMutex_);
                    runningApp_.reset();
                }
                if (callbacks.stop) callbacks.stop();
                mediaSessionId_ = 0;
            }
        } else if (ns == kYoutubeMdxNs) {
            HandleYoutubeMdx(socket, json);
        } else if (ns == kCastMediaNs) {
            HandleCastMedia(socket, json);
        }
    }

    // YouTube MDX namespace: urn:x-cast:com.google.youtube.mdx
    void HandleYoutubeMdx(SOCKET socket, const SimpleJson& json) {
        std::string type = json.GetString("type");
        int requestId = static_cast<int>(json.GetNumber("requestId", 1));

        auto sendStatus = [&]() {
            std::string resp = "{\"type\":\"MEDIA_STATUS\",\"requestId\":" + std::to_string(requestId) + ",";
            resp += "\"status\":[" + BuildMediaStatusJson() + "],";
            resp += "\"activePlayerStateIds\":[],\"customData\":null,\"seq\":1}";
            SendCastJson(socket, kCastMediaNs, resp);
        };

        if (type == "LOAD") {
            mediaSessionId_++;
            std::string videoId = json.GetString("videoId");
            if (videoId.empty()) videoId = json.GetString("contentId");
            std::string listId = json.GetString("listId");
            double currentTime = json.GetNumber("currentTime", 0);
            bool autoplay = json.GetBool("autoplay", true);
            bool muted = json.GetBool("muted", false);
            double volume = json.GetNumber("volume", -1);

            Log(L"YouTube LOAD videoId=" + Utf8ToWide(videoId) + L" listId=" + Utf8ToWide(listId));

            // 构造 YouTube URL — 让播放器自己解析（Media Foundation/MSE 不一定支持）
            std::string url = "https://www.youtube.com/watch?v=" + videoId;
            if (!listId.empty()) url += "&list=" + listId;

            // 如果 source 是 YouTube 但无法直接播放，我们先尝试播放
            // 实际场景：YouTube 需要客户端做 DASH/HLS 解析，而 Media Foundation 对 YouTube 的流 URL 有限制
            // 这里我们直接把 URL 交给播放器，能播就播
            if (callbacks.setUri) {
                callbacks.setUri(Utf8ToWide(url), L"");
            }
            if (volume >= 0 && callbacks.volume) callbacks.volume(static_cast<DWORD>(volume * 100));
            if (callbacks.mute) callbacks.mute(muted);
            if (autoplay && callbacks.play) callbacks.play();
            sendStatus();
        } else if (type == "PAUSE") {
            if (callbacks.pause) callbacks.pause();
            sendStatus();
        } else if (type == "PLAY") {
            if (callbacks.play) callbacks.play();
            sendStatus();
        } else if (type == "STOP") {
            mediaSessionId_ = 0;
            if (callbacks.stop) callbacks.stop();
            sendStatus();
        } else if (type == "SEEK") {
            double currentTime = json.GetNumber("currentTime", -1);
            if (currentTime >= 0 && callbacks.seek) {
                int h = static_cast<int>(currentTime / 3600);
                int m = static_cast<int>((currentTime - h * 3600) / 60);
                int s = static_cast<int>(currentTime - h * 3600 - m * 60);
                wchar_t buf[32];
                swprintf_s(buf, L"%02d:%02d:%02d", h, m, s);
                callbacks.seek(buf);
            }
            sendStatus();
        } else if (type == "NEXT") {
            Log(L"YouTube NEXT requested (unsupported - single video mode)");
        } else if (type == "PREVIOUS") {
            Log(L"YouTube PREVIOUS requested");
        } else if (type == "GET_VOLUME") {
            // 返回 JSON 音量
            PlaybackSnapshot state = callbacks.snapshot ? callbacks.snapshot() : PlaybackSnapshot{};
            std::string resp = "{\"type\":\"MEDIA_STATUS\",\"volume\":{";
            resp += "\"level\":" + std::to_string(static_cast<double>(state.volume) / 100.0) + ",";
            resp += "\"muted\":" + std::string(state.muted ? "true" : "false") + "},";
            resp += "\"requestId\":" + std::to_string(requestId) + "}";
            SendCastJson(socket, kYoutubeMdxNs, resp);
        } else if (type == "SET_VOLUME") {
            double level = json.GetNumber("volume", -1);
            bool muted = json.GetBool("muted", false);
            if (level >= 0 && callbacks.volume) callbacks.volume(static_cast<DWORD>(level * 100));
            if (callbacks.mute) callbacks.mute(muted);
            sendStatus();
        } else if (type == "GET_STATUS" || type == "MEDIA_STATUS") {
            sendStatus();
        } else if (type == "PLAY_BACKRATE") {
            // 忽略播放速率
        } else if (type == "QUEUE_NEXT" || type == "QUEUE_PREVIOUS") {
            // 忽略队列控制
        } else {
            Log(L"YouTube MDX unknown type: " + Utf8ToWide(type));
        }
    }

    // 通用 Cast Media namespace
    void HandleCastMedia(SOCKET socket, const SimpleJson& json) {
        std::string type = json.GetString("type");
        int requestId = static_cast<int>(json.GetNumber("requestId", 1));

        auto sendStatus = [&]() {
            std::string resp = "{\"type\":\"MEDIA_STATUS\",\"requestId\":" + std::to_string(requestId) + ",";
            resp += "\"status\":[" + BuildMediaStatusJson() + "],";
            resp += "\"activePlayerStateIds\":[],\"customData\":null,\"seq\":1}";
            SendCastJson(socket, kCastMediaNs, resp);
        };

        if (type == "LOAD") {
            mediaSessionId_++;
            SimpleJson media = ParseSimpleJson(json.GetString("media"));
            std::string url = media.GetString("contentId");
            if (url.empty()) url = json.GetString("url");
            bool autoplay = json.GetBool("autoplay", true);
            Log(L"Cast LOAD url=" + Utf8ToWide(url));

            if (callbacks.setUri) callbacks.setUri(Utf8ToWide(url), L"");
            if (autoplay && callbacks.play) callbacks.play();
            sendStatus();
        } else if (type == "PLAY") { if (callbacks.play) callbacks.play(); sendStatus(); }
        else if (type == "PAUSE") { if (callbacks.pause) callbacks.pause(); sendStatus(); }
        else if (type == "STOP") { mediaSessionId_ = 0; if (callbacks.stop) callbacks.stop(); sendStatus(); }
        else if (type == "SEEK") {
            double currentTime = json.GetNumber("currentTime", -1);
            if (currentTime >= 0 && callbacks.seek) {
                int h = static_cast<int>(currentTime / 3600);
                int m = static_cast<int>((currentTime - h * 3600) / 60);
                int s = static_cast<int>(currentTime - h * 3600 - m * 60);
                wchar_t buf[32]; swprintf_s(buf, L"%02d:%02d:%02d", h, m, s);
                callbacks.seek(buf);
            }
            sendStatus();
        } else if (type == "SET_VOLUME") {
            SimpleJson vol = ParseSimpleJson(json.GetString("volume"));
            double level = vol.GetNumber("level", -1);
            bool muted = vol.GetBool("muted", false);
            if (level >= 0 && callbacks.volume) callbacks.volume(static_cast<DWORD>(level * 100));
            if (callbacks.mute) callbacks.mute(muted);
            sendStatus();
        } else if (type == "GET_STATUS" || type == "MEDIA_STATUS") {
            sendStatus();
        }
    }

    void HandleWebSocket(SOCKET socket) {
        WsFrame frame;
        while (!stopping) {
            frame = {};
            if (!ReceiveWsFrame(socket, frame)) break;
            if (frame.payload.size() < 6) continue;

            // Cast V2 二进制帧: 4 bytes length + 1 byte version + 1 byte msgType + ns\0payload
            uint32_t beLen = (static_cast<uint32_t>(static_cast<uint8_t>(frame.payload[0])) << 24) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(frame.payload[1])) << 16) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(frame.payload[2])) << 8) |
                             static_cast<uint32_t>(static_cast<uint8_t>(frame.payload[3]));
            if (frame.payload.size() < 6 + beLen) continue;
            std::string afterHeader(frame.payload.data() + 6, beLen);

            size_t nullPos = afterHeader.find('\0');
            if (nullPos == std::string::npos) continue;
            std::string ns = afterHeader.substr(0, nullPos);
            std::string castPayload = afterHeader.substr(nullPos + 1);

            {
                std::lock_guard lock(wsMutex);
                wsClients[clientSourceId_].socket = socket;
            }

            ProcessCastMessage(socket, ns, castPayload);
        }
    }

    // ===== 成员变量 =====
    DlnaCallbacks callbacks;
    Settings settings;

    std::wstring localAddress;
    std::vector<std::wstring> localAddresses;
    std::wstring uuid;
    std::string friendlyNameUtf8_;
    std::string modelNameUtf8_;

    std::string clientSourceId_;
    std::string clientDestinationId_;
    int mediaSessionId_ = 0;

    WSADATA wsaData{};
    bool winsockStarted = false;
    std::atomic<bool> stopping{true};

    std::vector<SOCKET> listenSockets;
    SOCKET mdnsSocket = INVALID_SOCKET;

    std::thread httpThread;
    std::thread mdnsThread;

    std::mutex wsMutex;
    struct WsClient { SOCKET socket = INVALID_SOCKET; std::thread thread; };
    std::unordered_map<std::string, WsClient> wsClients;

    std::mutex appMutex_;
    std::unique_ptr<RunningApp> runningApp_;
};

// ===== 公开接口 =====
ChromecastRenderer::ChromecastRenderer(DlnaCallbacks callbacks) : impl_(std::make_unique<Impl>(std::move(callbacks))) {}
ChromecastRenderer::~ChromecastRenderer() = default;
bool ChromecastRenderer::Start(const Settings& settings, std::wstring* error) { return impl_->Start(settings, error); }
void ChromecastRenderer::Stop() { impl_->Stop(); }
void ChromecastRenderer::NotifyStateChanged() { impl_->NotifyStateChanged(); }

} // namespace app
