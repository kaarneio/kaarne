// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::SystemInfo, the portable half -- see SystemInfo.hpp.
#include "kaarne/Platform/SystemInfo.hpp"

#include <algorithm>
#include <charconv>
#include <thread>

namespace kaarne::Platform
{
    namespace
    {
        constexpr std::uint64_t kMiB = 1024ull * 1024ull;
        constexpr std::uint64_t kKiB = 1024ull;

        [[nodiscard]] std::string_view trim(std::string_view text)
        {
            while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
            {
                text.remove_prefix(1);
            }
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
            {
                text.remove_suffix(1);
            }
            return text;
        }

        // "<digits>" followed by `unit` (after optional spaces); nullopt for anything else (sign, decimals, junk).
        [[nodiscard]] std::optional<std::uint64_t> number_with_unit(std::string_view text, std::string_view unit)
        {
            text = trim(text);
            std::size_t digits = 0;
            while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9')
            {
                ++digits;
            }
            if (digits == 0 || digits > 15)
            {
                return std::nullopt;
            }
            std::uint64_t value = 0;
            const auto parsed = std::from_chars(text.data(), text.data() + digits, value);
            if (parsed.ec != std::errc{})
            {
                return std::nullopt;
            }
            if (trim(text.substr(digits)) != unit)
            {
                return std::nullopt;
            }
            return value;
        }

        // The value of "<key>:" in /proc/meminfo, in bytes (kB there means KiB).
        [[nodiscard]] std::optional<std::uint64_t> meminfo_value(std::string_view text, std::string_view key)
        {
            std::size_t pos = 0;
            while (pos < text.size())
            {
                const std::size_t end = std::min(text.find('\n', pos), text.size());
                const std::string_view line = text.substr(pos, end - pos);
                pos = end + 1;
                if (line.size() > key.size() && line.substr(0, key.size()) == key && line[key.size()] == ':')
                {
                    if (const auto kb = number_with_unit(line.substr(key.size() + 1), "kB"))
                    {
                        return *kb * kKiB;
                    }
                }
            }
            return std::nullopt;
        }
    } // namespace

    unsigned cpu_threads()
    {
        return std::max(1u, std::thread::hardware_concurrency());
    }

    std::optional<MemoryInfo> parse_meminfo(std::string_view text)
    {
        const auto total = meminfo_value(text, "MemTotal");
        if (!total || *total == 0)
        {
            return std::nullopt;
        }
        std::optional<std::uint64_t> available = meminfo_value(text, "MemAvailable");
        if (!available)
        {
            const auto free = meminfo_value(text, "MemFree");
            if (!free)
            {
                return std::nullopt;
            }
            available = *free + meminfo_value(text, "Buffers").value_or(0) + meminfo_value(text, "Cached").value_or(0);
        }
        return MemoryInfo{.total_bytes = *total, .available_bytes = std::min(*available, *total)};
    }

    std::optional<std::vector<GpuInfo>> parse_nvidia_smi_csv(std::string_view text)
    {
        std::vector<GpuInfo> gpus;
        std::size_t pos = 0;
        while (pos < text.size())
        {
            const std::size_t end = std::min(text.find('\n', pos), text.size());
            const std::string_view line = trim(text.substr(pos, end - pos));
            pos = end + 1;
            if (line.empty())
            {
                continue;
            }
            // Split from the right: a name may itself contain a comma.
            const std::size_t used_comma = line.rfind(',');
            if (used_comma == std::string_view::npos || used_comma == 0)
            {
                return std::nullopt;
            }
            const std::size_t total_comma = line.rfind(',', used_comma - 1);
            if (total_comma == std::string_view::npos || total_comma == 0)
            {
                return std::nullopt;
            }
            const std::string_view name = trim(line.substr(0, total_comma));
            const auto total = number_with_unit(line.substr(total_comma + 1, used_comma - total_comma - 1), "MiB");
            const auto used = number_with_unit(line.substr(used_comma + 1), "MiB");
            if (name.empty() || !total || !used || *used > *total)
            {
                return std::nullopt;
            }
            gpus.push_back(GpuInfo{.name = std::string(name), .vram_total_bytes = *total * kMiB, .vram_used_bytes = *used * kMiB});
        }
        if (gpus.empty())
        {
            return std::nullopt;
        }
        return gpus;
    }
} // namespace kaarne::Platform
