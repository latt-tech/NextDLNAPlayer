#include "Common.h"

#include <Shlwapi.h>
#include <XmlLite.h>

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

    std::wstring FirstText(std::wstring_view wanted) {
        if (!reader_) return {};
        while (true) {
            XmlNodeType type = XmlNodeType_None;
            if (FAILED(reader_->Read(&type)) || type == XmlNodeType_None) return {};
            if (type != XmlNodeType_Element) continue;
            const wchar_t* local = nullptr;
            if (FAILED(reader_->GetLocalName(&local, nullptr)) || !local || wanted != local) continue;
            if (reader_->IsEmptyElement()) return {};
            return ReadElementText();
        }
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

std::wstring XmlElementText(std::wstring_view xml, std::wstring_view localName) {
    XmlReader reader(xml);
    return reader.FirstText(localName);
}

MediaMetadata ParseDidlMetadata(std::wstring_view didl) {
    MediaMetadata metadata;
    if (didl.empty()) return metadata;
    metadata.title = XmlElementText(didl, L"title");
    metadata.artist = XmlElementText(didl, L"artist");
    metadata.album = XmlElementText(didl, L"album");
    metadata.albumArtUri = XmlElementText(didl, L"albumArtURI");
    return metadata;
}

} // namespace app
