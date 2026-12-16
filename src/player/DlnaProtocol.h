#pragma once

#include "Common.h"

namespace app {

inline constexpr wchar_t kDeviceType[] = L"urn:schemas-upnp-org:device:MediaRenderer:1";
inline constexpr wchar_t kDeviceTypeV2[] = L"urn:schemas-upnp-org:device:MediaRenderer:2";
inline constexpr wchar_t kAvTransport[] = L"urn:schemas-upnp-org:service:AVTransport:1";
inline constexpr wchar_t kRenderingControl[] = L"urn:schemas-upnp-org:service:RenderingControl:1";
inline constexpr wchar_t kConnectionManager[] = L"urn:schemas-upnp-org:service:ConnectionManager:1";
inline constexpr wchar_t kAvtEventNamespace[] = L"urn:schemas-upnp-org:metadata-1-0/AVT/";
inline constexpr wchar_t kRcsEventNamespace[] = L"urn:schemas-upnp-org:metadata-1-0/RCS/";

inline constexpr wchar_t kSinkProtocolInfo[] =
    L"http-get:*:video/mp4:*,"
    L"http-get:*:video/x-matroska:*,"
    L"http-get:*:video/webm:*,"
    L"http-get:*:video/mp2t:*,"
    L"http-get:*:video/quicktime:*,"
    L"http-get:*:video/x-msvideo:*,"
    L"http-get:*:video/x-ms-wmv:*,"
    L"http-get:*:video/x-flv:*,"
    L"http-get:*:application/vnd.apple.mpegurl:*,"
    L"http-get:*:application/x-mpegURL:*,"
    L"http-get:*:audio/mpeg:*,"
    L"http-get:*:audio/mp4:*,"
    L"http-get:*:audio/aac:*,"
    L"http-get:*:audio/flac:*,"
    L"http-get:*:audio/ogg:*,"
    L"http-get:*:audio/wav:*,"
    L"http-get:*:audio/x-wav:*,"
    L"http-get:*:video/*:*,"
    L"http-get:*:audio/*:*,"
    L"http-get:*:image/*:*";

struct HttpRequest {
    std::string method;
    std::string target;
    std::string version;
    std::unordered_map<std::string, std::string> headers;
    std::string body;
    bool keepAlive = false;
};

std::string LowerAscii(std::string value);
std::string TrimAscii(std::string_view value);
std::wstring NormalizeUuid(std::wstring uuid);
std::wstring TimeSeekTarget(std::wstring_view target);

bool ParseHttpRequestHeaders(std::string_view headerBlock, HttpRequest& request);
bool DecodeChunkedBody(std::string_view input, std::string& decoded, bool& complete,
                       size_t maxBytes = 2 * 1024 * 1024);
std::string HttpResponse(int status, std::string_view statusText, std::string_view contentType,
                         std::string_view body, std::string_view extraHeaders = {},
                         bool head = false, bool keepAlive = false);
std::string SoapFault(unsigned code, std::string_view description);
std::wstring MakeScpd(std::wstring_view service);

std::vector<std::wstring> ParseGenaCallbackUrls(std::wstring_view header);
unsigned ParseGenaTimeoutSeconds(std::string_view header);

} // namespace app
