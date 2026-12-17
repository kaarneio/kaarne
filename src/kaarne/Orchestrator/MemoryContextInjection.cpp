// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/MemoryContextInjection.hpp"

#include "kaarne/TextUtils.hpp"

namespace kaarne::Orchestrator
{
    namespace
    {
        constexpr std::string_view kOpen =
            "[Kaarne memory context: digest and recall added by the Kaarne daemon for this turn; not part of the sender's message]\n";
        constexpr std::string_view kClose = "\n[End of Kaarne memory context]";
        constexpr std::string_view kCut = "\n[memory context truncated]";

        [[nodiscard]] std::string_view trim(std::string_view text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos)
            {
                return {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return text.substr(first, last - first + 1);
        }
    } // namespace

    std::string bound_memory_context(std::string_view context)
    {
        const auto trimmed = trim(context);
        if (trimmed.size() <= kMaxMemoryContextBytes)
        {
            return std::string(trimmed);
        }
        return truncate_utf8_safe(trimmed, kMaxMemoryContextBytes - kCut.size()) + std::string(kCut);
    }

    std::string format_memory_context_item(std::string_view context)
    {
        const auto bounded = bound_memory_context(context);
        if (bounded.empty())
        {
            return {};
        }
        std::string text;
        text.reserve(kOpen.size() + bounded.size() + kClose.size());
        text += kOpen;
        text += bounded;
        text += kClose;
        return text;
    }
} // namespace kaarne::Orchestrator
