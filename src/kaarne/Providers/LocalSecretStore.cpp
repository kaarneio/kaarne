// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Providers/LocalSecretStore.hpp"

#include <nlohmann/json.hpp>

#include <fstream>
#include <sstream>

namespace kaarne::Providers
{
    namespace
    {
        // nullopt for "file doesn't exist" (the common, unconfigured case)
        // vs an Error for "exists but couldn't be read/parsed as the
        // {provider_id: token} object this store owns" — a corrupt local
        // file is a real problem worth surfacing, not silently treated as
        // empty (that would look like every token had quietly vanished).
        [[nodiscard]] std::expected<std::optional<std::unordered_map<std::string, std::string>>, Error> load(
            const std::filesystem::path& path)
        {
            std::error_code exists_ec;
            if (!std::filesystem::exists(path, exists_ec) || exists_ec)
            {
                return std::optional<std::unordered_map<std::string, std::string>>{std::nullopt};
            }

            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected(Error{.code = 0, .message = "could not open local secret store at " + path.string()});
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();

            std::unordered_map<std::string, std::string> tokens;
            try
            {
                const auto parsed = nlohmann::json::parse(buffer.str());
                if (!parsed.is_object())
                {
                    return std::unexpected(Error{.code = 0, .message = "local secret store at " + path.string() + " is not a JSON object"});
                }
                for (const auto& [key, value] : parsed.items())
                {
                    if (value.is_string())
                    {
                        tokens[key] = value.get<std::string>();
                    }
                }
            }
            catch (const nlohmann::json::exception& e)
            {
                return std::unexpected(Error{.code = 0, .message = "local secret store at " + path.string() + " is not valid JSON: " + e.what()});
            }
            return tokens;
        }

        [[nodiscard]] std::expected<void, Error> save(
            const std::filesystem::path& path, const std::unordered_map<std::string, std::string>& tokens)
        {
            std::error_code dir_ec;
            if (path.has_parent_path())
            {
                std::filesystem::create_directories(path.parent_path(), dir_ec);
                if (dir_ec)
                {
                    return std::unexpected(Error{.code = 0, .message = "could not create " + path.parent_path().string() + ": " + dir_ec.message()});
                }
            }

            nlohmann::json obj = nlohmann::json::object();
            for (const auto& [provider_id, token] : tokens)
            {
                obj[provider_id] = token;
            }

            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return std::unexpected(Error{.code = 0, .message = "could not write local secret store at " + path.string()});
            }
            const std::string dumped = obj.dump(2);
            out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
            if (!out)
            {
                return std::unexpected(Error{.code = 0, .message = "failed writing local secret store at " + path.string()});
            }
            return {};
        }
    } // namespace

    std::expected<bool, Error> LocalSecretStore::has_token(std::string_view provider_id) const
    {
        auto tokens = load(path);
        if (!tokens)
        {
            return std::unexpected(tokens.error());
        }
        if (!*tokens)
        {
            return false;
        }
        return (*tokens)->contains(std::string(provider_id));
    }

    std::expected<std::optional<std::string>, Error> LocalSecretStore::token(std::string_view provider_id) const
    {
        auto tokens = load(path);
        if (!tokens)
        {
            return std::unexpected(tokens.error());
        }
        if (!*tokens)
        {
            return std::optional<std::string>{std::nullopt};
        }
        auto it = (*tokens)->find(std::string(provider_id));
        if (it == (*tokens)->end())
        {
            return std::optional<std::string>{std::nullopt};
        }
        return it->second;
    }

    std::expected<void, Error> LocalSecretStore::set_token(std::string_view provider_id, std::string_view token) const
    {
        auto tokens = load(path);
        if (!tokens)
        {
            return std::unexpected(tokens.error());
        }
        std::unordered_map<std::string, std::string> map = tokens->value_or(std::unordered_map<std::string, std::string>{});
        map[std::string(provider_id)] = std::string(token);
        return save(path, map);
    }

    std::expected<void, Error> LocalSecretStore::clear_token(std::string_view provider_id) const
    {
        auto tokens = load(path);
        if (!tokens)
        {
            return std::unexpected(tokens.error());
        }
        if (!*tokens)
        {
            return {}; // nothing on file at all — clearing is a no-op
        }
        auto map = **tokens;
        map.erase(std::string(provider_id));
        return save(path, map);
    }
} // namespace kaarne::Providers
