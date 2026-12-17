// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The bridge the Settings page's "Add a provider" +
// "Role defaults" UI needed but never got: Storage::create_endpoint/
// set_role_default persist real DB rows, but every AI-backed capability
// (embeddings, memory distillation) only ever read its own KAARNE_*_env vars
// — a DB-configured endpoint had zero runtime effect. One default
// workspace per kaarned instance is the cheap stepping stone worth building
// first if the fuller instance-level provider migration (since landed as
// the endpoint table) is
// deferred — this is that stepping stone, not the migration itself.
//
// Lives in Mcp/ rather than Providers/ deliberately: kaarne_providers is
// kept free of a Storage dependency (its own CMakeLists comment — a future
// non-embedding consumer shouldn't have to drag Storage in just to read an
// env var), but this resolver's whole job is bridging Storage::EndpointStore
// into a Providers::EndpointConfig, so it belongs wherever both are already
// linked — kaarne_mcp already requires KAARNE_ENABLE_STORAGE (Server.hpp's own
// comment), so Server.cpp and ToolsMemory.cpp both reach this without any
// new link edge.

#include "kaarne/Providers/AiConfig.hpp"
#include "kaarne/Providers/LocalSecretStore.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Mcp
{
    // Same per-machine secret-file placement ApiRoutes.cpp's own (private)
    // local_secret_store() uses — this module's own copy, since that one
    // stays file-local there and Server.cpp needs the identical answer
    // before any HTTP route exists to ask. Both must keep agreeing on
    // "next to the db file, or .kaarne/ for :memory:/empty" if either ever
    // changes.
    //
    // `database_path` is a filesystem path only
    // for a SQLite file. A server-backend target (a Postgres conninfo or
    // postgres:// URL) is not one -- its parent_path() is "." or garbage, so the
    // store would be looked up in the wrong place. Such a target resolves to the
    // same `.kaarne/` directory the ":memory:"/empty value already does
    // (Server.cpp hands ":memory:" down for a server backend; this is the same
    // answer for a caller that passes the raw target). A real file path is
    // untouched.
    //
    // That `.kaarne/`
    // is resolved against the instance root EXPLICITLY, read from the
    // environment at each call, in the SAME precedence as the database path
    // (ProjectRoot.hpp resolve_database_path_from_env): the directory of the
    // kaarne.db a SQLite daemon would open, i.e. <KAARNE_REPO_ROOT>/.kaarne >
    // <private KAARNE_HOME>/.kaarne (explicit_private_kaarne_home, LogPath.hpp: set
    // and not the default ~/.kaarne) > <KAARNE_PROJECT_ROOT>/.kaarne >
    // <CLAUDE_PROJECT_DIR>/.kaarne > the cwd-relative `.kaarne/` (nothing names a
    // root). Before, it was always cwd-relative, so a Postgres daemon started
    // from another directory lost its provider keys.
    [[nodiscard]] Providers::LocalSecretStore local_secret_store_for_database(std::string_view database_path);

    // True when `database_path` names no local database file: empty, ":memory:",
    // or a server-backend target (key=value conninfo with a host/hostaddr/dbname/
    // service/user key, or a postgres:// / postgresql:// URL).
    [[nodiscard]] bool database_target_has_no_local_file(std::string_view database_path);

    // KAARNE_DEFAULT_WORKSPACE (a slug) if set and real; otherwise the
    // first workspace by Storage::list_workspaces' own slug ordering.
    // nullopt only when no workspace exists at all yet (a fresh install's
    // very first request) — honestly unresolvable, not a fallback case a
    // caller should treat as "assigned but empty."
    [[nodiscard]] std::optional<std::int64_t> default_workspace_id(Storage::Database& db);

    // role: a Storage::RoleDefaultRow.role value ("embeddings",
    // "memory_distillation", ...). Resolves through
    // Storage::list_role_defaults + Storage::find_endpoint, reading the
    // provider's token from `secrets` (per-machine local file, never the
    // shared DB — LocalSecretStore.hpp's own reasoning). nullopt whenever
    // the role is unassigned, the assigned provider no longer exists, no
    // default workspace could be resolved, or — because server-internal model usage is
    // Raw-only, "principal
    // preferences never redirect it" — the resolved endpoint's own
    // can_raw flag is false. Every case means "fall back to the env-var
    // path," matching resolve_*_config_from_env's own fail-soft contract;
    // never a hard failure.
    [[nodiscard]] std::optional<Providers::EndpointConfig> resolve_role_provider(
        Storage::Database& db, std::string_view role, const Providers::LocalSecretStore& secrets);

    // Embeddings' own variant: same resolution as
    // resolve_role_provider(db, "embeddings", secrets), but also reads the
    // resolved endpoint row's own `dimensions` column — closing the gap
    // where a DB-resolved endpoint still needed
    // KAARNE_EMBEDDING_DIMENSIONS from the environment because the column
    // didn't exist yet. nullopt under the exact same conditions as
    // resolve_role_provider, PLUS when the resolved endpoint has no
    // `dimensions` value recorded — that last case is the caller's own
    // cue to fall back to the env var for JUST the dimensions half,
    // exactly as Server.cpp's resolve_embedding_config already does.
    [[nodiscard]] std::optional<Providers::EmbeddingConfig> resolve_embedding_role_provider(
        Storage::Database& db, const Providers::LocalSecretStore& secrets);
} // namespace kaarne::Mcp
