// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::NamedText, Windows backend -- see NamedText.hpp.
#include "kaarne/Platform/NamedText.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace kaarne::Platform
{
    namespace
    {
        constexpr char kMagic[4] = {'K', 'N', 'T', '1'};
        constexpr DWORD kSectionBytes = static_cast<DWORD>(kNamedTextMaxBytes + 8);

        [[nodiscard]] std::wstring section_name(std::string_view name)
        {
            std::wstring wide = L"Local\\";
            const int needed = MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
            if (needed > 0)
            {
                std::wstring tail(static_cast<std::size_t>(needed), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), tail.data(), needed);
                wide += tail;
            }
            return wide;
        }
    } // namespace

    NamedText& NamedText::operator=(NamedText&& other) noexcept
    {
        if (this != &other)
        {
            if (handle_ != nullptr)
            {
                CloseHandle(static_cast<HANDLE>(handle_));
            }
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    NamedText::~NamedText()
    {
        if (handle_ != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(handle_));
            handle_ = nullptr;
        }
    }

    std::optional<NamedText> publish_named_text(const std::string& name, const std::string& text, std::string& error)
    {
        error.clear();
        if (text.size() > kNamedTextMaxBytes)
        {
            error = "text too long (" + std::to_string(text.size()) + " bytes)";
            return std::nullopt;
        }
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kSectionBytes, section_name(name).c_str());
        if (section == nullptr)
        {
            error = "CreateFileMappingW failed error=" + std::to_string(GetLastError());
            return std::nullopt;
        }
        auto* view = static_cast<char*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
        if (view == nullptr)
        {
            error = "MapViewOfFile failed error=" + std::to_string(GetLastError());
            CloseHandle(section);
            return std::nullopt;
        }
        std::memset(view, 0, sizeof(kMagic)); // a reader of a reused section sees no magic until the new text is in
        const auto length = static_cast<std::uint32_t>(text.size());
        std::memcpy(view + 4, &length, sizeof(length));
        std::memcpy(view + 8, text.data(), text.size());
        std::memcpy(view, kMagic, sizeof(kMagic));
        UnmapViewOfFile(view);
        NamedText published;
        published.handle_ = section;
        return published;
    }

    std::optional<std::string> read_named_text(const std::string& name)
    {
        HANDLE section = OpenFileMappingW(FILE_MAP_READ, FALSE, section_name(name).c_str());
        if (section == nullptr)
        {
            return std::nullopt;
        }
        std::optional<std::string> text;
        if (const auto* view = static_cast<const char*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0)); view != nullptr)
        {
            MEMORY_BASIC_INFORMATION info{};
            const SIZE_T region = VirtualQuery(view, &info, sizeof(info)) != 0 ? info.RegionSize : 0;
            if (region >= 8 && std::equal(std::begin(kMagic), std::end(kMagic), view))
            {
                std::uint32_t length = 0;
                std::memcpy(&length, view + 4, sizeof(length));
                if (length <= region - 8)
                {
                    text = std::string(view + 8, length);
                }
            }
            UnmapViewOfFile(view);
        }
        CloseHandle(section);
        return text;
    }
} // namespace kaarne::Platform
