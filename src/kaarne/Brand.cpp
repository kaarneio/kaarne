// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"

#include "kaarne/Platform/Environment.hpp"

#include <algorithm>
#include <cstdlib>

// Brand.hpp carries the design. Nothing here logs or formats a variable's value.

namespace kaarne
{
    namespace
    {
        [[nodiscard]] std::optional<std::string> raw_env(const std::string& name)
        {
#pragma warning(push)
#pragma warning(disable : 4996)
            const char* value = std::getenv(name.c_str());
#pragma warning(pop)
            if (value == nullptr)
            {
                return std::nullopt;
            }
            return std::string(value);
        }

        [[nodiscard]] bool starts_with_prefix(std::string_view name, std::string_view prefix)
        {
            return Platform::env_name_starts_with(name, prefix, Platform::native_env_name_case());
        }

        [[nodiscard]] std::string_view suffix_of(std::string_view name)
        {
            if (starts_with_prefix(name, Brand::kEnvPrefix))
            {
                return name.substr(Brand::kEnvPrefix.size());
            }
            return name;
        }

        // On Windows `kaarne_home` and `KAARNE_HOME` are one variable, so they get one spelling.
        [[nodiscard]] std::string with_prefix(std::string_view prefix, std::string_view name)
        {
            std::string out(prefix);
            out += suffix_of(name);
            if (Platform::native_env_name_case() == Platform::EnvNameCase::insensitive)
            {
                std::transform(out.begin(), out.end(), out.begin(),
                    [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
            }
            return out;
        }
    } // namespace

    std::optional<std::string> brand_env(std::string_view name_without_prefix)
    {
        return raw_env(brand_env_new_name(name_without_prefix));
    }

    namespace
    {
        // The name's stem, lower case: "D:\x\Kaarne.exe" -> "kaarne". Only ".exe" is an extension here; nothing else ships one.
        [[nodiscard]] std::string binary_name_key(std::string_view file_name)
        {
            const auto slash = file_name.find_last_of("\\/");
            std::string key(slash == std::string_view::npos ? file_name : file_name.substr(slash + 1));
            std::transform(key.begin(), key.end(), key.begin(),
                [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
            if (key.size() > 4 && key.ends_with(".exe"))
            {
                key.resize(key.size() - 4);
            }
            return key;
        }
    } // namespace

    std::string Brand::brand_command(std::string_view rest)
    {
        std::string out(Brand::kProductName);
        out += ' ';
        out += rest;
        return out;
    }

    bool is_test_binary_name(std::string_view file_name)
    {
        return binary_name_key(file_name) == Brand::kTestBinaryName;
    }

    bool is_main_binary_name(std::string_view file_name)
    {
        return binary_name_key(file_name) == Brand::kBinaryName;
    }

    ProgramFile resolve_program_file(const std::filesystem::path& dir, ProgramStems program, std::string_view suffix)
    {
        const auto regular_file_in_dir = [&](std::string_view stem) -> std::optional<std::filesystem::path> {
            std::filesystem::path candidate = dir / (std::string(stem) + std::string(suffix));
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec) && !ec)
            {
                return candidate;
            }
            return std::nullopt;
        };
        if (dir.empty())
        {
            return {};
        }
        if (auto path = regular_file_in_dir(program.stem))
        {
            return ProgramFile{.found = ProgramFileFound::new_name, .path = std::move(*path)};
        }
        return {};
    }

    bool is_brand_env_name(std::string_view name)
    {
        return starts_with_prefix(name, Brand::kEnvPrefix);
    }

    std::string brand_env_new_name(std::string_view name)
    {
        return with_prefix(Brand::kEnvPrefix, name);
    }

    std::string brand_env_set_name(std::string_view name)
    {
        return brand_env_new_name(name);
    }

    BrandChildEnv brand_child_env(
        const std::vector<std::pair<std::string, std::string>>& env_overrides, const std::vector<std::string>& env_removals)
    {
        BrandChildEnv out;
        for (const auto& [name, value] : env_overrides)
        {
            out.overrides.emplace_back(is_brand_env_name(name) ? brand_env_new_name(name) : name, value);
        }
        for (const std::string& name : env_removals)
        {
            out.removals.push_back(is_brand_env_name(name) ? brand_env_new_name(name) : name);
        }
        return out;
    }

    std::string mcp_tool_prefix_for(std::string_view key)
    {
        std::string prefix = "mcp__";
        prefix += key;
        prefix += "__";
        return prefix;
    }

    std::string mcp_tool_prefix()
    {
        return mcp_tool_prefix_for(Brand::kMcpConfigKey);
    }

    std::string mcp_tool_name(std::string_view tool)
    {
        std::string name = mcp_tool_prefix();
        name += tool;
        return name;
    }

    namespace
    {
        // `<tool>` when `name` is mcp__<key>__<tool> with a non-empty tool.
        [[nodiscard]] std::optional<std::string_view> bare_mcp_tool_name_under(std::string_view name, std::string_view key)
        {
            const std::string prefix = mcp_tool_prefix_for(key);
            if (name.size() > prefix.size() && name.starts_with(prefix))
            {
                return name.substr(prefix.size());
            }
            return std::nullopt;
        }
    } // namespace

    std::optional<std::string_view> bare_mcp_tool_name(std::string_view name)
    {
        return bare_mcp_tool_name_under(name, Brand::kMcpConfigKey);
    }

    bool is_mcp_config_key(std::string_view key)
    {
        return key == Brand::kMcpConfigKey;
    }

    bool is_mcp_tool(std::string_view name, std::string_view tool)
    {
        const auto bare = bare_mcp_tool_name(name);
        return bare && *bare == tool;
    }

    bool is_mcp_tool_in_history(std::string_view name, std::string_view tool)
    {
        return is_mcp_tool(name, tool);
    }

    std::string expand_mcp_tool_prefix(std::string_view text)
    {
        constexpr std::string_view kPlaceholder = "{{mcp_tool_prefix}}";
        const std::string prefix = mcp_tool_prefix();
        std::string out;
        out.reserve(text.size());
        std::size_t at = 0;
        for (auto hit = text.find(kPlaceholder); hit != std::string_view::npos; hit = text.find(kPlaceholder, at))
        {
            out.append(text.substr(at, hit - at));
            out += prefix;
            at = hit + kPlaceholder.size();
        }
        out.append(text.substr(at));
        return out;
    }
} // namespace kaarne
