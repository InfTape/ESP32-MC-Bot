// text_component.cpp ── Network NBT 文本组件提取器实现

#include "protocol/text_component.hpp"

namespace mc {
namespace {

constexpr int kMaxDepth = 24;
constexpr std::int32_t kMaxElements = 4096;
constexpr std::size_t kMaxTextBytes = 160;

class NbtTextReader {
public:
    NbtTextReader(std::span<const std::uint8_t> data, const std::size_t offset)
        : data_(data), pos_(offset) {}

    bool Read(std::string* out)
    {
        if (out == nullptr) return false;
        out_ = out;
        out_->clear();

        std::uint8_t type = 0;
        if (!U8(&type)) return false;
        if (type == 0) return true;
        if (!Payload(type, true, 0)) {
            out_->clear();
            return false;
        }

        const std::size_t first = out_->find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            out_->clear();
            return true;
        }
        const std::size_t last = out_->find_last_not_of(" \t\r\n");
        *out_ = out_->substr(first, last - first + 1);
        return true;
    }

private:
    bool U8(std::uint8_t* out)
    {
        if (pos_ >= data_.size()) return false;
        *out = data_[pos_++];
        return true;
    }

    bool U16(std::uint16_t* out)
    {
        std::uint8_t hi = 0;
        std::uint8_t lo = 0;
        if (!U8(&hi) || !U8(&lo)) return false;
        *out = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(hi) << 8U) | lo);
        return true;
    }

    bool I32(std::int32_t* out)
    {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            std::uint8_t byte = 0;
            if (!U8(&byte)) return false;
            value = (value << 8U) | byte;
        }
        *out = static_cast<std::int32_t>(value);
        return true;
    }

    bool Skip(const std::size_t count)
    {
        if (pos_ > data_.size() || data_.size() - pos_ < count) return false;
        pos_ += count;
        return true;
    }

    bool String(std::string* out)
    {
        std::uint16_t length = 0;
        if (!U16(&length) || pos_ > data_.size() ||
            data_.size() - pos_ < length)
            return false;
        out->assign(reinterpret_cast<const char*>(data_.data() + pos_), length);
        pos_ += length;
        return true;
    }

    void Append(const std::string& value)
    {
        if (out_->size() >= kMaxTextBytes) return;
        for (const unsigned char byte : value) {
            if (out_->size() >= kMaxTextBytes) break;
            if (byte >= 0x20U && byte != 0x7FU)
                out_->push_back(static_cast<char>(byte));
        }
    }

    bool Payload(const std::uint8_t type, const bool capture, const int depth)
    {
        if (depth > kMaxDepth) return false;

        switch (type) {
        case 1: return Skip(1);
        case 2: return Skip(2);
        case 3: return Skip(4);
        case 4: return Skip(8);
        case 5: return Skip(4);
        case 6: return Skip(8);
        case 7: {
            std::int32_t count = 0;
            return I32(&count) && count >= 0 &&
                   Skip(static_cast<std::size_t>(count));
        }
        case 8: {
            std::string value;
            if (!String(&value)) return false;
            if (capture) Append(value);
            return true;
        }
        case 9: {
            std::uint8_t element_type = 0;
            std::int32_t count = 0;
            if (!U8(&element_type) || !I32(&count) ||
                count < 0 || count > kMaxElements)
                return false;
            for (std::int32_t i = 0; i < count; ++i)
                if (!Payload(element_type, capture, depth + 1)) return false;
            return true;
        }
        case 10: {
            for (;;) {
                std::uint8_t entry_type = 0;
                if (!U8(&entry_type)) return false;
                if (entry_type == 0) return true;

                std::string name;
                if (!String(&name)) return false;
                const bool child_capture =
                    capture && (name == "text" || name == "extra" ||
                                name == "with" || name.empty());
                if (!Payload(entry_type, child_capture, depth + 1))
                    return false;
            }
        }
        case 11: {
            std::int32_t count = 0;
            return I32(&count) && count >= 0 &&
                   static_cast<std::size_t>(count) <=
                       (data_.size() - pos_) / 4U &&
                   Skip(static_cast<std::size_t>(count) * 4U);
        }
        case 12: {
            std::int32_t count = 0;
            return I32(&count) && count >= 0 &&
                   static_cast<std::size_t>(count) <=
                       (data_.size() - pos_) / 8U &&
                   Skip(static_cast<std::size_t>(count) * 8U);
        }
        default:
            return false;
        }
    }

    std::span<const std::uint8_t> data_;
    std::size_t                   pos_;
    std::string*                  out_ = nullptr;
};

} // namespace

bool ParseTextComponent(std::span<const std::uint8_t> data, const std::size_t offset,
                        std::string* text)
{
    if (offset > data.size()) return false;
    NbtTextReader reader(data, offset);
    return reader.Read(text);
}

} // namespace mc
