// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Platform/Environment.hpp"

#include <algorithm>
#include <utility>

// Portable half of Platform::Environment: entry parsing, name comparison and the child
// allow-list construction. No value is ever logged or formatted here.

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] char ascii_upper(char c)
        {
            return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        }
    } // namespace

    std::optional<EnvEntry> parse_env_entry(std::string_view raw)
    {
        // Index 0 is part of the name even when it is '=' (Windows "=C:=C:\dir", "=ExitCode=...").
        const std::size_t eq = raw.size() > 1 ? raw.find('=', 1) : std::string_view::npos;
        if (eq == std::string_view::npos)
        {
            return std::nullopt;
        }
        return EnvEntry{std::string(raw.substr(0, eq)), std::string(raw.substr(eq + 1))};
    }

    std::vector<std::string> startup_environment_names()
    {
        std::vector<std::string> names;
        for (EnvEntry& entry : startup_environment())
        {
            names.push_back(std::move(entry.name));
        }
        return names;
    }

    bool env_names_equal(std::string_view a, std::string_view b, EnvNameCase name_case)
    {
        if (a.size() != b.size())
        {
            return false;
        }
        if (name_case == EnvNameCase::exact)
        {
            return a == b;
        }
        return std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return ascii_upper(x) == ascii_upper(y); });
    }

    bool env_name_starts_with(std::string_view name, std::string_view prefix, EnvNameCase name_case)
    {
        return name.size() >= prefix.size() && env_names_equal(name.substr(0, prefix.size()), prefix, name_case);
    }

    std::vector<std::string> child_env_removals(
        const std::vector<std::string>& inherited_names, const ChildEnvAllowList& allow_list, EnvNameCase name_case)
    {
        std::vector<std::string> removals;
        if (allow_list.governed_prefix.empty())
        {
            return removals;
        }
        const auto same = [name_case](std::string_view a, std::string_view b) { return env_names_equal(a, b, name_case); };
        for (const std::string& name : inherited_names)
        {
            const bool also_governed =
                !allow_list.also_governed_prefix.empty() && env_name_starts_with(name, allow_list.also_governed_prefix, name_case);
            if (!env_name_starts_with(name, allow_list.governed_prefix, name_case) && !also_governed)
            {
                continue; // outside the governed namespace: always inherited
            }
            if (std::any_of(allow_list.allowed_names.begin(), allow_list.allowed_names.end(),
                    [&](const std::string& allowed) { return same(name, allowed); }))
            {
                continue;
            }
            if (std::none_of(removals.begin(), removals.end(), [&](const std::string& removed) { return same(removed, name); }))
            {
                removals.push_back(name);
            }
        }
        return removals;
    }
} // namespace kaarne::Platform
