// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/AdminCli.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Mcp/Tools/LaunchBriefs.hpp" // --default-brief-ref is validated against the brief registry
#include "kaarne/Orchestrator/PromptMacros.hpp" // save-time lint: --import-profiles, --import-briefs, --lint-macros
#include "kaarne/Orchestrator/PolicyGates.hpp" // gateBearing / permission ceiling names in roster.json
#include "kaarne/Orchestrator/BuildJobRegistry.hpp" // `kaarne gate take|queue`
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/SessionReapInputs.hpp"
#include "kaarne/Orchestrator/StorageOpen.hpp" // the configured storage for export/import
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Orchestrator/WaitAttachments.hpp" // move-root: the attachments root is a Kaarne root
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/ProcessTable.hpp" // move-root: the job owner and the live-index check
#include "kaarne/ProjectRoot.hpp"
#include "kaarne/Storage/GateAttestationStore.hpp"
#include "kaarne/Storage/AgentProfileStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/BriefStore.hpp" // --import-briefs
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/EndpointStore.hpp" // endpoint NAME <-> id
#include "kaarne/Storage/Maintenance.hpp" // VACUUM INTO / reset-code-index script
#include "kaarne/Storage/PeriodicBackup.hpp" // backup_before_migration
#include "kaarne/Storage/MemoryRetention.hpp" // `memory prune`
#include "kaarne/Storage/MemoryStore.hpp"
#include "kaarne/Storage/JobStore.hpp" // move-root runs on the JobRunner
#include "kaarne/Storage/MoveRoot.hpp"
#include "kaarne/Storage/NameOps.hpp" // --assign-repo (move_repo) and rename-workspace
#include "kaarne/Storage/MergeWorkspace.hpp" // merge-workspace
#include "kaarne/Storage/RenamePath.hpp" // rename-path
#include "kaarne/Storage/RenameSymbols.hpp" // rename-symbols
#include "kaarne/Indexing/DirectoryIndexJob.hpp" // The forced re-index of the moved files
#include "kaarne/Storage/WriteQueue.hpp"
#include "kaarne/Storage/PrincipalStore.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp" // --check-profile-parity
#include "kaarne/Storage/Schema.hpp"
#include "kaarne/Storage/Staleness.hpp"
#include "kaarne/Storage/StorageExport.hpp" // `storage export` / `storage import`
#include "kaarne/Storage/Retry.hpp"
#include "kaarne/Storage/ToolCallStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_set>
#include <sstream>
#include <vector>

namespace kaarne
{
    namespace
    {
        // Shared by every offline admin CLI path below (--add-principal,
        // --add-workspace, --set-member, --assign-repo, --add-repo) — same
        // three-tier path resolution and ensure_schema call each one used
        // to duplicate on its own. Returns a bare message (no "kaarne --xxx:"
        // prefix) so each call site can still report which subcommand
        // failed.
        [[nodiscard]] std::expected<kaarne::Storage::Database, std::string> open_admin_database()
        {
            // The same resolution Server::create uses (a private KAARNE_HOME owns its database).
            const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
            // path_from_utf8, not the narrow constructor — see Server.cpp's
            // identical comment: database_path is
            // UTF-8, and the narrow constructor decodes via the native
            // codepage on Windows.
            std::error_code ec;
            std::filesystem::create_directories(path_from_utf8(database_path).parent_path(), ec);

            auto db = kaarne::Storage::Database::create(database_path);
            if (!db)
            {
                return std::unexpected("could not open database at \"" + database_path + "\": " + db.error().message);
            }
            // A copy before any schema step; refuses rather than migrate without one.
            if (auto copied = kaarne::Storage::backup_before_migration(*db, database_path, [&database_path] {
                    return kaarne::path_from_utf8(kaarne::Orchestrator::resolve_backup_settings(database_path).dir);
                });
                !copied)
            {
                return std::unexpected("refusing to migrate the database schema: " + copied.error().message);
            }
            if (auto schema = kaarne::Storage::ensure_schema(*db); !schema)
            {
                return std::unexpected(schema.error().message);
            }
            return std::move(*db);
        }

        // Builds the reap sweep's ONLY dependency on Kaarne's own DB (see
        // Orchestrator::ReapSessionLookup's own comment for why
        // Worktree.cpp itself stays Storage-independent): every
        // agent_session row across every workspace, fetched ONCE up
        // front (list_agent_sessions_for_workspaces with workspace_ids=
        // nullopt — "all" resolving to literally everything, matching
        // this being an offline operator CLI with no membership scope of
        // its own to filter by; include_quick=true since a quick-chat
        // session's own working_dir is a scratch dir this sweep will
        // simply never match, not a reason to exclude it and risk
        // missing a real match). The actual join (working_dir first,
        // exact working_dir match ONLY, no dir-name fallback — see
        // build_session_lookup's own
        // header comment for why) lives once in Orchestrator::
        // build_session_lookup (Worktree.hpp/.cpp) — this just maps
        // AgentSessionRow's own fields into the flat ReapSessionRecord
        // shape that function takes, so this CLI and Mcp::Server's own
        // periodic tick (Server.cpp) share the identical join logic
        // rather than each growing its own copy.
        // The flat
        // vector half of build_reap_session_lookup just below, pulled out
        // so `--list-build-candidates`' own Orchestrator::census_build_
        // budget call (which takes the raw records, same shape
        // any_running_session_for_working_dir/any_running_session_under_dir
        // already take) can share the exact same fetch-and-map step
        // rather than a second, drifting copy of it.
        [[nodiscard]] std::vector<kaarne::Orchestrator::ReapSessionRecord> build_reap_session_records(kaarne::Storage::Database& db)
        {
            auto rows = kaarne::Storage::list_agent_sessions_for_workspaces(
                db, std::nullopt, kaarne::Storage::AgentSessionFilter{.include_quick = true});

            std::vector<kaarne::Orchestrator::ReapSessionRecord> records;
            if (rows)
            {
                records.reserve(rows->size());
                for (auto& row : *rows)
                {
                    records.push_back(kaarne::Orchestrator::ReapSessionRecord{
                        .session_id = row.session_id, .status = row.status, .working_dir = row.working_dir});
                }
            }
            return records;
        }

        [[nodiscard]] kaarne::Orchestrator::ReapSessionLookup build_reap_session_lookup(kaarne::Storage::Database& db)
        {
            return kaarne::Orchestrator::build_session_lookup(build_reap_session_records(db));
        }
    } // namespace

    // `kaarne --add-principal <slug> [--admin] [--label <text>] [--workspace
    // <slug> --role <role>]` — a token is minted by the server, offline, via
    // a CLI subcommand, never through an MCP tool: a tool that mints
    // credentials is reachable by anyone already holding a credential.
    // Prints the token exactly once; there is no way to
    // recover it after this process exits (Storage::create_principal's own
    // guarantee).
    //
    // `--workspace`/`--role` are sugar over create_principal +
    // upsert_member — not a third code path: minting and membership have
    // different lifecycles (a principal is global and minted once;
    // membership is per-workspace and mutable), so `--set-member` below is
    // still how an existing principal joins a second workspace or changes
    // role. Both flags are required together, or neither: a `--workspace`
    // with no `--role` has nothing to grant, and vice versa.
    // Returns the process exit code.
    int run_add_principal(const std::vector<std::string>& args)
    {
        if (args.empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--add-principal <slug> [--admin] [--label <text>] [--workspace <slug> --role <viewer|contributor|maintainer>]")
                       << std::endl;
            return 1;
        }

        const std::string slug = args[0];
        bool is_admin = false;
        std::string label;
        std::optional<std::string> workspace_slug;
        std::optional<kaarne::Storage::Role> role;
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--admin")
            {
                is_admin = true;
            }
            else if (args[i] == "--label" && i + 1 < args.size())
            {
                label = args[++i];
            }
            else if (args[i] == "--workspace" && i + 1 < args.size())
            {
                workspace_slug = args[++i];
            }
            else if (args[i] == "--role" && i + 1 < args.size())
            {
                role = kaarne::Storage::role_from_string(args[++i]);
                if (!role)
                {
                    std::cerr << Brand::brand_command("--add-principal: unrecognized --role \"") << args[i] << "\" (expected viewer, contributor, or maintainer)"
                               << std::endl;
                    return 1;
                }
            }
            else
            {
                std::cerr << Brand::brand_command("--add-principal: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (workspace_slug.has_value() != role.has_value())
        {
            std::cerr << Brand::brand_command("--add-principal: --workspace and --role must be given together") << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--add-principal: ") << db.error() << std::endl;
            return 1;
        }

        auto minted = kaarne::Storage::create_principal(*db, slug, label, is_admin);
        if (!minted)
        {
            std::cerr << Brand::brand_command("--add-principal: ") << minted.error().message << std::endl;
            return 1;
        }

        if (workspace_slug)
        {
            // upsert_member is
            // an RW-hybrid — routed through Storage::
            // retry_on_busy instead of calling Storage directly, same BUSY-
            // retry protection every other converted call site
            // gets. WriteQueue now owns
            // its Database and spins up a real writer thread, so it can no
            // longer be constructed as a temporary, per-invocation wrapper
            // over this process's own `*db` (see WriteQueue.hpp) —
            // AdminCli is a short-lived, single-threaded process with
            // nothing else ever contending over `*db`, so retry_on_busy
            // directly is the right-sized tool, not a queue+thread.
            if (auto member = kaarne::Storage::retry_on_busy(
                    [&]() { return kaarne::Storage::upsert_member(*db, *workspace_slug, slug, *role); });
                !member)
            {
                std::cerr << Brand::brand_command("--add-principal: principal created, but granting membership failed: ") << member.error().message
                           << std::endl;
                return 1;
            }
        }

        std::cout << "Principal \"" << slug << "\" created" << (is_admin ? " (admin)" : "") << ".\n";
        if (workspace_slug)
        {
            std::cout << "Granted " << kaarne::Storage::role_to_string(*role) << " in workspace \"" << *workspace_slug << "\".\n";
        }
        std::cout << "Token (shown once). IMPORTANT: it won't be shown again. Make sure to store it securely.\n\n"
                   << "  " << minted->token << "\n\n"
                   << "Add it to your MCP client config, e.g. .mcp.json's headers:\n"
                   << "  \"Authorization\": \"Bearer " << minted->token << "\"\n";
        return 0;
    }

    // `kaarne --remove-principal <slug>` — the remediation path for a stray
    // principal: `--add-principal` run under an ambient KAARNE_PROJECT_ROOT
    // inherited from an orchestrator-launched shell mints into the LIVE db,
    // and there is no tool-layer way to get it back out.
    // Hard-deletes via Storage::delete_principal (a genuine
    // DELETE, unlike --revoke's soft revoked_at stamp — this is for
    // "this row should never have existed," not "deauthorize but keep the
    // history"). Exit 2 (not 1, like every other subcommand's arg/DB-open
    // failure above) when the name doesn't exist, so a caller can tell
    // "nothing to remove" apart from a real failure.
    int run_remove_principal(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--remove-principal <slug>") << std::endl;
            return 1;
        }
        const std::string slug = args[0];

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--remove-principal: ") << db.error() << std::endl;
            return 1;
        }

        auto removed = kaarne::Storage::delete_principal(*db, slug);
        if (!removed)
        {
            std::cerr << Brand::brand_command("--remove-principal: ") << removed.error().message << std::endl;
            return 1;
        }
        if (!*removed)
        {
            std::cerr << Brand::brand_command("--remove-principal: no principal named \"") << slug << "\"" << std::endl;
            return 2;
        }

        std::cout << "Principal \"" << slug << "\" removed (row deleted, along with any workspace membership it held).\n";
        return 0;
    }

    // `kaarne --list-principals` — thin wrapper over the pre-existing
    // Storage::list_principals (the dashboard's GET /api/principals route
    // already calls it); added alongside --remove-principal so an operator
    // has an offline way to confirm a slug is actually gone. One line per
    // principal: slug, kind (admin/member), created_at — revoked ones are
    // still listed (list_principals' own documented behavior), tagged so
    // "gone" (--remove-principal) and "revoked" (--revoke, soft) read as
    // the visibly different states they are.
    int run_list_principals(const std::vector<std::string>& args)
    {
        if (!args.empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--list-principals") << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--list-principals: ") << db.error() << std::endl;
            return 1;
        }

        auto principals = kaarne::Storage::list_principals(*db);
        if (!principals)
        {
            std::cerr << Brand::brand_command("--list-principals: ") << principals.error().message << std::endl;
            return 1;
        }

        if (principals->empty())
        {
            std::cout << "(no principals)\n";
            return 0;
        }
        for (const auto& principal : *principals)
        {
            std::cout << principal.slug << "\t" << (principal.is_admin ? "admin" : "member") << "\t" << principal.created_at
                       << (principal.revoked_at.empty() ? "" : "\t(revoked " + principal.revoked_at + ")") << "\n";
        }
        return 0;
    }

    // `kaarne --add-workspace <slug> [--label <text>]` — same offline/
    // operator CLI pattern as --add-principal.
    int run_add_workspace(const std::vector<std::string>& args)
    {
        if (args.empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--add-workspace <slug> [--label <text>]") << std::endl;
            return 1;
        }

        const std::string slug = args[0];
        std::string label;
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--label" && i + 1 < args.size())
            {
                label = args[++i];
            }
            else
            {
                std::cerr << Brand::brand_command("--add-workspace: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--add-workspace: ") << db.error() << std::endl;
            return 1;
        }

        // create_workspace is a
        // plain W site — routed through Storage::retry_on_busy instead of
        // calling Storage directly (a
        // short-lived, single-threaded CLI invocation has nothing to
        // contend over `*db`, and the WriteQueue can no longer be
        // constructed as a temporary wrapper over it -- see AdminCli.cpp's
        // earlier --add-principal comment for the full reasoning).
        auto workspace_id = kaarne::Storage::retry_on_busy([&]() { return kaarne::Storage::create_workspace(*db, slug, label); });
        if (!workspace_id)
        {
            std::cerr << Brand::brand_command("--add-workspace: ") << workspace_id.error().message << std::endl;
            return 1;
        }

        std::cout << "Workspace \"" << slug << "\" created.\n";
        return 0;
    }

    // `kaarne --set-member <workspace> <principal> --role <viewer|contributor|maintainer>`
    // — named --set-member, not --add-member, because it upserts:
    // re-running it with a different --role changes an
    // existing membership in place rather than erroring or duplicating it.
    int run_set_member(const std::vector<std::string>& args)
    {
        if (args.size() < 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-member <workspace> <principal> --role <viewer|contributor|maintainer>") << std::endl;
            return 1;
        }

        const std::string workspace_slug = args[0];
        const std::string principal_slug = args[1];
        std::optional<kaarne::Storage::Role> role;
        for (std::size_t i = 2; i < args.size(); ++i)
        {
            if (args[i] == "--role" && i + 1 < args.size())
            {
                role = kaarne::Storage::role_from_string(args[++i]);
                if (!role)
                {
                    std::cerr << Brand::brand_command("--set-member: unrecognized --role \"") << args[i] << "\" (expected viewer, contributor, or maintainer)"
                               << std::endl;
                    return 1;
                }
            }
            else
            {
                std::cerr << Brand::brand_command("--set-member: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (!role)
        {
            std::cerr << Brand::brand_command("--set-member: --role <viewer|contributor|maintainer> is required") << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--set-member: ") << db.error() << std::endl;
            return 1;
        }

        // upsert_member is an
        // RW-hybrid — routed through Storage::retry_on_busy
        // instead of calling Storage directly (reasoning: see
        // --add-principal's own comment, above).
        if (auto result = kaarne::Storage::retry_on_busy(
                [&]() { return kaarne::Storage::upsert_member(*db, workspace_slug, principal_slug, *role); });
            !result)
        {
            std::cerr << Brand::brand_command("--set-member: ") << result.error().message << std::endl;
            return 1;
        }

        std::cout << "\"" << principal_slug << "\" is now " << kaarne::Storage::role_to_string(*role) << " in workspace \"" << workspace_slug
                   << "\".\n";
        return 0;
    }

    // `kaarne --add-repo <workspace> <key>` — repo registration precedes
    // ingest: registers an empty repo row at the
    // canonical "workspace/key" root_path, already bound to `workspace`,
    // with nothing indexed yet. Distinct from --assign-repo, which moves
    // an ALREADY-indexed repo (matched by its existing root_path) into a
    // workspace — this one exists so a repo a teammate will ingest
    // remotely can be authorized (Storage::authorize_repo_target's
    // pre-existence check) before any bytes ever arrive.
    int run_add_repo(const std::vector<std::string>& args)
    {
        if (args.size() != 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--add-repo <workspace> <key>") << std::endl;
            return 1;
        }

        const std::string workspace_slug = args[0];
        const std::string repo_key = args[1];

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--add-repo: ") << db.error() << std::endl;
            return 1;
        }

        // create_repo is an
        // RW-hybrid — routed through Storage::retry_on_busy
        // instead of calling Storage directly (reasoning: see
        // --add-principal's own comment, above).
        auto repo_id = kaarne::Storage::retry_on_busy([&]() { return kaarne::Storage::create_repo(*db, workspace_slug, repo_key); });
        if (!repo_id)
        {
            std::cerr << Brand::brand_command("--add-repo: ") << repo_id.error().message << std::endl;
            return 1;
        }

        std::cout << "\"" << workspace_slug << "/" << repo_key << "\" registered.\n";
        return 0;
    }

    // `kaarne --rebind-repo-root <root_path> <new_local_root>` — the
    // repo-identity policy sets repo.local_root exactly once (ToolsIndex.cpp's `index()` handler only
    // calls Storage::set_repo_local_root when the column is still unset) —
    // deliberately, because every indexed file/symbol row is stored path-
    // relative to that root with no upward search, so silently re-rooting
    // would corrupt resolution for anything already indexed. This
    // subcommand is the explicit, operator-invoked exception for when a
    // project genuinely moves on disk: it calls the SAME
    // Storage::set_repo_local_root primitive directly, bypassing that
    // guard on purpose.
    //
    // `root_path` identifies the repo the same way --set-auto-repair's own
    // argument does (Storage::find_repo_id_by_root_path — the repo's
    // canonical "workspace_slug/repo_key" string, or a raw legacy path for
    // a legacy row); `new_local_root` is the new filesystem path.
    //
    // Deliberately scoped down from a full content migration: no table
    // referencing repo_id or file_id (file, file_state, and ~8 more —
    // grepped across Schema.cpp, none ON DELETE CASCADE) is touched here,
    // and nothing in this codebase clears or migrates a repo's existing
    // indexed rows. Content indexed under the OLD root is left in place —
    // stale (its stored paths no longer resolve under the new root) but
    // not deleted or corrupted. Re-running `index`/`index_directory`
    // against the new root adds/updates rows going forward; cleaning up
    // the stale old-root rows is a separate, not-yet-built operation, and
    // this command says so out loud rather than pretending to have done it.
    int run_rebind_repo_root(const std::vector<std::string>& args)
    {
        if (args.size() != 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--rebind-repo-root <root_path> <new_local_root>") << std::endl;
            return 1;
        }

        const std::string root_path = args[0];
        const std::string new_local_root = args[1];

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--rebind-repo-root: ") << db.error() << std::endl;
            return 1;
        }

        auto repo_id = kaarne::Storage::find_repo_id_by_root_path(*db, root_path);
        if (!repo_id)
        {
            std::cerr << Brand::brand_command("--rebind-repo-root: ") << repo_id.error().message << std::endl;
            return 1;
        }
        if (!repo_id->has_value())
        {
            std::cerr << Brand::brand_command("--rebind-repo-root: no repo with root_path \"") << root_path << "\"" << std::endl;
            return 1;
        }

        auto old_local_root = kaarne::Storage::repo_local_root(*db, **repo_id);
        if (!old_local_root)
        {
            std::cerr << Brand::brand_command("--rebind-repo-root: ") << old_local_root.error().message << std::endl;
            return 1;
        }

        if (auto result = kaarne::Storage::set_repo_local_root(*db, **repo_id, new_local_root); !result)
        {
            std::cerr << Brand::brand_command("--rebind-repo-root: ") << result.error().message << std::endl;
            return 1;
        }

        std::cout << "\"" << root_path << "\" local_root rebound";
        if (old_local_root->has_value())
        {
            std::cout << " from \"" << **old_local_root << "\"";
        }
        std::cout << " to \"" << new_local_root << "\".\n"
                   << "WARNING: content already indexed under the previous root is NOT migrated or cleared -- "
                      "its stored paths are now stale. Re-run `index`/`index_directory` against the new root to "
                      "pick up current content; cleaning up the stale old-root rows is a separate operation this "
                      "command does not perform.\n";
        return 0;
    }

    // `--default-brief-ref <ref|none>` on add/edit-agent-profile: "none"
    // clears the field; anything else must name a brief the COMMITTED
    // registry (`<primary root>/.kaarne/briefs/<ref>.md`: the exact lookup
    // orchestrator launch uses) holds right now -- an unknown or malformed
    // ref is refused at save time (exit 1) rather than at some later launch.
    // Returns the value to store ("" = none) or an error message.
    std::expected<std::string, std::string> resolve_default_brief_ref_flag(const std::string& value)
    {
        if (value == "none")
        {
            return std::string{};
        }
        const auto root = kaarne::Mcp::Tools::resolve_brief_lookup_root(
            kaarne::own_repo_root_env(
                kaarne::brand_env("REPO_ROOT"), kaarne::brand_env("PROJECT_ROOT"),
                kaarne::getenv_string("CLAUDE_PROJECT_DIR")),
            std::filesystem::current_path());
        auto expanded = kaarne::Mcp::Tools::expand_brief_ref(root, value);
        if (!expanded)
        {
            return std::unexpected(expanded.error());
        }
        return expanded->ref;
    }

    // `kaarne --add-agent-profile <workspace> <name> --role <category>
    // [--allowed-tools <comma,separated,tool,names>] [--endpoint <id>]
    // [--model <id>] [--effort <level>] [--permission-mode <mode>]
    // [--system-prompt <text>] [--can-delegate on|off]`. Calls the SAME
    // application-level `Storage::create_agent_profile` the Settings
    // roster editor's own `POST /api/workspaces/:slug/agent-profiles`
    // route calls (ApiRoutes.cpp) — this CLI path exists purely so an
    // admin (or this one-off provisioning step) can seed/edit roster rows
    // offline, without a browser session or an admin bearer token, same
    // reasoning as every other --add-* subcommand above:
    // an application-level mutation, never raw SQL against
    // agent_profile. `--role` here is the profile's own CATEGORY field
    // (board badge/grouping, e.g. several differently-named profiles can
    // share role="scout") — distinct from `<name>`, the unique roster
    // label a launch's own `role=` argument matches against
    // (AgentProfileStore.hpp; ToolsOrchestrator.cpp's identical
    // `role_name` comment flags the same naming overlap as a pre-existing,
    // not newly-introduced, wart). `--can-delegate` exempts a session
    // launched under this profile from orchestrator(action="launch")'s own
    // depth-refusal (ToolsOrchestrator.cpp) — omitted/off preserves
    // today's behavior, unchanged for every pre-existing profile.
    // `--can-notify-users` gates session(action=
    // "notify") the same way — omitted/off means this profile's own
    // sessions get a clean refusal if they ever call it; there is no
    // schema-level seeding anywhere in this codebase (see AgentProfileStore
    // .cpp's own row_from_statement/create_agent_profile — no fixture rows
    // are ever inserted by a migration), so flipping it on for the roster's
    // "Overseer" profile specifically is an operator action via THIS flag
    // (or --edit-agent-profile below for an already-provisioned one), not
    // something this binary does automatically on startup.
    int run_add_agent_profile(const std::vector<std::string>& args)
    {
        if (args.size() < 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--add-agent-profile <workspace> <name> --role <category> "
                          "[--allowed-tools <comma,separated,tool,names>] [--endpoint <id>] [--model <id>] "
                          "[--effort <level>] [--permission-mode <mode>] [--system-prompt <text>] "
                          "[--can-delegate on|off] [--can-notify-users on|off] "
                          "[--can-build-primary-checkout on|off] [--can-read-all-transcripts on|off] "
                          "[--can-view-processes on|off] [--can-launch-metered on|off] [--default-brief-ref <ref|none>]")
                       << std::endl;
            return 1;
        }

        const std::string workspace_slug = args[0];
        kaarne::Storage::AgentProfileDraft draft;
        draft.name = args[1];
        std::string allowed_tools_csv;
        for (std::size_t i = 2; i < args.size(); ++i)
        {
            if (args[i] == "--role" && i + 1 < args.size())
            {
                draft.role = args[++i];
            }
            else if (args[i] == "--endpoint" && i + 1 < args.size())
            {
                draft.endpoint_id = args[++i];
            }
            else if (args[i] == "--model" && i + 1 < args.size())
            {
                draft.model = args[++i];
            }
            else if (args[i] == "--effort" && i + 1 < args.size())
            {
                draft.effort = args[++i];
            }
            else if (args[i] == "--permission-mode" && i + 1 < args.size())
            {
                draft.permission_mode = args[++i];
            }
            else if (args[i] == "--system-prompt" && i + 1 < args.size())
            {
                draft.system_prompt_append = args[++i];
            }
            else if (args[i] == "--allowed-tools" && i + 1 < args.size())
            {
                allowed_tools_csv = args[++i];
            }
            else if (args[i] == "--can-delegate" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--add-agent-profile: --can-delegate must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                draft.can_delegate = (value == "on");
            }
            else if (args[i] == "--can-notify-users" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--add-agent-profile: --can-notify-users must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                draft.can_notify_users = (value == "on");
            }
            else if (args[i] == "--can-build-primary-checkout" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--add-agent-profile: --can-build-primary-checkout must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                draft.can_build_primary_checkout = (value == "on");
            }
            else if (args[i] == "--can-read-all-transcripts" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--add-agent-profile: --can-read-all-transcripts must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                // The first named
                // bit in capability_flags (Storage::
                // kCapabilityReadAllTranscripts), not its own boolean
                // column; see AgentProfileStore.hpp's AgentProfileCapability
                // enum for the full reasoning.
                if (value == "on")
                {
                    draft.capability_flags |= kaarne::Storage::kCapabilityReadAllTranscripts;
                }
                else
                {
                    draft.capability_flags &= ~kaarne::Storage::kCapabilityReadAllTranscripts;
                }
            }
            else if (args[i] == "--can-view-processes" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--add-agent-profile: --can-view-processes must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                // Same shape as --can-read-all-transcripts just
                // above, second named bit (Storage::kCapabilityViewProcesses,
                // AgentProfileStore.hpp); a fresh draft's capability_flags
                // starts at 0 so setting/clearing this bit directly is safe.
                if (value == "on")
                {
                    draft.capability_flags |= kaarne::Storage::kCapabilityViewProcesses;
                }
                else
                {
                    draft.capability_flags &= ~kaarne::Storage::kCapabilityViewProcesses;
                }
            }
            else if (args[i] == "--can-launch-metered" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--add-agent-profile: --can-launch-metered must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                // The metered-launch bit
                // (Storage::kCapabilityLaunchMetered), same shape as above.
                if (value == "on")
                {
                    draft.capability_flags |= kaarne::Storage::kCapabilityLaunchMetered;
                }
                else
                {
                    draft.capability_flags &= ~kaarne::Storage::kCapabilityLaunchMetered;
                }
            }
            else if (args[i] == "--default-brief-ref" && i + 1 < args.size())
            {
                auto resolved = resolve_default_brief_ref_flag(args[++i]);
                if (!resolved)
                {
                    std::cerr << Brand::brand_command("--add-agent-profile: --default-brief-ref: ") << resolved.error() << std::endl;
                    return 1;
                }
                draft.default_brief_ref = *resolved;
            }
            else
            {
                std::cerr << Brand::brand_command("--add-agent-profile: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (draft.role.empty())
        {
            std::cerr << Brand::brand_command("--add-agent-profile: --role <category> is required") << std::endl;
            return 1;
        }
        if (!allowed_tools_csv.empty())
        {
            nlohmann::json tools = nlohmann::json::array();
            std::size_t start = 0;
            while (start <= allowed_tools_csv.size())
            {
                const auto comma = allowed_tools_csv.find(',', start);
                const std::string tool = allowed_tools_csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!tool.empty())
                {
                    tools.push_back(tool);
                }
                if (comma == std::string::npos)
                {
                    break;
                }
                start = comma + 1;
            }
            draft.allowed_tools_json = tools.dump();
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--add-agent-profile: ") << db.error() << std::endl;
            return 1;
        }

        auto workspace_id = kaarne::Storage::find_workspace_id(*db, workspace_slug);
        if (!workspace_id)
        {
            std::cerr << Brand::brand_command("--add-agent-profile: ") << workspace_id.error().message << std::endl;
            return 1;
        }
        if (!workspace_id->has_value())
        {
            std::cerr << Brand::brand_command("--add-agent-profile: no workspace \"") << workspace_slug << "\"" << std::endl;
            return 1;
        }

        // Storage::retry_on_busy
        // lives in Storage (kaarne_core), not Mcp, specifically so a
        // standalone CLI process like this one can reuse it too — the same
        // BUSY-retry every kaarned write site now gets via
        // WriteQueue, at no cost (this process has no concurrent writer of
        // its own to serialize against).
        // WriteQueue itself now owns a Database outright and spins up a
        // real writer thread, so it's no longer the right tool for a
        // single, short-lived CLI statement like this one -- see
        // --add-principal's own comment, above, for the full reasoning.
        auto profile_id = kaarne::Storage::retry_on_busy([&]() {
            return kaarne::Storage::create_agent_profile(*db, **workspace_id, draft, kaarne::Storage::AgentProfileProvenance{});
        });
        if (!profile_id)
        {
            std::cerr << Brand::brand_command("--add-agent-profile: ") << profile_id.error().message << std::endl;
            return 1;
        }

        std::cout << "Agent profile \"" << draft.name << "\" (role \"" << draft.role << "\") created in workspace \"" << workspace_slug
                   << "\".\n";
        return 0;
    }

    // `kaarne --edit-agent-profile <workspace> <name> [--role <category>]
    // [--endpoint <id>] [--model <id>] [--effort <level>]
    // [--permission-mode <mode>] [--system-prompt <text>]
    // [--allowed-tools <comma,separated,tool,names>] [--can-delegate on|off]`
    // — --add-agent-profile's own
    // twin for an ALREADY-provisioned roster row: resolves <name> within
    // <workspace> via find_agent_profile_by_name, then applies whichever
    // flags were actually passed through the SAME application-level
    // Storage::update_agent_profile the Settings roster editor's own PATCH
    // route calls (ApiRoutes.cpp) — sparse update, unset fields left
    // untouched, never raw SQL. It exists
    // because --add-agent-profile alone can only CREATE (UNIQUE(workspace_
    // id, name) refuses re-adding an existing name), and flipping a single
    // flag like can_delegate on an already-seeded profile (e.g. an
    // "Overseer" role provisioned earlier) has no other offline path.
    int run_edit_agent_profile(const std::vector<std::string>& args)
    {
        if (args.size() < 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--edit-agent-profile <workspace> <name> [--role <category>] "
                          "[--endpoint <id>] [--model <id>] [--effort <level>] [--permission-mode <mode>] "
                          "[--system-prompt <text>] [--allowed-tools <comma,separated,tool,names>] "
                          "[--can-delegate on|off] [--can-notify-users on|off] "
                          "[--can-build-primary-checkout on|off] [--can-read-all-transcripts on|off] "
                          "[--can-view-processes on|off] [--can-launch-metered on|off] [--default-brief-ref <ref|none>]")
                       << std::endl;
            return 1;
        }

        const std::string workspace_slug = args[0];
        const std::string name = args[1];
        kaarne::Storage::AgentProfileUpdate update;
        std::optional<std::string> allowed_tools_csv;
        // AgentProfileUpdate::capability_flags is a whole-value replace of
        // the bitmask column (same "sparse at the field level, not the
        // bit level" shape update_agent_profile's own value_or(current...)
        // gives every field) -- so a single --can-read-all-transcripts
        // flag can't be turned straight into update.capability_flags yet;
        // it needs the profile's CURRENT capability_flags (fetched below,
        // once <name> resolves to a real row) merged in first, or a
        // second `on --can-read-all-transcripts off` this same session
        // would silently clobber every OTHER bit the profile happens to
        // carry. Captured here, applied after `found` below.
        std::optional<bool> want_can_read_all_transcripts;
        // Same deferred-merge
        // reasoning as want_can_read_all_transcripts just above, second bit
        // (Storage::kCapabilityViewProcesses).
        std::optional<bool> want_can_view_processes;
        // Same deferred merge, the
        // metered-launch bit (Storage::kCapabilityLaunchMetered).
        std::optional<bool> want_can_launch_metered;
        for (std::size_t i = 2; i < args.size(); ++i)
        {
            if (args[i] == "--role" && i + 1 < args.size())
            {
                update.role = args[++i];
            }
            else if (args[i] == "--endpoint" && i + 1 < args.size())
            {
                update.endpoint_id = args[++i];
            }
            else if (args[i] == "--model" && i + 1 < args.size())
            {
                update.model = args[++i];
            }
            else if (args[i] == "--effort" && i + 1 < args.size())
            {
                update.effort = args[++i];
            }
            else if (args[i] == "--permission-mode" && i + 1 < args.size())
            {
                update.permission_mode = args[++i];
            }
            else if (args[i] == "--system-prompt" && i + 1 < args.size())
            {
                update.system_prompt_append = args[++i];
            }
            else if (args[i] == "--allowed-tools" && i + 1 < args.size())
            {
                allowed_tools_csv = args[++i];
            }
            else if (args[i] == "--can-delegate" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--edit-agent-profile: --can-delegate must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                update.can_delegate = (value == "on");
            }
            else if (args[i] == "--can-notify-users" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--edit-agent-profile: --can-notify-users must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                update.can_notify_users = (value == "on");
            }
            else if (args[i] == "--can-build-primary-checkout" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--edit-agent-profile: --can-build-primary-checkout must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                update.can_build_primary_checkout = (value == "on");
            }
            else if (args[i] == "--can-read-all-transcripts" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--edit-agent-profile: --can-read-all-transcripts must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                want_can_read_all_transcripts = (value == "on");
            }
            else if (args[i] == "--can-view-processes" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--edit-agent-profile: --can-view-processes must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                want_can_view_processes = (value == "on");
            }
            else if (args[i] == "--can-launch-metered" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "on" && value != "off")
                {
                    std::cerr << Brand::brand_command("--edit-agent-profile: --can-launch-metered must be \"on\" or \"off\"") << std::endl;
                    return 1;
                }
                want_can_launch_metered = (value == "on");
            }
            else if (args[i] == "--default-brief-ref" && i + 1 < args.size())
            {
                auto resolved = resolve_default_brief_ref_flag(args[++i]);
                if (!resolved)
                {
                    std::cerr << Brand::brand_command("--edit-agent-profile: --default-brief-ref: ") << resolved.error() << std::endl;
                    return 1;
                }
                update.default_brief_ref = *resolved;
            }
            else
            {
                std::cerr << Brand::brand_command("--edit-agent-profile: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (allowed_tools_csv)
        {
            nlohmann::json tools = nlohmann::json::array();
            std::size_t start = 0;
            while (start <= allowed_tools_csv->size())
            {
                const auto comma = allowed_tools_csv->find(',', start);
                const std::string tool =
                    allowed_tools_csv->substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!tool.empty())
                {
                    tools.push_back(tool);
                }
                if (comma == std::string::npos)
                {
                    break;
                }
                start = comma + 1;
            }
            update.allowed_tools_json = tools.dump();
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--edit-agent-profile: ") << db.error() << std::endl;
            return 1;
        }

        auto workspace_id = kaarne::Storage::find_workspace_id(*db, workspace_slug);
        if (!workspace_id)
        {
            std::cerr << Brand::brand_command("--edit-agent-profile: ") << workspace_id.error().message << std::endl;
            return 1;
        }
        if (!workspace_id->has_value())
        {
            std::cerr << Brand::brand_command("--edit-agent-profile: no workspace \"") << workspace_slug << "\"" << std::endl;
            return 1;
        }

        auto found = kaarne::Storage::find_agent_profile_by_name(*db, **workspace_id, name);
        if (!found)
        {
            std::cerr << Brand::brand_command("--edit-agent-profile: ") << found.error().message << std::endl;
            return 1;
        }
        if (!found->has_value())
        {
            std::cerr << Brand::brand_command("--edit-agent-profile: no profile named \"") << name << "\" in workspace \"" << workspace_slug << "\""
                       << std::endl;
            return 1;
        }

        // merge the one bit this
        // flag toggles into the profile's CURRENT capability_flags (see
        // want_can_read_all_transcripts's own comment, above, for why a
        // whole-value replace would be wrong here) now that `found` gives
        // us that current value.
        if (want_can_read_all_transcripts || want_can_view_processes || want_can_launch_metered)
        {
            std::int64_t merged = found->value().capability_flags;
            if (want_can_read_all_transcripts)
            {
                if (*want_can_read_all_transcripts)
                {
                    merged |= kaarne::Storage::kCapabilityReadAllTranscripts;
                }
                else
                {
                    merged &= ~kaarne::Storage::kCapabilityReadAllTranscripts;
                }
            }
            if (want_can_view_processes)
            {
                if (*want_can_view_processes)
                {
                    merged |= kaarne::Storage::kCapabilityViewProcesses;
                }
                else
                {
                    merged &= ~kaarne::Storage::kCapabilityViewProcesses;
                }
            }
            if (want_can_launch_metered)
            {
                if (*want_can_launch_metered)
                {
                    merged |= kaarne::Storage::kCapabilityLaunchMetered;
                }
                else
                {
                    merged &= ~kaarne::Storage::kCapabilityLaunchMetered;
                }
            }
            update.capability_flags = merged;
        }

        // Same Storage::retry_on_busy reasoning as --add-agent-profile's own
        // comment, above.
        auto applied = kaarne::Storage::retry_on_busy([&profile_id = found->value().profile_id, &workspace_id, &update, &db]() {
            return kaarne::Storage::update_agent_profile(*db, profile_id, **workspace_id, update);
        });
        if (!applied)
        {
            std::cerr << Brand::brand_command("--edit-agent-profile: ") << applied.error().message << std::endl;
            return 1;
        }

        std::cout << "Agent profile \"" << name << "\" updated in workspace \"" << workspace_slug << "\".\n";
        return 0;
    }

    // Backup design: a `VACUUM INTO` snapshot (safe
    // against a live WAL, produces a compact single-file copy) plus a
    // memory-export JSON alongside, belt-and-suspenders for the one table
    // a schema change can't regenerate (symbols come back from
    // re-indexing; memories don't). The memory-export JSON reuses the
    // exact field shape the `memory` tool's action="export" already
    // returns (memoryId/kind/scope/title/body/createdAt/source/
    // supersededBy/links/authorId/repoId/workspaceId/visibility) —
    // duplicated here rather than shared, since Storage:: stays
    // deliberately JSON-free (the include policy's one JSON boundary is
    // Mcp/JsonRpc.hpp) and this file already depends on nlohmann_json via
    // kaarne_mcp regardless.
    //
    // LIMITATION, matching MemoryRecord's own documented one: the JSON
    // export's author/repo/workspace ids are real foreign keys, so it
    // only round-trips losslessly back into THIS SAME database (via the
    // `memory` tool's action="import") — restoring the .db snapshot
    // itself is the full-fidelity path; the JSON is the same-database
    // belt, not a portable cross-database export.
    //
    // Split from run_backup (below) specifically so a restore test ("backup
    // designs that were never restored are folklore") can call this
    // directly against an injected temp Database
    // and a real `--workspace`-free path, instead of needing
    // KAARNE_PROJECT_ROOT env-var plumbing just to exercise it.
    // `timestamp` is a caller-supplied parameter rather than computed
    // in here for the same testability reason — a test wants a
    // deterministic, collision-free filename, not "whatever second this
    // ran in."
    std::expected<void, std::string> backup_database(kaarne::Storage::Database& db, const std::string& backup_dir, std::string_view timestamp)
    {
        std::error_code mkdir_ec;
        std::filesystem::create_directories(kaarne::path_from_utf8(backup_dir), mkdir_ec);
        if (mkdir_ec)
        {
            return std::unexpected("could not create \"" + backup_dir + "\": " + mkdir_ec.message());
        }

        const std::string snapshot_path = kaarne::utf8_string(kaarne::path_from_utf8(backup_dir) / ("kaarne-" + std::string(timestamp) + ".db"));
        // The escaped VACUUM INTO
        // statement lives in Storage::vacuum_into now (same text, same error).
        if (auto vacuumed = kaarne::Storage::vacuum_into(db, snapshot_path); !vacuumed)
        {
            return std::unexpected("VACUUM INTO failed: " + vacuumed.error().message);
        }
        std::cout << "Database snapshot: " << snapshot_path << "\n";

        auto records = kaarne::Storage::export_memories(db);
        if (!records)
        {
            return std::unexpected(
                "database snapshot succeeded, but exporting memories failed: " + records.error().message +
                " (the .db snapshot above is still a complete, restorable backup on its own)");
        }

        nlohmann::json memories_json = nlohmann::json::array();
        for (const auto& record : *records)
        {
            nlohmann::json links_json = nlohmann::json::array();
            for (const auto& link : record.links)
            {
                links_json.push_back(nlohmann::json{
                    {"targetKind", link.target_kind},
                    {"targetId", link.target_id},
                    {"relation", link.relation},
                });
            }
            memories_json.push_back(nlohmann::json{
                {"memoryId", record.memory_id},
                {"kind", record.kind},
                {"scope", record.scope},
                {"title", record.title},
                {"body", record.body},
                {"createdAt", record.created_at},
                {"source", record.source},
                {"supersededBy", record.superseded_by ? nlohmann::json(*record.superseded_by) : nlohmann::json(nullptr)},
                {"links", links_json},
                {"authorId", record.author_id ? nlohmann::json(*record.author_id) : nlohmann::json(nullptr)},
                {"repoId", record.repo_id ? nlohmann::json(*record.repo_id) : nlohmann::json(nullptr)},
                {"workspaceId", record.workspace_id ? nlohmann::json(*record.workspace_id) : nlohmann::json(nullptr)},
                {"visibility", record.visibility},
            });
        }

        const std::string memories_path =
            kaarne::utf8_string(kaarne::path_from_utf8(backup_dir) / ("kaarne-" + std::string(timestamp) + "-memories.json"));
        std::ofstream out(kaarne::path_from_utf8(memories_path), std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return std::unexpected(
                "database snapshot succeeded, but could not write " + memories_path +
                " (the .db snapshot above is still a complete, restorable backup on its own)");
        }
        out << nlohmann::json{{"count", records->size()}, {"memories", memories_json}}.dump(2) << "\n";
        std::cout << "Memory export (" << records->size() << " row(s), same-database restore only — see this function's own limitation note): "
                   << memories_path << "\n";

        return {};
    }

    // `kaarne --set-auto-repair <workspace_slug/repo_key> <on|off>` — the
    // per-repo auto-repair toggle, deliberately CLI-config rather than an
    // MCP action ("not an action — a boolean the heartbeat reads"). Off
    // by default everywhere; the dogfood journal decides when a repo has
    // earned automatic repair.
    // `kaarne --check-profile-parity
    // <workspace> <rosterA> <rosterB>` -- every P field of the two entries'
    // current policy revisions (category, capability bits, delegation depth,
    // allowed tools, instructions, default brief, permission ceiling) plus each
    // variant's permission mode against its ceiling. Exit 0 = at parity, 2 =
    // a difference (each printed), 1 = a usage/lookup error. Read-only.
    int run_check_profile_parity(const std::vector<std::string>& args)
    {
        if (args.size() != 3)
        {
            std::cerr << "usage: " + Brand::brand_command("--check-profile-parity <workspace> <roster name A> <roster name B>") << std::endl;
            return 1;
        }
        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--check-profile-parity: ") << db.error() << std::endl;
            return 1;
        }
        auto workspace_id = kaarne::Storage::find_workspace_id(*db, args[0]);
        if (!workspace_id)
        {
            std::cerr << Brand::brand_command("--check-profile-parity: ") << workspace_id.error().message << std::endl;
            return 1;
        }
        if (!workspace_id->has_value())
        {
            std::cerr << Brand::brand_command("--check-profile-parity: no workspace \"") << args[0] << "\"" << std::endl;
            return 1;
        }
        auto report = kaarne::Storage::check_profile_parity(*db, **workspace_id, args[1], args[2]);
        if (!report)
        {
            std::cerr << Brand::brand_command("--check-profile-parity: ") << report.error().message << std::endl;
            return 1;
        }
        if (!report->a_found || !report->b_found)
        {
            std::cerr << Brand::brand_command("--check-profile-parity: no roster entry \"") << (report->a_found ? args[2] : args[1]) << "\" in workspace \""
                      << args[0] << "\"" << std::endl;
            return 1;
        }
        for (const auto& note : report->notes)
        {
            std::cout << "  " << note << std::endl;
        }
        if (report->differences.empty())
        {
            std::cout << "parity: \"" << args[1] << "\" and \"" << args[2] << "\" carry the same role policy fields" << std::endl;
            return 0;
        }
        for (const auto& difference : report->differences)
        {
            std::cout << "DIFFERENT: " << difference << std::endl;
        }
        return 2;
    }

    // ---- `kaarne --export-profiles` / `kaarne --import-profiles` -------------
    // A roster travels between installs as plain files: one <name>.json per
    // profile (every AgentProfileStore field plus its policy/variant facts) and
    // a roster.json listing the policies. NEVER written: a token, a credential,
    // an endpoint URL -- an endpoint travels by its NAME (the label) and is
    // re-resolved on import (blank + a warning when this install has no such
    // endpoint). Raw text (system_prompt_append, ...) is stored verbatim: macros
    // are expanded at spawn (prompt macros), never here. JSON lives in this file
    // only -- Storage stays JSON-free (AgentProfileStore.hpp). Both flags go
    // through the same application-level Storage calls the roster API uses,
    // never raw SQL; an import is ONE transaction (all or nothing) and
    // --dry-run reads only.
    namespace
    {
        // ---- save-time macro lint ------------------------------------------
        // One place that knows which scopes a kind of text may use and how a
        // finding reads. Role text is system-channel text: every non-prompt
        // scope (a prompt-only macro such as task_title is refused there). A
        // brief travels in the launch prompt: the prompt scope is allowed too.
        namespace PM = kaarne::Orchestrator::PromptMacros;
        constexpr PM::Scope kRoleTextScopes = PM::Scope::install | PM::Scope::spawn | PM::Scope::origin;
        constexpr PM::Scope kBriefTextScopes = kRoleTextScopes | PM::Scope::prompt;

        struct MacroFinding
        {
            bool error = false;
            std::string text; // "line N: <message>"
        };

        [[nodiscard]] std::vector<MacroFinding> lint_macro_text(std::string_view text, PM::Scope allowed, PM::Channel channel)
        {
            std::vector<MacroFinding> findings;
            for (const auto& issue : PM::lint_prompt_macros(text, allowed, channel))
            {
                findings.push_back(MacroFinding{.error = issue.severity == PM::LintSeverity::error,
                    .text = "line " + std::to_string(issue.line) + ": " + issue.message});
            }
            return findings;
        }

        constexpr const char* kProfileStringKeys[] = {"name", "role", "endpoint_id", "model", "effort", "permission_mode",
            "system_prompt_append", "allowed_tools_json", "context_mode", "default_brief_ref", "instruction_mode", "harness",
            "policyKey", "variantKey", "suggestedModel"};
        constexpr const char* kProfileIntKeys[] = {"max_delegation_depth", "capability_flags", "context_threshold_tokens",
            "run_max_turns", "run_max_minutes", "run_max_tokens_w", "idle_sleep_minutes"};
        constexpr const char* kProfileBoolKeys[] = {"can_delegate", "can_notify_users", "enable_permission_prompts",
            "can_build_primary_checkout", "isDefaultVariant", "variantEnabled", "variantApproved"};
        constexpr const char* kRosterTopKeys[] = {"format", "version", "policies"};
        constexpr const char* kRosterPolicyKeys[] = {"policyKey", "displayName", "category", "gateBearing", "permissionCeiling"};
        constexpr const char* kRosterFileName = "roster.json";
        constexpr const char* kRosterFormat = "kaarne-profile-roster"; // what --export-profiles writes and the only name it reads

        template <std::size_t N>
        [[nodiscard]] bool in_list(const char* const (&list)[N], const std::string& key)
        {
            for (const char* k : list)
            {
                if (key == k)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] std::string lower_ascii(std::string s)
        {
            for (char& c : s)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return s;
        }

        // A key that looks like it carries a secret. Deliberately about the KEY
        // (a value cannot be classified), and careful not to flag the real
        // field "context_threshold_tokens".
        [[nodiscard]] bool looks_like_secret_key(const std::string& key)
        {
            std::string k;
            for (char c : lower_ascii(key))
            {
                if (c != '_' && c != '-' && c != ' ' && c != '.')
                {
                    k += c;
                }
            }
            for (const char* needle : {"secret", "password", "passwd", "passphrase", "credential", "apikey", "privatekey",
                     "accesskey", "authorization", "bearer", "cookie", "sessionkey"})
            {
                if (k.find(needle) != std::string::npos)
                {
                    return true;
                }
            }
            return k == "pwd" || k == "auth" || (k.size() >= 5 && k.compare(k.size() - 5, 5, "token") == 0);
        }

        void collect_secret_keys(const nlohmann::json& value, std::vector<std::string>& out)
        {
            if (value.is_object())
            {
                for (auto it = value.begin(); it != value.end(); ++it)
                {
                    if (looks_like_secret_key(it.key()))
                    {
                        out.push_back(it.key());
                    }
                    collect_secret_keys(it.value(), out);
                }
            }
            else if (value.is_array())
            {
                for (const auto& element : value)
                {
                    collect_secret_keys(element, out);
                }
            }
        }

        [[nodiscard]] std::string join_list(const std::vector<std::string>& items)
        {
            std::string out;
            for (const auto& item : items)
            {
                out += (out.empty() ? "" : ", ") + item;
            }
            return out;
        }

        [[nodiscard]] std::string clip(const std::string& s)
        {
            std::string one;
            for (char c : s)
            {
                one += (c == '\n' || c == '\r') ? ' ' : c;
            }
            return one.size() > 60 ? one.substr(0, 57) + "..." : one;
        }

        // The file-name stem for a profile name: characters Windows (or a path)
        // cannot hold become '_'; a reserved device name or an empty result is
        // prefixed. Uniqueness is the caller's.
        [[nodiscard]] std::string safe_file_stem(const std::string& name)
        {
            std::string out;
            for (unsigned char c : name)
            {
                out += (c < 0x20 || std::string_view("<>:\"/\\|?*").find(static_cast<char>(c)) != std::string_view::npos)
                    ? '_'
                    : static_cast<char>(c);
            }
            while (!out.empty() && (out.back() == '.' || out.back() == ' '))
            {
                out.pop_back();
            }
            const std::string l = lower_ascii(out);
            if (out.empty() || l == "con" || l == "prn" || l == "aux" || l == "nul" || l == "com1" || l == "lpt1")
            {
                out = "_" + out;
            }
            return out;
        }

        [[nodiscard]] std::expected<void, std::string> write_text_file(const std::filesystem::path& path, const std::string& body)
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return std::unexpected("could not write " + utf8_string(path));
            }
            out << body;
            out.close();
            if (!out)
            {
                return std::unexpected("could not write " + utf8_string(path));
            }
            return {};
        }

        [[nodiscard]] bool policy_is_gate_bearing(const std::string& policy_key)
        {
            for (const char* harness : {"claude_code", "codex"})
            {
                if ((kaarne::Orchestrator::policy_gate_capabilities(policy_key, harness) & kaarne::Orchestrator::kGateBearingCapabilities) != 0)
                {
                    return true;
                }
            }
            return false;
        }

        struct WorkspaceHandle
        {
            kaarne::Storage::Database db;
            std::int64_t id = 0;
        };

        [[nodiscard]] std::expected<WorkspaceHandle, std::string> open_workspace(const std::string& slug)
        {
            auto db = open_admin_database();
            if (!db)
            {
                return std::unexpected(db.error());
            }
            auto workspace_id = kaarne::Storage::find_workspace_id(*db, slug);
            if (!workspace_id)
            {
                return std::unexpected(workspace_id.error().message);
            }
            if (!workspace_id->has_value())
            {
                return std::unexpected("no workspace \"" + slug + "\"");
            }
            return WorkspaceHandle{.db = std::move(*db), .id = **workspace_id};
        }

        // ---- import: parsed file model -------------------------------------
        struct ImportedProfile
        {
            std::string file; // display path
            kaarne::Storage::AgentProfileDraft draft;
            std::string endpoint_name;     // the file's endpoint_id: a NAME
            std::set<std::string> present; // keys the file carried
            std::string policy_key;
            std::string variant_key;
            // An author's advisory model for this role.
            // Parsed and validated, then IGNORED -- never written to the row's
            // `model` (blank = the endpoint default). Kept only so an export
            // into the directory the file came from can write it back.
            std::string suggested_model;
            bool is_default = true;
            bool variant_enabled = true;
            // lint warnings on system_prompt_append (errors refuse the file).
            std::vector<std::string> macro_warnings;
        };

        struct ImportedPolicy
        {
            std::string policy_key;
            std::string display_name;
            std::string permission_ceiling;
        };

        [[nodiscard]] std::expected<nlohmann::json, std::string> read_json_file(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::unexpected("cannot read " + utf8_string(path));
            }
            std::stringstream buffer;
            buffer << in.rdbuf();
            std::string text = buffer.str();
            if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB &&
                static_cast<unsigned char>(text[2]) == 0xBF)
            {
                text.erase(0, 3);
            }
            auto parsed = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
            if (parsed.is_discarded())
            {
                return std::unexpected("malformed JSON in " + utf8_string(path));
            }
            if (!parsed.is_object())
            {
                return std::unexpected("not a JSON object: " + utf8_string(path));
            }
            return parsed;
        }

        // Validates one profile file and fills `out`. Returns the refusals
        // (empty = fine).
        [[nodiscard]] std::vector<std::string> parse_profile_file(
            const std::string& display, const nlohmann::json& file, ImportedProfile& out)
        {
            std::vector<std::string> problems;
            std::vector<std::string> secrets;
            collect_secret_keys(file, secrets);
            if (!secrets.empty())
            {
                problems.push_back(display + ": refused -- secret-looking key(s): " + join_list(secrets) +
                    " (an export never carries a token or credential; remove them)");
                return problems;
            }
            std::vector<std::string> unknown;
            for (auto it = file.begin(); it != file.end(); ++it)
            {
                const std::string& key = it.key();
                if (!in_list(kProfileStringKeys, key) && !in_list(kProfileIntKeys, key) && !in_list(kProfileBoolKeys, key))
                {
                    unknown.push_back(key);
                }
                else
                {
                    out.present.insert(key);
                }
            }
            if (!unknown.empty())
            {
                problems.push_back(display + ": refused -- unknown field(s): " + join_list(unknown));
                return problems;
            }
            out.file = display;
            auto str = [&](const char* key, std::string& dest) {
                if (!file.contains(key))
                {
                    return;
                }
                const auto& v = file.at(key);
                if (v.is_string())
                {
                    dest = v.get<std::string>();
                }
                else if (v.is_null() && std::string(key) != "name" && std::string(key) != "role")
                {
                    dest.clear();
                }
                else if (std::string(key) == "allowed_tools_json" && v.is_array())
                {
                    dest = v.dump();
                }
                else
                {
                    problems.push_back(display + ": field \"" + key + "\" must be a string");
                }
            };
            auto integer = [&](const char* key, std::int64_t& dest) {
                if (!file.contains(key))
                {
                    return;
                }
                if (file.at(key).is_number_integer())
                {
                    dest = file.at(key).get<std::int64_t>();
                }
                else
                {
                    problems.push_back(display + ": field \"" + key + "\" must be an integer");
                }
            };
            auto boolean = [&](const char* key, bool& dest) {
                if (!file.contains(key))
                {
                    return;
                }
                if (file.at(key).is_boolean())
                {
                    dest = file.at(key).get<bool>();
                }
                else
                {
                    problems.push_back(display + ": field \"" + key + "\" must be true or false");
                }
            };
            str("name", out.draft.name);
            str("role", out.draft.role);
            str("endpoint_id", out.endpoint_name);
            str("model", out.draft.model);
            str("effort", out.draft.effort);
            str("permission_mode", out.draft.permission_mode);
            str("system_prompt_append", out.draft.system_prompt_append);
            str("allowed_tools_json", out.draft.allowed_tools_json);
            str("context_mode", out.draft.context_mode);
            str("default_brief_ref", out.draft.default_brief_ref);
            str("instruction_mode", out.draft.instruction_mode);
            str("harness", out.draft.harness);
            str("policyKey", out.policy_key);
            str("variantKey", out.variant_key);
            str("suggestedModel", out.suggested_model); // null/blank = absent; a non-string is refused
            integer("max_delegation_depth", out.draft.max_delegation_depth);
            integer("capability_flags", out.draft.capability_flags);
            integer("context_threshold_tokens", out.draft.context_threshold_tokens);
            integer("run_max_turns", out.draft.run_max_turns);
            integer("run_max_minutes", out.draft.run_max_minutes);
            integer("run_max_tokens_w", out.draft.run_max_tokens_w);
            integer("idle_sleep_minutes", out.draft.idle_sleep_minutes);
            boolean("can_delegate", out.draft.can_delegate);
            boolean("can_notify_users", out.draft.can_notify_users);
            boolean("enable_permission_prompts", out.draft.enable_permission_prompts);
            boolean("can_build_primary_checkout", out.draft.can_build_primary_checkout);
            boolean("isDefaultVariant", out.is_default);
            boolean("variantEnabled", out.variant_enabled);
            // "variantApproved" is informational: the importing admin's own
            // act is the approval (set_variant_enabled stamps it).
            bool approved_ignored = false;
            boolean("variantApproved", approved_ignored);
            if (!problems.empty())
            {
                return problems;
            }
            if (out.draft.name.empty() || out.draft.role.empty())
            {
                problems.push_back(display + ": \"name\" and \"role\" are required and must not be empty");
            }
            if (!out.draft.allowed_tools_json.empty() && !nlohmann::json::accept(out.draft.allowed_tools_json))
            {
                problems.push_back(display + ": \"allowed_tools_json\" is not valid JSON");
            }
            if (out.draft.max_delegation_depth < 0 || out.draft.max_delegation_depth > 5)
            {
                problems.push_back(display + ": \"max_delegation_depth\" must be 0-5");
            }
            if (!kaarne::Storage::is_valid_context_mode(out.draft.context_mode))
            {
                problems.push_back(display + ": \"context_mode\" must be off, rotate or compact");
            }
            if (out.draft.context_threshold_tokens < kaarne::Storage::kMinContextThresholdTokens ||
                out.draft.context_threshold_tokens > kaarne::Storage::kMaxContextThresholdTokens)
            {
                problems.push_back(display + ": \"context_threshold_tokens\" is out of range");
            }
            if (out.draft.instruction_mode != "replace" && out.draft.instruction_mode != "append")
            {
                problems.push_back(display + ": \"instruction_mode\" must be replace or append");
            }
            if (!out.draft.harness.empty() && out.draft.harness != "claude_code" && out.draft.harness != "codex")
            {
                problems.push_back(display + ": \"harness\" must be empty, claude_code or codex");
            }
            if (!out.variant_key.empty() && kaarne::Storage::policy_slug(out.variant_key) != out.variant_key)
            {
                problems.push_back(display + ": \"variantKey\" must be a lowercase slug");
            }
            // An unknown or out-of-scope macro in the role text refuses the
            // whole file (and so the whole import). The raw text is still stored verbatim on success.
            for (const auto& finding : lint_macro_text(out.draft.system_prompt_append, kRoleTextScopes, PM::Channel::system))
            {
                if (finding.error)
                {
                    problems.push_back(display + ": refused -- system_prompt_append " + finding.text);
                }
                else
                {
                    out.macro_warnings.push_back(display + ": system_prompt_append " + finding.text);
                }
            }
            return problems;
        }

        [[nodiscard]] std::vector<std::string> parse_roster_file(
            const std::string& display, const nlohmann::json& file, std::vector<ImportedPolicy>& out)
        {
            std::vector<std::string> problems;
            std::vector<std::string> secrets;
            collect_secret_keys(file, secrets);
            if (!secrets.empty())
            {
                problems.push_back(display + ": refused -- secret-looking key(s): " + join_list(secrets));
                return problems;
            }
            std::vector<std::string> unknown;
            for (auto it = file.begin(); it != file.end(); ++it)
            {
                if (!in_list(kRosterTopKeys, it.key()))
                {
                    unknown.push_back(it.key());
                }
            }
            if (file.contains("policies") && file.at("policies").is_array())
            {
                for (const auto& policy : file.at("policies"))
                {
                    if (!policy.is_object())
                    {
                        problems.push_back(display + ": every entry of \"policies\" must be an object");
                        return problems;
                    }
                    for (auto it = policy.begin(); it != policy.end(); ++it)
                    {
                        if (!in_list(kRosterPolicyKeys, it.key()))
                        {
                            unknown.push_back("policies[]." + it.key());
                        }
                    }
                }
            }
            if (!unknown.empty())
            {
                problems.push_back(display + ": refused -- unknown field(s): " + join_list(unknown));
                return problems;
            }
            // One name is read, the one written; any other (the pre-rename one included) is refused.
            if (file.contains("format") && file.at("format") != kRosterFormat)
            {
                problems.push_back(display + ": \"format\" is not " + kRosterFormat);
            }
            if (file.contains("version") && !(file.at("version").is_number_integer() && file.at("version").get<int>() == 1))
            {
                problems.push_back(display + ": unsupported \"version\" (this build reads version 1)");
            }
            if (!file.contains("policies") || !file.at("policies").is_array())
            {
                problems.push_back(display + ": \"policies\" must be an array");
                return problems;
            }
            for (const auto& policy : file.at("policies"))
            {
                ImportedPolicy p;
                p.policy_key = policy.value("policyKey", std::string());
                p.display_name = policy.value("displayName", std::string());
                p.permission_ceiling = policy.value("permissionCeiling", std::string());
                if (p.policy_key.empty())
                {
                    problems.push_back(display + ": a policy entry has no \"policyKey\"");
                    continue;
                }
                if (!p.permission_ceiling.empty() && !kaarne::Orchestrator::permission_class_from_key(p.permission_ceiling))
                {
                    problems.push_back(display + ": policy \"" + p.policy_key +
                        "\": permissionCeiling must be read_only, ask, accept_edits or unrestricted");
                    continue;
                }
                out.push_back(std::move(p));
            }
            return problems;
        }

        struct FieldChange
        {
            std::string field;
            std::string from;
            std::string to;
        };

        // The sparse update that makes `current` equal the file's present
        // fields (names, not ids, in `changes`).
        struct ProfilePlan
        {
            kaarne::Storage::AgentProfileUpdate update;
            std::vector<FieldChange> changes;
            [[nodiscard]] bool empty() const { return changes.empty(); }
        };

        [[nodiscard]] ProfilePlan plan_overwrite(const kaarne::Storage::AgentProfileRow& current, const ImportedProfile& file,
            const std::string& resolved_endpoint_id, const std::string& current_endpoint_name)
        {
            ProfilePlan plan;
            auto str = [&](const char* key, const std::string& cur, const std::string& want, std::optional<std::string>& slot) {
                if (file.present.count(key) != 0 && cur != want)
                {
                    slot = want;
                    plan.changes.push_back({key, cur, want});
                }
            };
            auto integer = [&](const char* key, std::int64_t cur, std::int64_t want, std::optional<std::int64_t>& slot) {
                if (file.present.count(key) != 0 && cur != want)
                {
                    slot = want;
                    plan.changes.push_back({key, std::to_string(cur), std::to_string(want)});
                }
            };
            auto boolean = [&](const char* key, bool cur, bool want, std::optional<bool>& slot) {
                if (file.present.count(key) != 0 && cur != want)
                {
                    slot = want;
                    plan.changes.push_back({key, cur ? "true" : "false", want ? "true" : "false"});
                }
            };
            const auto& d = file.draft;
            auto& u = plan.update;
            str("role", current.role, d.role, u.role);
            if (file.present.count("endpoint_id") != 0 && current.endpoint_id != resolved_endpoint_id)
            {
                u.endpoint_id = resolved_endpoint_id;
                plan.changes.push_back({"endpoint_id", current_endpoint_name, resolved_endpoint_id.empty() ? std::string() : file.endpoint_name});
            }
            str("model", current.model, d.model, u.model);
            str("effort", current.effort, d.effort, u.effort);
            str("permission_mode", current.permission_mode, d.permission_mode, u.permission_mode);
            str("system_prompt_append", current.system_prompt_append, d.system_prompt_append, u.system_prompt_append);
            str("allowed_tools_json", current.allowed_tools_json, d.allowed_tools_json, u.allowed_tools_json);
            boolean("can_delegate", current.can_delegate, d.can_delegate, u.can_delegate);
            boolean("can_notify_users", current.can_notify_users, d.can_notify_users, u.can_notify_users);
            integer("max_delegation_depth", current.max_delegation_depth, d.max_delegation_depth, u.max_delegation_depth);
            boolean("enable_permission_prompts", current.enable_permission_prompts, d.enable_permission_prompts, u.enable_permission_prompts);
            boolean("can_build_primary_checkout", current.can_build_primary_checkout, d.can_build_primary_checkout,
                u.can_build_primary_checkout);
            integer("capability_flags", current.capability_flags, d.capability_flags, u.capability_flags);
            str("context_mode", current.context_mode, d.context_mode, u.context_mode);
            integer("context_threshold_tokens", current.context_threshold_tokens, d.context_threshold_tokens, u.context_threshold_tokens);
            integer("run_max_turns", current.run_max_turns, d.run_max_turns, u.run_max_turns);
            integer("run_max_minutes", current.run_max_minutes, d.run_max_minutes, u.run_max_minutes);
            integer("run_max_tokens_w", current.run_max_tokens_w, d.run_max_tokens_w, u.run_max_tokens_w);
            integer("idle_sleep_minutes", current.idle_sleep_minutes, d.idle_sleep_minutes, u.idle_sleep_minutes);
            str("default_brief_ref", current.default_brief_ref, d.default_brief_ref, u.default_brief_ref);
            str("instruction_mode", current.instruction_mode, d.instruction_mode, u.instruction_mode);
            str("harness", current.harness, d.harness, u.harness);
            return plan;
        }

        struct EndpointNames
        {
            std::vector<kaarne::Storage::EndpointRow> rows;

            // id for a NAME: "" when absent or ambiguous (reason in `why`).
            [[nodiscard]] std::string id_for(const std::string& name, std::string& why) const
            {
                if (name.empty())
                {
                    return {};
                }
                std::string found;
                int count = 0;
                for (const auto& row : rows)
                {
                    if (row.label == name)
                    {
                        found = row.endpoint_id;
                        ++count;
                    }
                }
                if (count == 0)
                {
                    why = "no endpoint named \"" + name + "\" on this install";
                    return {};
                }
                if (count > 1)
                {
                    why = "more than one endpoint is named \"" + name + "\"";
                    return {};
                }
                return found;
            }

            [[nodiscard]] std::string name_for(const std::string& id) const
            {
                for (const auto& row : rows)
                {
                    if (row.endpoint_id == id)
                    {
                        return row.label;
                    }
                }
                return {};
            }
        };
    } // namespace

    // `kaarne --export-profiles <workspace> <dir>` -- writes <dir>/<name>.json
    // for every roster profile and <dir>/roster.json for the policies. Files of
    // the same names are replaced; anything else in <dir> is left alone (so
    // export into a fresh directory).
    int run_export_profiles(const std::vector<std::string>& args)
    {
        if (args.size() != 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--export-profiles <workspace> <dir>") << std::endl;
            return 1;
        }
        try
        {
            auto ws = open_workspace(args[0]);
            if (!ws)
            {
                std::cerr << Brand::brand_command("--export-profiles: ") << ws.error() << std::endl;
                return 1;
            }
            auto& db = ws->db;
            auto profiles = kaarne::Storage::list_agent_profiles(db, ws->id);
            if (!profiles)
            {
                std::cerr << Brand::brand_command("--export-profiles: ") << profiles.error().message << std::endl;
                return 1;
            }
            auto endpoints = kaarne::Storage::list_endpoints(db);
            if (!endpoints)
            {
                std::cerr << Brand::brand_command("--export-profiles: ") << endpoints.error().message << std::endl;
                return 1;
            }
            const EndpointNames names{.rows = std::move(*endpoints)};

            const std::filesystem::path dir = path_from_utf8(args[1]);
            std::error_code ec;
            if (std::filesystem::exists(dir, ec) && !std::filesystem::is_directory(dir, ec))
            {
                std::cerr << Brand::brand_command("--export-profiles: ") << args[1] << " exists and is not a directory" << std::endl;
                return 1;
            }
            std::filesystem::create_directories(dir, ec);
            if (ec)
            {
                std::cerr << Brand::brand_command("--export-profiles: cannot create ") << args[1] << ": " << ec.message() << std::endl;
                return 1;
            }

            std::set<std::string> used_stems{lower_ascii(std::filesystem::path(kRosterFileName).stem().string())};
            std::size_t written = 0;
            for (const auto& p : *profiles)
            {
                auto variant = kaarne::Storage::find_variant_by_profile(db, p.profile_id);
                if (!variant)
                {
                    std::cerr << Brand::brand_command("--export-profiles: ") << variant.error().message << std::endl;
                    return 1;
                }
                std::string policy_key;
                std::string variant_key;
                bool is_default = false;
                bool enabled = false;
                bool approved = false;
                if (variant->has_value())
                {
                    const auto& v = **variant;
                    variant_key = v.variant_key;
                    is_default = v.is_default;
                    enabled = v.enabled;
                    approved = v.approved();
                    auto policy = kaarne::Storage::get_role_policy(db, v.policy_id);
                    if (!policy)
                    {
                        std::cerr << Brand::brand_command("--export-profiles: ") << policy.error().message << std::endl;
                        return 1;
                    }
                    if (policy->has_value())
                    {
                        policy_key = (*policy)->policy_key;
                    }
                }
                nlohmann::json doc = nlohmann::json::object();
                doc["name"] = p.name;
                doc["role"] = p.role;
                doc["model"] = p.model;
                doc["effort"] = p.effort;
                doc["permission_mode"] = p.permission_mode;
                doc["system_prompt_append"] = p.system_prompt_append;
                doc["allowed_tools_json"] = p.allowed_tools_json;
                doc["can_delegate"] = p.can_delegate;
                doc["can_notify_users"] = p.can_notify_users;
                doc["max_delegation_depth"] = p.max_delegation_depth;
                doc["enable_permission_prompts"] = p.enable_permission_prompts;
                doc["can_build_primary_checkout"] = p.can_build_primary_checkout;
                doc["capability_flags"] = p.capability_flags;
                doc["context_mode"] = p.context_mode;
                doc["context_threshold_tokens"] = p.context_threshold_tokens;
                doc["run_max_turns"] = p.run_max_turns;
                doc["run_max_minutes"] = p.run_max_minutes;
                doc["run_max_tokens_w"] = p.run_max_tokens_w;
                doc["idle_sleep_minutes"] = p.idle_sleep_minutes;
                doc["default_brief_ref"] = p.default_brief_ref;
                doc["instruction_mode"] = p.instruction_mode;
                doc["harness"] = p.harness;
                doc["endpoint_id"] = names.name_for(p.endpoint_id); // the NAME, never the id or URL
                doc["policyKey"] = policy_key;
                doc["variantKey"] = variant_key;
                doc["isDefaultVariant"] = is_default;
                doc["variantEnabled"] = enabled;
                doc["variantApproved"] = approved;

                const std::string base_stem = safe_file_stem(p.name);
                std::string stem = base_stem;
                for (int n = 2; used_stems.count(lower_ascii(stem)) != 0; ++n)
                {
                    stem = base_stem + "-" + std::to_string(n);
                }
                used_stems.insert(lower_ascii(stem));
                // The roster row has no place for a suggested model (and
                // must not grow one), so a re-export into the directory the
                // profile was seeded from carries over the `suggestedModel` of
                // the file it is about to replace, verbatim -- but only when
                // that file is this profile's (same "name").
                const auto target = dir / path_from_utf8(stem + ".json");
                if (auto previous = read_json_file(target); previous && previous->contains("name") && previous->at("name") == p.name &&
                    previous->contains("suggestedModel") && previous->at("suggestedModel").is_string() &&
                    !previous->at("suggestedModel").get<std::string>().empty())
                {
                    doc["suggestedModel"] = previous->at("suggestedModel");
                }
                if (auto w = write_text_file(target, doc.dump(2) + "\n"); !w)
                {
                    std::cerr << Brand::brand_command("--export-profiles: ") << w.error() << std::endl;
                    return 1;
                }
                ++written;
            }

            nlohmann::json roster = nlohmann::json::object();
            roster["format"] = kRosterFormat;
            roster["version"] = 1;
            roster["policies"] = nlohmann::json::array();
            auto policies = kaarne::Storage::list_role_policies(db, ws->id);
            if (!policies)
            {
                std::cerr << Brand::brand_command("--export-profiles: ") << policies.error().message << std::endl;
                return 1;
            }
            for (const auto& policy : *policies)
            {
                auto live = kaarne::Storage::list_live_variants(db, policy.policy_id);
                if (!live)
                {
                    std::cerr << Brand::brand_command("--export-profiles: ") << live.error().message << std::endl;
                    return 1;
                }
                if (live->empty())
                {
                    continue; // a policy no live profile uses carries nothing to restore
                }
                auto revision = kaarne::Storage::get_policy_revision(db, policy.policy_id, policy.current_revision);
                if (!revision)
                {
                    std::cerr << Brand::brand_command("--export-profiles: ") << revision.error().message << std::endl;
                    return 1;
                }
                nlohmann::json entry = nlohmann::json::object();
                entry["policyKey"] = policy.policy_key;
                entry["displayName"] = policy.display_name;
                entry["category"] = revision->has_value() ? (*revision)->category : std::string();
                entry["gateBearing"] = policy_is_gate_bearing(policy.policy_key);
                entry["permissionCeiling"] = revision->has_value() ? (*revision)->permission_ceiling : std::string("unrestricted");
                roster["policies"].push_back(std::move(entry));
            }
            if (auto w = write_text_file(dir / kRosterFileName, roster.dump(2) + "\n"); !w)
            {
                std::cerr << Brand::brand_command("--export-profiles: ") << w.error() << std::endl;
                return 1;
            }
            std::cout << "Exported " << written << " profile(s) and " << kRosterFileName << " from workspace \"" << args[0] << "\" to "
                      << args[1] << ".\n";
            return 0;
        }
        catch (const std::exception& ex)
        {
            std::cerr << Brand::brand_command("--export-profiles: ") << ex.what() << std::endl;
            return 1;
        }
    }

    // `kaarne --import-profiles <workspace> <dir> [--skip-existing|--overwrite]
    // [--dry-run]` -- see the block comment above. Default (= --skip-existing):
    // a profile whose name already exists in the workspace is left untouched and
    // reported. --overwrite replaces the file's fields on it. Every file is
    // validated first; any refusal (malformed, unknown field, secret-looking
    // key) aborts the whole run before anything is written. Exit 0 ok, 1 refused
    // or failed.
    int run_import_profiles(const std::vector<std::string>& args)
    {
        if (args.size() < 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--import-profiles <workspace> <dir> [--skip-existing|--overwrite] [--dry-run]") << std::endl;
            return 1;
        }
        bool overwrite = false;
        bool skip_existing = false;
        bool dry_run = false;
        for (std::size_t i = 2; i < args.size(); ++i)
        {
            if (args[i] == "--overwrite")
            {
                overwrite = true;
            }
            else if (args[i] == "--skip-existing")
            {
                skip_existing = true;
            }
            else if (args[i] == "--dry-run")
            {
                dry_run = true;
            }
            else
            {
                std::cerr << Brand::brand_command("--import-profiles: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (overwrite && skip_existing)
        {
            std::cerr << Brand::brand_command("--import-profiles: --overwrite and --skip-existing are mutually exclusive") << std::endl;
            return 1;
        }
        try
        {
            const std::filesystem::path dir = path_from_utf8(args[1]);
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec))
            {
                std::cerr << Brand::brand_command("--import-profiles: ") << args[1] << " is not a directory" << std::endl;
                return 1;
            }
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
            {
                if (entry.is_regular_file() && lower_ascii(entry.path().extension().string()) == ".json")
                {
                    files.push_back(entry.path());
                }
            }
            std::sort(files.begin(), files.end());

            // 1. read + validate everything before touching the database.
            std::vector<std::string> problems;
            std::vector<ImportedProfile> profiles;
            std::vector<ImportedPolicy> roster;
            bool saw_roster = false;
            std::map<std::string, std::string> seen_names;
            for (const auto& path : files)
            {
                const std::string display = utf8_string(path);
                auto json = read_json_file(path);
                if (!json)
                {
                    problems.push_back(json.error());
                    continue;
                }
                if (path.filename() == kRosterFileName)
                {
                    saw_roster = true;
                    auto more = parse_roster_file(display, *json, roster);
                    problems.insert(problems.end(), more.begin(), more.end());
                    continue;
                }
                ImportedProfile profile;
                auto more = parse_profile_file(display, *json, profile);
                if (!more.empty())
                {
                    problems.insert(problems.end(), more.begin(), more.end());
                    continue;
                }
                if (auto [it, inserted] = seen_names.emplace(profile.draft.name, display); !inserted)
                {
                    problems.push_back(display + ": profile \"" + profile.draft.name + "\" is also defined by " + it->second);
                    continue;
                }
                profiles.push_back(std::move(profile));
            }
            if (!problems.empty())
            {
                for (const auto& problem : problems)
                {
                    std::cerr << Brand::brand_command("--import-profiles: ") << problem << std::endl;
                }
                std::cerr << Brand::brand_command("--import-profiles: nothing imported") << std::endl;
                return 1;
            }
            if (profiles.empty())
            {
                std::cerr << Brand::brand_command("--import-profiles: no profile files (*.json) in ") << args[1] << std::endl;
                return 1;
            }
            // Default variants first, so a policy exists before a non-default
            // variant is attached to it.
            std::stable_sort(profiles.begin(), profiles.end(), [](const ImportedProfile& a, const ImportedProfile& b) {
                if (a.is_default != b.is_default)
                {
                    return a.is_default;
                }
                return a.draft.name < b.draft.name;
            });

            // 2. apply (or, for --dry-run, only read and describe).
            auto ws = open_workspace(args[0]);
            if (!ws)
            {
                std::cerr << Brand::brand_command("--import-profiles: ") << ws.error() << std::endl;
                return 1;
            }
            auto& db = ws->db;
            auto endpoint_rows = kaarne::Storage::list_endpoints(db);
            if (!endpoint_rows)
            {
                std::cerr << Brand::brand_command("--import-profiles: ") << endpoint_rows.error().message << std::endl;
                return 1;
            }
            const EndpointNames names{.rows = std::move(*endpoint_rows)};
            auto before_policies = kaarne::Storage::list_role_policies(db, ws->id);
            if (!before_policies)
            {
                std::cerr << Brand::brand_command("--import-profiles: ") << before_policies.error().message << std::endl;
                return 1;
            }
            std::set<std::string> policies_before;
            for (const auto& p : *before_policies)
            {
                policies_before.insert(p.policy_key);
            }

            // All-or-nothing: the destructor rolls back on any early return.
            std::optional<kaarne::Storage::Transaction> transaction;
            if (!dry_run)
            {
                auto begun = kaarne::Storage::Transaction::begin(db);
                if (!begun)
                {
                    std::cerr << Brand::brand_command("--import-profiles: ") << begun.error().message << std::endl;
                    return 1;
                }
                transaction.emplace(std::move(*begun));
            }

            const std::string would = dry_run ? "would " : "";
            std::size_t created = 0;
            std::size_t overwritten = 0;
            std::size_t skipped = 0;
            std::size_t unchanged = 0;
            std::size_t warnings = 0;
            const auto warn = [&](const std::string& message) {
                ++warnings;
                std::cerr << Brand::brand_command("--import-profiles: warning: ") << message << std::endl;
            };
            const auto fail = [&](const std::string& message) {
                std::cerr << Brand::brand_command("--import-profiles: ") << message << "\n" + Brand::brand_command("--import-profiles: nothing imported") << std::endl;
                return 1;
            };
            for (const auto& profile : profiles)
            {
                for (const auto& message : profile.macro_warnings)
                {
                    warn(message);
                }
            }
            const auto toggle_enabled = [&](const std::string& profile_name, const std::string& variant_id, bool enabled) -> bool {
                auto toggled = kaarne::Storage::set_variant_enabled(
                    db, ws->id, variant_id, enabled, std::nullopt, kaarne::Platform::platform_name());
                if (!toggled)
                {
                    fail(toggled.error().message);
                    return false;
                }
                if (!toggled->refusal.empty())
                {
                    warn("profile \"" + profile_name + "\": variant not " + (enabled ? "enabled" : "disabled") + ": " + toggled->refusal);
                }
                return true;
            };

            for (auto& profile : profiles)
            {
                std::string why;
                const std::string endpoint_id = names.id_for(profile.endpoint_name, why);
                if (!profile.endpoint_name.empty() && endpoint_id.empty())
                {
                    warn("profile \"" + profile.draft.name + "\": " + why + " -- endpoint left blank (ambient default)");
                }
                profile.draft.endpoint_id = endpoint_id;

                auto existing = kaarne::Storage::find_agent_profile_by_name(db, ws->id, profile.draft.name);
                if (!existing)
                {
                    return fail(existing.error().message);
                }
                if (!existing->has_value())
                {
                    std::cout << would << "create    " << profile.draft.name << " (role " << profile.draft.role << ")\n";
                    ++created;
                    if (dry_run)
                    {
                        continue;
                    }
                    auto id = kaarne::Storage::retry_on_busy(
                        [&]() { return kaarne::Storage::create_agent_profile(db, ws->id, profile.draft, {}); });
                    if (!id)
                    {
                        return fail("profile \"" + profile.draft.name + "\": " + id.error().message);
                    }
                    auto variant = kaarne::Storage::find_variant_by_profile(db, *id);
                    if (!variant || !variant->has_value())
                    {
                        return fail("profile \"" + profile.draft.name + "\": its policy variant is missing after create");
                    }
                    const std::string variant_id = (**variant).variant_id;
                    auto binding = kaarne::Storage::load_current_binding(db, variant_id);
                    if (!binding || !binding->has_value())
                    {
                        return fail("profile \"" + profile.draft.name + "\": its policy binding cannot be resolved");
                    }
                    // Fold into the file's policy when the new profile's own
                    // (name-derived) policy is not the one the file names.
                    if (!profile.policy_key.empty() && (**binding).policy.policy_key != profile.policy_key)
                    {
                        auto attached = kaarne::Storage::attach_variant_to_policy(db, ws->id, variant_id, profile.policy_key,
                            profile.variant_key.empty() ? std::string("claude") : profile.variant_key);
                        if (!attached)
                        {
                            return fail(attached.error().message);
                        }
                        if (!attached->refusal.empty() || !attached->found)
                        {
                            warn("profile \"" + profile.draft.name + "\": not attached to policy \"" + profile.policy_key + "\": " +
                                (attached->refusal.empty() ? std::string("variant not found") : attached->refusal) +
                                " -- it keeps its own policy \"" + (**binding).policy.policy_key + "\"");
                        }
                    }
                    else if (!profile.policy_key.empty() && !profile.variant_key.empty() && (**variant).variant_key != profile.variant_key)
                    {
                        warn("profile \"" + profile.draft.name + "\": variantKey \"" + profile.variant_key + "\" not applied (kept \"" +
                            (**variant).variant_key + "\")");
                    }
                    auto after = kaarne::Storage::get_execution_variant(db, variant_id);
                    if (!after || !after->has_value())
                    {
                        return fail("profile \"" + profile.draft.name + "\": variant lookup failed");
                    }
                    if (profile.variant_enabled != (**after).enabled && !toggle_enabled(profile.draft.name, variant_id, profile.variant_enabled))
                    {
                        return 1;
                    }
                    if (profile.is_default && !(**after).is_default)
                    {
                        auto made_default = kaarne::Storage::set_default_variant(db, ws->id, variant_id);
                        if (!made_default)
                        {
                            return fail(made_default.error().message);
                        }
                    }
                    continue;
                }

                // The (workspace, name) already exists.
                const auto& current = **existing;
                if (!overwrite)
                {
                    std::cout << "skip      " << profile.draft.name << " (already exists; use --overwrite to replace)\n";
                    ++skipped;
                    continue;
                }
                const auto plan = plan_overwrite(current, profile, endpoint_id, names.name_for(current.endpoint_id));
                auto variant = kaarne::Storage::find_variant_by_profile(db, current.profile_id);
                if (!variant)
                {
                    return fail(variant.error().message);
                }
                std::vector<FieldChange> variant_changes;
                if (variant->has_value())
                {
                    const auto& v = **variant;
                    if (profile.present.count("variantEnabled") != 0 && profile.variant_enabled != v.enabled)
                    {
                        variant_changes.push_back({"variantEnabled", v.enabled ? "true" : "false", profile.variant_enabled ? "true" : "false"});
                    }
                    if (profile.present.count("isDefaultVariant") != 0 && profile.is_default && !v.is_default)
                    {
                        variant_changes.push_back({"isDefaultVariant", "false", "true"});
                    }
                    auto binding = kaarne::Storage::load_current_binding(db, v.variant_id);
                    if (binding && binding->has_value() && !profile.policy_key.empty() && (**binding).policy.policy_key != profile.policy_key)
                    {
                        warn("profile \"" + profile.draft.name + "\": file says policy \"" + profile.policy_key + "\" but it is in \"" +
                            (**binding).policy.policy_key + "\" here -- policy membership not changed");
                    }
                }
                if (plan.empty() && variant_changes.empty())
                {
                    std::cout << "unchanged " << profile.draft.name << "\n";
                    ++unchanged;
                    continue;
                }
                std::cout << would << "overwrite " << profile.draft.name << "\n";
                for (const auto& change : plan.changes)
                {
                    std::cout << "            " << change.field << ": \"" << clip(change.from) << "\" -> \"" << clip(change.to) << "\"\n";
                }
                for (const auto& change : variant_changes)
                {
                    std::cout << "            " << change.field << ": " << change.from << " -> " << change.to << "\n";
                }
                ++overwritten;
                if (dry_run)
                {
                    continue;
                }
                if (!plan.empty())
                {
                    auto updated = kaarne::Storage::retry_on_busy(
                        [&]() { return kaarne::Storage::update_agent_profile(db, current.profile_id, ws->id, plan.update); });
                    if (!updated)
                    {
                        return fail("profile \"" + profile.draft.name + "\": " + updated.error().message);
                    }
                }
                for (const auto& change : variant_changes)
                {
                    if (change.field == "variantEnabled")
                    {
                        if (!toggle_enabled(profile.draft.name, (**variant).variant_id, profile.variant_enabled))
                        {
                            return 1;
                        }
                    }
                    else if (change.field == "isDefaultVariant")
                    {
                        auto made_default = kaarne::Storage::set_default_variant(db, ws->id, (**variant).variant_id);
                        if (!made_default)
                        {
                            return fail(made_default.error().message);
                        }
                    }
                }
            }

            // Policy-level data: the permission ceiling. Applied to policies
            // this run created, and to existing ones only under --overwrite.
            if (!saw_roster)
            {
                warn(std::string(kRosterFileName) + " not found in the directory -- policy permission ceilings keep their defaults");
            }
            for (const auto& wanted : roster)
            {
                if (wanted.permission_ceiling.empty())
                {
                    continue;
                }
                const bool is_new = policies_before.count(wanted.policy_key) == 0;
                auto policy = kaarne::Storage::find_role_policy_by_key(db, ws->id, wanted.policy_key);
                if (!policy)
                {
                    return fail(policy.error().message);
                }
                if (!policy->has_value())
                {
                    if (dry_run && is_new)
                    {
                        std::cout << would << "create    policy " << wanted.policy_key << " (permission ceiling "
                                  << wanted.permission_ceiling << ")\n";
                    }
                    else
                    {
                        warn("policy \"" + wanted.policy_key + "\" has no profile in this import -- not created");
                    }
                    continue;
                }
                if (!is_new && !overwrite)
                {
                    continue;
                }
                auto revision = kaarne::Storage::get_policy_revision(db, (*policy)->policy_id, (*policy)->current_revision);
                if (!revision)
                {
                    return fail(revision.error().message);
                }
                if (revision->has_value() && (*revision)->permission_ceiling == wanted.permission_ceiling)
                {
                    continue;
                }
                std::cout << would << "set       policy " << wanted.policy_key << " permission ceiling "
                          << (revision->has_value() ? (*revision)->permission_ceiling : std::string("?")) << " -> "
                          << wanted.permission_ceiling << "\n";
                if (dry_run)
                {
                    continue;
                }
                auto set = kaarne::Storage::set_policy_permission_ceiling(
                    db, ws->id, wanted.policy_key, wanted.permission_ceiling, std::nullopt);
                if (!set)
                {
                    return fail(set.error().message);
                }
                if (!set->refusal.empty())
                {
                    warn("policy \"" + wanted.policy_key + "\": " + set->refusal);
                }
            }

            if (transaction)
            {
                if (auto committed = transaction->commit(); !committed)
                {
                    return fail(committed.error().message);
                }
            }
            std::cout << (dry_run ? "Dry run (nothing written): " : "Imported: ") << created << " created, " << overwritten
                      << " overwritten, " << unchanged << " unchanged, " << skipped << " skipped, " << warnings << " warning(s).\n";
            return 0;
        }
        catch (const std::exception& ex)
        {
            std::cerr << Brand::brand_command("--import-profiles: ") << ex.what() << std::endl;
            return 1;
        }
    }

    // `kaarne --import-briefs <workspace> <dir>`: every `<name>@v<N>.md` in
    // <dir> (e.g. a checkout's .kaarne/briefs) becomes revision N of <name> in
    // <workspace>, its bytes verbatim and their sha256 (Storage/BriefStore
    // import_brief_revisions). Idempotent by (name, N, sha256): a second run
    // prints "unchanged" and writes nothing; a different sha256 for an
    // existing (name, N) is refused (exit 1, nothing written) -- a published
    // revision is immutable. Other files are listed as skipped. The author is
    // the operator (NULL author_id); the note records the source file.
    int run_import_briefs(const std::vector<std::string>& args)
    {
        if (args.size() != 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--import-briefs <workspace> <dir>") << std::endl;
            return 1;
        }
        try
        {
            const std::filesystem::path dir = path_from_utf8(args[1]);
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec))
            {
                std::cerr << Brand::brand_command("--import-briefs: ") << args[1] << " is not a directory" << std::endl;
                return 1;
            }
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
            {
                std::error_code entry_ec;
                if (entry.is_regular_file(entry_ec))
                {
                    files.push_back(entry.path());
                }
            }
            if (ec)
            {
                std::cerr << Brand::brand_command("--import-briefs: cannot list ") << args[1] << ": " << ec.message() << std::endl;
                return 1;
            }
            std::sort(files.begin(), files.end());

            std::vector<kaarne::Storage::BriefImportItem> items;
            std::vector<std::string> macro_errors;
            for (const auto& path : files)
            {
                const std::string file_name = utf8_string(path.filename());
                const std::string ref = file_name.ends_with(".md") ? file_name.substr(0, file_name.size() - 3) : std::string{};
                if (ref.empty() || !kaarne::Mcp::Tools::is_well_formed_brief_ref(ref))
                {
                    std::cout << "skipped " << file_name << " (not <name>@v<N>.md)\n";
                    continue;
                }
                std::error_code size_ec;
                const auto size = std::filesystem::file_size(path, size_ec);
                if (size_ec || size > kaarne::Storage::kMaxBriefRevisionBytes)
                {
                    std::cerr << Brand::brand_command("--import-briefs: ") << file_name << ": "
                              << (size_ec ? size_ec.message() : std::to_string(size) + " bytes, over the brief limit")
                              << "; nothing imported" << std::endl;
                    return 1;
                }
                std::ifstream in(path, std::ios::binary);
                if (!in)
                {
                    std::cerr << Brand::brand_command("--import-briefs: cannot open ") << file_name << "; nothing imported" << std::endl;
                    return 1;
                }
                const auto at = ref.find('@');
                items.push_back(kaarne::Storage::BriefImportItem{
                    .name = ref.substr(0, at),
                    .revision = std::stoll(ref.substr(at + 2)),
                    .text = std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()),
                });
                // A brief travels in the launch prompt, so the same lint the
                // brief POST route runs applies here; any error refuses the whole import before the database is
                // opened. The bytes stored are still the file's, never expanded.
                for (const auto& finding : lint_macro_text(items.back().text, kBriefTextScopes, PM::Channel::prompt))
                {
                    if (finding.error)
                    {
                        macro_errors.push_back(file_name + ": " + finding.text);
                    }
                    else
                    {
                        std::cerr << Brand::brand_command("--import-briefs: warning: ") << file_name << ": " << finding.text << std::endl;
                    }
                }
            }
            if (!macro_errors.empty())
            {
                for (const auto& message : macro_errors)
                {
                    std::cerr << Brand::brand_command("--import-briefs: refused -- ") << message << std::endl;
                }
                std::cerr << Brand::brand_command("--import-briefs: nothing imported") << std::endl;
                return 1;
            }

            auto db = open_admin_database();
            if (!db)
            {
                std::cerr << Brand::brand_command("--import-briefs: ") << db.error() << std::endl;
                return 1;
            }
            auto workspace_id = kaarne::Storage::find_workspace_id(*db, args[0]);
            if (!workspace_id)
            {
                std::cerr << Brand::brand_command("--import-briefs: ") << workspace_id.error().message << std::endl;
                return 1;
            }
            if (!workspace_id->has_value())
            {
                std::cerr << Brand::brand_command("--import-briefs: no workspace \"") << args[0] << "\"" << std::endl;
                return 1;
            }
            auto result = kaarne::Storage::import_brief_revisions(
                *db, **workspace_id, items, std::nullopt, "imported by " + Brand::brand_command("--import-briefs from ") + utf8_string(dir));
            if (!result)
            {
                std::cerr << Brand::brand_command("--import-briefs: ") << result.error().message << std::endl;
                return 1;
            }
            for (const auto& ref : result->imported)
            {
                std::cout << "imported " << ref << "\n";
            }
            for (const auto& ref : result->unchanged)
            {
                std::cout << "unchanged " << ref << "\n";
            }
            std::cout << "Briefs: " << result->imported.size() << " imported, " << result->unchanged.size() << " unchanged.\n";
            return 0;
        }
        catch (const std::exception& ex)
        {
            std::cerr << Brand::brand_command("--import-briefs: ") << ex.what() << std::endl;
            return 1;
        }
    }

    // ---- `kaarne --lint-macros` ------------------
    // See AdminCli.hpp. No database, no daemon: only the pure lint over files.
    namespace
    {
        [[nodiscard]] std::optional<std::string> read_whole_file(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        void lint_one_file(MacroLintReport& report, const std::filesystem::path& path, bool is_dir_entry, PM::Scope role_scope,
            PM::Scope text_scope, std::optional<PM::Channel> channel_override)
        {
            const std::string display = utf8_string(path);
            const std::string ext = lower_ascii(path.extension().string());
            const bool is_profile = ext == ".json";
            if (is_dir_entry && !is_profile && ext != ".md")
            {
                return; // a directory contributes its profiles and briefs only
            }
            auto bytes = read_whole_file(path);
            if (!bytes)
            {
                report.errors.push_back(display + ": error: cannot read the file");
                return;
            }
            ++report.files;
            std::string where = display;
            std::string text = std::move(*bytes);
            PM::Scope allowed = text_scope;
            PM::Channel channel = channel_override.value_or(PM::Channel::prompt);
            if (is_profile)
            {
                if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB &&
                    static_cast<unsigned char>(text[2]) == 0xBF)
                {
                    text.erase(0, 3);
                }
                const auto parsed = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
                if (parsed.is_discarded())
                {
                    report.errors.push_back(display + ": error: malformed JSON");
                    return;
                }
                // A kaarne.role-policy/1 document
                // carries its role text as `prompt` -- the same system-channel text a profile's
                // system_prompt_append is, and the same text the import route lints at save time.
                const bool is_policy_document = parsed.is_object() && parsed.contains("format") && parsed.at("format").is_string() &&
                    Storage::is_role_policy_document_format(parsed.at("format").get<std::string>());
                const char* const field = is_policy_document ? "prompt" : "system_prompt_append";
                if (!parsed.is_object() || !parsed.contains(field) || !parsed.at(field).is_string())
                {
                    return; // roster.json and friends carry no role text
                }
                text = parsed.at(field).get<std::string>();
                where = display + " [" + field + "]";
                allowed = role_scope;
                channel = PM::Channel::system;
            }
            for (const auto& issue : PM::lint_prompt_macros(text, allowed, channel))
            {
                const bool error = issue.severity == PM::LintSeverity::error;
                (error ? report.errors : report.warnings)
                    .push_back(where + ":" + std::to_string(issue.line) + ": " + (error ? "error: " : "warning: ") + issue.message);
            }
        }
    } // namespace

    MacroLintReport lint_macros_path(const std::filesystem::path& path, std::string_view scope_name, std::string_view channel_name)
    {
        MacroLintReport report;
        const bool install_only = scope_name == "install";
        if (!install_only && scope_name != "spawn")
        {
            report.errors.push_back("--scope must be install or spawn, not \"" + std::string(scope_name) + "\"");
            return report;
        }
        std::optional<PM::Channel> channel_override;
        if (channel_name == "system")
        {
            channel_override = PM::Channel::system;
        }
        else if (channel_name == "prompt")
        {
            channel_override = PM::Channel::prompt;
        }
        else if (!channel_name.empty())
        {
            report.errors.push_back("--channel must be system or prompt, not \"" + std::string(channel_name) + "\"");
            return report;
        }
        // install: only the install scope (the CLAUDE.md template, `kaarne doctor`). spawn: everything a role text
        // or brief may use at spawn time; a prompt-channel text also gets the prompt-only macros.
        const PM::Scope role_scope = install_only ? PM::Scope::install : kRoleTextScopes;
        const PM::Scope brief_scope = install_only ? PM::Scope::install : kBriefTextScopes;
        const PM::Scope text_scope = channel_override.value_or(PM::Channel::prompt) == PM::Channel::prompt ? brief_scope : role_scope;

        std::error_code ec;
        if (std::filesystem::is_directory(path, ec))
        {
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::directory_iterator(path, ec))
            {
                std::error_code entry_ec;
                if (entry.is_regular_file(entry_ec))
                {
                    files.push_back(entry.path());
                }
            }
            if (ec)
            {
                report.errors.push_back(utf8_string(path) + ": error: cannot list the directory: " + ec.message());
                return report;
            }
            std::sort(files.begin(), files.end());
            for (const auto& file : files)
            {
                lint_one_file(report, file, true, role_scope, text_scope, channel_override);
            }
            return report;
        }
        if (!std::filesystem::is_regular_file(path, ec))
        {
            report.errors.push_back(utf8_string(path) + ": error: no such file or directory");
            return report;
        }
        lint_one_file(report, path, false, role_scope, text_scope, channel_override);
        return report;
    }

    int run_lint_macros(const std::vector<std::string>& args)
    {
        const std::string kUsage = "usage: " + Brand::brand_command("--lint-macros <file|dir> [--scope install|spawn] [--channel system|prompt]");
        std::string target;
        std::string scope = "spawn";
        std::string channel;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if ((args[i] == "--scope" || args[i] == "--channel") && i + 1 < args.size())
            {
                std::string& slot = args[i] == "--scope" ? scope : channel;
                slot = args[++i]; // (the right side of an assignment may run first: pick the slot before advancing)
            }
            else if (!args[i].starts_with("--") && target.empty())
            {
                target = args[i];
            }
            else
            {
                std::cerr << kUsage << std::endl;
                return 2;
            }
        }
        if (target.empty())
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }
        try
        {
            const auto report = lint_macros_path(path_from_utf8(target), scope, channel);
            for (const auto& line : report.warnings)
            {
                std::cout << line << "\n";
            }
            for (const auto& line : report.errors)
            {
                std::cerr << line << "\n";
            }
            std::cout << "Macro lint: " << report.files << " file(s), " << report.errors.size() << " error(s), " << report.warnings.size()
                      << " warning(s).\n";
            return report.ok() ? 0 : 1;
        }
        catch (const std::exception& ex)
        {
            std::cerr << Brand::brand_command("--lint-macros: ") << ex.what() << std::endl;
            return 1;
        }
    }

    int run_set_auto_repair(const std::vector<std::string>& args)
    {
        if (args.size() != 2 || (args[1] != "on" && args[1] != "off"))
        {
            std::cerr << "usage: " + Brand::brand_command("--set-auto-repair <workspace_slug/repo_key> <on|off>") << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--set-auto-repair: ") << db.error() << std::endl;
            return 1;
        }

        // set_auto_repair is an
        // RW-hybrid — routed through Storage::retry_on_busy
        // instead of calling Storage directly (reasoning: see
        // --add-principal's own comment, above).
        auto applied = kaarne::Storage::retry_on_busy([&]() { return kaarne::Storage::set_auto_repair(*db, args[0], args[1] == "on"); });
        if (!applied)
        {
            std::cerr << Brand::brand_command("--set-auto-repair: ") << applied.error().message << std::endl;
            return 1;
        }
        if (!*applied)
        {
            std::cerr << Brand::brand_command("--set-auto-repair: no repo with root_path \"") << args[0] << "\" — index it (or --add-repo) first" << std::endl;
            return 1;
        }

        std::cout << "auto-repair " << args[1] << " for \"" << args[0] << "\".\n";
        return 0;
    }

    // `kaarne --backup <dir>` — the CLI wrapper: resolves the database the
    // same way every other admin subcommand does, then hands off to
    // backup_database above.
    int run_backup(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--backup <dir>") << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--backup: ") << db.error() << std::endl;
            return 1;
        }

        const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
        const std::string timestamp = std::format("{:%Y%m%d-%H%M%S}", now);

        if (auto result = backup_database(*db, args[0], timestamp); !result)
        {
            std::cerr << Brand::brand_command("--backup: ") << result.error() << std::endl;
            return 1;
        }
        return 0;
    }

    int run_reset_code_index(const std::vector<std::string>& args)
    {
        // Dev-phase wipe: everything the index can regenerate —
        // and ONLY that. Memories, plans, tasks, work links, workspaces,
        // principals, dirty-of-nothing aside, all untouched: they are the
        // things a re-index can NOT bring back. Tool-first destruction
        // (the standing critical no-raw-SQL-on-live preference applies to
        // the operator too); --confirm required so a stray shell history
        // replay can't fire it.
        if (args.size() != 1 || args[0] != "--confirm")
        {
            std::cerr << "usage: " + Brand::brand_command("--reset-code-index --confirm") << std::endl;
            std::cerr << "  Deletes every code-index table (files, symbols, blobs, edges, history," << std::endl;
            std::cerr << "  symbol embeddings, dirty marks) so the next index runs rebuild them fresh" << std::endl;
            std::cerr << "  under the repo-relative path convention. Memories, plans, tasks," << std::endl;
            std::cerr << "  workspaces and principals are untouched. Take a --backup first." << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--reset-code-index: ") << db.error() << std::endl;
            return 1;
        }

        // Child tables before their FK parents; one transaction so a
        // failure partway leaves the index whole rather than gutted.
        //
        // Uses Transaction::begin (Database.cpp:89), not a hand-rolled
        // DEFERRED `BEGIN;`: it does BEGIN IMMEDIATE, taking the write lock
        // up front instead of upgrading mid-transaction on the first DELETE.
        // Low real-world contention impact (this is an explicit, rare,
        // single-operator CLI command, not something every spawned process
        // hits), but kept consistent with the other transactions.
        auto transaction = Storage::Transaction::begin(*db);
        if (!transaction)
        {
            std::cerr << Brand::brand_command("--reset-code-index: ") << transaction.error().message << std::endl;
            return 1;
        }
        if (auto result = Storage::reset_code_index_tables(*db); !result)
        {
            std::cerr << Brand::brand_command("--reset-code-index: ") << result.error().message << std::endl;
            return 1; // Transaction's destructor rolls back
        }
        if (auto committed = transaction->commit(); !committed)
        {
            std::cerr << Brand::brand_command("--reset-code-index: ") << committed.error().message << std::endl;
            return 1;
        }
        std::cout << "code index reset — re-run index(action=\"directory\") per repo to rebuild under the relative-path convention" << std::endl;
        return 0;
    }

    // `kaarne --reap-worktrees --repo <root> [--dry-run]` — the operator
    // entry point into Orchestrator::reap_worktrees, the ONE reaper
    // (not a script) — the exact same function the dashboard
    // process's own daily tick (Mcp/Server.cpp) calls, just invoked here
    // offline, on demand. `--repo` is the main checkout's path on this
    // machine (same raw-filesystem-path convention as the `git` tool's
    // own `repoRoot` argument, ToolsGit.cpp) — required, since an offline
    // admin subcommand has no "current repo" of its own to default to.
    //
    // SAFETY: the real pass runs only against TempDir fixtures in tests;
    // a live run starts with `--dry-run`. Nothing in this function enforces
    // that itself — an offline CLI invocation has no "session" to confirm
    // within — the operator typing `--repo` (and omitting `--dry-run` only
    // once ready) is the enforcement. `--dry-run` prints the exact same table a real
    // pass would act on without deleting a single byte.
    //
    // `--include-non-canonical`:
    // OFF by default, same as Orchestrator::reap_worktrees'
    // own `include_non_canonical` parameter it maps straight onto — the
    // automatic reaper (this CLI included, by default) may only delete
    // what Kaarne itself provisioned (a session-<12 hex>[-verify]-shaped
    // worktree/build dir). A registered or stray worktree/build dir named
    // anything else (an older manual checkout, a hand-run experiment) is
    // always reported "skip (non-canonical)" and left alone UNLESS the
    // operator passes this flag explicitly, opting into the
    // "reap anything unchanged with no session row" behavior for this
    // one invocation only -- never a default, and never available to the
    // daemon's own unattended daily tick (Mcp/Server.cpp never passes it).
    //
    // A SECOND mode,
    // the session-AGE reaper (Orchestrator::reap_terminal_session_worktrees):
    //   kaarne --reap-worktrees [--dry-run] [--older-than H] [--include-dirty] [--repo <root>]
    // selected whenever `--repo` is absent OR `--older-than` is given.
    // Sweeps every repo with a local_root in this DB (or just `--repo`),
    // removing -- `git worktree remove --force`, branch KEPT -- each
    // worktree whose owning sessions have ALL been terminal for >= H hours
    // with no live pid, then its exact central build dir. H defaults to
    // the session_reap_after_hours setting (24 when that is 0/off); this
    // CLI deliberately ignores session_reap_enabled -- running it IS the
    // operator's decision. `--dry-run` prints the same table and deletes
    // nothing. `--include-dirty` also reaps checkouts with uncommitted
    // work (lost for good -- the branch only holds commits). The legacy
    // `--repo <root>` sweep above (no `--older-than`) is unchanged.
    //
    // `--include-unowned` (implies the
    // session-age mode) also reaps a worktree under the configured root that NO
    // agent_session row owns -- the hand-made fail-before/base trees -- plus its
    // central build dir, and an orphan build dir whose worktree is already gone.
    // Only when idle for >= `--unowned-older-than-days N` (default: the
    // reap_unowned_after_days setting, 7), the tree is clean (or --include-dirty,
    // alias --include-uncommitted), no process works inside it, and it is not on
    // the keep-list. ALWAYS run it with `--dry-run` first: that prints each
    // candidate with its checkout/build sizes and the totals.
    // The operator's step that removes old branches:
    //   kaarne --reap-worktrees --delete-listed-branches <file> --repo <root> [--merged-into <ref>] [--dry-run]
    // <file>: one "<40-hex sha> refs/heads/<name>" per line (the list the operator confirmed, made from the LIVE binary's
    // `--reap-worktrees --dry-run --list-branches`). A ref is deleted only when it still points at that sha, is RECORDED (a
    // gate attestation names the sha, or an agent_session row's working_dir ends in the ref's last name component) and is
    // MERGED into <ref> (default the repo's HEAD); everything else is kept and printed with its reason; a malformed line
    // refuses the whole file. It never selects by prefix (Orchestrator::delete_listed_branches). No other code runs it.
    static int run_delete_listed_branches(const std::optional<std::string>& list_file, const std::optional<std::string>& merged_into,
        const std::optional<std::string>& repo_root_arg, bool dry_run, bool other_reap_options)
    {
        if (!list_file || list_file->empty())
        {
            std::cerr << Brand::brand_command("--reap-worktrees: --merged-into only applies together with --delete-listed-branches <file>") << std::endl;
            return 1;
        }
        if (!repo_root_arg || repo_root_arg->empty())
        {
            std::cerr << Brand::brand_command("--reap-worktrees: --delete-listed-branches needs --repo <root> (the repository whose refs the file names)")
                      << std::endl;
            return 1;
        }
        if (other_reap_options)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: --delete-listed-branches takes only --repo, --merged-into and --dry-run") << std::endl;
            return 1;
        }
        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: ") << db.error() << std::endl;
            return 1;
        }
        auto records = kaarne::Orchestrator::load_session_age_records(*db);
        if (!records)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: could not read agent_session rows: ") << records.error().message << std::endl;
            return 1;
        }
        std::unordered_set<std::string> session_leaves;
        for (const auto& record : *records)
        {
            if (!record.working_dir.empty())
            {
                const std::string leaf = kaarne::utf8_string(kaarne::path_from_utf8(record.working_dir).filename());
                if (!leaf.empty())
                {
                    session_leaves.insert(leaf);
                }
            }
        }
        kaarne::Orchestrator::ListedBranchDeleteOptions options;
        options.dry_run = dry_run;
        if (merged_into)
        {
            options.merged_into = *merged_into;
        }
        options.is_recorded = [&db, &session_leaves](const std::string& ref, const std::string& sha) {
            const auto slash = ref.find_last_of('/');
            if (slash != std::string::npos && session_leaves.contains(ref.substr(slash + 1)))
            {
                return true;
            }
            auto rows = kaarne::Storage::list_gate_attestations_for_commit(*db, sha);
            return rows && !rows->empty();
        };
        auto report = kaarne::Orchestrator::delete_listed_branches(kaarne::path_from_utf8(*repo_root_arg), kaarne::path_from_utf8(*list_file), options);
        if (!report)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: --delete-listed-branches: ") << report.error().message << " -- nothing was deleted"
                      << std::endl;
            return 1;
        }
        std::cout << kaarne::Orchestrator::format_listed_branch_delete_report(*report);
        return report->refused || report->failed > 0 ? 1 : 0;
    }

    int run_reap_worktrees(const std::vector<std::string>& args)
    {
        std::optional<std::string> repo_root_arg;
        std::optional<double> older_than_hours;
        bool dry_run = false;
        bool include_non_canonical = false;
        bool include_dirty = false;
        bool include_unowned = false;
        bool list_branches = false;
        std::optional<std::string> delete_listed_branches_file; // the operator's confirmed list (see below)
        std::optional<std::string> merged_into;
        std::optional<double> unowned_older_than_days;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if (args[i] == "--include-unowned")
            {
                include_unowned = true;
            }
            else if (args[i] == "--list-branches")
            {
                list_branches = true;
            }
            else if (args[i] == "--delete-listed-branches" && i + 1 < args.size())
            {
                delete_listed_branches_file = args[++i];
            }
            else if (args[i] == "--merged-into" && i + 1 < args.size())
            {
                merged_into = args[++i];
            }
            else if (args[i] == "--unowned-older-than-days" && i + 1 < args.size())
            {
                const std::string& raw = args[++i];
                double parsed = 0.0;
                std::size_t consumed = 0;
                try
                {
                    parsed = std::stod(raw, &consumed);
                }
                catch (const std::exception&)
                {
                    consumed = 0;
                }
                if (consumed != raw.size() || !(parsed > 0.0) || parsed > 1.0e5)
                {
                    std::cerr << Brand::brand_command("--reap-worktrees: --unowned-older-than-days needs a positive number of days, got \"") << raw << "\""
                              << std::endl;
                    return 1;
                }
                unowned_older_than_days = parsed;
            }
            else if (args[i] == "--dry-run")
            {
                dry_run = true;
            }
            else if (args[i] == "--include-non-canonical")
            {
                include_non_canonical = true;
            }
            else if (args[i] == "--include-dirty" || args[i] == "--include-uncommitted")
            {
                include_dirty = true;
            }
            else if (args[i] == "--repo" && i + 1 < args.size())
            {
                repo_root_arg = args[++i];
            }
            else if (args[i] == "--older-than" && i + 1 < args.size())
            {
                const std::string& raw = args[++i];
                double parsed = 0.0;
                std::size_t consumed = 0;
                try
                {
                    parsed = std::stod(raw, &consumed);
                }
                catch (const std::exception&)
                {
                    consumed = 0;
                }
                if (consumed != raw.size() || !(parsed > 0.0) || parsed > 1.0e6)
                {
                    std::cerr << Brand::brand_command("--reap-worktrees: --older-than needs a positive number of hours, got \"") << raw << "\"" << std::endl;
                    return 1;
                }
                older_than_hours = parsed;
            }
            else
            {
                std::cerr << Brand::brand_command("--reap-worktrees: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (repo_root_arg && repo_root_arg->empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--reap-worktrees [--dry-run] [--older-than H] [--include-dirty] [--include-unowned [--unowned-older-than-days N]] [--list-branches] [--repo <root>]\n"
                         "       ") + Brand::brand_command("--reap-worktrees --repo <root> [--dry-run] [--include-non-canonical]   (legacy unchanged-checkout sweep)")
                      << std::endl;
            return 1;
        }

        if (delete_listed_branches_file || merged_into)
        {
            return run_delete_listed_branches(delete_listed_branches_file, merged_into, repo_root_arg, dry_run,
                older_than_hours.has_value() || include_dirty || include_unowned || include_non_canonical || list_branches ||
                    unowned_older_than_days.has_value());
        }

        if (unowned_older_than_days && !include_unowned)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: --unowned-older-than-days only applies together with --include-unowned") << std::endl;
            return 1;
        }
        const bool session_age_mode = !repo_root_arg || older_than_hours.has_value() || include_unowned;
        if (session_age_mode)
        {
            if (include_non_canonical)
            {
                std::cerr << Brand::brand_command("--reap-worktrees: --include-non-canonical only applies to the legacy `--repo <root>` sweep "
                             "(without --older-than); the session-age reaper only ever reaps Kaarne-provisioned worktrees")
                          << std::endl;
                return 1;
            }
            double hours = 0.0;
            if (older_than_hours)
            {
                hours = *older_than_hours;
            }
            else
            {
                const auto setting = kaarne::Orchestrator::resolve_session_reap_after_hours();
                hours = static_cast<double>(setting.hours > 0 ? setting.hours : kaarne::Orchestrator::kDefaultSessionReapAfterHours);
            }

            auto db = open_admin_database();
            if (!db)
            {
                std::cerr << Brand::brand_command("--reap-worktrees: ") << db.error() << std::endl;
                return 1;
            }
            auto records = kaarne::Orchestrator::load_session_age_records(*db);
            if (!records)
            {
                std::cerr << Brand::brand_command("--reap-worktrees: could not read agent_session rows: ") << records.error().message << std::endl;
                return 1;
            }
            std::vector<std::filesystem::path> repo_roots;
            if (repo_root_arg)
            {
                repo_roots.push_back(kaarne::path_from_utf8(*repo_root_arg));
            }
            else
            {
                // The same selection the daemon's reap ticks make -- one pass
                // per git repository at its top-level; every skipped registration is printed, one line each.
                auto selection = kaarne::Orchestrator::select_reap_repo_roots(kaarne::Orchestrator::load_local_repo_roots(*db));
                for (const auto& skip : selection.skipped)
                {
                    std::cout << kaarne::Orchestrator::format_reap_repo_root_skip(skip) << std::endl;
                }
                repo_roots = std::move(selection.roots);
            }
            if (repo_roots.empty())
            {
                std::cout << "no repo with a local_root in this database -- nothing to sweep (pass --repo <root>)" << std::endl;
                return 0;
            }

            kaarne::Orchestrator::SessionAgeReapOptions options;
            options.older_than_hours = hours;
            options.dry_run = dry_run;
            options.include_dirty = include_dirty;
            options.measure_sizes = true;
            if (list_branches)
            {
                options.list_branches = true;
                options.commit_attested = [&db](const std::string& sha) {
                    auto rows = kaarne::Storage::list_gate_attestations_for_commit(*db, sha);
                    return rows && !rows->empty();
                };
            }
            if (include_unowned)
            {
                options.include_unowned = true;
                options.unowned_older_than_days = unowned_older_than_days
                    ? *unowned_older_than_days
                    : static_cast<double>(kaarne::Orchestrator::resolve_reap_unowned_after_days().days);
            }
            if (!dry_run)
            {
                options.refresh_records = [&db]() -> std::optional<std::vector<kaarne::Orchestrator::SessionAgeRecord>> {
                    auto fresh = kaarne::Orchestrator::load_session_age_records(*db);
                    if (!fresh)
                    {
                        return std::nullopt;
                    }
                    return std::move(*fresh);
                };
            }

            int exit_code = 0;
            for (const auto& repo_root : repo_roots)
            {
                auto report = kaarne::Orchestrator::reap_terminal_session_worktrees(repo_root, *records, options);
                if (!report)
                {
                    std::cerr << Brand::brand_command("--reap-worktrees: repo ") << kaarne::utf8_string(repo_root) << ": " << report.error().message
                              << std::endl;
                    exit_code = 1;
                    continue;
                }
                std::cout << kaarne::Orchestrator::format_session_age_reap_table(*report);
            }
            return exit_code;
        }
        if (list_branches)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: --list-branches only applies to the session-age reaper (omit --repo, or add "
                         "--older-than H)")
                      << std::endl;
            return 1;
        }
        if (include_dirty)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: --include-dirty only applies to the session-age reaper (omit --repo, or add "
                         "--older-than H)")
                      << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: ") << db.error() << std::endl;
            return 1;
        }

        const std::filesystem::path repo_root = kaarne::path_from_utf8(*repo_root_arg);
        auto session_lookup = build_reap_session_lookup(*db);
        // The same live guard the daemon's sweep passes (Server.cpp run_sweep), so
        // this listing -- and a real CLI pass -- keeps the build dir of a running, sleeping or young session exactly as
        // the daemon would, re-reading the rows right before each build-dir delete.
        kaarne::Orchestrator::SweepLiveGuard live_guard;
        {
            const int hold_hours = kaarne::Orchestrator::resolve_session_reap_after_hours().hours;
            live_guard.hold_hours =
                static_cast<double>(hold_hours > 0 ? hold_hours : kaarne::Orchestrator::kDefaultSessionReapAfterHours);
        }
        live_guard.refresh_records = [&db]() -> std::optional<std::vector<kaarne::Orchestrator::SessionAgeRecord>> {
            auto fresh = kaarne::Orchestrator::load_session_age_records(*db);
            if (!fresh)
            {
                return std::nullopt;
            }
            return std::move(*fresh);
        };
        auto report = kaarne::Orchestrator::reap_worktrees(
            repo_root, session_lookup, dry_run, include_non_canonical, /*min_build_idle_hours=*/0.0, live_guard);
        if (!report)
        {
            std::cerr << Brand::brand_command("--reap-worktrees: ") << report.error().message << std::endl;
            return 1;
        }

        std::cout << kaarne::Orchestrator::format_reap_report_table(*report);
        return 0;
    }

    // `kaarne --reap-quick-chat [--dry-run | --confirm-delete] [--older-than-days N]`
    // -- The
    // operator's entry point into Orchestrator::sweep_quick_chat_scratch, the
    // SAME function the daemon's startup sweep + daily tick and the session
    // DELETE route call. Sweeps the per-session scratch directories under
    // central_quick_chat_root() (default ~/.kaarne/quick-chat, or
    // KAARNE_QUICK_CHAT_ROOT): a dir is removed only when no live/needsInput
    // session row owns it, none of its rows' pids is alive, and every owning
    // row has been terminal for >= N days (default: quick_chat_scratch_reap_
    // days, 7 when that is 0) -- or NO row owns it at all (and it is older
    // than a 1h launch grace). Output: one table row per directory (state,
    // age in days, path, sessions, reason) plus a summary line.
    //   --dry-run         print exactly that table and delete nothing.
    //   --confirm-delete  the ONLY way to a real pass; without it (and
    //                     without --dry-run) the verb refuses (exit 2) and
    //                     deletes nothing. Run --dry-run first.
    // Reads the session rows read-only (open_admin_database: KAARNE_REPO_ROOT >
    // KAARNE_PROJECT_ROOT > CLAUDE_PROJECT_DIR precedence).
    int run_reap_quick_chat(const std::vector<std::string>& args)
    {
        bool dry_run = false;
        bool confirm_delete = false;
        std::optional<double> older_than_days;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if (args[i] == "--dry-run")
            {
                dry_run = true;
            }
            else if (args[i] == "--confirm-delete")
            {
                confirm_delete = true;
            }
            else if (args[i] == "--older-than-days" && i + 1 < args.size())
            {
                const std::string& raw = args[++i];
                double parsed = 0.0;
                std::size_t consumed = 0;
                try
                {
                    parsed = std::stod(raw, &consumed);
                }
                catch (const std::exception&)
                {
                    consumed = 0;
                }
                if (consumed != raw.size() || !(parsed >= 0.0) || parsed > 1.0e5)
                {
                    std::cerr << Brand::brand_command("--reap-quick-chat: --older-than-days needs a non-negative number of days, got \"") << raw << "\""
                              << std::endl;
                    return 1;
                }
                older_than_days = parsed;
            }
            else
            {
                std::cerr << Brand::brand_command("--reap-quick-chat: unrecognized argument \"") << args[i] << "\"" << std::endl;
                return 1;
            }
        }
        if (dry_run && confirm_delete)
        {
            std::cerr << Brand::brand_command("--reap-quick-chat: --dry-run and --confirm-delete are mutually exclusive") << std::endl;
            return 1;
        }
        if (!dry_run && !confirm_delete)
        {
            std::cerr << Brand::brand_command("--reap-quick-chat: refusing to delete without an explicit --confirm-delete.\n"
                         "usage: ") + Brand::brand_command("--reap-quick-chat --dry-run [--older-than-days N]      (prints what would go, deletes nothing)\n"
                         "       ") + Brand::brand_command("--reap-quick-chat --confirm-delete [--older-than-days N]   (real pass; run the dry run first)")
                      << std::endl;
            return 2;
        }

        double days = static_cast<double>(kaarne::Orchestrator::kDefaultQuickChatScratchReapDays);
        if (older_than_days)
        {
            days = *older_than_days;
        }
        else if (const auto setting = kaarne::Orchestrator::resolve_quick_chat_scratch_reap_days(); setting.days > 0)
        {
            days = static_cast<double>(setting.days);
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--reap-quick-chat: ") << db.error() << std::endl;
            return 1;
        }
        auto records = kaarne::Orchestrator::load_session_age_records(*db);
        if (!records)
        {
            std::cerr << Brand::brand_command("--reap-quick-chat: could not read agent_session rows: ") << records.error().message << std::endl;
            return 1;
        }

        kaarne::Orchestrator::QuickChatScratchSweepOptions options;
        options.older_than_days = days;
        options.dry_run = dry_run;
        options.profile_dir = kaarne::Orchestrator::quick_chat_sweep_profile_dir();
        if (!dry_run)
        {
            options.refresh_records = [&db]() -> std::optional<std::vector<kaarne::Orchestrator::SessionAgeRecord>> {
                auto fresh = kaarne::Orchestrator::load_session_age_records(*db);
                if (!fresh)
                {
                    return std::nullopt;
                }
                return std::move(*fresh);
            };
        }
        auto report = kaarne::Orchestrator::sweep_quick_chat_scratch(kaarne::Orchestrator::central_quick_chat_root(), *records, options);
        if (!report)
        {
            std::cerr << Brand::brand_command("--reap-quick-chat: ") << report.error().message << std::endl;
            return 1;
        }
        std::cout << kaarne::Orchestrator::format_quick_chat_scratch_table(*report);
        return report->failed > 0 ? 1 : 0;
    }

    // See AdminCli.hpp. Same --dry-run / --confirm-delete shape as
    // --reap-quick-chat: neither given is refused (exit 2), never a default
    // purge.
    int run_memory(const std::vector<std::string>& args)
    {
        static const std::string kUsage =
            "usage: " + Brand::brand_command("memory prune --dry-run [--retention-days N]          (lists what would be purged; writes nothing)\n"
            "       ") + Brand::brand_command("memory prune --confirm-delete [--retention-days N]   (purges to tombstones; run the dry run first)");
        if (args.empty() || args[0] != "prune")
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }
        bool dry_run = false;
        bool confirm_delete = false;
        std::optional<int> retention_days;
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--dry-run")
            {
                dry_run = true;
            }
            else if (args[i] == "--confirm-delete")
            {
                confirm_delete = true;
            }
            else if (args[i] == "--retention-days" && i + 1 < args.size())
            {
                const std::string& raw = args[++i];
                const auto parsed = kaarne::Orchestrator::parse_worktree_cap(raw);
                if (!parsed || *parsed > kaarne::Orchestrator::kMaxSupersededRetentionDays)
                {
                    std::cerr << Brand::brand_command("memory prune: --retention-days needs a whole number of days 0..")
                              << kaarne::Orchestrator::kMaxSupersededRetentionDays << ", got \"" << raw << "\"" << std::endl;
                    return 1;
                }
                retention_days = *parsed;
            }
            else
            {
                std::cerr << Brand::brand_command("memory prune: unrecognized argument \"") << args[i] << "\"\n" << kUsage << std::endl;
                return 1;
            }
        }
        if (dry_run && confirm_delete)
        {
            std::cerr << Brand::brand_command("memory prune: --dry-run and --confirm-delete are mutually exclusive") << std::endl;
            return 1;
        }
        if (!dry_run && !confirm_delete)
        {
            std::cerr << Brand::brand_command("memory prune: refusing to purge without an explicit --confirm-delete.\n") << kUsage << std::endl;
            return 2;
        }

        const int days = retention_days ? *retention_days : kaarne::Orchestrator::resolve_superseded_retention_days().days;

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("memory prune: ") << db.error() << std::endl;
            return 1;
        }
        kaarne::Storage::SupersededPruneOptions options;
        options.retention_days = days;
        options.dry_run = dry_run;
        auto report = kaarne::Storage::prune_superseded_memories(*db, options);
        if (!report)
        {
            std::cerr << Brand::brand_command("memory prune: ") << report.error().message << std::endl;
            return 1;
        }
        if (!report->pruned.empty())
        {
            std::cout << (dry_run ? "would-prune" : "pruned") << "\tmemory_id\tkind\tcreated_at\tsuperseded_at\tlast_surfaced_at\tsuperseded_by\ttitle\n";
            for (const auto& m : report->pruned)
            {
                std::cout << (dry_run ? "would-prune" : "pruned") << '\t' << m.memory_id << '\t' << m.kind << '\t' << m.created_at << '\t'
                          << m.superseded_at << '\t' << (m.last_surfaced_at.empty() ? "never" : m.last_surfaced_at) << '\t'
                          << m.superseded_by << '\t' << m.title.substr(0, 80) << '\n';
            }
        }
        std::cout << kaarne::Storage::format_superseded_prune_summary(*report) << std::endl;
        return 0;
    }

    // `kaarne --write-build-presets [--allow-worktree] [<repo-root>]` —
    // a developer's primary checkout (where the IDE actually opens the
    // project) never goes through provision_worktree, so it never got
    // CMakeUserPresets.json / the build launchers at all — see Orchestrator::write_build_presets_
    // for_checkout's own doc comment (Worktree.hpp) for the fix and its
    // naming/idempotency contract. `<repo-root>` is optional; when
    // omitted this resolves it the SAME way open_admin_database resolves
    // the database path (resolve_database_path's own precedence:
    // KAARNE_REPO_ROOT, then KAARNE_PROJECT_ROOT, then CLAUDE_PROJECT_DIR,
    // then cwd) — deliberately NOT open_admin_database itself, since this
    // subcommand needs the resolved directory, not a database path built
    // from it, and never opens a Database at all (no DB dependency for
    // this operation, unlike every subcommand above). `--allow-worktree`
    // is the explicit override for
    // write_build_presets_for_checkout's own default refusal when the
    // resolved target turns out to be a linked worktree — see that
    // function's own header comment for exactly what it does and does
    // not bypass.
    int run_write_build_presets(const std::vector<std::string>& args)
    {
        // `--allow-worktree` is the
        // operator's explicit override for write_build_presets_for_
        // checkout's own default refusal on a linked worktree (see that
        // function's header comment, Worktree.hpp) -- pulled out of
        // `args` before the positional <repo-root> count check below so
        // it can appear anywhere on the command line, same as any other
        // flag would.
        bool allow_worktree = false;
        std::vector<std::string> positional;
        positional.reserve(args.size());
        for (const auto& arg : args)
        {
            if (arg == "--allow-worktree")
            {
                allow_worktree = true;
            }
            else
            {
                positional.push_back(arg);
            }
        }

        if (positional.size() > 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--write-build-presets [--allow-worktree] [<repo-root>]") << std::endl;
            return 1;
        }

        std::filesystem::path repo_root;
        if (!positional.empty() && !positional[0].empty())
        {
            repo_root = kaarne::path_from_utf8(positional[0]);
        }
        else if (auto repo_root_env = brand_env("REPO_ROOT"); repo_root_env && !repo_root_env->empty())
        {
            repo_root = kaarne::path_from_utf8(*repo_root_env);
        }
        else if (auto project_root_env = brand_env("PROJECT_ROOT"); project_root_env && !project_root_env->empty())
        {
            repo_root = kaarne::path_from_utf8(*project_root_env);
        }
        else if (auto claude_dir_env = getenv_string("CLAUDE_PROJECT_DIR"); claude_dir_env && !claude_dir_env->empty())
        {
            repo_root = kaarne::path_from_utf8(*claude_dir_env);
        }
        else
        {
            repo_root = std::filesystem::current_path();
        }

        auto written = kaarne::Orchestrator::write_build_presets_for_checkout(repo_root, "", allow_worktree);
        if (!written)
        {
            std::cerr << Brand::brand_command("--write-build-presets: ") << written.error().message << std::endl;
            // Error::code == 2 is write_build_presets_for_checkout's own
            // deliberate "no detectable build system" signal (see its own
            // doc comment) -- every other failure (a write error, a bad
            // repo-root) stays exit 1, same as every other subcommand's
            // generic-failure convention.
            return written.error().code == 2 ? 2 : 1;
        }

        std::cout << kaarne::utf8_string(written->presets_path) << std::endl;
        std::cout << kaarne::utf8_string(written->launcher_bat_path) << std::endl;
        std::cout << kaarne::utf8_string(written->launcher_sh_path) << std::endl;
        return 0;
    }

    // `kaarne --write-build-launchers [--check] <worktree>`: re-render an
    // existing Kaarne worktree's kaarne-build.bat/.sh from THIS binary's
    // template (Orchestrator::write_worktree_build_launchers, Worktree.hpp).
    // Prints one `<path>: current|rewritten|STALE` line per launcher. Exit 0
    // = both now match this binary's template (with --check: already
    // matched), 3 = --check found a difference, 2 = not a Kaarne-provisioned
    // linked worktree, 1 = usage/write error. No Storage::Database opened.
    int run_write_build_launchers(const std::vector<std::string>& args)
    {
        bool check_only = false;
        std::vector<std::string> positional;
        for (const auto& arg : args)
        {
            if (arg == "--check")
            {
                check_only = true;
            }
            else
            {
                positional.push_back(arg);
            }
        }
        if (positional.size() != 1 || positional[0].empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--write-build-launchers [--check] <worktree>") << std::endl;
            return 1;
        }
        auto rendered = kaarne::Orchestrator::write_worktree_build_launchers(kaarne::path_from_utf8(positional[0]), check_only);
        if (!rendered)
        {
            std::cerr << Brand::brand_command("--write-build-launchers: ") << rendered.error().message << std::endl;
            return rendered.error().code == 2 ? 2 : 1;
        }
        const auto state = [&](bool was_current) {
            return was_current ? "current" : (check_only ? "STALE (differs from this binary's template)" : "rewritten");
        };
        std::cout << kaarne::utf8_string(rendered->bat_path) << ": " << state(rendered->bat_was_current) << std::endl;
        std::cout << kaarne::utf8_string(rendered->sh_path) << ": " << state(rendered->sh_was_current) << std::endl;
        return (check_only && !(rendered->bat_was_current && rendered->sh_was_current)) ? 3 : 0;
    }

    namespace
    {
        // `--set-root`/`--show-roots`'s shared name -> RootKind parse.
        // "build"/"cache"/"worktrees" — the same three words the
        // CLI shape names, never the env var or config.json
        // spelling (KAARNE_BUILD_ROOT / build_root) to keep the command
        // line itself short.
        [[nodiscard]] std::optional<kaarne::Orchestrator::RootKind> parse_root_kind(const std::string& text)
        {
            if (text == "build")
            {
                return kaarne::Orchestrator::RootKind::Build;
            }
            if (text == "cache")
            {
                return kaarne::Orchestrator::RootKind::Cache;
            }
            if (text == "worktrees")
            {
                return kaarne::Orchestrator::RootKind::Worktrees;
            }
            return std::nullopt;
        }
    } // namespace

    // `kaarne --set-root <build|cache|worktrees> <path>` —
    // validates/creates `<path>`, writes it into
    // config.json (Orchestrator::RootsConfig::set_root), and prints the
    // resolved value that write produced. Note this does NOT clear a
    // same-named env var still exported in the CURRENT shell — see
    // RootsConfig::set_root's own doc comment for why that's the correct,
    // intentional behavior (env still wins at read time in a shell that
    // has it; every OTHER process on the machine, which never had it, now
    // sees the value this just persisted).
    int run_set_root(const std::vector<std::string>& args)
    {
        if (args.size() != 2)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-root <build|cache|worktrees> <path>") << std::endl;
            return 1;
        }

        const auto kind = parse_root_kind(args[0]);
        if (!kind)
        {
            std::cerr << Brand::brand_command("--set-root: unknown root \"") << args[0] << "\" (expected build, cache, or worktrees)" << std::endl;
            return 1;
        }

        auto resolved = kaarne::Orchestrator::set_root(*kind, kaarne::path_from_utf8(args[1]));
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-root: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << kaarne::utf8_string(*resolved) << std::endl;
        return 0;
    }

    // `kaarne --show-roots` — prints
    // each of the three roots' resolved value and its source (env|config|
    // default) on its own line, `<root>\t<value>\t<source>` — exactly
    // what a shell with no KAARNE_*_ROOT exported would actually resolve,
    // which is what is needed to debug a preset writer that silently fell
    // back to ~/.kaarne because the process that ran it never inherited a
    // shell-only env var.
    int run_show_roots(const std::vector<std::string>& args)
    {
        if (!args.empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--show-roots") << std::endl;
            return 1;
        }

        static constexpr std::pair<const char*, kaarne::Orchestrator::RootKind> kRoots[] = {
            {"build", kaarne::Orchestrator::RootKind::Build},
            {"cache", kaarne::Orchestrator::RootKind::Cache},
            {"worktrees", kaarne::Orchestrator::RootKind::Worktrees},
        };

        for (const auto& [label, kind] : kRoots)
        {
            const auto resolution = kaarne::Orchestrator::resolve_root_with_source(kind);
            std::cout << label << '\t' << kaarne::utf8_string(resolution.value) << '\t'
                       << kaarne::Orchestrator::root_source_label(resolution.source) << std::endl;
        }

        // Same
        // `<label>\t<value>\t<source>` shape as the three roots above,
        // plus a fourth line with no "source" column of its own
        // (`build_used_bytes` is a live filesystem measurement, not a
        // configured value with a provenance to report) for the current
        // total across build_root().
        {
            const auto budget = kaarne::Orchestrator::resolve_build_budget_bytes();
            std::cout << "build_budget_bytes\t" << budget.bytes << '\t' << kaarne::Orchestrator::root_source_label(budget.source)
                       << std::endl;
        }
        {
            const auto reap_mode = kaarne::Orchestrator::resolve_build_reap_mode();
            std::cout << "build_reap\t" << reap_mode.mode << '\t' << kaarne::Orchestrator::root_source_label(reap_mode.source)
                       << std::endl;
        }
        std::cout << "build_used_bytes\t" << kaarne::Orchestrator::build_root_used_bytes() << '\t' << "-" << std::endl;

        // Same
        // `<label>\t<value>\t<source>` shape as build_budget_bytes/
        // build_reap above; "0" prints literally (never "unlimited"
        // here — that reading lives in the launch-refusal message and
        // the CLI usage text, not this machine-parseable table).
        {
            const auto cap = kaarne::Orchestrator::resolve_max_worktrees_per_repo();
            std::cout << "max_worktrees_per_repo\t" << cap.value << '\t' << kaarne::Orchestrator::root_source_label(cap.source)
                       << std::endl;
        }

        // Same `<label>\t<value>\t<source>`
        // shape as every other setting above. Prints the backend and,
        // when configured, the endpoint/bucket/region/prefix/use_ssl —
        // NEVER a secret, because none of those fields (nor config.json
        // itself) ever holds one: AWS_ACCESS_KEY_ID/AWS_SECRET_ACCESS_KEY
        // live only in the daemon's/runner's own process environment, per
        // RootsConfig.hpp's own header comment. `backend_source` is the
        // only field with a tracked provenance (env|config|default) —
        // the s3_* fields don't get their own row-per-source treatment,
        // same "one resolution, not five" shape build_budget/build_reap
        // already use for their own sub-fields.
        {
            const auto backend = kaarne::Orchestrator::resolve_cache_backend();
            std::cout << "cache_backend\t" << kaarne::Orchestrator::cache_backend_label(backend.config.backend) << '\t'
                       << kaarne::Orchestrator::root_source_label(backend.backend_source) << std::endl;
            if (backend.config.backend == kaarne::Orchestrator::CacheBackend::S3)
            {
                std::cout << "cache_s3_endpoint\t" << backend.config.s3_endpoint.value_or("(unset)") << '\t' << "-" << std::endl;
                std::cout << "cache_s3_bucket\t" << backend.config.s3_bucket.value_or("(unset)") << '\t' << "-" << std::endl;
                std::cout << "cache_s3_region\t" << backend.config.s3_region.value_or("(unset)") << '\t' << "-" << std::endl;
                std::cout << "cache_s3_key_prefix\t" << backend.config.s3_key_prefix << '\t' << "-" << std::endl;
                std::cout << "cache_s3_use_ssl\t" << (backend.config.s3_use_ssl ? "true" : "false") << '\t' << "-" << std::endl;
            }
        }

        // Same
        // `<label>\t<value>\t<source>` shape as every other setting above.
        // `census_pause_during_gate` has no dedicated `--set-*` CLI (only
        // the interval has one) but is
        // still printed here since it's resolved the same env>config>
        // default way and is just as much a "what would this daemon
        // actually do" fact worth showing.
        {
            const auto census_interval = kaarne::Orchestrator::resolve_census_interval_seconds();
            std::cout << "census_interval_seconds\t" << census_interval.seconds << '\t'
                       << kaarne::Orchestrator::root_source_label(census_interval.source) << std::endl;
        }
        {
            const auto census_pause = kaarne::Orchestrator::resolve_census_pause_during_gate();
            std::cout << "census_pause_during_gate\t" << (census_pause.value ? "true" : "false") << '\t'
                       << kaarne::Orchestrator::root_source_label(census_pause.source) << std::endl;
        }
        // The
        // session-age reaper's own two settings, same shape.
        {
            const auto session_reap = kaarne::Orchestrator::resolve_session_reap_enabled();
            std::cout << "session_reap_enabled\t" << (session_reap.value ? "true" : "false") << '\t'
                       << kaarne::Orchestrator::root_source_label(session_reap.source) << std::endl;
        }
        {
            const auto session_reap_hours = kaarne::Orchestrator::resolve_session_reap_after_hours();
            std::cout << "session_reap_after_hours\t" << session_reap_hours.hours << '\t'
                       << kaarne::Orchestrator::root_source_label(session_reap_hours.source) << std::endl;
        }
        // The build reaper's age floor and
        // the reap thread's run interval, same shape.
        {
            const auto build_reap_hours = kaarne::Orchestrator::resolve_build_reap_after_hours();
            std::cout << "build_reap_after_hours\t" << build_reap_hours.hours << '\t'
                       << kaarne::Orchestrator::root_source_label(build_reap_hours.source) << std::endl;
        }
        {
            const auto interval = kaarne::Orchestrator::resolve_reap_run_interval_hours();
            // format_hours, never `<< double`: independent of std::cout's flags (gate).
            std::cout << "reap_run_interval_hours\t" << kaarne::Orchestrator::format_hours(interval.hours) << '\t'
                       << kaarne::Orchestrator::root_source_label(interval.source) << std::endl;
        }
        // The indexer's two budgets.
        {
            const auto index_depth = kaarne::Orchestrator::resolve_index_max_depth();
            std::cout << "index_max_depth\t" << index_depth.value << '\t'
                       << kaarne::Orchestrator::root_source_label(index_depth.source) << std::endl;
        }
        {
            const auto index_budget = kaarne::Orchestrator::resolve_index_walk_budget_entries();
            std::cout << "index_walk_budget_entries\t" << index_budget.value << '\t'
                       << kaarne::Orchestrator::root_source_label(index_budget.source) << std::endl;
        }

        // Same
        // `<label>\t<value>\t<source>` shape as every other setting above.
        {
            const auto test_concurrency = kaarne::Orchestrator::resolve_test_concurrency();
            std::cout << "test_concurrency\t" << test_concurrency.value << '\t'
                       << kaarne::Orchestrator::root_source_label(test_concurrency.source) << std::endl;
        }
        {
            const auto build_concurrency = kaarne::Orchestrator::resolve_build_concurrency();
            std::cout << "build_concurrency\t" << build_concurrency.value << '\t'
                       << kaarne::Orchestrator::root_source_label(build_concurrency.source) << std::endl;
        }
        return 0;
    }

    // `kaarne --set-build-budget <bytes|NG>`. See this
    // function's own AdminCli.hpp declaration comment; same "validate,
    // persist, echo the resolved value" shape as run_set_root.
    int run_set_build_budget(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-build-budget <bytes|NG>") << std::endl;
            return 1;
        }

        auto resolved = kaarne::Orchestrator::set_build_budget_bytes(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-build-budget: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-build-reap auto|manual`.
    int run_set_build_reap(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-build-reap auto|manual") << std::endl;
            return 1;
        }

        auto resolved = kaarne::Orchestrator::set_build_reap_mode(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-build-reap: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-max-worktrees <n>`. See this function's
    // own AdminCli.hpp declaration comment; same "validate, persist, echo
    // the resolved value" shape as run_set_build_budget.
    int run_set_max_worktrees(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-max-worktrees <n>") << std::endl;
            return 1;
        }

        auto resolved = kaarne::Orchestrator::set_max_worktrees_per_repo(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-max-worktrees: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-census-interval <seconds>`. See
    // this function's own AdminCli.hpp declaration comment; same
    // "validate, persist, echo the resolved value" shape as run_set_max_
    // worktrees.
    int run_set_census_interval(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-census-interval <seconds>") << std::endl;
            return 1;
        }

        auto resolved = kaarne::Orchestrator::set_census_interval_seconds(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-census-interval: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-session-reap on|off`: same "validate, persist, echo the resolved value" shape as
    // run_set_census_interval; the daemon's reap thread re-reads it every
    // tick, so no restart is needed.
    int run_set_session_reap(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-session-reap on|off") << std::endl;
            return 1;
        }
        auto resolved = kaarne::Orchestrator::set_session_reap_enabled(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-session-reap: ") << resolved.error().message << std::endl;
            return 1;
        }
        std::cout << (*resolved ? "on" : "off") << std::endl;
        return 0;
    }

    // `kaarne --set-session-reap-hours <H>`:
    // whole hours >= 24 only (the shared
    // validate_reap_after_hours); off is `--set-session-reap off`.
    int run_set_session_reap_hours(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-session-reap-hours <hours>   (whole hours, 24..8760; off = --set-session-reap off)")
                      << std::endl;
            return 1;
        }
        auto resolved = kaarne::Orchestrator::set_session_reap_after_hours(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-session-reap-hours: ") << resolved.error().message << std::endl;
            return 1;
        }
        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-build-reap-hours <H>`:
    // same shared validator as --set-session-reap-hours (whole hours >= 24).
    int run_set_build_reap_hours(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-build-reap-hours <hours>   (whole hours, 24..8760, default 24)") << std::endl;
            return 1;
        }
        auto resolved = kaarne::Orchestrator::set_build_reap_after_hours(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-build-reap-hours: ") << resolved.error().message << std::endl;
            return 1;
        }
        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-reap-interval <H>`: how
    // often the daemon's reap thread runs its sweep (0.25..168 h, default
    // 24; fractions allowed). The running daemon re-reads it at every
    // re-arm (at most one current interval later; a dashboard save
    // re-arms at once).
    int run_set_reap_interval(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-reap-interval <hours>   (0.25..168, default 24; e.g. 6 or 0.5)") << std::endl;
            return 1;
        }
        auto resolved = kaarne::Orchestrator::set_reap_run_interval_hours(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-reap-interval: ") << resolved.error().message << std::endl;
            return 1;
        }
        std::cout << kaarne::Orchestrator::format_hours(*resolved) << std::endl; // never `<< double` (gate)
        return 0;
    }

    // `kaarne --set-index-max-depth <N>`.
    // The index tool reads the setting fresh on every call, so no restart.
    int run_set_index_max_depth(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-index-max-depth <N>   (1..256, default 32)") << std::endl;
            return 1;
        }
        auto resolved = kaarne::Orchestrator::set_index_max_depth(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-index-max-depth: ") << resolved.error().message << std::endl;
            return 1;
        }
        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-index-walk-budget <N>`.
    int run_set_index_walk_budget(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-index-walk-budget <N>   (1000..10000000, default 200000)") << std::endl;
            return 1;
        }
        auto resolved = kaarne::Orchestrator::set_index_walk_budget_entries(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-index-walk-budget: ") << resolved.error().message << std::endl;
            return 1;
        }
        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-test-concurrency <n>`. See this function's own
    // AdminCli.hpp declaration comment; same "validate, persist, echo the
    // resolved value" shape as run_set_max_worktrees. Orchestrator::
    // BuildJobScheduler re-resolves this fresh every scheduling decision,
    // so a change here takes effect for the next queued/run job without a
    // daemon restart.
    int run_set_test_concurrency(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-test-concurrency <n>") << std::endl;
            return 1;
        }

        auto resolved = kaarne::Orchestrator::set_test_concurrency(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-test-concurrency: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << *resolved << std::endl;
        return 0;
    }

    // `kaarne --set-build-concurrency <n>`. Same shape as run_set_test_
    // concurrency, against build_concurrency.
    int run_set_build_concurrency(const std::vector<std::string>& args)
    {
        if (args.size() != 1)
        {
            std::cerr << "usage: " + Brand::brand_command("--set-build-concurrency <n>") << std::endl;
            return 1;
        }

        auto resolved = kaarne::Orchestrator::set_build_concurrency(args[0]);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-build-concurrency: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << *resolved << std::endl;
        return 0;
    }

    // See AdminCli.hpp.
    int run_gate(const std::vector<std::string>& args)
    {
        const std::string kUsage =
            "usage: " + Brand::brand_command("gate take --owner \"<who>\" --winpid <pid> [--dir <gate-lock-dir>] [--timeout-sec <s>]\n"
            "       ") + Brand::brand_command("gate queue [--dir <gate-lock-dir>]\n"
            "       ") + Brand::brand_command("gate release --owner \"<who>\" [--dir <gate-lock-dir>]\n");
        if (args.empty() || (args[0] != "take" && args[0] != "queue" && args[0] != "release"))
        {
            std::cerr << kUsage;
            return 2;
        }
        const bool take = args[0] == "take";
        const bool release = args[0] == "release";
        std::optional<std::string> owner;
        std::optional<std::string> dir_arg;
        std::optional<long long> winpid;
        long long timeout_sec = 540;
        const auto parse_number = [](const std::string& text) -> std::optional<long long> {
            if (text.empty() || text.size() > 18 || text.find_first_not_of("0123456789") != std::string::npos)
            {
                return std::nullopt;
            }
            return std::stoll(text);
        };
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            const bool has_value = i + 1 < args.size();
            if (args[i] == "--dir" && has_value)
            {
                dir_arg = args[++i];
            }
            else if ((take || release) && args[i] == "--owner" && has_value)
            {
                owner = args[++i];
            }
            else if (take && args[i] == "--winpid" && has_value)
            {
                winpid = parse_number(args[++i]);
                if (!winpid || *winpid <= 0)
                {
                    std::cerr << Brand::brand_command("gate take: --winpid must be a positive integer\n") << kUsage;
                    return 2;
                }
            }
            else if (take && args[i] == "--timeout-sec" && has_value)
            {
                const auto parsed = parse_number(args[++i]);
                if (!parsed)
                {
                    std::cerr << Brand::brand_command("gate take: --timeout-sec must be a non-negative integer\n") << kUsage;
                    return 2;
                }
                timeout_sec = *parsed;
            }
            else
            {
                std::cerr << Brand::brand_command("gate: unexpected argument \"") << args[i] << "\"\n" << kUsage;
                return 2;
            }
        }
        const std::filesystem::path gate_dir =
            dir_arg ? kaarne::path_from_utf8(*dir_arg) : kaarne::Orchestrator::resolve_gate_lock_dir().value;
        const std::filesystem::path ticket_dir = kaarne::Orchestrator::gate_ticket_dir(gate_dir);

        // The manual holder's own
        // ownership-checked release (release_manual_gate_lock): 0 = released
        // or no lock, 1 = refused/failed (the lock is left exactly as is).
        if (release)
        {
            if (!owner || owner->empty() || owner->find_first_of("\r\n") != std::string::npos)
            {
                std::cerr << Brand::brand_command("gate release: --owner \"<who>\" is required (one line; the text your `gate take --owner` used)\n") << kUsage;
                return 2;
            }
            std::string judged;
            const auto result = kaarne::Orchestrator::release_manual_gate_lock(gate_dir, *owner, &judged);
            const std::string dir_text = kaarne::utf8_string(gate_dir);
            switch (result)
            {
            case kaarne::Orchestrator::ManualGateRelease::Absent:
                std::cout << "no lock " << dir_text << std::endl;
                return 0;
            case kaarne::Orchestrator::ManualGateRelease::Released:
                std::cout << "released " << dir_text << " (owner: " << judged << ")" << std::endl;
                return 0;
            case kaarne::Orchestrator::ManualGateRelease::NoOwnerRecord:
                std::cerr << Brand::brand_command("gate release: refused -- ") << dir_text << " has no owner.txt, so ownership cannot be verified; left untouched"
                          << std::endl;
                return 1;
            case kaarne::Orchestrator::ManualGateRelease::DaemonOwner:
                std::cerr << Brand::brand_command("gate release: refused -- ") << dir_text << " is held by a daemon build job (" << judged
                          << "); only that job (or `build action=cancel`) releases it; left untouched" << std::endl;
                return 1;
            case kaarne::Orchestrator::ManualGateRelease::NotOwner:
                std::cerr << Brand::brand_command("gate release: refused -- ") << dir_text << " is held by \"" << judged << "\", which does not start with \""
                          << *owner << "\"; left untouched" << std::endl;
                return 1;
            case kaarne::Orchestrator::ManualGateRelease::RemoveFailed:
                std::cerr << Brand::brand_command("gate release: ") << dir_text << " changed while releasing or could not be removed; left in place" << std::endl;
                return 1;
            }
            return 1;
        }

        if (!take)
        {
            const auto owner_text = kaarne::Orchestrator::read_gate_lock_owner(gate_dir);
            std::error_code ec;
            const bool held = std::filesystem::exists(gate_dir, ec) && !ec;
            std::cout << "lock\t" << kaarne::utf8_string(gate_dir) << "\t" << (held ? owner_text.value_or("(no owner.txt yet)") : "(free)") << "\n";
            const auto tickets = kaarne::Orchestrator::list_gate_tickets(ticket_dir, /*prune=*/false);
            int position = 0;
            for (const auto& ticket : tickets)
            {
                if (ticket.pid &&
                    kaarne::Orchestrator::gate_ticket_holder_state(*ticket.pid, ticket.start_time) == kaarne::Orchestrator::GateTicketHolder::Dead)
                {
                    continue;
                }
                std::cout << ++position << "\t" << ticket.key << "\t" << ticket.owner << "\n";
            }
            std::cout.flush();
            return 0;
        }

        if (!owner || owner->empty() || owner->find_first_of("\r\n") != std::string::npos)
        {
            std::cerr << Brand::brand_command("gate take: --owner \"<who>\" is required (one line)\n") << kUsage;
            return 2;
        }
        if (!winpid)
        {
            std::cerr << Brand::brand_command("gate take: --winpid <pid> is required -- the live process that owns the lock after this command "
                         "exits (from Git Bash: --winpid $(cat /proc/$$/winpid))\n")
                      << kUsage;
            return 2;
        }
        if (kaarne::Orchestrator::gate_ticket_holder_state(*winpid, 0) == kaarne::Orchestrator::GateTicketHolder::Dead)
        {
            std::cerr << Brand::brand_command("gate take: --winpid ") << *winpid << " is not a live process -- the lock would be stale at once\n";
            return 2;
        }

        const std::string queued_at = kaarne::Orchestrator::utc_now_iso_millis();
        kaarne::Orchestrator::GateTakeOptions options;
        options.gate_dir = gate_dir;
        options.key = kaarne::Orchestrator::gate_ticket_key_from_utc(queued_at);
        options.ticket_owner_text = "manual " + *owner + " queuedAt=" + queued_at;
        options.timeout = std::chrono::seconds(timeout_sec);
        options.on_position = [&](int position, int total, const std::string& head_owner) {
            if (position == 1)
            {
                std::cerr << Brand::brand_command("gate take: you are next -- head of the machine-wide gate queue (") << total << " ticket(s))" << std::endl;
            }
            else if (position > 1)
            {
                std::cerr << Brand::brand_command("gate take: queued at machine-wide position ") << position << " of " << total << " (head: " << head_owner << ")"
                          << std::endl;
            }
        };
        // The timestamp is the take request time; owner.txt age never matters
        // for this line (its winpid= always resolves).
        const auto lock_owner_line = [&]() {
            const std::string now = kaarne::Orchestrator::utc_now_iso_millis();
            return *owner + " " + now.substr(0, 19) + "Z pid=" + std::to_string(*winpid) + " winpid=" + std::to_string(*winpid) + " via=gate-take";
        };
        options.lock_owner_text = lock_owner_line();
        const auto result = kaarne::Orchestrator::take_gate_lock_fifo(options);
        switch (result)
        {
        case kaarne::Orchestrator::GateTakeResult::Acquired:
            std::cout << options.lock_owner_text << std::endl;
            return 0;
        case kaarne::Orchestrator::GateTakeResult::Unavailable:
            std::cerr << Brand::brand_command("gate take: could not write a ticket under ") << kaarne::utf8_string(ticket_dir) << std::endl;
            return 1;
        case kaarne::Orchestrator::GateTakeResult::TimedOut:
        case kaarne::Orchestrator::GateTakeResult::Cancelled:
            break;
        }
        std::cout << "LOCK-BUSY " << kaarne::Orchestrator::read_gate_lock_owner(gate_dir).value_or("(lock free, but older tickets are queued)") << std::endl;
        return 1;
    }

    // `kaarne --set-cache-backend local|s3 [--endpoint <url>] [--bucket
    // <name>] [--region <region>] [--prefix <key-prefix>] [--use-ssl
    // true|false]`. Same flag-parsing shape
    // run_add_agent_profile already uses for its own optional `--flag
    // value` pairs. Deliberately no `--access-key`/`--secret-key`/
    // anything credential-shaped exists here at all — sccache reads
    // AWS_ACCESS_KEY_ID/AWS_SECRET_ACCESS_KEY (or the standard AWS
    // credential chain) from its OWN process environment; see this file's
    // RootsConfig.hpp include's own header comment for the full policy.
    int run_set_cache_backend(const std::vector<std::string>& args)
    {
        static const std::string kUsage = "usage: " + Brand::brand_command("--set-cache-backend local|s3 [--endpoint <url>] "
                                               "[--bucket <name>] [--region <region>] [--prefix <key-prefix>] "
                                               "[--use-ssl true|false]");
        if (args.empty())
        {
            std::cerr << kUsage << std::endl;
            return 1;
        }

        const std::string raw_backend = args[0];
        std::optional<std::string> endpoint;
        std::optional<std::string> bucket;
        std::optional<std::string> region;
        std::optional<std::string> prefix;
        std::optional<bool> use_ssl;

        for (std::size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--endpoint" && i + 1 < args.size())
            {
                endpoint = args[++i];
            }
            else if (args[i] == "--bucket" && i + 1 < args.size())
            {
                bucket = args[++i];
            }
            else if (args[i] == "--region" && i + 1 < args.size())
            {
                region = args[++i];
            }
            else if (args[i] == "--prefix" && i + 1 < args.size())
            {
                prefix = args[++i];
            }
            else if (args[i] == "--use-ssl" && i + 1 < args.size())
            {
                const std::string value = args[++i];
                if (value != "true" && value != "false")
                {
                    std::cerr << Brand::brand_command("--set-cache-backend: --use-ssl must be \"true\" or \"false\"") << std::endl;
                    return 1;
                }
                use_ssl = (value == "true");
            }
            else
            {
                std::cerr << kUsage << std::endl;
                return 1;
            }
        }

        auto resolved = kaarne::Orchestrator::set_cache_backend(raw_backend, endpoint, bucket, region, prefix, use_ssl);
        if (!resolved)
        {
            std::cerr << Brand::brand_command("--set-cache-backend: ") << resolved.error().message << std::endl;
            return 1;
        }

        std::cout << kaarne::Orchestrator::cache_backend_label(resolved->backend) << std::endl;
        if (resolved->backend == kaarne::Orchestrator::CacheBackend::S3)
        {
            std::cout << "endpoint\t" << resolved->s3_endpoint.value_or("(unset)") << std::endl;
            std::cout << "bucket\t" << resolved->s3_bucket.value_or("(unset)") << std::endl;
            std::cout << "region\t" << resolved->s3_region.value_or("(unset)") << std::endl;
            std::cout << "prefix\t" << resolved->s3_key_prefix << std::endl;
            std::cout << "use_ssl\t" << (resolved->s3_use_ssl ? "true" : "false") << std::endl;
        }
        return 0;
    }

    // `kaarne --set-storage <backend> [--dsn ..] [--schema ..] [--password-env NAME]
    // [--pool-readers N]`. Same flag-parsing shape as
    // run_set_cache_backend; usage errors are exit 2, refusals exit 1. There is
    // deliberately no flag that takes a password: only the NAME of the env var that holds it.
    int run_set_storage(const std::vector<std::string>& args)
    {
        static const std::string kUsage = "usage: " + Brand::brand_command("--set-storage <sqlite|postgres> [--dsn <dsn>] [--schema <name>] "
                                               "[--password-env <ENV_VAR_NAME>] [--pool-readers <N>]");
        if (args.empty() || args[0].rfind("--", 0) == 0)
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }

        std::optional<std::string> dsn;
        std::optional<std::string> schema;
        std::optional<std::string> password_env;
        std::optional<std::string> pool_readers;
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--dsn" && i + 1 < args.size())
            {
                dsn = args[++i];
            }
            else if (args[i] == "--schema" && i + 1 < args.size())
            {
                schema = args[++i];
            }
            else if (args[i] == "--password-env" && i + 1 < args.size())
            {
                password_env = args[++i];
            }
            else if (args[i] == "--pool-readers" && i + 1 < args.size())
            {
                pool_readers = args[++i];
            }
            else
            {
                std::cerr << kUsage << std::endl;
                return 2;
            }
        }

        auto stored = kaarne::Orchestrator::set_storage(args[0], dsn, schema, password_env, pool_readers);
        if (!stored)
        {
            std::cerr << Brand::brand_command("--set-storage: ") << stored.error().message << std::endl;
            return 1;
        }

        std::cout << "backend\t" << kaarne::Orchestrator::storage_backend_label(stored->backend) << std::endl;
        std::cout << "dsn\t" << (stored->dsn ? kaarne::Orchestrator::redact_storage_dsn(*stored->dsn) : std::string("(unset)")) << std::endl;
        std::cout << "schema\t" << stored->schema << std::endl;
        std::cout << "password_env\t" << stored->password_env << std::endl;
        std::cout << "pool_readers\t" << stored->pool_readers << std::endl;
        // The env tier still wins at read time (same asymmetry as --set-root); say so rather than let a
        // stale shell variable silently shadow what was just stored.
        if (auto shadow = getenv_string(kaarne::Orchestrator::storage_backend_env_var_name().c_str()); shadow && !shadow->empty())
        {
            std::cout << "note\t" << kaarne::brand_env_set_name(kaarne::Orchestrator::storage_backend_env_var_name()) << " is set in this environment and overrides the stored backend"
                      << std::endl;
        }
        return 0;
    }

    namespace
    {
        const std::string kStorageUsage =
            "usage: " + Brand::brand_command("storage check [--json]\n"
            "       ") + Brand::brand_command("storage export <dir|file.jsonl> [--json]\n"
            "       ") + Brand::brand_command("storage import <dir|file.jsonl> [--replace] [--json]");

        // The configured storage (env > config.json > default, the same resolution
        // `storage check` and the daemon use) opened for export/import. An import creates a missing SQLite
        // file (and its directory); an export needs an existing database and opens it read-only. `created`
        // names a file this call made, so a failed import can take it away again. `label` is what may be
        // printed: the SQLite path, or the DSN through storage_target_for_log (never a password -- that only
        // ever lives in the env var storage.password_env names).
        struct OpenedStorage
        {
            kaarne::Storage::Database db;
            std::string label;
            std::optional<std::filesystem::path> created;
        };

        [[nodiscard]] std::expected<OpenedStorage, std::string> open_storage_for_copy(bool for_import)
        {
            const auto resolved = kaarne::Orchestrator::resolve_storage_config();
            if (!resolved)
            {
                return std::unexpected(resolved.error().message);
            }
            const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
            const auto config = kaarne::Orchestrator::storage_config_for(*resolved, database_path);
            if (resolved->backend != kaarne::Orchestrator::StorageBackend::Sqlite)
            {
                auto db = kaarne::Orchestrator::open_configured_storage(
                    *resolved, database_path, for_import ? kaarne::Storage::ConnectionRole::Writer : kaarne::Storage::ConnectionRole::Reader);
                if (!db)
                {
                    return std::unexpected(db.error().message);
                }
                return OpenedStorage{.db = std::move(*db), .label = kaarne::Storage::storage_target_for_log(config), .created = std::nullopt};
            }
            const std::filesystem::path file = path_from_utf8(database_path);
            std::error_code ec;
            const bool exists = std::filesystem::is_regular_file(file, ec);
            if (!for_import)
            {
                if (!exists)
                {
                    return std::unexpected("no database at " + database_path + " (nothing to export)");
                }
                // Read-only: an export never migrates, creates or writes its source.
                auto db = kaarne::Storage::Database::open_read_only(database_path);
                if (!db)
                {
                    return std::unexpected("could not open the database at " + database_path + ": " + db.error().message);
                }
                return OpenedStorage{.db = std::move(*db), .label = database_path, .created = std::nullopt};
            }
            std::filesystem::create_directories(file.parent_path(), ec);
            auto db = kaarne::Storage::Database::create(database_path);
            if (!db)
            {
                return std::unexpected("could not open the database at " + database_path + ": " + db.error().message);
            }
            return OpenedStorage{.db = std::move(*db), .label = database_path, .created = exists ? std::nullopt : std::optional(file)};
        }

        void print_copy_counts(const kaarne::Storage::ExportManifest& m)
        {
            std::cout << "schema_version\t" << m.schema_version << std::endl;
            std::cout << "tables\t" << m.tables.size() << std::endl;
            std::cout << "rows\t" << m.total_rows() << std::endl;
            std::cout << "search_documents\t" << m.total_documents() << std::endl;
            for (const auto& t : m.tables)
            {
                std::cout << "table\t" << t.name << "\t" << t.rows << std::endl;
            }
            for (const auto& c : m.search)
            {
                std::cout << "search\t" << c.corpus << "\t" << c.documents << std::endl;
            }
        }

        // `kaarne storage export <dir|file.jsonl> [--json]`
        int run_storage_export(const std::vector<std::string>& args)
        {
            std::optional<std::string> destination;
            bool as_json = false;
            for (std::size_t i = 1; i < args.size(); ++i)
            {
                if (args[i] == "--json")
                {
                    as_json = true;
                }
                else if (!destination && !args[i].starts_with("--"))
                {
                    destination = args[i];
                }
                else
                {
                    std::cerr << kStorageUsage << std::endl;
                    return 2;
                }
            }
            if (!destination)
            {
                std::cerr << kStorageUsage << std::endl;
                return 2;
            }
            auto opened = open_storage_for_copy(false);
            if (!opened)
            {
                std::cerr << Brand::brand_command("storage export: ") << opened.error() << std::endl;
                return 1;
            }
            const std::filesystem::path path = path_from_utf8(*destination);
            auto manifest = kaarne::Storage::export_database(opened->db, path);
            if (!manifest)
            {
                std::cerr << Brand::brand_command("storage export: ") << manifest.error().message << std::endl;
                return 1;
            }
            if (as_json)
            {
                std::cout << kaarne::Storage::export_manifest_json(*manifest) << std::endl;
                return 0;
            }
            std::error_code ec;
            const auto absolute = std::filesystem::absolute(path, ec);
            std::cout << "exported\t" << utf8_string(ec ? path : absolute) << std::endl;
            std::cout << "database\t" << opened->label << std::endl;
            std::cout << "backend\t" << manifest->backend << std::endl;
            print_copy_counts(*manifest);
            return 0;
        }

        // `kaarne storage import <dir|file.jsonl> [--replace] [--json]`
        int run_storage_import(const std::vector<std::string>& args)
        {
            std::optional<std::string> source;
            bool as_json = false;
            kaarne::Storage::ImportOptions options;
            for (std::size_t i = 1; i < args.size(); ++i)
            {
                if (args[i] == "--json")
                {
                    as_json = true;
                }
                else if (args[i] == "--replace")
                {
                    options.replace = true;
                }
                else if (!source && !args[i].starts_with("--"))
                {
                    source = args[i];
                }
                else
                {
                    std::cerr << kStorageUsage << std::endl;
                    return 2;
                }
            }
            if (!source)
            {
                std::cerr << kStorageUsage << std::endl;
                return 2;
            }
            const std::filesystem::path path = path_from_utf8(*source);
            // The export is read and its schema version checked BEFORE the target is opened: a refused
            // import never touches (or creates) the target.
            auto manifest = kaarne::Storage::read_export_manifest(path);
            if (!manifest)
            {
                std::cerr << Brand::brand_command("storage import: ") << manifest.error().message << std::endl;
                return 1;
            }
            if (auto r = kaarne::Storage::check_export_schema_version(*manifest); !r)
            {
                std::cerr << Brand::brand_command("storage import: refused -- ") << r.error().message << std::endl;
                return 1;
            }
            auto opened = open_storage_for_copy(true);
            if (!opened)
            {
                std::cerr << Brand::brand_command("storage import: ") << opened.error() << std::endl;
                return 1;
            }
            auto imported = kaarne::Storage::import_database(opened->db, path, options);
            if (!imported)
            {
                if (opened->created)
                {
                    // This call made the file: leave nothing behind (its -wal/-shm sidecars go with it).
                    opened->db.close_now();
                    std::error_code ec;
                    for (const char* suffix : {"", "-wal", "-shm"})
                    {
                        std::filesystem::remove(path_from_utf8(utf8_string(*opened->created) + suffix), ec);
                    }
                }
                const int code = imported.error().code;
                const bool refusal = code == kaarne::Storage::kImportSchemaVersionMismatch || code == kaarne::Storage::kImportTargetNotEmpty ||
                                     code == kaarne::Storage::kImportSchemaMismatch;
                std::cerr << Brand::brand_command("storage import: ") << (refusal ? "refused -- " : "") << imported.error().message << std::endl;
                return 1;
            }
            if (as_json)
            {
                auto out = nlohmann::ordered_json::parse(kaarne::Storage::export_manifest_json(imported->manifest));
                out["created_schema"] = imported->created_schema;
                out["replaced"] = imported->replaced;
                std::cout << out.dump(2) << std::endl;
                return 0;
            }
            std::cout << "imported\t" << *source << std::endl;
            std::cout << "database\t" << opened->label << std::endl;
            std::cout << "source_backend\t" << imported->manifest.backend << std::endl;
            std::cout << "created_schema\t" << (imported->created_schema ? "true" : "false") << std::endl;
            std::cout << "replaced\t" << (imported->replaced ? "true" : "false") << std::endl;
            print_copy_counts(imported->manifest);
            return 0;
        }
    } // namespace

    // `kaarne storage check [--json]` -- the one validation entry point.
    // `storage export` / `storage import`: the backend-neutral copy.
    int run_storage(const std::vector<std::string>& args)
    {
        const std::string& kUsage = kStorageUsage;
        if (!args.empty() && args[0] == "export")
        {
            return run_storage_export(args);
        }
        if (!args.empty() && args[0] == "import")
        {
            return run_storage_import(args);
        }
        if (args.empty() || args[0] != "check")
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }
        bool as_json = false;
        for (std::size_t i = 1; i < args.size(); ++i)
        {
            if (args[i] == "--json")
            {
                as_json = true;
            }
            else
            {
                std::cerr << kUsage << std::endl;
                return 2;
            }
        }

        const kaarne::Orchestrator::StorageCheck check = kaarne::Orchestrator::run_storage_check();
        if (as_json)
        {
            std::cout << kaarne::Orchestrator::storage_check_to_json(check) << std::endl;
        }
        else
        {
            const auto yes_no = [](bool value) { return value ? "true" : "false"; };
            std::cout << "backend\t" << check.backend << std::endl;
            std::cout << "source\t" << check.source << std::endl;
            std::cout << "reachable\t" << yes_no(check.reachable) << std::endl;
            if (check.server_version)
            {
                std::cout << "server_version\t" << *check.server_version << std::endl;
            }
            if (check.schema_version)
            {
                std::cout << "schema_version\t" << *check.schema_version << std::endl;
            }
            std::cout << "features\tfts=" << yes_no(check.features.fts) << " returning=" << yes_no(check.features.returning)
                      << " online_backup=" << yes_no(check.features.online_backup) << " read_pool=" << yes_no(check.features.read_pool) << std::endl;
            std::cout << "writable\t" << yes_no(check.writable) << std::endl;
            if (check.path)
            {
                std::cout << "path\t" << *check.path << std::endl;
            }
            if (check.backup)
            {
                // The effective storage.backup.* values.
                const auto& b = *check.backup;
                std::cout << "backup\tbuiltin=" << kaarne::Orchestrator::storage_builtin_backup_label(b.backend)
                          << " enabled=" << yes_no(b.enabled) << " interval_minutes=" << b.interval_minutes << " keep=" << b.keep
                          << " quiet_while_gate=" << yes_no(b.quiet_while_gate) << " command=" << (b.command.empty() ? "none" : "set")
                          << std::endl;
                std::cout << "backup_dir\t" << b.dir << std::endl;
            }
            if (check.error)
            {
                std::cerr << Brand::brand_command("storage check: ") << *check.error << std::endl;
            }
        }
        return (check.reachable && check.writable && !check.error) ? 0 : 1;
    }

    // `kaarne --list-build-candidates` — the DRY RUN entry
    // point. See this function's own AdminCli.hpp declaration comment.
    // Opens the admin database ONLY to fetch the agent_session rows the
    // running-session guard needs (build_reap_session_records) — same
    // "no session lookup possible without Kaarne's own DB" dependency
    // --reap-worktrees already has, never a write.
    int run_list_build_candidates(const std::vector<std::string>& args)
    {
        if (!args.empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--list-build-candidates") << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--list-build-candidates: ") << db.error() << std::endl;
            return 1;
        }

        const auto session_records = build_reap_session_records(*db);
        const auto census = kaarne::Orchestrator::census_build_budget(session_records);
        const auto budget = kaarne::Orchestrator::resolve_build_budget_bytes();
        const auto reap_mode = kaarne::Orchestrator::resolve_build_reap_mode();

        std::cout << kaarne::Orchestrator::format_build_budget_candidates_table(census, budget.bytes, reap_mode.mode);
        return 0;
    }

    // `kaarne --tool-call-stats` — deliberately an OFFLINE admin subcommand,
    // not an HTTP route: a per-row/aggregate enrichment folded into
    // GET /api/agent-sessions?workspace=all slows it badly under
    // dispatch_mutex_, blocking launches machine-wide, so Storage::
    // ToolCallStore::tool_call_stats' AVG(duration_ms)/failure-rate GROUP
    // BY name query must never sit on that polled path. This subcommand
    // is a SEPARATE PROCESS INVOCATION from the daemon (same as --backup/
    // --reset-code-index/--list-build-candidates above) — it never
    // constructs an Mcp::Server, so Server::dispatch_mutex_ does not exist
    // anywhere in this call graph at all, which is a stronger guarantee
    // than "releases the lock around a slow section" (the
    // write_queue-job pattern the daemon's own routes use for slow I/O):
    // there is no lock here to release in the first place. See
    // tests/tool_call_stats_test.cpp's own DispatchMutexProbe test for
    // the belt-and-suspenders proof that the underlying query function
    // ALSO behaves correctly if a future caller ever does wire it through
    // write_queue.submit(...).get() + Mcp::UnlockForSlowIo the way a real
    // route would have to.
    int run_tool_call_stats(const std::vector<std::string>& args)
    {
        if (!args.empty())
        {
            std::cerr << "usage: " + Brand::brand_command("--tool-call-stats") << std::endl;
            return 1;
        }

        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << Brand::brand_command("--tool-call-stats: ") << db.error() << std::endl;
            return 1;
        }

        auto stats = kaarne::Storage::tool_call_stats(*db);
        if (!stats)
        {
            std::cerr << Brand::brand_command("--tool-call-stats: ") << stats.error().message << std::endl;
            return 1;
        }

        if (stats->empty())
        {
            std::cout << "no completed tool calls recorded yet" << std::endl;
            return 0;
        }

        std::cout << std::format("{:<28} {:>8} {:>8} {:>9} {:>14}\n", "TOOL", "TOTAL", "FAILED", "FAIL%", "AVG_MS");
        for (const auto& stat : *stats)
        {
            const double fail_pct = stat.total > 0 ? (100.0 * static_cast<double>(stat.failed) / static_cast<double>(stat.total)) : 0.0;
            std::cout << std::format(
                "{:<28} {:>8} {:>8} {:>8.1f}% {:>14.1f}\n", stat.name, stat.total, stat.failed, fail_pct, stat.avg_duration_ms);
        }
        return 0;
    }

    namespace
    {
        [[nodiscard]] std::string move_root_spelling(const std::filesystem::path& path)
        {
            std::string text = kaarne::utf8_string(path.lexically_normal());
            std::replace(text.begin(), text.end(), '\\', '/');
            while (text.size() > 3 && text.back() == '/')
            {
                text.pop_back();
            }
            return text;
        }

        [[nodiscard]] bool same_move_root_path(const std::string& a, const std::string& b)
        {
            return kaarne::Storage::rebase_path_prefix(a, b, b).has_value() && kaarne::Storage::rebase_path_prefix(b, a, a).has_value();
        }

        // The job's params from this machine's own roots: the Kaarne roots (worktrees, build, cache,
        // attachments) and Kaarne's per-checkout folders <worktrees_root>/<name> and <build_root>/<name> that exist.
        // Those folders are named after a CHECKOUT ROOT (Worktree.cpp,
        // repo_worktree_subdir_name of the main checkout), so a pair is derived only when `from` is itself the root
        // of a registered checkout -- a repo local_root in the database (`registered_roots`) holding a .git folder
        // (at `from`, or at `to` once the folder was renamed by hand) -- never for a folder inside one: e.g.
        // <checkout>/src/Oldname -> src/kaarne must not rename <worktrees_root>/Oldname. Each derived pair carries its
        // reason; `derived_folders` says what was derived, or why none. `leave` (move-root --leave-folder) names
        // derived folders the job must leave where they are (the new name exists already); a `leave` path that
        // is not a derived folder is an error.
        [[nodiscard]] std::expected<kaarne::Storage::MoveRootParams, std::string> build_move_root_params(
            const std::string& from, const std::string& to, const std::vector<std::filesystem::path>& registered_roots,
            const std::vector<std::string>& leave = {})
        {
            kaarne::Storage::MoveRootParams params{.from = move_root_spelling(kaarne::path_from_utf8(from)),
                                                  .to = move_root_spelling(kaarne::path_from_utf8(to))};
            const std::filesystem::path worktrees = kaarne::Orchestrator::central_worktrees_root();
            const std::filesystem::path build = kaarne::Orchestrator::build_root();
            params.kaarne_roots = {
                {.name = "worktrees_root", .path = move_root_spelling(worktrees)},
                {.name = "build_root", .path = move_root_spelling(build)},
                {.name = "cache_root", .path = move_root_spelling(kaarne::Orchestrator::cache_root())},
                {.name = "attachments", .path = move_root_spelling(kaarne::Orchestrator::wait_attachments_root())},
            };
            bool from_is_kaarne = false;
            for (const auto& root : params.kaarne_roots)
            {
                from_is_kaarne = from_is_kaarne || kaarne::Storage::rebase_path_prefix(params.from, root.path, root.path).has_value();
            }
            const std::string old_name = kaarne::utf8_string(kaarne::path_from_utf8(params.from).filename());
            const std::string new_name = kaarne::utf8_string(kaarne::path_from_utf8(params.to).filename());
            const std::string quoted_from = "\"" + params.from + "\"";
            const std::string candidates = "\"" + move_root_spelling(worktrees / kaarne::path_from_utf8(old_name)) + "\" and \"" +
                                           move_root_spelling(build / kaarne::path_from_utf8(old_name)) + "\"";

            std::vector<std::string> left_out;
            std::vector<bool> leave_used(leave.size(), false);
            std::string why_none;
            if (from_is_kaarne)
            {
                why_none = "none: " + quoted_from + " lies under a Kaarne root; Kaarne's per-checkout folders follow a checkout root only";
            }
            else if (old_name.empty() || new_name.empty() || old_name == new_name)
            {
                why_none = "none: the folder keeps its name, so Kaarne's per-checkout folders keep theirs";
            }
            else
            {
                std::error_code ec;
                const bool holds_git = std::filesystem::is_directory(kaarne::path_from_utf8(params.from) / ".git", ec) ||
                                       std::filesystem::is_directory(kaarne::path_from_utf8(params.to) / ".git", ec);
                bool registered = false;
                for (const auto& root : registered_roots)
                {
                    registered = registered || same_move_root_path(move_root_spelling(root), params.from);
                }
                if (!holds_git)
                {
                    why_none = "none: " + quoted_from + " is not the root of a git checkout (no .git folder in it or in \"" + params.to +
                               "\"), so " + candidates + " are not its folders; they stay where they are";
                }
                else if (!registered)
                {
                    why_none = "none: " + quoted_from + " holds .git but is not a repo root registered in the database, so " + candidates +
                               " are not taken for its folders; they stay where they are";
                }
                else
                {
                    const std::pair<std::string, std::filesystem::path> roots[] = {{"worktrees_root", worktrees}, {"build_root", build}};
                    for (const auto& [root_name, root] : roots)
                    {
                        const std::filesystem::path folder = root / kaarne::path_from_utf8(old_name);
                        if (!std::filesystem::is_directory(folder, ec))
                        {
                            continue;
                        }
                        const std::string folder_from = move_root_spelling(folder);
                        bool leave_it = false;
                        for (std::size_t i = 0; i < leave.size(); ++i)
                        {
                            if (same_move_root_path(move_root_spelling(kaarne::path_from_utf8(leave[i])), folder_from))
                            {
                                leave_used[i] = true;
                                leave_it = true;
                            }
                        }
                        if (leave_it)
                        {
                            left_out.push_back(folder_from);
                            continue;
                        }
                        params.folders.push_back(
                            {.from = folder_from,
                             .to = move_root_spelling(root / kaarne::path_from_utf8(new_name)),
                             .reason = quoted_from + " is the root of the registered checkout (repo root in the database, .git in it); " + root_name +
                                       " holds Kaarne's folder for it under its old name \"" + old_name + "\""});
                    }
                    if (params.folders.empty() && left_out.empty())
                    {
                        why_none = "none: " + quoted_from + " is a registered checkout root, but neither " + candidates + " exists";
                    }
                }
            }
            for (std::size_t i = 0; i < leave.size(); ++i)
            {
                if (leave_used[i])
                {
                    continue;
                }
                std::string derived;
                for (const auto& folder : params.folders)
                {
                    derived += (derived.empty() ? "\"" : ", \"") + folder.from + "\"";
                }
                for (const auto& folder : left_out)
                {
                    derived += (derived.empty() ? "\"" : ", \"") + folder + "\"";
                }
                return std::unexpected("--leave-folder \"" + leave[i] + "\" is not a folder this move derives (" +
                                       (derived.empty() ? why_none : "it derives " + derived) + ")");
            }
            if (!params.folders.empty() || !left_out.empty())
            {
                params.derived_folders = "derived " + std::to_string(params.folders.size()) + ": " + quoted_from +
                                         " is the root of a registered checkout, so Kaarne's per-checkout folders named \"" + old_name +
                                         "\" move with it (each pair says why)";
                for (const auto& folder : left_out)
                {
                    params.derived_folders += "; left out by --leave-folder: \"" + folder + "\" (it keeps its name and its stored paths)";
                }
            }
            else
            {
                params.derived_folders = why_none;
            }
            return params;
        }

        [[nodiscard]] std::string move_root_count_line(const kaarne::Storage::JobRow& row)
        {
            return row.expected_count ? std::to_string(*row.expected_count) : std::string("?");
        }

        void print_move_root_report(std::string_view report_json, bool json_only)
        {
            const auto report = nlohmann::json::parse(report_json, nullptr, false);
            if (report.is_discarded())
            {
                std::cout << report_json << "\n";
                return;
            }
            std::cout << report.dump(2) << "\n";
            if (json_only)
            {
                return;
            }
            for (const auto& step : report.value("ownerSteps", nlohmann::json::array()))
            {
                std::cout << "YOUR STEP: " << step.get<std::string>() << "\n";
            }
            for (const auto& step : report.value("manualSteps", nlohmann::json::array()))
            {
                std::cout << "NOT DONE BY ANY JOB: " << step.get<std::string>() << "\n";
            }
        }

        // What the recorded owner of a 'running' job row is right now. Identity
        // only (pid + start token, never an image name): `stopped` only when the pid names no process, an exited one, or a
        // process whose start token differs (the pid was reused); anything this process cannot read is `unknown`.
        enum class JobOwnerState
        {
            alive,
            stopped,
            no_identity, // no pid or no start token recorded: whether it runs cannot be judged
            unknown,     // the pid names a process whose state or start token this process cannot read
        };

        [[nodiscard]] JobOwnerState judge_job_owner(const kaarne::Storage::JobRow& row)
        {
            if (!row.owner_pid || !row.owner_start_token || *row.owner_pid <= 0 || *row.owner_start_token == 0)
            {
                return JobOwnerState::no_identity;
            }
            const auto pid = *row.owner_pid;
            const auto token = static_cast<unsigned long long>(*row.owner_start_token);
            // The check the server's start-up reconcile makes (Server.cpp job_owner_alive)...
            if (kaarne::Platform::is_same_process_alive(pid, token))
            {
                return JobOwnerState::alive;
            }
            // ...which also answers false for a process it may not open: "gone" is proven here, never assumed.
            switch (kaarne::Platform::process_liveness(pid))
            {
            case kaarne::Platform::Liveness::gone:
            case kaarne::Platform::Liveness::exited:
                return JobOwnerState::stopped;
            case kaarne::Platform::Liveness::unknown:
                return JobOwnerState::unknown;
            case kaarne::Platform::Liveness::alive:
                break;
            }
            const auto now_token = kaarne::Platform::start_token(pid);
            if (!now_token)
            {
                return JobOwnerState::unknown; // alive, its start token unreadable
            }
            return *now_token == token ? JobOwnerState::alive : JobOwnerState::stopped;
        }

        // A job whose CLI process died half way (closed window, Ctrl+C, power
        // cut) stays 'running' with its dead owner, and only a server start (close_interrupted_jobs) used to reconcile it.
        // Before the --job <id> resume or confirm, a 'running' row of THIS id is judged here: its owner proven gone -> the
        // row reads 'interrupted' (a line says so) and the command goes on; an owner alive, or one that cannot be judged,
        // refuses, naming the pid. nullopt = go on (any other state is the runner's to accept or refuse); a number = the
        // exit code (the reason is printed). `prefix` starts the stdout line ("rename-path"), `tool` the stderr one.
        // `kind` is the ONE job kind the calling front registers (and so can itself resume or confirm): a row of any
        // other kind is never judged nor written here -- it goes on untouched to the runner, which refuses it exactly as
        // before this reconcile existed (a cross-kind --job line re-stated another kind's row).
        [[nodiscard]] std::optional<int> reconcile_dead_job_owner(kaarne::Storage::WriteQueue& queue, const std::string& tool, const std::string& prefix,
                                                                  std::string_view kind, const std::string& job_id, bool resume)
        {
            auto read = queue.submit([job_id](kaarne::Storage::Database& conn) { return kaarne::Storage::get_job(conn, job_id); }).get();
            if (!read)
            {
                std::cerr << tool << ": " << read.error().message << std::endl;
                return 1;
            }
            if (!*read || (*read)->source != "runner" || (*read)->status != "running" || (*read)->kind != kind)
            {
                return std::nullopt;
            }
            const auto row = **read;
            const std::string pid_text = row.owner_pid ? std::to_string(*row.owner_pid) : std::string("(none recorded)");
            switch (judge_job_owner(row))
            {
            case JobOwnerState::alive:
                std::cerr << tool << ": refused: job " << job_id << " is running in process " << pid_text
                          << ", which is still alive (pid and start token match); let it finish or stop that process, then resume" << std::endl;
                return 1;
            case JobOwnerState::no_identity:
                std::cerr << tool << ": refused: job " << job_id << " is running and its row records no start token for its owner process "
                          << pid_text << ", so whether that process still runs cannot be judged; nothing was changed" << std::endl;
                return 1;
            case JobOwnerState::unknown:
                std::cerr << tool << ": refused: job " << job_id << " is running in process " << pid_text
                          << ", whose state this process cannot read (no access); nothing was changed" << std::endl;
                return 1;
            case JobOwnerState::stopped:
                break;
            }
            const kaarne::Storage::JobOwner owner{.pid = *row.owner_pid, .start_token = *row.owner_start_token};
            const std::string error = "the process running it (pid " + pid_text + ") stopped; found by " + tool + " --job " + job_id;
            auto moved = queue.submit([job_id, kind, owner, error](kaarne::Storage::Database& conn) {
                              return kaarne::Storage::interrupt_job_of_stopped_owner(conn, job_id, kind, owner, error);
                          }).get();
            if (!moved)
            {
                std::cerr << tool << ": " << moved.error().message << std::endl;
                return 1;
            }
            if (!*moved)
            {
                return std::nullopt; // the row changed meanwhile (another process took it): the runner judges what it is now
            }
            std::cout << prefix << ": job " << job_id << " was left running by process " << pid_text
                      << ", which has stopped (pid and start token checked); marked interrupted at phase \"" << row.phase << "\", "
                      << row.batches << " batch(es) committed\n";
            if (!resume)
            {
                std::cerr << tool << ": refused: job " << job_id << " had already started, so it is resumed, not confirmed: " << tool
                          << " --job " << job_id << " --resume" << std::endl;
                return 1;
            }
            return std::nullopt;
        }
    } // namespace

    int run_move_root(const std::vector<std::string>& args)
    {
        static constexpr const char* kUsage =
            "usage: kaarne move-root <old folder> <new folder> [--leave-folder <folder>]... [--json]\n"
            "           dry run: prints the report (folders, repos, stored paths, your steps); writes nothing\n"
            "           Kaarne's per-checkout folders <worktrees_root>/<name> and <build_root>/<name> move with it only\n"
            "           when <old folder> is the root of a registered checkout (derivedFolders says why or why not);\n"
            "           --leave-folder <folder> leaves one of them where it is (its stored paths keep their text)\n"
            "       kaarne move-root <old folder> <new folder> [--leave-folder <folder>]... --apply --expected-count N\n"
            "           creates the move_root job (N = expectedCount of the dry run): renames Kaarne's own folders,\n"
            "           re-roots the repos, rewrites the stored paths, verifies 0 missing files; exit 3 = it waits for\n"
            "           a folder of yours to be renamed first (the step is printed)\n"
            "       kaarne move-root <old folder> <new folder> [--folder OLD=NEW]... --rewrite-links [--json | --apply --expected-count N]\n"
            "           the link pass alone, for folders that HAVE moved (also long ago): the memory and work link texts under\n"
            "           <old folder> (and each OLD) get the new prefix; nothing else is renamed or rewritten. The dry run counts\n"
            "           them per table and per prefix; --apply is refused while a folder is still at its old place;\n"
            "           its undo is the database copy the job made, not the swapped command\n"
            "       kaarne move-root <old folder> <new folder> [--folder OLD=NEW]... --rewrite-deliverables [--json | --apply --expected-count N]\n"
            "           the deliverable pass alone, for folders that HAVE moved (also long ago): every listed task deliverable path\n"
            "           under <old folder> (and each OLD) gets the new prefix; only the path is written (the measures stay); a row\n"
            "           whose task holds the new path already is a conflict, left as it is and listed (N counts the rewrites). The\n"
            "           whole move does it too; with --rewrite-links both passes run in one job. Its undo is the database copy the\n"
            "           job made; the swapped command is a reverse only once the folders are back, and it also moves the rows\n"
            "           declared under the new prefix since\n"
            "       kaarne move-root --job <id> --expected-count N    confirm a waiting job once your folders are renamed\n"
            "       kaarne move-root --job <id> --resume              continue an interrupted or failed job\n"
            "Stop every session and the Kaarne daemon first. The reverse is the same command with the folders swapped.";
        std::vector<std::string> positionals;
        bool apply = false;
        bool resume = false;
        bool json_only = false;
        std::optional<std::int64_t> expected_count;
        std::string job_id;
        std::vector<std::string> leave_folders;
        bool rewrite_links = false;
        bool rewrite_deliverables = false; // The deliverable pass
        std::vector<kaarne::Storage::MoveRootPair> link_folders; // --folder OLD=NEW, the passes only
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--apply")
            {
                apply = true;
            }
            else if (arg == "--leave-folder" && i + 1 < args.size())
            {
                leave_folders.push_back(args[++i]);
            }
            else if (arg == "--rewrite-links")
            {
                rewrite_links = true;
            }
            else if (arg == "--rewrite-deliverables")
            {
                rewrite_deliverables = true;
            }
            else if (arg == "--folder" && i + 1 < args.size())
            {
                const std::string& value = args[++i];
                const auto eq = value.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 == value.size())
                {
                    std::cerr << "kaarne move-root: --folder takes OLD=NEW, got \"" << value << "\"" << std::endl;
                    return 2;
                }
                link_folders.push_back({.from = move_root_spelling(kaarne::path_from_utf8(value.substr(0, eq))),
                                        .to = move_root_spelling(kaarne::path_from_utf8(value.substr(eq + 1)))});
            }
            else if (arg == "--resume")
            {
                resume = true;
            }
            else if (arg == "--json")
            {
                json_only = true;
            }
            else if (arg == "--expected-count" && i + 1 < args.size())
            {
                try
                {
                    std::size_t used = 0;
                    expected_count = std::stoll(args[i + 1], &used);
                    if (used != args[i + 1].size() || *expected_count < 0)
                    {
                        throw std::invalid_argument("count");
                    }
                }
                catch (const std::exception&)
                {
                    std::cerr << "kaarne move-root: --expected-count needs a whole number, got \"" << args[i + 1] << "\"" << std::endl;
                    return 2;
                }
                ++i;
            }
            else if (arg == "--job" && i + 1 < args.size())
            {
                job_id = args[++i];
            }
            else if (!arg.starts_with("--"))
            {
                positionals.push_back(arg);
            }
            else
            {
                std::cerr << "kaarne move-root: unrecognized argument \"" << arg << "\"\n" << kUsage << std::endl;
                return 2;
            }
        }
        const bool by_job = !job_id.empty();
        // A pass (links, deliverables) takes the pairs it is given and derives none (no --leave-folder); --folder belongs
        // to the passes alone.
        const bool pass_only = rewrite_links || rewrite_deliverables;
        const bool link_flags_wrong = pass_only ? (by_job || !leave_folders.empty()) : !link_folders.empty();
        if (link_flags_wrong || (by_job && (!positionals.empty() || apply || !leave_folders.empty() || (resume == expected_count.has_value()))) ||
            (!by_job && (positionals.size() != 2 || resume || (apply != expected_count.has_value()))))
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }

        const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << "kaarne move-root: " << db.error() << std::endl;
            return 1;
        }

        // The params once, from the registered repo roots (a per-checkout folder pair follows a
        // registered checkout root only); --apply derives them again the same way, so it takes the same flags.
        std::string built_params_json;
        if (!by_job && pass_only)
        {
            built_params_json = kaarne::Storage::move_root_params_json(
                kaarne::Storage::MoveRootParams{.from = move_root_spelling(kaarne::path_from_utf8(positionals[0])),
                                               .to = move_root_spelling(kaarne::path_from_utf8(positionals[1])),
                                               .folders = link_folders,
                                               .rewrite_links = rewrite_links,
                                               .rewrite_deliverables = rewrite_deliverables});
        }
        else if (!by_job)
        {
            auto built = build_move_root_params(positionals[0], positionals[1], kaarne::Orchestrator::load_local_repo_roots(*db), leave_folders);
            if (!built)
            {
                std::cerr << "kaarne move-root: " << built.error() << "\n" << kUsage << std::endl;
                return 2;
            }
            built_params_json = kaarne::Storage::move_root_params_json(*built);
        }

        if (!by_job && !apply)
        {
            auto params = kaarne::Storage::parse_move_root_params(built_params_json);
            if (!params)
            {
                std::cerr << "kaarne move-root: " << params.error().message << std::endl;
                return 1;
            }
            auto dry = kaarne::Storage::move_root_dry_run(*db, *params);
            if (!dry)
            {
                std::cerr << "kaarne move-root: " << dry.error().message << std::endl;
                return 1;
            }
            print_move_root_report(dry->report_json, json_only);
            if (!json_only)
            {
                std::cout << "Dry run only: nothing was written. To apply: kaarne move-root \"" << params->from << "\" \"" << params->to << "\"";
                for (const auto& folder : leave_folders)
                {
                    std::cout << " --leave-folder \"" << folder << "\"";
                }
                for (const auto& folder : link_folders)
                {
                    std::cout << " --folder \"" << folder.from << "=" << folder.to << "\"";
                }
                std::cout << (rewrite_links ? " --rewrite-links" : "") << (rewrite_deliverables ? " --rewrite-deliverables" : "")
                          << " --apply --expected-count " << dry->expected_count << "\n";
            }
            return 0;
        }

        // The job: the JobRunner on this process's own queue. The row is the hold of record (an index run of a
        // held repo in a daemon reads it); a live index run of one of the repos refuses the confirm.
        kaarne::Storage::WriteQueue queue(std::move(*db));
        kaarne::Storage::JobRunnerHooks hooks;
        hooks.owner = kaarne::Storage::JobOwner{.pid = static_cast<std::int64_t>(kaarne::Platform::current_pid()),
                                               .start_token = static_cast<std::int64_t>(kaarne::Platform::current_start_token())};
        hooks.log = [](std::string_view line) { std::cout << "move-root: " << line << "\n"; };
        hooks.hold = [&queue](const std::string&, const std::vector<std::string>& repos) -> std::optional<std::string> {
            auto live = queue
                            .submit([repos](kaarne::Storage::Database& conn) {
                                return kaarne::Storage::find_live_task_for_repos(conn, repos, [](std::int64_t pid, std::int64_t token) {
                                    return pid > 0 && kaarne::Platform::is_same_process_alive(pid, static_cast<unsigned long long>(token));
                                });
                            })
                            .get();
            if (!live)
            {
                return "an unreadable job table (" + live.error().message + ")";
            }
            return *live;
        };
        hooks.backup = [&queue, &database_path](const std::string& id) -> std::expected<std::string, kaarne::Error> {
            const auto dir = kaarne::path_from_utf8(kaarne::Orchestrator::resolve_backup_settings(database_path).dir);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const auto stamp = std::format("{:%Y%m%d-%H%M%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
            const auto target = dir / kaarne::path_from_utf8("kaarne-pre-move_root-" + id + "-" + stamp + ".db");
            const std::string target_text = kaarne::utf8_string(target);
            if (auto copied = queue.submit([target_text](kaarne::Storage::Database& conn) { return kaarne::Storage::vacuum_into(conn, target_text); }).get();
                !copied)
            {
                return std::unexpected(copied.error());
            }
            if (auto verified = kaarne::Storage::check_backup_integrity(target); !verified)
            {
                return std::unexpected(verified.error());
            }
            std::cout << "move-root: database copied to " << target_text << "\n";
            return target_text;
        };
        kaarne::Storage::JobRunner runner(queue, std::move(hooks));
        if (auto registered = runner.register_kind(kaarne::Storage::move_root_job_kind()); !registered)
        {
            std::cerr << "kaarne move-root: " << registered.error().message << std::endl;
            return 1;
        }

        kaarne::Storage::JobRow row;
        if (!by_job)
        {
            auto created = runner.create(kaarne::Storage::kMoveRootKind, built_params_json, "operator");
            if (!created)
            {
                std::cerr << "kaarne move-root: " << created.error().message << std::endl;
                return 1;
            }
            row = *created;
            if (row.status != "awaiting_confirmation")
            {
                std::cerr << "kaarne move-root: job " << row.job_id << " is " << row.status << ": " << row.error << std::endl;
                return 1;
            }
            print_move_root_report(row.report_json, json_only);
            const auto report = nlohmann::json::parse(row.report_json, nullptr, false);
            if (!report.is_discarded() && !report.value("readyToConfirm", false))
            {
                std::cout << "Job " << row.job_id << " waits at awaiting_confirmation. Do the steps above, then: kaarne move-root --job "
                          << row.job_id << " --expected-count " << move_root_count_line(row) << "\n";
                return 3;
            }
            job_id = row.job_id;
        }

        if (by_job)
        {
            if (const auto refused = reconcile_dead_job_owner(queue, "kaarne move-root", "move-root", kaarne::Storage::kMoveRootKind, job_id, resume))
            {
                return *refused;
            }
        }
        auto acted = resume ? runner.resume(job_id) : runner.confirm(job_id, *expected_count);
        if (!acted)
        {
            std::cerr << "kaarne move-root: " << acted.error().message << std::endl;
            return 1;
        }
        if (!acted->accepted)
        {
            std::cerr << "kaarne move-root: refused: " << acted->refusal << std::endl;
            return acted->row.status == "awaiting_confirmation" ? 3 : 1;
        }
        while (!runner.wait_idle(std::chrono::minutes(1)))
        {
            std::cout << "move-root: job " << job_id << " still running\n";
        }
        auto final_row = queue.submit([job_id](kaarne::Storage::Database& conn) { return kaarne::Storage::get_job(conn, job_id); }).get();
        if (!final_row || !*final_row)
        {
            std::cerr << "kaarne move-root: could not read job " << job_id << " back" << std::endl;
            return 1;
        }
        const auto& done = **final_row;
        std::cout << "Job " << done.job_id << ": " << done.status << " (phase \"" << done.phase << "\", " << done.batches << " batch(es)"
                  << (done.backup_path.empty() ? std::string{} : ", database copy " + done.backup_path) << ")"
                  << (done.error.empty() ? std::string{} : ": " + done.error) << "\n";
        if (done.status != "done")
        {
            std::cout << "Resume with: kaarne move-root --job " << done.job_id << " --resume\n";
            return 4;
        }
        const auto done_params = kaarne::Storage::parse_move_root_params(done.params_json);
        const auto done_report = nlohmann::json::parse(done.report_json, nullptr, false);
        if (done_report.is_object() && done_report.contains("links"))
        {
            std::cout << "Link texts: " << done_report["links"].value("rewritten", 0) << " rewritten, " << done_report["links"].value("merged", 0)
                      << " merged; one audit entry per row in the job report\n";
        }
        if (done_report.is_object() && done_report.contains("deliverables"))
        {
            const auto& section = done_report["deliverables"];
            std::cout << "Deliverable paths: " << section.value("rewritten", 0) << " rewritten, " << section.value("conflict", 0)
                      << " left as they are (a conflict: the task holds the new path already; listed in the job report); one audit "
                         "entry per rewritten row\n";
        }
        if (done_params && done_params->pass_only())
        {
            return 0;
        }
        std::cout << "Not done by any job: git worktree repair; config.json build_root / cache_root / worktrees_root or the "
                     "KAARNE_*_ROOT env names when a Kaarne root moved; kaarne setup in the moved checkout.\n";
        return 0;
    }

    namespace
    {
        // One runner front for the two name jobs (move_repo, rename_workspace), the
        // move-root shape: create (dry run) -> confirm with the expected count -> run; or --job <id> to confirm or
        // resume one. Exit 0 done, 1 error, 3 waits at awaiting_confirmation (the reasons are printed), 4 interrupted
        // or failed.
        int run_name_job(const std::string& tool, kaarne::Storage::JobKind kind, const std::optional<std::string>& params_json, std::string job_id,
                         bool resume, std::optional<std::int64_t> expected_count, bool json_only)
        {
            const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
            auto db = open_admin_database();
            if (!db)
            {
                std::cerr << tool << ": " << db.error() << std::endl;
                return 1;
            }
            const std::string kind_name = kind.kind;
            kaarne::Storage::WriteQueue queue(std::move(*db));
            kaarne::Storage::JobRunnerHooks hooks;
            hooks.owner = kaarne::Storage::JobOwner{.pid = static_cast<std::int64_t>(kaarne::Platform::current_pid()),
                                                   .start_token = static_cast<std::int64_t>(kaarne::Platform::current_start_token())};
            hooks.log = [kind_name](std::string_view line) { std::cout << kind_name << ": " << line << "\n"; };
            hooks.hold = [&queue](const std::string&, const std::vector<std::string>& repos) -> std::optional<std::string> {
                auto live = queue
                                .submit([repos](kaarne::Storage::Database& conn) {
                                    return kaarne::Storage::find_live_task_for_repos(conn, repos, [](std::int64_t pid, std::int64_t token) {
                                        return pid > 0 && kaarne::Platform::is_same_process_alive(pid, static_cast<unsigned long long>(token));
                                    });
                                })
                                .get();
                if (!live)
                {
                    return "an unreadable job table (" + live.error().message + ")";
                }
                return *live;
            };
            hooks.backup = [&queue, &database_path, kind_name](const std::string& id) -> std::expected<std::string, kaarne::Error> {
                const auto dir = kaarne::path_from_utf8(kaarne::Orchestrator::resolve_backup_settings(database_path).dir);
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                const auto stamp = std::format("{:%Y%m%d-%H%M%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
                const auto target = dir / kaarne::path_from_utf8("kaarne-pre-" + kind_name + "-" + id + "-" + stamp + ".db");
                const std::string target_text = kaarne::utf8_string(target);
                if (auto copied = queue.submit([target_text](kaarne::Storage::Database& conn) { return kaarne::Storage::vacuum_into(conn, target_text); }).get();
                    !copied)
                {
                    return std::unexpected(copied.error());
                }
                if (auto verified = kaarne::Storage::check_backup_integrity(target); !verified)
                {
                    return std::unexpected(verified.error());
                }
                std::cout << kind_name << ": database copied to " << target_text << "\n";
                return target_text;
            };
            kaarne::Storage::JobRunner runner(queue, std::move(hooks));
            if (auto registered = runner.register_kind(std::move(kind)); !registered)
            {
                std::cerr << tool << ": " << registered.error().message << std::endl;
                return 1;
            }
            const auto print_report = [json_only](const std::string& report_json) {
                const auto report = nlohmann::json::parse(report_json, nullptr, false);
                std::cout << (report.is_discarded() ? report_json : report.dump(2)) << "\n";
                if (json_only || report.is_discarded())
                {
                    return;
                }
                for (const auto& reason : report.value("notReady", nlohmann::json::array()))
                {
                    std::cout << "NOT READY: " << (reason.is_string() ? reason.get<std::string>() : reason.dump()) << "\n";
                }
                for (const auto& step : report.value("ownerSteps", nlohmann::json::array()))
                {
                    std::cout << "YOUR STEP: " << (step.is_string() ? step.get<std::string>() : step.dump()) << "\n";
                }
                for (const auto& step : report.value("manualSteps", nlohmann::json::array()))
                {
                    std::cout << "NOT DONE BY ANY JOB: " << (step.is_string() ? step.get<std::string>() : step.dump()) << "\n";
                }
            };
            if (params_json)
            {
                auto created = runner.create(kind_name, *params_json, "operator");
                if (!created)
                {
                    std::cerr << tool << ": " << created.error().message << std::endl;
                    return 1;
                }
                if (created->status != "awaiting_confirmation")
                {
                    std::cerr << tool << ": job " << created->job_id << " is " << created->status << ": " << created->error << std::endl;
                    return 1;
                }
                print_report(created->report_json);
                job_id = created->job_id;
            }
            if (!resume && !expected_count)
            {
                return 0;
            }
            if (!params_json)
            {
                if (const auto refused = reconcile_dead_job_owner(queue, tool, kind_name, kind_name, job_id, resume))
                {
                    return *refused;
                }
            }
            auto acted = resume ? runner.resume(job_id) : runner.confirm(job_id, *expected_count);
            if (!acted)
            {
                std::cerr << tool << ": " << acted.error().message << std::endl;
                return 1;
            }
            if (!acted->accepted)
            {
                std::cerr << tool << ": refused: " << acted->refusal << std::endl;
                if (acted->row.status == "awaiting_confirmation")
                {
                    std::cout << "Job " << job_id << " waits at awaiting_confirmation; confirm again with " << tool << " --job " << job_id
                              << " --expected-count " << (acted->row.expected_count ? std::to_string(*acted->row.expected_count) : std::string("?")) << "\n";
                    return 3;
                }
                return 1;
            }
            while (!runner.wait_idle(std::chrono::minutes(1)))
            {
                std::cout << kind_name << ": job " << job_id << " still running\n";
            }
            auto final_row = queue.submit([job_id](kaarne::Storage::Database& conn) { return kaarne::Storage::get_job(conn, job_id); }).get();
            if (!final_row || !*final_row)
            {
                std::cerr << tool << ": could not read job " << job_id << " back" << std::endl;
                return 1;
            }
            const auto& done = **final_row;
            std::cout << "Job " << done.job_id << ": " << done.status << " (phase \"" << done.phase << "\", " << done.batches << " batch(es)"
                      << (done.backup_path.empty() ? std::string{} : ", database copy " + done.backup_path) << ")"
                      << (done.error.empty() ? std::string{} : ": " + done.error) << "\n";
            if (done.status != "done")
            {
                std::cout << "Resume with: " << tool << " --job " << done.job_id << " --resume\n";
                return 4;
            }
            return 0;
        }

        // The shared flag reader of the two fronts: --apply, --resume, --json, --expected-count N, --job <id>, and the
        // command's own value flags (collected in `values`, repeatable). false = a usage error (printed).
        struct NameJobArgs
        {
            std::vector<std::string> positionals;
            bool apply = false;
            bool resume = false;
            bool json_only = false;
            std::optional<std::int64_t> expected_count;
            std::string job_id;
            std::vector<std::pair<std::string, std::string>> values;
        };

        [[nodiscard]] bool read_name_job_args(const std::string& tool, const std::vector<std::string>& args, const std::set<std::string>& value_flags,
                                              NameJobArgs& out)
        {
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string& arg = args[i];
                if (arg == "--apply")
                {
                    out.apply = true;
                }
                else if (arg == "--resume")
                {
                    out.resume = true;
                }
                else if (arg == "--json")
                {
                    out.json_only = true;
                }
                else if (arg == "--expected-count" && i + 1 < args.size())
                {
                    try
                    {
                        std::size_t used = 0;
                        out.expected_count = std::stoll(args[i + 1], &used);
                        if (used != args[i + 1].size() || *out.expected_count < 0)
                        {
                            throw std::invalid_argument("count");
                        }
                    }
                    catch (const std::exception&)
                    {
                        std::cerr << tool << ": --expected-count needs a whole number, got \"" << args[i + 1] << "\"" << std::endl;
                        return false;
                    }
                    ++i;
                }
                else if (arg == "--job" && i + 1 < args.size())
                {
                    out.job_id = args[++i];
                }
                else if (value_flags.contains(arg) && i + 1 < args.size())
                {
                    out.values.emplace_back(arg, args[i + 1]);
                    ++i;
                }
                else if (!arg.starts_with("--"))
                {
                    out.positionals.push_back(arg);
                }
                else
                {
                    std::cerr << tool << ": unrecognized argument \"" << arg << "\"" << std::endl;
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] std::string first_value(const NameJobArgs& args, std::string_view flag)
        {
            for (const auto& [name, value] : args.values)
            {
                if (name == flag)
                {
                    return value;
                }
            }
            return {};
        }

        // --job <id> with exactly one of --resume / --expected-count, or the positionals with --apply exactly when a count is given.
        [[nodiscard]] bool name_job_shape_ok(const NameJobArgs& parsed, std::size_t positionals)
        {
            if (!parsed.job_id.empty())
            {
                return parsed.positionals.empty() && !parsed.apply && parsed.resume != parsed.expected_count.has_value();
            }
            return parsed.positionals.size() == positionals && !parsed.resume && parsed.apply == parsed.expected_count.has_value();
        }
    } // namespace

    // `kaarne --assign-repo <workspace> <repo>` -- binds an already-indexed repo
    // (named by its root_path or any name it answers to) to a workspace. A repo
    // with no workspace yet (or already in that workspace) is bound at once, as
    // always: index it first. A repo that sits in
    // ANOTHER workspace is moved by the move_repo job (Storage/NameOps.hpp) --
    // a dry run first (what follows the repo, the rows you can tick, the key
    // collision, the links removed); --apply --expected-count N runs it;
    // --job <id> confirms or resumes one.
    int run_assign_repo(const std::vector<std::string>& args)
    {
        static const std::string kUsage =
            "usage: " + Brand::brand_command("--assign-repo <workspace> <repo>\n"
            "           binds a repo that has no workspace yet; for a repo in another workspace it is the move_repo dry run\n"
            "       ") + Brand::brand_command("--assign-repo <workspace> <repo> [--key K] [--take <plan or memory id>]... [--json]\n"
            "           dry run of the move: the rows that follow the repo, the rows you can tick (--take), the links removed\n"
            "       ") + Brand::brand_command("--assign-repo <workspace> <repo> [--key K] [--take ID]... --apply --expected-count N\n"
            "           runs the move_repo job (N = expectedCount of the dry run)\n"
            "       ") + Brand::brand_command("--assign-repo --job <id> --expected-count N | --resume\n"
            "The reverse is the same command with the old workspace (and --key <old key>).");
        const std::string tool = Brand::brand_command("--assign-repo");
        NameJobArgs parsed;
        if (!read_name_job_args(tool, args, {"--key", "--take"}, parsed) || !name_job_shape_ok(parsed, 2))
        {
            std::cerr << kUsage << std::endl;
            return 1;
        }
        if (!parsed.job_id.empty())
        {
            return run_name_job(tool, kaarne::Storage::move_repo_job_kind(), std::nullopt, parsed.job_id, parsed.resume, parsed.expected_count,
                                parsed.json_only);
        }

        const std::string workspace_slug = parsed.positionals[0];
        const std::string repo_name = parsed.positionals[1];
        kaarne::Storage::MoveRepoParams params;
        {
            auto db = open_admin_database();
            if (!db)
            {
                std::cerr << Brand::brand_command("--assign-repo: ") << db.error() << std::endl;
                return 1;
            }
            auto repo = kaarne::Storage::find_repo_by_seed_or_name(*db, repo_name);
            if (!repo)
            {
                std::cerr << Brand::brand_command("--assign-repo: ") << repo.error().message << std::endl;
                return 1;
            }
            std::optional<std::string> current_slug;
            if (*repo && (*repo)->workspace_id)
            {
                auto summary = kaarne::Storage::find_workspace_summary(*db, *(*repo)->workspace_id);
                if (!summary)
                {
                    std::cerr << Brand::brand_command("--assign-repo: ") << summary.error().message << std::endl;
                    return 1;
                }
                if (*summary)
                {
                    current_slug = (*summary)->slug;
                }
            }
            auto target = kaarne::Storage::resolve_workspace_slug(*db, workspace_slug);
            if (!target)
            {
                std::cerr << Brand::brand_command("--assign-repo: ") << target.error().message << std::endl;
                return 1;
            }
            const std::string target_slug = *target ? (*target)->slug : workspace_slug;

            if (!current_slug || *current_slug == target_slug)
            {
                // assign_repo is an
                // RW-hybrid — routed through Storage::retry_on_busy
                // instead of calling Storage directly (reasoning: see
                // --add-principal's own comment, above).
                const std::string root_path = *repo ? (*repo)->root_path : repo_name;
                if (auto result = kaarne::Storage::retry_on_busy([&]() { return kaarne::Storage::assign_repo(*db, target_slug, root_path); }); !result)
                {
                    std::cerr << Brand::brand_command("--assign-repo: ") << result.error().message << std::endl;
                    return 1;
                }
                std::cout << "\"" << root_path << "\" assigned to workspace \"" << target_slug << "\".\n";
                return 0;
            }

            params = kaarne::Storage::MoveRepoParams{.repo = (*repo)->live_name, .from = *current_slug, .to = target_slug, .key = first_value(parsed, "--key")};
            for (const auto& [flag, value] : parsed.values)
            {
                if (flag == "--take")
                {
                    params.take.push_back(value);
                }
            }
            auto checked = kaarne::Storage::parse_move_repo_params(kaarne::Storage::move_repo_params_json(params));
            if (!checked)
            {
                std::cerr << Brand::brand_command("--assign-repo: ") << checked.error().message << std::endl;
                return 1;
            }
            if (!parsed.apply)
            {
                auto dry = kaarne::Storage::move_repo_dry_run(*db, *checked);
                if (!dry)
                {
                    std::cerr << Brand::brand_command("--assign-repo: ") << dry.error().message << std::endl;
                    return 1;
                }
                const auto report = nlohmann::json::parse(dry->report_json, nullptr, false);
                std::cout << (report.is_discarded() ? dry->report_json : report.dump(2)) << "\n";
                if (!parsed.json_only)
                {
                    std::cout << "Dry run only: nothing was written. To apply: " + Brand::brand_command("--assign-repo ") << target_slug << " " << params.repo
                              << (params.key.empty() ? std::string{} : " --key " + params.key);
                    for (const auto& id : params.take)
                    {
                        std::cout << " --take " << id;
                    }
                    std::cout << " --apply --expected-count " << dry->expected_count << "\n";
                }
                return 0;
            }
        } // the admin connection closes here: the job opens its own
        return run_name_job(tool, kaarne::Storage::move_repo_job_kind(), kaarne::Storage::move_repo_params_json(params), {}, false, parsed.expected_count,
                            parsed.json_only);
    }

    // `kaarne rename-workspace <old slug> <new slug>`: the rename_workspace job
    // (Storage/NameOps.hpp). A dry run by default; --apply --expected-count N runs it; --folder FROM=TO (repeatable)
    // adds folder pairs that move with it (the move_root phases: Kaarne's own folders are renamed by the job, the
    // user's are walked through); --job <id> confirms or resumes one.
    int run_rename_workspace(const std::vector<std::string>& args)
    {
        static constexpr const char* kUsage =
            "usage: kaarne rename-workspace <old slug> <new slug> [--label T] [--folder FROM=TO]... [--json]\n"
            "           dry run: the workspace renamed in place, the repo names that follow, the rows that get the moved mark,\n"
            "           the links removed, what keeps the old text (run kaarne setup), the folders and your steps\n"
            "       kaarne rename-workspace <old slug> <new slug> [--label T] [--folder FROM=TO]... --apply --expected-count N\n"
            "       kaarne rename-workspace --job <id> --expected-count N | --resume\n"
            "With --folder, every session of the workspace must be stopped. The reverse is the same command with the slugs swapped.";
        const std::string tool = "kaarne rename-workspace";
        NameJobArgs parsed;
        if (!read_name_job_args(tool, args, {"--label", "--folder"}, parsed) || !name_job_shape_ok(parsed, 2))
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }
        if (!parsed.job_id.empty())
        {
            return run_name_job(tool, kaarne::Storage::rename_workspace_job_kind(), std::nullopt, parsed.job_id, parsed.resume, parsed.expected_count,
                                parsed.json_only);
        }
        kaarne::Storage::RenameWorkspaceParams params{.from = parsed.positionals[0], .to = parsed.positionals[1], .label = first_value(parsed, "--label")};
        std::vector<std::pair<std::string, std::string>> pairs;
        for (const auto& [flag, value] : parsed.values)
        {
            if (flag != "--folder")
            {
                continue;
            }
            const auto eq = value.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 == value.size())
            {
                std::cerr << tool << ": --folder takes FROM=TO, got \"" << value << "\"" << std::endl;
                return 2;
            }
            pairs.emplace_back(value.substr(0, eq), value.substr(eq + 1));
        }
        if (!pairs.empty())
        {
            // The first pair is the main one; Kaarne's own per-checkout folders join it (build_move_root_params: only
            // when that folder is the root of a registered checkout).
            std::vector<std::filesystem::path> registered_roots;
            {
                auto db = open_admin_database();
                if (!db)
                {
                    std::cerr << tool << ": " << db.error() << std::endl;
                    return 1;
                }
                registered_roots = kaarne::Orchestrator::load_local_repo_roots(*db);
            } // the admin connection closes here
            auto built = build_move_root_params(pairs.front().first, pairs.front().second, registered_roots);
            if (!built)
            {
                std::cerr << tool << ": " << built.error() << std::endl;
                return 1;
            }
            auto folders = std::move(*built);
            for (std::size_t i = 1; i < pairs.size(); ++i)
            {
                folders.folders.push_back({.from = move_root_spelling(kaarne::path_from_utf8(pairs[i].first)),
                                           .to = move_root_spelling(kaarne::path_from_utf8(pairs[i].second))});
            }
            params.folders = std::move(folders);
        }
        auto checked = kaarne::Storage::parse_rename_workspace_params(kaarne::Storage::rename_workspace_params_json(params));
        if (!checked)
        {
            std::cerr << tool << ": " << checked.error().message << std::endl;
            return 1;
        }
        if (!parsed.apply)
        {
            auto db = open_admin_database();
            if (!db)
            {
                std::cerr << tool << ": " << db.error() << std::endl;
                return 1;
            }
            auto dry = kaarne::Storage::rename_workspace_dry_run(*db, *checked);
            if (!dry)
            {
                std::cerr << tool << ": " << dry.error().message << std::endl;
                return 1;
            }
            const auto report = nlohmann::json::parse(dry->report_json, nullptr, false);
            std::cout << (report.is_discarded() ? dry->report_json : report.dump(2)) << "\n";
            if (!parsed.json_only)
            {
                std::cout << "Dry run only: nothing was written. To apply: add --apply --expected-count " << dry->expected_count << "\n";
            }
            return 0;
        }
        return run_name_job(tool, kaarne::Storage::rename_workspace_job_kind(), kaarne::Storage::rename_workspace_params_json(*checked), {}, false,
                            parsed.expected_count, parsed.json_only);
    }

    // `kaarne merge-workspace <from> <to>`: the merge_workspace job
    // (Storage/MergeWorkspace.hpp). A dry run by default (per table the rows that move, every collision with both
    // rows, repo key collisions, sameNames, cleanupNeeded); --apply --expected-count N runs it -- the point of no
    // return: the only undo is the database copy the job takes first; --job <id> confirms or resumes one.
    int run_merge_workspace(const std::vector<std::string>& args)
    {
        static constexpr const char* kUsage =
            "usage: kaarne merge-workspace <from slug> <into slug> [--json]\n"
            "           dry run: per table the rows that move, every collision with both rows (kept both: the incoming one\n"
            "           renamed <name>-from-<from>), repo key collisions, members, links, same names, the cleanup left to you\n"
            "       kaarne merge-workspace <from slug> <into slug> --apply --expected-count N\n"
            "       kaarne merge-workspace --job <id> --expected-count N | --resume\n"
            "Every session of <from> must be stopped. NOT REVERSIBLE: the only undo is restoring the database copy the job takes.";
        const std::string tool = "kaarne merge-workspace";
        NameJobArgs parsed;
        if (!read_name_job_args(tool, args, {}, parsed) || !name_job_shape_ok(parsed, 2))
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }
        if (!parsed.job_id.empty())
        {
            return run_name_job(tool, kaarne::Storage::merge_workspace_job_kind(), std::nullopt, parsed.job_id, parsed.resume, parsed.expected_count,
                                parsed.json_only);
        }
        auto checked = kaarne::Storage::parse_merge_workspace_params(
            kaarne::Storage::merge_workspace_params_json(kaarne::Storage::MergeWorkspaceParams{.from = parsed.positionals[0], .to = parsed.positionals[1]}));
        if (!checked)
        {
            std::cerr << tool << ": " << checked.error().message << std::endl;
            return 1;
        }
        if (!parsed.apply)
        {
            auto db = open_admin_database();
            if (!db)
            {
                std::cerr << tool << ": " << db.error() << std::endl;
                return 1;
            }
            auto dry = kaarne::Storage::merge_workspace_dry_run(*db, *checked);
            if (!dry)
            {
                std::cerr << tool << ": " << dry.error().message << std::endl;
                return 1;
            }
            const auto report = nlohmann::json::parse(dry->report_json, nullptr, false);
            std::cout << (report.is_discarded() ? dry->report_json : report.dump(2)) << "\n";
            if (!parsed.json_only)
            {
                for (const auto& reason : report.value("notReady", nlohmann::json::array()))
                {
                    std::cout << "NOT READY: " << (reason.is_string() ? reason.get<std::string>() : reason.dump()) << "\n";
                }
                std::cout << "Dry run only: nothing was written. The apply is NOT reversible (the only undo is the database copy the job "
                             "takes). To apply: add --apply --expected-count "
                          << dry->expected_count << "\n";
            }
            return 0;
        }
        return run_name_job(tool, kaarne::Storage::merge_workspace_job_kind(), kaarne::Storage::merge_workspace_params_json(*checked), {}, false,
                            parsed.expected_count, parsed.json_only);
    }

    // `kaarne rename-path`: the rename_path job (Storage/RenamePath.hpp) on
    // the JobRunner, the move-root shape. PREPARE (confirm) holds the repo and stops; the user renames the folder
    // on disk; --resume is APPLY. The re-index of the moved files is Indexing::force_reindex_files.
    namespace
    {
        // The dry run's "rootMoveNotDone" as one line -- a warning only (no exit code, no refusal of
        // --prepare); APPLY refuses in its check_disk phase while it holds.
        void print_rename_path_root_warning(const nlohmann::json& report)
        {
            if (report.is_object() && report.contains("rootMoveNotDone") && report["rootMoveNotDone"].is_string())
            {
                std::cout << "rename-path: WARNING: " << report["rootMoveNotDone"].get<std::string>() << "; APPLY (--resume) refuses until then\n";
            }
        }
    } // namespace

    int run_rename_path(const std::vector<std::string>& args)
    {
        static constexpr const char* kUsage =
            "usage: kaarne rename-path <workspace/repo> <old prefix> <new prefix> [--name-map Old::=New::]... [--rewrite-links] [--json]\n"
            "           dry run: the rows to move, the rows left (and why), the links into the old prefix, how many symbols pair\n"
            "           with and without the name map; writes nothing\n"
            "       kaarne rename-path <workspace/repo> <old prefix> <new prefix> [--name-map Old::=New::]... [--rewrite-links] --prepare --expected-count N\n"
            "           PREPARE (N = expectedCount of the dry run): creates the rename_path job, holds the repo (no index run\n"
            "           or auto-repair touches it) and stops; exit 3 = now rename the folder on disk yourself\n"
            "       kaarne rename-path --job <id> --resume\n"
            "           APPLY: moves the rows (file_id kept, so the history stays), re-indexes the moved files, verifies\n"
            "       kaarne rename-path --map-check <map.json> <checkout root> [--json]\n"
            "           PREFLIGHT, read-only: checks a rename map (fileJobs, paths, folders; the C3 script's --map file) against\n"
            "           this database before any job is prepared: every file job's repo key exists and holds its source, indexed,\n"
            "           at that repo-relative path; every map path lies in a registered repo; every folder re-roots a repo. Lists\n"
            "           the map paths no repo indexes. Exit 0 = no offender, 5 = offenders (each printed), 1 = unreadable map\n"
            "The prefixes are repo-relative. The reverse is the same command with the prefixes swapped.\n"
            "--name-map Old::=New:: (repeatable; the longest matching prefix wins) tells the symbol carry that the qualified names\n"
            "of the moved files change with the move (Oldname::=kaarne::), so the old and the new symbols are paired. Without it a\n"
            "file whose namespace changes leaves every symbol unpaired. Give it again on --prepare; it is stored with the job.\n"
            "--rewrite-links also rewrites the TEXT of the memory and work links (kind file or path, memory_link / work_link\n"
            "target_id) that name the old prefix, repo-relative or absolute under the repo's local root, to the new prefix. The dry run\n"
            "counts them (expectedCount = rows to move + link texts) and shows a sample; the job report's \"links\" lists one audit entry\n"
            "per changed row, printed when the job ends; a second run changes nothing. Give it again on --prepare.";
        std::vector<std::string> positionals;
        std::vector<std::pair<std::string, std::string>> name_map;
        bool prepare = false;
        bool resume = false;
        bool json_only = false;
        bool rewrite_links = false;
        std::optional<std::int64_t> expected_count;
        std::string job_id;
        std::string map_check_file; // c3-ready: --map-check <map.json>
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--rewrite-links")
            {
                rewrite_links = true;
            }
            else if (arg == "--map-check" && i + 1 < args.size())
            {
                map_check_file = args[++i];
            }
            else if (arg == "--name-map" && i + 1 < args.size())
            {
                const std::string& entry = args[++i];
                const auto eq = entry.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 == entry.size())
                {
                    std::cerr << "kaarne rename-path: --name-map needs Old::=New:: (both sides non-empty), got \"" << entry << "\"" << std::endl;
                    return 2;
                }
                std::string from = entry.substr(0, eq);
                if (std::any_of(name_map.begin(), name_map.end(), [&from](const auto& existing) { return existing.first == from; }))
                {
                    std::cerr << "kaarne rename-path: --name-map \"" << from << "\" is given twice" << std::endl;
                    return 2;
                }
                name_map.emplace_back(std::move(from), entry.substr(eq + 1));
            }
            else if (arg == "--prepare")
            {
                prepare = true;
            }
            else if (arg == "--resume")
            {
                resume = true;
            }
            else if (arg == "--json")
            {
                json_only = true;
            }
            else if (arg == "--expected-count" && i + 1 < args.size())
            {
                try
                {
                    std::size_t used = 0;
                    expected_count = std::stoll(args[i + 1], &used);
                    if (used != args[i + 1].size() || *expected_count < 0)
                    {
                        throw std::invalid_argument("count");
                    }
                }
                catch (const std::exception&)
                {
                    std::cerr << "kaarne rename-path: --expected-count needs a whole number, got \"" << args[i + 1] << "\"" << std::endl;
                    return 2;
                }
                ++i;
            }
            else if (arg == "--job" && i + 1 < args.size())
            {
                job_id = args[++i];
            }
            else if (!arg.starts_with("--"))
            {
                positionals.push_back(arg);
            }
            else
            {
                std::cerr << "kaarne rename-path: unrecognized argument \"" << arg << "\"\n" << kUsage << std::endl;
                return 2;
            }
        }
        const bool by_job = !job_id.empty();
        const bool map_check = !map_check_file.empty();
        if (map_check)
        {
            if (by_job || positionals.size() != 1 || prepare || resume || expected_count.has_value() || !name_map.empty() || rewrite_links)
            {
                std::cerr << kUsage << std::endl;
                return 2;
            }
        }
        else if ((by_job && (!positionals.empty() || prepare || !resume || expected_count.has_value() || !name_map.empty() || rewrite_links)) ||
                 (!by_job && (positionals.size() != 3 || resume || (prepare != expected_count.has_value()))))
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }

        const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << "kaarne rename-path: " << db.error() << std::endl;
            return 1;
        }

        if (map_check)
        {
            std::ifstream in(kaarne::path_from_utf8(map_check_file), std::ios::binary);
            if (!in)
            {
                std::cerr << "kaarne rename-path: cannot read the map file \"" << map_check_file << "\"" << std::endl;
                return 1;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            auto checked = kaarne::Storage::rename_map_check(*db, buffer.str(), positionals[0]);
            if (!checked)
            {
                std::cerr << "kaarne rename-path: " << map_check_file << ": " << checked.error().message << std::endl;
                return 1;
            }
            const auto report = nlohmann::json::parse(checked->report_json);
            std::cout << report.dump(2) << "\n";
            if (!json_only)
            {
                for (const auto& item : report.at("paths").at("unindexed"))
                {
                    std::cout << "unindexed (listed, not an offender): " << item.at("path").get<std::string>() << " (repo "
                              << item.at("repo").get<std::string>() << ")\n";
                }
                for (const auto& offender : report.at("offenders"))
                {
                    std::cout << "OFFENDER " << offender.at("where").get<std::string>() << " " << offender.at("item").get<std::string>() << ": "
                              << offender.at("reason").get<std::string>() << "\n";
                }
                std::cout << "map check: " << checked->offenders << " offender(s), " << report.at("fileJobs").at("ok").get<std::int64_t>() << " of "
                          << report.at("fileJobs").at("count").get<std::int64_t>() << " file jobs ready, "
                          << report.at("paths").at("indexed").get<std::int64_t>() << " of " << report.at("paths").at("count").get<std::int64_t>()
                          << " map paths indexed, " << checked->unindexed << " unindexed; nothing was written\n";
            }
            return checked->offenders == 0 ? 0 : 5;
        }

        std::string params_json;
        if (!by_job)
        {
            auto params = kaarne::Storage::parse_rename_path_params(kaarne::Storage::rename_path_params_json(
                kaarne::Storage::RenamePathParams{
                    .repo = positionals[0], .from = positionals[1], .to = positionals[2], .qualified_name_map = name_map, .rewrite_links = rewrite_links}));
            if (!params)
            {
                std::cerr << "kaarne rename-path: " << params.error().message << std::endl;
                return 1;
            }
            params_json = kaarne::Storage::rename_path_params_json(*params);
            if (!prepare)
            {
                auto dry = kaarne::Storage::rename_path_dry_run(*db, *params);
                if (!dry)
                {
                    std::cerr << "kaarne rename-path: " << dry.error().message << std::endl;
                    return 1;
                }
                const auto report = nlohmann::json::parse(dry->report_json, nullptr, false);
                std::cout << (report.is_discarded() ? dry->report_json : report.dump(2)) << "\n";
                if (!json_only)
                {
                    print_rename_path_root_warning(report);
                    std::cout << "Dry run only: nothing was written. To prepare: kaarne rename-path \"" << params->repo << "\" \"" << params->from
                              << "\" \"" << params->to << "\"";
                    for (const auto& [from, to] : params->qualified_name_map)
                    {
                        std::cout << " --name-map \"" << from << "=" << to << "\"";
                    }
                    std::cout << (params->rewrite_links ? " --rewrite-links" : "") << " --prepare --expected-count " << dry->expected_count << "\n";
                }
                return 0;
            }
        }

        kaarne::Storage::WriteQueue queue(std::move(*db));
        kaarne::Storage::JobRunnerHooks hooks;
        hooks.owner = kaarne::Storage::JobOwner{.pid = static_cast<std::int64_t>(kaarne::Platform::current_pid()),
                                               .start_token = static_cast<std::int64_t>(kaarne::Platform::current_start_token())};
        hooks.log = [](std::string_view line) { std::cout << "rename-path: " << line << "\n"; };
        hooks.hold = [&queue](const std::string&, const std::vector<std::string>& repos) -> std::optional<std::string> {
            auto live = queue
                            .submit([repos](kaarne::Storage::Database& conn) {
                                return kaarne::Storage::find_live_task_for_repos(conn, repos, [](std::int64_t pid, std::int64_t token) {
                                    return pid > 0 && kaarne::Platform::is_same_process_alive(pid, static_cast<unsigned long long>(token));
                                });
                            })
                            .get();
            if (!live)
            {
                return "an unreadable job table (" + live.error().message + ")";
            }
            return *live;
        };
        hooks.backup = [&queue, &database_path](const std::string& id) -> std::expected<std::string, kaarne::Error> {
            const auto dir = kaarne::path_from_utf8(kaarne::Orchestrator::resolve_backup_settings(database_path).dir);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const auto stamp = std::format("{:%Y%m%d-%H%M%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
            const auto target = dir / kaarne::path_from_utf8("kaarne-pre-rename_path-" + id + "-" + stamp + ".db");
            const std::string target_text = kaarne::utf8_string(target);
            if (auto copied = queue.submit([target_text](kaarne::Storage::Database& conn) { return kaarne::Storage::vacuum_into(conn, target_text); }).get();
                !copied)
            {
                return std::unexpected(copied.error());
            }
            if (auto verified = kaarne::Storage::check_backup_integrity(target); !verified)
            {
                return std::unexpected(verified.error());
            }
            std::cout << "rename-path: database copied to " << target_text << "\n";
            return target_text;
        };
        kaarne::Storage::JobRunner runner(queue, std::move(hooks));
        if (auto registered = runner.register_kind(kaarne::Storage::rename_path_job_kind(kaarne::Indexing::rename_path_indexer())); !registered)
        {
            std::cerr << "kaarne rename-path: " << registered.error().message << std::endl;
            return 1;
        }

        if (!by_job)
        {
            auto created = runner.create(kaarne::Storage::kRenamePathKind, params_json, "operator");
            if (!created)
            {
                std::cerr << "kaarne rename-path: " << created.error().message << std::endl;
                return 1;
            }
            if (created->status != "awaiting_confirmation")
            {
                std::cerr << "kaarne rename-path: job " << created->job_id << " is " << created->status << ": " << created->error << std::endl;
                return 1;
            }
            auto confirmed = runner.confirm(created->job_id, *expected_count);
            if (!confirmed)
            {
                std::cerr << "kaarne rename-path: " << confirmed.error().message << std::endl;
                return 1;
            }
            const auto report = nlohmann::json::parse(confirmed->row.report_json, nullptr, false);
            std::cout << (report.is_discarded() ? confirmed->row.report_json : report.dump(2)) << "\n";
            if (!json_only)
            {
                print_rename_path_root_warning(report);
            }
            if (!confirmed->accepted)
            {
                std::cerr << "kaarne rename-path: refused: " << confirmed->refusal << std::endl;
                return 1;
            }
            std::cout << "Job " << created->job_id << " is prepared: repo " << positionals[0]
                      << " is held. Rename the folder on disk now, then: kaarne rename-path --job " << created->job_id << " --resume\n";
            return 3;
        }

        if (const auto refused = reconcile_dead_job_owner(queue, "kaarne rename-path", "rename-path", kaarne::Storage::kRenamePathKind, job_id, true))
        {
            return *refused;
        }
        auto acted = runner.resume(job_id);
        if (!acted)
        {
            std::cerr << "kaarne rename-path: " << acted.error().message << std::endl;
            return 1;
        }
        if (!acted->accepted)
        {
            std::cerr << "kaarne rename-path: refused: " << acted->refusal << std::endl;
            return 1;
        }
        while (!runner.wait_idle(std::chrono::minutes(1)))
        {
            std::cout << "rename-path: job " << job_id << " still running\n";
        }
        auto final_row = queue.submit([job_id](kaarne::Storage::Database& conn) { return kaarne::Storage::get_job(conn, job_id); }).get();
        if (!final_row || !*final_row)
        {
            std::cerr << "kaarne rename-path: could not read job " << job_id << " back" << std::endl;
            return 1;
        }
        const auto& done = **final_row;
        const auto report = nlohmann::json::parse(done.report_json, nullptr, false);
        // The audit of the link texts the job rewrote, one line per changed row.
        if (!report.is_discarded() && report.is_object() && report.contains("links") && report["links"].is_object())
        {
            const auto& links = report["links"];
            for (const auto& entry : links.value("audit", nlohmann::json::array()))
            {
                std::cout << "rename-path: link " << entry.value("outcome", "") << ": " << entry.value("table", "") << " " << entry.value("owner", "")
                          << " " << entry.value("targetKind", "") << " " << entry.value("relation", "") << " \"" << entry.value("from", "") << "\" -> \""
                          << entry.value("to", "") << "\"\n";
            }
            std::cout << "rename-path: link texts: " << links.value("rewritten", 0) << " rewritten, " << links.value("merged", 0) << " merged\n";
        }
        // The job's symbol pairing, as the report's "symbols" section holds it (the keys
        // rename-symbols prints): one summary line, one line per listed unpaired symbol. A field of the wrong type reads as 0 / "".
        if (!report.is_discarded() && report.is_object() && report.contains("symbols") && report["symbols"].is_object())
        {
            const auto& symbols = report["symbols"];
            const auto count = [](const nlohmann::json& object, const char* key) -> std::int64_t {
                const auto found = object.find(key);
                return found != object.end() && found->is_number_integer() ? found->get<std::int64_t>() : 0;
            };
            const auto text = [](const nlohmann::json& object, const char* key) -> std::string {
                const auto found = object.find(key);
                return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
            };
            std::cout << "rename-path: symbols: paired " << count(symbols, "paired") << ", unpairedOld " << count(symbols, "unpairedOld")
                      << ", unpairedNew " << count(symbols, "unpairedNew") << "\n";
            std::int64_t listed = 0;
            if (const auto unpaired = symbols.find("unpaired"); unpaired != symbols.end() && unpaired->is_array())
            {
                for (const auto& entry : *unpaired)
                {
                    if (!entry.is_object())
                    {
                        continue;
                    }
                    ++listed;
                    std::cout << "rename-path: symbols unpaired " << text(entry, "side") << ": " << text(entry, "path") << " " << text(entry, "kind") << " "
                              << text(entry, "qualifiedName") << ": " << text(entry, "reason") << "\n";
                }
            }
            if (const std::int64_t total = count(symbols, "unpairedOld") + count(symbols, "unpairedNew"); total > listed)
            {
                std::cout << "rename-path: symbols: " << (total - listed) << " more unpaired not listed (the report lists at most "
                          << count(symbols, "unpairedListedCap") << ")\n";
            }
        }
        else
        {
            std::cout << "rename-path: symbols: no symbols section in the job report\n";
        }
        std::cout << "Job " << done.job_id << ": " << done.status << " (phase \"" << done.phase << "\", " << done.batches << " batch(es)"
                  << (done.backup_path.empty() ? std::string{} : ", database copy " + done.backup_path) << ")"
                  << (done.error.empty() ? std::string{} : ": " + done.error) << "\n";
        if (done.status != "done")
        {
            std::cout << "Resume with: kaarne rename-path --job " << done.job_id << " --resume\n";
            return 4;
        }
        return 0;
    }

    // `kaarne rename-symbols`: the rename_symbols job
    // (Storage/RenameSymbols.hpp) on the JobRunner, the rename-path shape over many repos. PREPARE (before the
    // commit) holds the repos; the commit lands; --resume is APPLY. Exit 5 = the dry run or --measure found something that refuses.
    int run_rename_symbols(const std::vector<std::string>& args)
    {
        static constexpr const char* kTool = "kaarne rename-symbols";
        static constexpr const char* kUsage =
            "usage: kaarne rename-symbols <workspace/repo>... (--name-map Old=New | --name-map-file <json>)... [--json]\n"
            "           dry run: per repo the symbols the map renames (expectedCount), the groups that pair by position, the\n"
            "           links to renamed symbols, alreadyNew, the repos NOT listed that hold renamed symbols; writes nothing\n"
            "       kaarne rename-symbols <workspace/repo>... <map> --measure [--json]\n"
            "           after the commit, before APPLY: each changed file re-indexed for real and rolled back -- the exact pairs\n"
            "       kaarne rename-symbols <workspace/repo>... <map> --prepare --expected-count N\n"
            "           PREPARE, BEFORE the commit: creates the job and holds the repos; exit 3 = now land the commit\n"
            "       kaarne rename-symbols --job <id> --resume\n"
            "           APPLY: re-indexes the changed files, pairing each renamed symbol's old id with its new one\n"
            "The map rewrites every key at an identifier boundary of a qualified name (Oldname::=kaarne::); the map file is a JSON\n"
            "object {\"Oldname::\": \"kaarne::\", ...} (the C3 script's own). Exit codes: 0 done / nothing blocks, 1 error or\n"
            "refused, 2 usage, 3 prepared, 4 not done (resume), 5 the dry run or --measure found a blocking finding.";
        std::vector<std::string> positionals;
        kaarne::Storage::QualifiedNameMap name_map;
        bool prepare = false;
        bool resume = false;
        bool measure = false;
        bool json_only = false;
        std::optional<std::int64_t> expected_count;
        std::string job_id;
        const auto add_entry = [&name_map](std::string from, std::string to) -> bool {
            if (std::any_of(name_map.begin(), name_map.end(), [&from](const auto& existing) { return existing.first == from; }))
            {
                std::cerr << kTool << ": the name map gives \"" << from << "\" twice" << std::endl;
                return false;
            }
            name_map.emplace_back(std::move(from), std::move(to));
            return true;
        };
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--name-map" && i + 1 < args.size())
            {
                const std::string& entry = args[++i];
                const auto eq = entry.find('=');
                if (eq == std::string::npos || eq == 0 || eq + 1 == entry.size())
                {
                    std::cerr << kTool << ": --name-map needs Old=New (both sides non-empty), got \"" << entry << "\"" << std::endl;
                    return 2;
                }
                if (!add_entry(entry.substr(0, eq), entry.substr(eq + 1)))
                {
                    return 2;
                }
            }
            else if (arg == "--name-map-file" && i + 1 < args.size())
            {
                const std::string& file = args[++i];
                std::ifstream in(kaarne::path_from_utf8(file), std::ios::binary);
                if (!in)
                {
                    std::cerr << kTool << ": cannot read the name map file \"" << file << "\"" << std::endl;
                    return 1;
                }
                std::ostringstream buffer;
                buffer << in.rdbuf();
                auto parsed = kaarne::Storage::parse_name_map_json(buffer.str());
                if (!parsed)
                {
                    std::cerr << kTool << ": " << file << ": " << parsed.error().message << std::endl;
                    return 2;
                }
                for (auto& [from, to] : *parsed)
                {
                    if (!add_entry(std::move(from), std::move(to)))
                    {
                        return 2;
                    }
                }
            }
            else if (arg == "--prepare")
            {
                prepare = true;
            }
            else if (arg == "--resume")
            {
                resume = true;
            }
            else if (arg == "--measure")
            {
                measure = true;
            }
            else if (arg == "--json")
            {
                json_only = true;
            }
            else if (arg == "--expected-count" && i + 1 < args.size())
            {
                try
                {
                    std::size_t used = 0;
                    expected_count = std::stoll(args[i + 1], &used);
                    if (used != args[i + 1].size() || *expected_count < 0)
                    {
                        throw std::invalid_argument("count");
                    }
                }
                catch (const std::exception&)
                {
                    std::cerr << kTool << ": --expected-count needs a whole number, got \"" << args[i + 1] << "\"" << std::endl;
                    return 2;
                }
                ++i;
            }
            else if (arg == "--job" && i + 1 < args.size())
            {
                job_id = args[++i];
            }
            else if (!arg.starts_with("--"))
            {
                positionals.push_back(arg);
            }
            else
            {
                std::cerr << kTool << ": unrecognized argument \"" << arg << "\"\n" << kUsage << std::endl;
                return 2;
            }
        }
        const bool by_job = !job_id.empty();
        if ((by_job && (!positionals.empty() || prepare || measure || !resume || expected_count.has_value() || !name_map.empty())) ||
            (!by_job && (positionals.empty() || name_map.empty() || resume || (prepare != expected_count.has_value()) || (prepare && measure))))
        {
            std::cerr << kUsage << std::endl;
            return 2;
        }

        const std::string database_path = resolve_database_path_from_env(kDefaultDatabasePath).path;
        auto db = open_admin_database();
        if (!db)
        {
            std::cerr << kTool << ": " << db.error() << std::endl;
            return 1;
        }
        const auto print_report = [json_only](const std::string& report_json) {
            const auto report = nlohmann::json::parse(report_json, nullptr, false);
            if (!json_only && !report.is_discarded() && report.contains("repos") && report["repos"].is_array())
            {
                for (const auto& blocking : report.value("blocking", nlohmann::json::array()))
                {
                    std::cout << "BLOCKING: " << (blocking.is_string() ? blocking.get<std::string>() : blocking.dump()) << "\n";
                }
                for (const auto& repo : report["repos"])
                {
                    std::cout << "  " << repo.value("repo", std::string{}) << ":";
                    for (const char* key : {"files", "filesChangedOnDisk", "symbolsCurrent", "mapped", "overloadGroups", "colliding", "alreadyNew",
                                            "filesMeasured", "wouldPair", "unpairedOld", "unpairedNew"})
                    {
                        if (repo.contains(key))
                        {
                            std::cout << " " << key << "=" << repo[key].dump();
                        }
                    }
                    std::cout << "\n";
                }
            }
            std::cout << (report.is_discarded() ? report_json : report.dump(2)) << "\n";
            return report;
        };

        std::string params_json;
        if (!by_job)
        {
            auto params = kaarne::Storage::parse_rename_symbols_params(
                kaarne::Storage::rename_symbols_params_json(kaarne::Storage::RenameSymbolsParams{.repos = positionals, .qualified_name_map = name_map}));
            if (!params)
            {
                std::cerr << kTool << ": " << params.error().message << std::endl;
                return 1;
            }
            params_json = kaarne::Storage::rename_symbols_params_json(*params);
            if (measure)
            {
                auto measured = kaarne::Storage::rename_symbols_measure(*db, *params, kaarne::Indexing::rename_path_indexer(),
                                                                     kaarne::Indexing::rename_symbols_forecaster());
                if (!measured)
                {
                    std::cerr << kTool << ": " << measured.error().message << std::endl;
                    return 1;
                }
                const auto report = print_report(*measured);
                // As the dry run: APPLY would refuse (check_root / check_window), so "nothing to pair" is not the answer.
                const bool blocked = !report.is_discarded() && !report.value("blocking", nlohmann::json::array()).empty();
                if (!json_only)
                {
                    std::cout << "Measure only: every changed file was re-indexed and rolled back; nothing was kept.\n";
                    if (blocked)
                    {
                        std::cout << "APPLY would refuse (see BLOCKING): it pairs nothing until that is resolved.\n";
                    }
                }
                return blocked ? 5 : 0;
            }
            if (!prepare)
            {
                auto dry = kaarne::Storage::rename_symbols_dry_run(*db, *params);
                if (!dry)
                {
                    std::cerr << kTool << ": " << dry.error().message << std::endl;
                    return 1;
                }
                const auto report = print_report(dry->report_json);
                const bool blocked = !report.is_discarded() && !report.value("blocking", nlohmann::json::array()).empty();
                if (!json_only)
                {
                    std::cout << "Dry run only: nothing was written. To prepare (BEFORE the commit): kaarne rename-symbols";
                    for (const auto& repo : params->repos)
                    {
                        std::cout << " \"" << repo << "\"";
                    }
                    for (const auto& [from, to] : params->qualified_name_map)
                    {
                        std::cout << " --name-map \"" << from << "=" << to << "\"";
                    }
                    std::cout << " --prepare --expected-count " << dry->expected_count << "\n";
                }
                return blocked ? 5 : 0;
            }
        }

        kaarne::Storage::WriteQueue queue(std::move(*db));
        kaarne::Storage::JobRunnerHooks hooks;
        hooks.owner = kaarne::Storage::JobOwner{.pid = static_cast<std::int64_t>(kaarne::Platform::current_pid()),
                                               .start_token = static_cast<std::int64_t>(kaarne::Platform::current_start_token())};
        hooks.log = [](std::string_view line) { std::cout << "rename-symbols: " << line << "\n"; };
        hooks.hold = [&queue](const std::string&, const std::vector<std::string>& repos) -> std::optional<std::string> {
            auto live = queue
                            .submit([repos](kaarne::Storage::Database& conn) {
                                return kaarne::Storage::find_live_task_for_repos(conn, repos, [](std::int64_t pid, std::int64_t token) {
                                    return pid > 0 && kaarne::Platform::is_same_process_alive(pid, static_cast<unsigned long long>(token));
                                });
                            })
                            .get();
            if (!live)
            {
                return "an unreadable job table (" + live.error().message + ")";
            }
            return *live;
        };
        hooks.backup = [&queue, &database_path](const std::string& id) -> std::expected<std::string, kaarne::Error> {
            const auto dir = kaarne::path_from_utf8(kaarne::Orchestrator::resolve_backup_settings(database_path).dir);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const auto stamp = std::format("{:%Y%m%d-%H%M%S}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
            const auto target = dir / kaarne::path_from_utf8("kaarne-pre-rename_symbols-" + id + "-" + stamp + ".db");
            const std::string target_text = kaarne::utf8_string(target);
            if (auto copied = queue.submit([target_text](kaarne::Storage::Database& conn) { return kaarne::Storage::vacuum_into(conn, target_text); }).get();
                !copied)
            {
                return std::unexpected(copied.error());
            }
            if (auto verified = kaarne::Storage::check_backup_integrity(target); !verified)
            {
                return std::unexpected(verified.error());
            }
            std::cout << "rename-symbols: database copied to " << target_text << "\n";
            return target_text;
        };
        kaarne::Storage::JobRunner runner(queue, std::move(hooks));
        if (auto registered = runner.register_kind(kaarne::Storage::rename_symbols_job_kind(kaarne::Indexing::rename_path_indexer())); !registered)
        {
            std::cerr << kTool << ": " << registered.error().message << std::endl;
            return 1;
        }

        if (!by_job)
        {
            auto created = runner.create(kaarne::Storage::kRenameSymbolsKind, params_json, "operator");
            if (!created)
            {
                std::cerr << kTool << ": " << created.error().message << std::endl;
                return 1;
            }
            if (created->status != "awaiting_confirmation")
            {
                std::cerr << kTool << ": job " << created->job_id << " is " << created->status << ": " << created->error << std::endl;
                return 1;
            }
            const auto report = print_report(created->report_json);
            if (!report.is_discarded() && !report.value("blocking", nlohmann::json::array()).empty())
            {
                (void)runner.cancel(created->job_id);
                std::cerr << kTool << ": refused: the dry run found a blocking finding (above); job " << created->job_id
                          << " cancelled, nothing held" << std::endl;
                return 5;
            }
            auto confirmed = runner.confirm(created->job_id, *expected_count);
            if (!confirmed)
            {
                std::cerr << kTool << ": " << confirmed.error().message << std::endl;
                return 1;
            }
            if (!confirmed->accepted)
            {
                std::cerr << kTool << ": refused: " << confirmed->refusal << std::endl;
                return 1;
            }
            std::cout << "Job " << created->job_id << " is prepared: " << positionals.size()
                      << " repo(s) held. Land the commit now (and re-root the repos if their folder moved), then: kaarne rename-symbols --job "
                      << created->job_id << " --resume\n";
            return 3;
        }

        if (const auto refused = reconcile_dead_job_owner(queue, kTool, "rename-symbols", kaarne::Storage::kRenameSymbolsKind, job_id, true))
        {
            return *refused;
        }
        auto acted = runner.resume(job_id);
        if (!acted)
        {
            std::cerr << kTool << ": " << acted.error().message << std::endl;
            return 1;
        }
        if (!acted->accepted)
        {
            std::cerr << kTool << ": refused: " << acted->refusal << std::endl;
            return 1;
        }
        while (!runner.wait_idle(std::chrono::minutes(1)))
        {
            std::cout << "rename-symbols: job " << job_id << " still running\n";
        }
        auto final_row = queue.submit([job_id](kaarne::Storage::Database& conn) { return kaarne::Storage::get_job(conn, job_id); }).get();
        if (!final_row || !*final_row)
        {
            std::cerr << kTool << ": could not read job " << job_id << " back" << std::endl;
            return 1;
        }
        const auto& done = **final_row;
        const auto report = nlohmann::json::parse(done.report_json, nullptr, false);
        if (!report.is_discarded() && report.contains("symbols"))
        {
            std::cout << report["symbols"].dump(2) << "\n";
        }
        std::cout << "Job " << done.job_id << ": " << done.status << " (phase \"" << done.phase << "\", " << done.batches << " batch(es)"
                  << (done.backup_path.empty() ? std::string{} : ", database copy " + done.backup_path) << ")"
                  << (done.error.empty() ? std::string{} : ": " + done.error) << "\n";
        if (done.status != "done")
        {
            std::cout << "Resume with: kaarne rename-symbols --job " << done.job_id << " --resume\n";
            return 4;
        }
        return 0;
    }
} // namespace kaarne
