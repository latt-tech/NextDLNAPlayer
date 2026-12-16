#include "Common.h"

#include <Shlwapi.h>
#include <XmlLite.h>
#include <unordered_set>

namespace app {
namespace {
class XmlReader final {
public:
    explicit XmlReader(std::wstring_view xml) {
        // XmlLite 会按报文里的 encoding 声明解码，必须提供与声明一致的 UTF-8 字节流
        utf8_ = WideToUtf8(xml);
        Microsoft::WRL::ComPtr<IStream> stream;
        stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(utf8_.data()),
                                       static_cast<UINT>(utf8_.size())));
        if (!stream || FAILED(CreateXmlReader(IID_PPV_ARGS(&reader_), nullptr))) return;
        Microsoft::WRL::ComPtr<IXmlReaderInput> input;
        if (FAILED(CreateXmlReaderInputWithEncodingName(stream.Get(), nullptr, L"utf-8", TRUE,
                                                        L"", &input)) ||
            FAILED(reader_->SetInput(input.Get()))) {
            reader_.Reset();
            return;
        }
        reader_->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit);
    }

    std::unordered_map<std::wstring, std::wstring> CollectFirstTexts(
        const std::vector<std::wstring_view>& wanted) {
        std::unordered_map<std::wstring, std::wstring> results;
        if (!reader_ || wanted.empty()) return results;
        std::unordered_set<std::wstring> remaining;
        remaining.reserve(wanted.size());
        for (const auto name : wanted) remaining.emplace(name);

        while (!remaining.empty()) {
            XmlNodeType type = XmlNodeType_None;
            if (FAILED(reader_->Read(&type)) || type == XmlNodeType_None) break;
            if (type != XmlNodeType_Element) continue;
            const wchar_t* local = nullptr;
            if (FAILED(reader_->GetLocalName(&local, nullptr)) || !local) continue;
            const auto it = remaining.find(local);
            if (it == remaining.end()) continue;
            std::wstring key = *it;
            remaining.erase(it);
            if (reader_->IsEmptyElement()) {
                results.emplace(std::move(key), L"");
            } else {
                results.emplace(std::move(key), ReadElementText());
            }
        }
        return results;
    }

private:
    std::wstring ReadElementText() {
        std::wstring result;
        unsigned depth = 1;
        while (depth > 0) {
            XmlNodeType type = XmlNodeType_None;
            if (FAILED(reader_->Read(&type)) || type == XmlNodeType_None) break;
            if (type == XmlNodeType_Element && !reader_->IsEmptyElement()) {
                ++depth;
            } else if (type == XmlNodeType_EndElement) {
                --depth;
            } else if (type == XmlNodeType_Text || type == XmlNodeType_CDATA ||
                       type == XmlNodeType_Whitespace) {
                const wchar_t* value = nullptr;
                UINT length = 0;
                if (SUCCEEDED(reader_->GetValue(&value, &length)) && value) {
                    result.append(value, length);
                }
            }
        }
        return Trim(result);
    }

    Microsoft::WRL::ComPtr<IXmlReader> reader_;
    std::string utf8_;
};
} // namespace

std::unordered_map<std::wstring, std::wstring> XmlParseElements(
    std::wstring_view xml, const std::vector<std::wstring_view>& localNames) {
    XmlReader reader(xml);
    return reader.CollectFirstTexts(localNames);
}

std::wstring XmlElementText(std::wstring_view xml, std::wstring_view localName) {
    auto values = XmlParseElements(xml, {localName});
    const auto it = values.find(std::wstring(localName));
    return it != values.end() ? it->second : L"";
}

MediaMetadata ParseDidlMetadata(std::wstring_view didl) {
    MediaMetadata metadata;
    if (didl.empty()) return metadata;
    auto values = XmlParseElements(didl, {L"title", L"artist", L"album", L"albumArtURI"});
    if (const auto it = values.find(L"title"); it != values.end()) metadata.title = std::move(it->second);
    if (const auto it = values.find(L"artist"); it != values.end()) metadata.artist = std::move(it->second);
    if (const auto it = values.find(L"album"); it != values.end()) metadata.album = std::move(it->second);
    if (const auto it = values.find(L"albumArtURI"); it != values.end()) {
        metadata.albumArtUri = std::move(it->second);
    }
    return metadata;
}

} // namespace app
