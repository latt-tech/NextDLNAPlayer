#include "DlnaProtocol.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace app {

std::string LowerAscii(std::string value) {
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

std::wstring NormalizeUuid(std::wstring uuid) {
    uuid.erase(std::remove(uuid.begin(), uuid.end(), L'{'), uuid.end());
    uuid.erase(std::remove(uuid.begin(), uuid.end(), L'}'), uuid.end());
    return uuid;
}

std::wstring TimeSeekTarget(std::wstring_view target) {
    std::wstring text(target);
    const auto semicolon = text.find(L";");
    if (semicolon != std::wstring::npos) text.resize(semicolon);
    return Trim(text);
}

bool ParseHttpRequestHeaders(std::string_view headerBlock, HttpRequest& request) {
    request = HttpRequest{};
    std::istringstream stream{std::string(headerBlock)};
    std::string line;
    if (!std::getline(stream, line)) return false;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream firstLine(line);
    firstLine >> request.method >> request.target >> request.version;
    if (request.method.empty() || request.target.empty()) return false;

    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        request.headers[LowerAscii(TrimAscii(std::string_view(line).substr(0, colon)))] =
            TrimAscii(std::string_view(line).substr(colon + 1));
    }

    const auto connIt = request.headers.find("connection");
    const std::string connValue = connIt != request.headers.end() ? LowerAscii(connIt->second) : "";
    if (request.version == "HTTP/1.1") {
        request.keepAlive = connValue.find("close") == std::string::npos;
    } else {
        request.keepAlive = connValue.find("keep-alive") != std::string::npos;
    }
    return true;
}

bool DecodeChunkedBody(std::string_view input, std::string& decoded, bool& complete, size_t maxBytes) {
    decoded.clear();
    complete = false;
    size_t pos = 0;
    while (pos < input.size()) {
        const size_t lineEnd = input.find("\r\n", pos);
        if (lineEnd == std::string_view::npos) return true; // need more data
        std::string sizePart = TrimAscii(input.substr(pos, lineEnd - pos));
        const auto semi = sizePart.find(';');
        if (semi != std::string::npos) sizePart.resize(semi);
        if (sizePart.empty()) return false;
        size_t chunkSize = 0;
        try {
            size_t parsed = 0;
            chunkSize = std::stoull(sizePart, &parsed, 16);
            if (parsed != sizePart.size()) return false;
        } catch (...) {
            return false;
        }
        pos = lineEnd + 2;
        if (chunkSize == 0) {
            if (input.size() - pos < 2) return true; // wait for final CRLF
            if (input.substr(pos, 2) == "\r\n") {
                complete = true;
                return true;
            }
            const size_t trailerEnd = input.find("\r\n\r\n", pos);
            if (trailerEnd == std::string_view::npos) return true;
            complete = true;
            return true;
        }
        if (decoded.size() + chunkSize > maxBytes) return false;
        if (input.size() - pos < chunkSize + 2) return true; // need more data
        if (input[pos + chunkSize] != '\r' || input[pos + chunkSize + 1] != '\n') return false;
        decoded.append(input.data() + pos, chunkSize);
        pos += chunkSize + 2;
    }
    return true;
}

std::string HttpResponse(int status, std::string_view statusText, std::string_view contentType,
                         std::string_view body, std::string_view extraHeaders, bool head,
                         bool keepAlive) {
    std::string response = "HTTP/1.1 " + std::to_string(status) + " " + std::string(statusText) +
        "\r\nContent-Type: " + std::string(contentType) +
        "\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nConnection: " + (keepAlive ? "keep-alive\r\nKeep-Alive: timeout=5, max=32" : "close") +
        "\r\nAccess-Control-Allow-Origin: *\r\n" + std::string(extraHeaders) + "\r\n";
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
    xml += XmlEscape(Utf8ToWide(description));
    xml += L"</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>";
    return WideToUtf8(xml);
}

std::vector<std::wstring> ParseGenaCallbackUrls(std::wstring_view header) {
    std::vector<std::wstring> urls;
    size_t pos = 0;
    while (pos < header.size()) {
        const size_t open = header.find(L'<', pos);
        if (open == std::wstring_view::npos) break;
        const size_t close = header.find(L'>', open + 1);
        if (close == std::wstring_view::npos) break;
        std::wstring url = Trim(header.substr(open + 1, close - open - 1));
        if (url.rfind(L"http://", 0) == 0 && url.size() > 7) {
            urls.push_back(std::move(url));
        }
        pos = close + 1;
    }
    return urls;
}

unsigned ParseGenaTimeoutSeconds(std::string_view header) {
    const std::string lower = LowerAscii(TrimAscii(header));
    if (lower.empty() || lower == "infinite") return 1800;
    const auto dash = lower.find("second-");
    if (dash == std::string::npos) return 1800;
    const std::string num = lower.substr(dash + 7);
    if (num == "infinite") return 1800;
    try {
        const unsigned long parsed = std::stoul(num);
        return static_cast<unsigned>(std::clamp<unsigned long>(parsed, 60, 3600));
    } catch (...) {
        return 1800;
    }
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
        result += L"</name><direction>";
        result += direction;
        result += L"</direction><relatedStateVariable>";
        result += state;
        result += L"</relatedStateVariable></argument>";
        return result;
    };
    auto state = [&](const wchar_t* name, const wchar_t* type, bool events = false,
                     const wchar_t* extra = L"") {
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
        state(L"A_ARG_TYPE_SeekMode", L"string");
        state(L"A_ARG_TYPE_SeekTarget", L"string");
        state(L"A_ARG_TYPE_InstanceID", L"ui4");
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
        state(L"A_ARG_TYPE_InstanceID", L"ui4");
        state(L"A_ARG_TYPE_Channel", L"string", false, L"<allowedValueList><allowedValue>Master</allowedValue></allowedValueList>");
        state(L"A_ARG_TYPE_PresetName", L"string");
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
        state(L"A_ARG_TYPE_ProtocolInfo", L"string");
        state(L"A_ARG_TYPE_ConnectionID", L"i4");
        state(L"A_ARG_TYPE_RcsID", L"i4");
        state(L"A_ARG_TYPE_AVTransportID", L"ui4");
        state(L"A_ARG_TYPE_ConnectionManager", L"string");
        state(L"A_ARG_TYPE_Direction", L"string");
        state(L"A_ARG_TYPE_ConnectionStatus", L"string");
    }
    return L"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        L"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
        L"<actionList>" + actions + L"</actionList><serviceStateTable>" + states +
        L"</serviceStateTable></scpd>";
}

} // namespace app
