#include "Common.h"
#include "DlnaProtocol.h"

#include <cmath>
#include <iostream>

namespace {

int g_failures = 0;

void Check(bool condition, const char* expr, int line) {
    if (!condition) {
        std::cerr << "[FAIL] line " << line << ": " << expr << std::endl;
        ++g_failures;
    }
}

#define EXPECT(cond) Check((cond), #cond, __LINE__)

void TestTimeFormattingAndParsing() {
    EXPECT(app::SecondsToRelativeTime(0) == L"00:00:00");
    EXPECT(app::SecondsToRelativeTime(65.4) == L"00:01:05");
    EXPECT(app::SecondsToRelativeTime(3661.6) == L"01:01:02");
    EXPECT(app::SecondsToRelativeTime(-10.0) == L"00:00:00");

    EXPECT(std::abs(app::RelativeTimeToSeconds(L"01:02:03") - 3723.0) < 1e-6);
    EXPECT(std::abs(app::RelativeTimeToSeconds(L"00:01:23.500") - 83.5) < 1e-6);
    EXPECT(std::abs(app::RelativeTimeToSeconds(L"02:30") - 150.0) < 1e-6);
    EXPECT(std::abs(app::RelativeTimeToSeconds(L" +00:00:12.25 ") - 12.25) < 1e-6);
    EXPECT(app::RelativeTimeToSeconds(L"-00:01:00") == 0.0);
    EXPECT(app::RelativeTimeToSeconds(L"invalid") == 0.0);
}

void TestXmlAndDidlParsing() {
    EXPECT(app::XmlEscape(L"a&b<c>\"'").compare(L"a&amp;b&lt;c&gt;&quot;&apos;") == 0);

    const std::wstring soap =
        L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        L"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        L"<s:Body><u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        L"<InstanceID>0</InstanceID>"
        L"<CurrentURI>http://example.com/v.mp4?a=1&amp;b=2</CurrentURI>"
        L"<CurrentURIMetaData></CurrentURIMetaData>"
        L"</u:SetAVTransportURI></s:Body></s:Envelope>";
    const auto map = app::XmlParseElements(soap, {L"InstanceID", L"CurrentURI", L"CurrentURIMetaData"});
    EXPECT(map.at(L"InstanceID") == L"0");
    EXPECT(map.at(L"CurrentURI") == L"http://example.com/v.mp4?a=1&b=2");
    EXPECT(map.at(L"CurrentURIMetaData").empty());

    const std::wstring didl =
        L"<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
        L"xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
        L"xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">"
        L"<item id=\"1\"><dc:title>测试视频</dc:title><upnp:artist>UP主</upnp:artist>"
        L"<upnp:album>合集</upnp:album><upnp:albumArtURI>http://x/a.jpg</upnp:albumArtURI></item>"
        L"</DIDL-Lite>";
    const auto meta = app::ParseDidlMetadata(didl);
    EXPECT(meta.title == L"测试视频");
    EXPECT(meta.artist == L"UP主");
    EXPECT(meta.album == L"合集");
    EXPECT(meta.albumArtUri == L"http://x/a.jpg");
}

void TestLetterboxAspectRatio() {
    // 16:9 video in 16:9 window -> full frame
    const RECT r1 = app::ComputeLetterboxRect(1920, 1080, 1280, 720);
    EXPECT(r1.left == 0 && r1.top == 0 && r1.right == 1280 && r1.bottom == 720);

    // 9:16 portrait video in 16:9 window -> pillarbox centered
    const RECT r2 = app::ComputeLetterboxRect(1080, 1920, 1600, 900);
    EXPECT(r2.top == 0 && r2.bottom == 900);
    EXPECT(r2.right - r2.left == 506);
    EXPECT(r2.left == (1600 - 506) / 2);

    // 21:9 ultrawide video in 16:9 window -> letterbox centered
    const RECT r3 = app::ComputeLetterboxRect(2100, 900, 1600, 900);
    EXPECT(r3.left == 0 && r3.right == 1600);
    EXPECT(r3.bottom - r3.top == 686);
    EXPECT(r3.top == (900 - 686) / 2);

    // Zero video size -> fills target safely
    const RECT r4 = app::ComputeLetterboxRect(0, 0, 800, 600);
    EXPECT(r4.left == 0 && r4.top == 0 && r4.right == 800 && r4.bottom == 600);
}

void TestHttpParsingAndChunkedDecoding() {
    app::HttpRequest req;
    EXPECT(app::ParseHttpRequestHeaders(
        "POST /AVTransport/control HTTP/1.1\r\n"
        "Host: 192.168.1.5:49200\r\n"
        "SOAPACTION: \"urn:schemas-upnp-org:service:AVTransport:1#Play\"\r\n"
        "Content-Length: 10",
        req));
    EXPECT(req.method == "POST");
    EXPECT(req.target == "/AVTransport/control");
    EXPECT(req.keepAlive == true);
    EXPECT(req.headers.at("host") == "192.168.1.5:49200");

    app::HttpRequest reqClose;
    EXPECT(app::ParseHttpRequestHeaders("GET /device.xml HTTP/1.1\r\nConnection: close", reqClose));
    EXPECT(reqClose.keepAlive == false);

    std::string decoded;
    bool complete = false;
    EXPECT(app::DecodeChunkedBody("5\r\nHello\r\n6;ext=1\r\n World\r\n0\r\n\r\n", decoded, complete));
    EXPECT(complete == true);
    EXPECT(decoded == "Hello World");

    // Incomplete chunked body
    EXPECT(app::DecodeChunkedBody("5\r\nHel", decoded, complete));
    EXPECT(complete == false);

    // Malformed chunk size
    EXPECT(!app::DecodeChunkedBody("ZZ\r\nabc\r\n", decoded, complete));
}

void TestGenaHelpersAndScpd() {
    const auto urls = app::ParseGenaCallbackUrls(L"<http://192.168.1.2:8080/cb1><http://10.0.0.5/cb2>");
    EXPECT(urls.size() == 2);
    EXPECT(urls[0] == L"http://192.168.1.2:8080/cb1");
    EXPECT(urls[1] == L"http://10.0.0.5/cb2");

    EXPECT(app::ParseGenaTimeoutSeconds("Second-300") == 300);
    EXPECT(app::ParseGenaTimeoutSeconds("Second-10") == 60);
    EXPECT(app::ParseGenaTimeoutSeconds("Second-99999") == 3600);
    EXPECT(app::ParseGenaTimeoutSeconds("infinite") == 1800);

    EXPECT(app::NormalizeUuid(L"{abc-123}") == L"abc-123");
    EXPECT(app::TimeSeekTarget(L"00:05:10;extra") == L"00:05:10");

    const std::wstring avtScpd = app::MakeScpd(app::kAvTransport);
    EXPECT(avtScpd.find(L"SetNextAVTransportURI") != std::wstring::npos);
    EXPECT(avtScpd.find(L"GetPositionInfo") != std::wstring::npos);

    const std::string fault = app::SoapFault(701, "Transition not available");
    EXPECT(fault.find("<errorCode>701</errorCode>") != std::string::npos);
}

} // namespace

int main() {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    TestTimeFormattingAndParsing();
    TestXmlAndDidlParsing();
    TestLetterboxAspectRatio();
    TestHttpParsingAndChunkedDecoding();
    TestGenaHelpersAndScpd();
    if (SUCCEEDED(hr)) CoUninitialize();

    if (g_failures == 0) {
        std::cout << "All NextDLNATests passed!" << std::endl;
        return 0;
    }
    std::cerr << g_failures << " test(s) failed." << std::endl;
    return 1;
}
