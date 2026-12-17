// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::NamedText, POSIX backend -- not supported (see NamedText.hpp).
#include "kaarne/Platform/NamedText.hpp"

namespace kaarne::Platform
{
    NamedText& NamedText::operator=(NamedText&& other) noexcept
    {
        handle_ = other.handle_;
        other.handle_ = nullptr;
        return *this;
    }

    NamedText::~NamedText() = default;

    std::optional<NamedText> publish_named_text(const std::string& name, const std::string& text, std::string& error)
    {
        (void)name;
        (void)text;
        error = "not supported on this platform";
        return std::nullopt;
    }

    std::optional<std::string> read_named_text(const std::string& name)
    {
        (void)name;
        return std::nullopt;
    }
} // namespace kaarne::Platform
