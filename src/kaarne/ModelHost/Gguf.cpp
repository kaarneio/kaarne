// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/Gguf.hpp"

#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <string_view>

namespace kaarne::ModelHost
{
    namespace
    {
        // The GGUF value types (gguf.h `gguf_type`).
        enum GgufType : std::uint32_t
        {
            kU8 = 0,
            kI8 = 1,
            kU16 = 2,
            kI16 = 3,
            kU32 = 4,
            kI32 = 5,
            kF32 = 6,
            kBool = 7,
            kString = 8,
            kArray = 9,
            kU64 = 10,
            kI64 = 11,
            kF64 = 12,
        };

        constexpr std::uint64_t kMaxKeyBytes = 1024;
        constexpr std::size_t kMaxSuffixKeys = 64;

        [[nodiscard]] std::size_t scalar_size(std::uint32_t type)
        {
            switch (type)
            {
            case kU8:
            case kI8:
            case kBool:
                return 1;
            case kU16:
            case kI16:
                return 2;
            case kU32:
            case kI32:
            case kF32:
                return 4;
            case kU64:
            case kI64:
            case kF64:
                return 8;
            default:
                return 0;
            }
        }

        [[nodiscard]] bool is_integer_type(std::uint32_t type)
        {
            return type == kU8 || type == kI8 || type == kU16 || type == kI16 || type == kU32 || type == kI32 || type == kU64 ||
                   type == kI64;
        }

        [[nodiscard]] bool is_signed_type(std::uint32_t type)
        {
            return type == kI8 || type == kI16 || type == kI32 || type == kI64;
        }

        // Sequential little-endian reader over a seekable stream; every read/skip is checked against the end of the
        // file and against the metadata window, so a truncated or hostile header can only produce a refusal.
        class Reader
        {
        public:
            Reader(std::istream& in, std::uint64_t window)
                : in_(in)
            {
                in_.clear();
                const auto start = in_.tellg();
                in_.seekg(0, std::ios::end);
                const auto end = in_.tellg();
                in_.seekg(start);
                if (start < 0 || end < 0 || !in_)
                {
                    return; // limit_ stays 0: every read fails
                }
                const auto begin = static_cast<std::uint64_t>(start);
                const auto size = static_cast<std::uint64_t>(end);
                const std::uint64_t available = size > begin ? size - begin : 0;
                limit_ = begin + std::min(window, available);
                pos_ = begin;
            }

            [[nodiscard]] bool read(void* out, std::uint64_t n)
            {
                if (n > limit_ - pos_)
                {
                    return false;
                }
                in_.read(static_cast<char*>(out), static_cast<std::streamsize>(n));
                if (!in_)
                {
                    return false;
                }
                pos_ += n;
                return true;
            }

            template <typename T>
            [[nodiscard]] bool read_le(T& value)
            {
                std::array<unsigned char, sizeof(T)> bytes{};
                if (!read(bytes.data(), bytes.size()))
                {
                    return false;
                }
                std::uint64_t acc = 0;
                for (std::size_t i = 0; i < bytes.size(); ++i)
                {
                    acc |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
                }
                value = static_cast<T>(acc);
                return true;
            }

            [[nodiscard]] bool skip(std::uint64_t n)
            {
                if (n > limit_ - pos_)
                {
                    return false;
                }
                pos_ += n;
                in_.seekg(static_cast<std::streamoff>(pos_));
                return static_cast<bool>(in_);
            }

        private:
            std::istream& in_;
            std::uint64_t limit_ = 0;
            std::uint64_t pos_ = 0;
        };

        [[nodiscard]] std::expected<std::string, std::string> read_string(Reader& reader, std::uint64_t max_bytes, bool keep)
        {
            std::uint64_t length = 0;
            if (!reader.read_le(length))
            {
                return std::unexpected("truncated header: string length cut off");
            }
            if (length > max_bytes)
            {
                return std::unexpected(
                    "string length " + std::to_string(length) + " exceeds the cap of " + std::to_string(max_bytes));
            }
            if (!keep)
            {
                if (!reader.skip(length))
                {
                    return std::unexpected("truncated header: string bytes cut off");
                }
                return std::string();
            }
            std::string text(static_cast<std::size_t>(length), '\0');
            if (length > 0 && !reader.read(text.data(), length))
            {
                return std::unexpected("truncated header: string bytes cut off");
            }
            return text;
        }

        // Skips one array value (element type, count, elements). Nested arrays are refused.
        [[nodiscard]] std::expected<void, std::string> skip_array(Reader& reader, const GgufLimits& limits)
        {
            std::uint32_t element_type = 0;
            std::uint64_t count = 0;
            if (!reader.read_le(element_type) || !reader.read_le(count))
            {
                return std::unexpected("truncated header: array header cut off");
            }
            if (count > limits.max_array_elements)
            {
                return std::unexpected("array element count " + std::to_string(count) + " exceeds the cap of " +
                                       std::to_string(limits.max_array_elements));
            }
            if (const std::size_t width = scalar_size(element_type); width != 0)
            {
                if (!reader.skip(count * width))
                {
                    return std::unexpected("truncated header: array elements cut off");
                }
                return {};
            }
            if (element_type == kString)
            {
                for (std::uint64_t i = 0; i < count; ++i)
                {
                    if (auto skipped = read_string(reader, limits.max_string_bytes, false); !skipped)
                    {
                        return std::unexpected(skipped.error());
                    }
                }
                return {};
            }
            if (element_type == kArray)
            {
                return std::unexpected("nested arrays are not supported");
            }
            return std::unexpected("unknown array element type " + std::to_string(element_type));
        }

        // Reads an integer-typed scalar; nullopt (value consumed) for a negative signed value.
        [[nodiscard]] std::expected<std::optional<std::uint64_t>, std::string> read_integer(Reader& reader, std::uint32_t type)
        {
            const std::size_t width = scalar_size(type);
            std::array<unsigned char, 8> bytes{};
            if (!reader.read(bytes.data(), width))
            {
                return std::unexpected("truncated header: integer value cut off");
            }
            std::uint64_t raw = 0;
            for (std::size_t i = 0; i < width; ++i)
            {
                raw |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
            }
            if (is_signed_type(type) && (raw >> (8 * width - 1)) != 0)
            {
                return std::optional<std::uint64_t>();
            }
            return std::optional<std::uint64_t>(raw);
        }

        [[nodiscard]] bool ends_with(std::string_view text, std::string_view suffix)
        {
            return text.size() > suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
        }
    } // namespace

    std::string gguf_file_type_label(std::uint32_t file_type)
    {
        // llama.cpp's LLAMA_FTYPE_* numbering (ids 4-6 were removed upstream and are not listed).
        static constexpr std::array<std::pair<std::uint32_t, std::string_view>, 33> kLabels{{
            {0, "F32"},
            {1, "F16"},
            {2, "Q4_0"},
            {3, "Q4_1"},
            {7, "Q8_0"},
            {8, "Q5_0"},
            {9, "Q5_1"},
            {10, "Q2_K"},
            {11, "Q3_K_S"},
            {12, "Q3_K_M"},
            {13, "Q3_K_L"},
            {14, "Q4_K_S"},
            {15, "Q4_K_M"},
            {16, "Q5_K_S"},
            {17, "Q5_K_M"},
            {18, "Q6_K"},
            {19, "IQ2_XXS"},
            {20, "IQ2_XS"},
            {21, "Q2_K_S"},
            {22, "IQ3_XS"},
            {23, "IQ3_XXS"},
            {24, "IQ1_S"},
            {25, "IQ4_NL"},
            {26, "IQ3_S"},
            {27, "IQ3_M"},
            {28, "IQ2_S"},
            {29, "IQ2_M"},
            {30, "IQ4_XS"},
            {31, "IQ1_M"},
            {32, "BF16"},
            {36, "TQ1_0"},
            {37, "TQ2_0"},
            {38, "MXFP4_MOE"},
        }};
        for (const auto& [id, label] : kLabels)
        {
            if (id == file_type)
            {
                return std::string(label);
            }
        }
        return "file_type_" + std::to_string(file_type);
    }

    std::expected<GgufInfo, std::string> parse_gguf_header(std::istream& in, const GgufLimits& limits)
    {
        Reader reader(in, limits.max_metadata_bytes);
        std::array<char, 4> magic{};
        if (!reader.read(magic.data(), magic.size()))
        {
            return std::unexpected("truncated header: fewer than 4 bytes");
        }
        if (std::string_view(magic.data(), magic.size()) != "GGUF")
        {
            return std::unexpected("not a GGUF file (bad magic)");
        }
        GgufInfo info;
        if (!reader.read_le(info.version))
        {
            return std::unexpected("truncated header: version cut off");
        }
        if (info.version != 2 && info.version != 3)
        {
            return std::unexpected("unsupported GGUF version " + std::to_string(info.version) + " (only 2 and 3)");
        }
        if (!reader.read_le(info.tensor_count) || !reader.read_le(info.kv_count))
        {
            return std::unexpected("truncated header: counts cut off");
        }
        if (info.kv_count > limits.max_kv_count)
        {
            return std::unexpected(
                "KV count " + std::to_string(info.kv_count) + " exceeds the cap of " + std::to_string(limits.max_kv_count));
        }

        std::map<std::string, std::uint64_t> context_by_arch;
        std::map<std::string, std::uint64_t> blocks_by_arch;
        for (std::uint64_t index = 0; index < info.kv_count; ++index)
        {
            auto key = read_string(reader, kMaxKeyBytes, true);
            if (!key)
            {
                return std::unexpected(key.error());
            }
            std::uint32_t type = 0;
            if (!reader.read_le(type))
            {
                return std::unexpected("truncated header: value type cut off");
            }

            if (type == kString)
            {
                const bool keep = *key == "general.architecture" || *key == "general.name" || *key == "tokenizer.chat_template";
                auto value = read_string(reader, limits.max_string_bytes, keep);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                if (*key == "general.architecture")
                {
                    info.architecture = std::move(*value);
                }
                else if (*key == "general.name")
                {
                    info.name = std::move(*value);
                }
                else if (*key == "tokenizer.chat_template")
                {
                    info.has_chat_template = true;
                    info.tool_template = value->find("tools") != std::string::npos;
                }
            }
            else if (type == kArray)
            {
                if (auto skipped = skip_array(reader, limits); !skipped)
                {
                    return std::unexpected(skipped.error());
                }
            }
            else if (is_integer_type(type))
            {
                auto value = read_integer(reader, type);
                if (!value)
                {
                    return std::unexpected(value.error());
                }
                if (*value)
                {
                    if (*key == "general.file_type")
                    {
                        info.file_type = static_cast<std::uint32_t>(**value);
                    }
                    else if (ends_with(*key, ".context_length") && context_by_arch.size() < kMaxSuffixKeys)
                    {
                        context_by_arch[key->substr(0, key->size() - std::string_view(".context_length").size())] = **value;
                    }
                    else if (ends_with(*key, ".block_count") && blocks_by_arch.size() < kMaxSuffixKeys)
                    {
                        blocks_by_arch[key->substr(0, key->size() - std::string_view(".block_count").size())] = **value;
                    }
                }
            }
            else if (const std::size_t width = scalar_size(type); width != 0)
            {
                if (!reader.skip(width))
                {
                    return std::unexpected("truncated header: value cut off");
                }
            }
            else
            {
                return std::unexpected("unknown value type " + std::to_string(type) + " for key \"" + *key + "\"");
            }
        }

        if (!info.architecture.empty())
        {
            if (const auto it = context_by_arch.find(info.architecture); it != context_by_arch.end())
            {
                info.context_length = it->second;
            }
            if (const auto it = blocks_by_arch.find(info.architecture); it != blocks_by_arch.end())
            {
                info.block_count = it->second;
            }
        }
        if (info.file_type)
        {
            info.quant = gguf_file_type_label(*info.file_type);
        }
        return info;
    }

    std::expected<GgufInfo, std::string> read_gguf_header(const std::filesystem::path& path, const GgufLimits& limits)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
        {
            return std::unexpected("cannot open " + kaarne::utf8_string(path));
        }
        auto info = parse_gguf_header(file, limits);
        if (!info)
        {
            return std::unexpected(kaarne::utf8_string(path) + ": " + info.error());
        }
        return info;
    }
} // namespace kaarne::ModelHost
