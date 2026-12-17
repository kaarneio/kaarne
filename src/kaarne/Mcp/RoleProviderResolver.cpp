// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/RoleProviderResolver.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/HomeMigration.hpp"
#include "kaarne/ProjectRoot.hpp" // resolve_database_path_from_env -- the secret store's instance root
#include "kaarne/Utf8Path.hpp"
#include "kaarne/Storage/EndpointStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <string_view>

namespace kaarne::Mcp
{
    bool database_target_has_no_local_file(std::string_view database_path)
    {
        if (database_path.empty() || database_path == ":memory:")
        {
            return true;
        }
        if (database_path.starts_with("postgres://") || database_path.starts_with("postgresql://"))
        {
            return true;
        }
        // libpq key=value form: a token at the start or after a space that is one of the connection keys.
        for (const std::string_view key : {"host=", "hostaddr=", "dbname=", "service=", "user="})
        {
            for (std::size_t at = database_path.find(key); at != std::string_view::npos; at = database_path.find(key, at + 1))
            {
                if (at == 0 || database_path[at - 1] == ' ')
                {
                    return true;
                }
            }
        }
        return false;
    }

    Providers::LocalSecretStore local_secret_store_for_database(std::string_view database_path)
    {
        std::filesystem::path dir;
        if (database_target_has_no_local_file(database_path))
        {
            // The instance root, explicitly, in
            // the SAME precedence the database path uses -- the directory of the file a SQLite daemon would
            // open (resolve_database_path_from_env: KAARNE_REPO_ROOT > private KAARNE_HOME >
            // KAARNE_PROJECT_ROOT > CLAUDE_PROJECT_DIR > the default data root). A source checkout's
            // cwd-relative default stays the pre-ruling ".kaarne", byte-unchanged.
            const auto resolved = resolve_database_path_from_env();
            dir = resolved.source == "dev-checkout" ? std::filesystem::path(brand_dir_name_under(std::filesystem::path("."))) : path_from_utf8(resolved.path).parent_path();
        }
        else
        {
            const std::filesystem::path db_path(database_path);
            dir = db_path.has_parent_path() && !db_path.parent_path().empty() ? db_path.parent_path() : std::filesystem::path(".");
        }
        return Providers::LocalSecretStore{.path = dir / "provider-secrets.local.json"};
    }

    std::optional<std::int64_t> default_workspace_id(Storage::Database& db)
    {
        if (auto slug = brand_env("DEFAULT_WORKSPACE"); slug && !slug->empty())
        {
            auto id = Storage::find_workspace_id(db, *slug);
            if (id && id->has_value())
            {
                return **id;
            }
            std::cerr << "Kaarne: KAARNE_DEFAULT_WORKSPACE=\"" << *slug
                      << "\" does not name a real workspace; falling back to the first workspace" << std::endl;
        }
        auto workspaces = Storage::list_workspaces(db);
        if (!workspaces || workspaces->empty())
        {
            return std::nullopt;
        }
        return workspaces->front().workspace_id;
    }

    namespace
    {
        // Shared by resolve_role_provider and resolve_embedding_role_provider
        // below: the instance role -> endpoint row lookup, plus whichever
        // model the role default itself picked (falling back to the
        // endpoint's own default_model). Enforces the Four Layers ruling
        // that server-internal/aux-role consumers are
        // Raw-only — an endpoint an admin marked Agent-only (can_raw=false)
        // is never a valid answer here, same as an unassigned role or a
        // deleted endpoint.
        struct ResolvedRoleEndpoint
        {
            Storage::EndpointRow endpoint;
            std::string model;
        };

        [[nodiscard]] std::optional<ResolvedRoleEndpoint> resolve_role_endpoint(Storage::Database& db, std::string_view role)
        {
            auto workspace_id = default_workspace_id(db);
            if (!workspace_id)
            {
                return std::nullopt;
            }

            auto defaults = Storage::list_role_defaults(db, *workspace_id);
            if (!defaults)
            {
                return std::nullopt;
            }
            auto it = std::find_if(defaults->begin(), defaults->end(), [role](const Storage::RoleDefaultRow& row) { return row.role == role; });
            if (it == defaults->end() || it->endpoint_id.empty())
            {
                return std::nullopt;
            }

            auto endpoint = Storage::find_endpoint(db, it->endpoint_id);
            if (!endpoint || !*endpoint || !(*endpoint)->can_raw)
            {
                return std::nullopt;
            }

            ResolvedRoleEndpoint resolved;
            resolved.model = !it->model.empty() ? it->model : (*endpoint)->default_model;
            resolved.endpoint = std::move(**endpoint);
            return resolved;
        }

        [[nodiscard]] Providers::EndpointConfig build_endpoint_config(
            const ResolvedRoleEndpoint& resolved, const Providers::LocalSecretStore& secrets)
        {
            Providers::EndpointConfig config;
            const bool speaks_ollama_native =
                std::find(resolved.endpoint.protocols.begin(), resolved.endpoint.protocols.end(), "ollama-native") !=
                resolved.endpoint.protocols.end();
            config.backend = speaks_ollama_native ? Providers::Backend::Ollama : Providers::Backend::Http;
            config.base_url = resolved.endpoint.base_url;
            config.model = resolved.model;
            config.allow_remote = resolved.endpoint.allow_remote;
            if (auto token = secrets.token(resolved.endpoint.endpoint_id); token && token->has_value())
            {
                config.token = **token;
            }
            return config;
        }
    } // namespace

    std::optional<Providers::EndpointConfig> resolve_role_provider(
        Storage::Database& db, std::string_view role, const Providers::LocalSecretStore& secrets)
    {
        auto resolved = resolve_role_endpoint(db, role);
        if (!resolved)
        {
            return std::nullopt;
        }
        return build_endpoint_config(*resolved, secrets);
    }

    std::optional<Providers::EmbeddingConfig> resolve_embedding_role_provider(
        Storage::Database& db, const Providers::LocalSecretStore& secrets)
    {
        auto resolved = resolve_role_endpoint(db, "embeddings");
        if (!resolved || !resolved->endpoint.dimensions || *resolved->endpoint.dimensions <= 0)
        {
            return std::nullopt;
        }
        return Providers::EmbeddingConfig{
            .endpoint = build_endpoint_config(*resolved, secrets),
            .dimensions = static_cast<std::size_t>(*resolved->endpoint.dimensions),
        };
    }
} // namespace kaarne::Mcp
