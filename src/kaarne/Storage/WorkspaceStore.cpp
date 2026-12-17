// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/WorkspaceStore.hpp"

#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/SymbolStore.hpp"

#include <algorithm>

namespace kaarne::Storage
{
    // The slug rule. Promoted out of this file's anonymous namespace so
    // the /api/workspaces and /api/principals
    // mutation routes validate caller-supplied slugs against the SAME
    // grammar create_workspace enforces (reuse the
    // existing slug validation, don't restate the regex). No <regex> for
    // four characters of grammar; a linear scan is both faster and easier
    // to read than the equivalent pattern.
    bool is_valid_slug(std::string_view slug)
    {
        if (slug.empty())
        {
            return false;
        }
        const auto is_lower_alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
        if (!is_lower_alnum(slug.front()))
        {
            return false;
        }
        for (const char c : slug)
        {
            if (!is_lower_alnum(c) && c != '-')
            {
                return false;
            }
        }
        return true;
    }

    namespace
    {
        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_principal_id(Database& db, std::string_view slug)
        {
            auto select = Statement::create(db, "SELECT principal_id FROM principal WHERE slug = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, slug); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::int64_t>{};
            }
            return std::optional<std::int64_t>{select->column_int64(0)};
        }

        // Shared by list_workspaces and find_workspace_summary — same
        // "one SELECT prefix, two callers" split RepoStore.cpp's
        // kSummarySelect/find_repo_summary already establishes, so the two
        // can never drift on what a workspace summary's stat columns mean.
        constexpr std::string_view kWorkspaceSummarySelect =
            "SELECT w.workspace_id, w.slug, COALESCE(w.label, ''), "
            "(SELECT COUNT(*) FROM repo r WHERE r.workspace_id = w.workspace_id), "
            "(SELECT COUNT(*) FROM workspace_member m WHERE m.workspace_id = w.workspace_id) "
            "FROM workspace w ";

        [[nodiscard]] WorkspaceSummary read_workspace_summary_row(Statement& stmt)
        {
            return WorkspaceSummary{
                .workspace_id = stmt.column_int64(0),
                .slug = stmt.column_text(1),
                .label = stmt.column_text(2),
                .project_count = stmt.column_int64(3),
                .member_count = stmt.column_int64(4),
            };
        }
    } // namespace

    std::optional<Role> role_from_string(std::string_view text)
    {
        if (text == "viewer")
        {
            return Role::Viewer;
        }
        if (text == "contributor")
        {
            return Role::Contributor;
        }
        if (text == "maintainer")
        {
            return Role::Maintainer;
        }
        return std::nullopt;
    }

    std::string_view role_to_string(Role role)
    {
        switch (role)
        {
        case Role::Viewer:
            return "viewer";
        case Role::Contributor:
            return "contributor";
        case Role::Maintainer:
            return "maintainer";
        }
        return "viewer"; // unreachable — every enumerator handled above
    }

    namespace
    {
        // The workspace whose LIVE slug is `slug` (no rename_map). What the resolvers below, delete,
        // create_repo and the live half of every name read; find_workspace_id adds the map on top.
        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_live_workspace_id(Database& db, std::string_view slug)
        {
            auto select = Statement::create(db, "SELECT workspace_id FROM workspace WHERE slug = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, slug); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::int64_t>{};
            }
            return std::optional<std::int64_t>{select->column_int64(0)};
        }
    } // namespace

    // The live slug first; a slug renamed by rename_workspace still answers through
    // rename_map (resolve_workspace_slug), so every caller handed an old slug keeps working.
    std::expected<std::optional<std::int64_t>, Error> find_workspace_id(Database& db, std::string_view slug)
    {
        auto live = find_live_workspace_id(db, slug);
        if (!live || *live)
        {
            return live;
        }
        auto mapped = resolve_workspace_slug(db, slug);
        if (!mapped)
        {
            return std::unexpected(mapped.error());
        }
        return *mapped ? std::optional<std::int64_t>{(*mapped)->workspace_id} : std::optional<std::int64_t>{};
    }

    std::expected<std::int64_t, Error> create_workspace(Database& db, std::string_view slug, std::string_view label)
    {
        if (!is_valid_slug(slug))
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "create_workspace: slug \"" + std::string(slug) + "\" must match ^[a-z0-9][a-z0-9-]*$",
            });
        }

        // No ON CONFLICT clause, deliberately — same reasoning as
        // create_principal: a duplicate slug is a real error, surfaced as
        // "UNIQUE constraint failed: workspace.slug", not silently
        // returning the existing row's id.
        auto insert = Statement::create(db, "INSERT INTO workspace (slug, label) VALUES (?, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, slug); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto id = find_live_workspace_id(db, slug);
        if (!id)
        {
            return std::unexpected(id.error());
        }
        if (!*id)
        {
            return std::unexpected(Error{.code = 0, .message = "create_workspace: insert appeared to succeed but the row can't be found"});
        }
        return **id;
    }

    std::expected<std::int64_t, Error> find_or_create_workspace(Database& db, std::string_view slug)
    {
        auto existing = find_workspace_id(db, slug);
        if (!existing)
        {
            return std::unexpected(existing.error());
        }
        if (*existing)
        {
            return **existing;
        }
        return create_workspace(db, slug, "");
    }

    std::optional<std::pair<std::string, std::string>> parse_canonical_repo(std::string_view repo_arg)
    {
        const auto separator = repo_arg.find('/');
        if (separator == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view workspace_slug = repo_arg.substr(0, separator);
        const std::string_view repo_key = repo_arg.substr(separator + 1);
        // A second '/' (or one embedded in either half) is invalid — reject
        // rather than silently taking everything after the first slash,
        // which would let "main/sub/repo" quietly become repo_key
        // "sub/repo" instead of a rejected malformed argument.
        if (repo_key.find('/') != std::string_view::npos)
        {
            return std::nullopt;
        }
        if (!is_valid_slug(workspace_slug) || !is_valid_slug(repo_key))
        {
            return std::nullopt;
        }
        return std::pair<std::string, std::string>{std::string(workspace_slug), std::string(repo_key)};
    }

    // ---- Repo names ----

    std::string derived_repo_key(std::string_view root_path)
    {
        if (auto canonical = parse_canonical_repo(root_path))
        {
            return canonical->second;
        }
        return std::string(root_path);
    }

    namespace
    {
        // A repo row joined with its workspace's live slug.
        struct RepoNameRow
        {
            std::int64_t repo_id{};
            std::optional<std::int64_t> workspace_id;
            std::string root_path;
            std::string repo_key; // the stored key, or derived_repo_key(root_path) while NULL
            std::string live_name;
        };

        [[nodiscard]] std::expected<std::optional<RepoNameRow>, Error> load_repo_name_row(Database& db, std::int64_t repo_id)
        {
            auto select = Statement::create(db,
                                            "SELECT r.repo_id, r.workspace_id, r.root_path, r.repo_key, w.slug FROM repo r "
                                            "LEFT JOIN workspace w ON w.workspace_id = r.workspace_id WHERE r.repo_id = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<RepoNameRow>{};
            }
            RepoNameRow out;
            out.repo_id = select->column_int64(0);
            out.root_path = select->column_text(2);
            out.repo_key = select->column_is_null(3) ? derived_repo_key(out.root_path) : select->column_text(3);
            if (!select->column_is_null(1) && !select->column_is_null(4))
            {
                out.workspace_id = select->column_int64(1);
                out.live_name = select->column_text(4) + "/" + out.repo_key;
            }
            else
            {
                out.live_name = out.root_path; // no workspace: nothing to compose with
            }
            return std::optional<RepoNameRow>{std::move(out)};
        }

        [[nodiscard]] std::expected<bool, Error> workspace_exists(Database& db, std::int64_t workspace_id)
        {
            auto select = Statement::create(db, "SELECT 1 FROM workspace WHERE workspace_id = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row;
        }

        // The repo of `workspace_id` whose key is `key`: a stored repo_key first (unique per workspace), then
        // a row whose repo_key is still NULL and whose root_path implies `key` (index_file's lazy rows).
        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_live_repo_in_workspace(
            Database& db, std::int64_t workspace_id, std::string_view key)
        {
            auto select = Statement::create(db,
                                            "SELECT repo_id, root_path, repo_key FROM repo WHERE workspace_id = ? "
                                            "AND (repo_key = ? OR repo_key IS NULL) ORDER BY repo_id");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, key); !r)
            {
                return std::unexpected(r.error());
            }
            std::optional<std::int64_t> derived_match;
            for (;;)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                if (!select->column_is_null(2))
                {
                    return std::optional<std::int64_t>{select->column_int64(0)};
                }
                if (!derived_match && derived_repo_key(select->column_text(1)) == key)
                {
                    derived_match = select->column_int64(0);
                }
            }
            return derived_match;
        }

        // Splits a name at its FIRST '/' into a slug and a key; nullopt when either half would be empty.
        [[nodiscard]] std::optional<std::pair<std::string_view, std::string_view>> split_name(std::string_view name)
        {
            const auto separator = name.find('/');
            if (separator == std::string_view::npos || separator == 0 || separator + 1 == name.size())
            {
                return std::nullopt;
            }
            return std::pair{name.substr(0, separator), name.substr(separator + 1)};
        }

        // Step 1 of resolve_repo_name: the input as a live "slug/key" name.
        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_live_repo(Database& db, std::string_view name)
        {
            const auto parts = split_name(name);
            if (!parts)
            {
                return std::optional<std::int64_t>{};
            }
            auto workspace_id = find_live_workspace_id(db, parts->first);
            if (!workspace_id)
            {
                return std::unexpected(workspace_id.error());
            }
            if (!*workspace_id)
            {
                return std::optional<std::int64_t>{};
            }
            return find_live_repo_in_workspace(db, **workspace_id, parts->second);
        }

        struct MapRow
        {
            std::optional<std::int64_t> id; // repo_id (kind repo_name) or workspace_id (kind workspace_slug)
            std::string new_value;
        };

        // Every rename_map row of `kind` whose old_value is `old_value`, newest first.
        [[nodiscard]] std::expected<std::vector<MapRow>, Error> map_rows(Database& db, std::string_view kind, std::string_view old_value)
        {
            const std::string id_column = kind == "repo_name" ? "repo_id" : "workspace_id";
            auto select = Statement::create(db,
                                            "SELECT " + id_column + ", new_value FROM rename_map WHERE kind = ? AND old_value = ? "
                                            "ORDER BY created_at DESC, rename_id DESC");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, old_value); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<MapRow> rows;
            for (;;)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                rows.push_back(MapRow{
                    .id = select->column_is_null(0) ? std::nullopt : std::optional<std::int64_t>(select->column_int64(0)),
                    .new_value = select->column_text(1),
                });
            }
            return rows;
        }

        // Step 2 of resolve_repo_name: a repo_name row for the whole name, then a workspace_slug row for its
        // slug half with the key half looked up live in that workspace.
        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_mapped_repo(Database& db, std::string_view name)
        {
            auto repo_rows = map_rows(db, "repo_name", name);
            if (!repo_rows)
            {
                return std::unexpected(repo_rows.error());
            }
            for (const auto& row : *repo_rows)
            {
                if (row.id)
                {
                    auto loaded = load_repo_name_row(db, *row.id);
                    if (!loaded)
                    {
                        return std::unexpected(loaded.error());
                    }
                    if (*loaded)
                    {
                        return std::optional<std::int64_t>{(*loaded)->repo_id};
                    }
                    continue; // that repo is gone: an older row may still lead somewhere
                }
                auto live = find_live_repo(db, row.new_value);
                if (!live)
                {
                    return std::unexpected(live.error());
                }
                if (*live)
                {
                    return live;
                }
            }

            const auto parts = split_name(name);
            if (!parts)
            {
                return std::optional<std::int64_t>{};
            }
            auto slug_rows = map_rows(db, "workspace_slug", parts->first);
            if (!slug_rows)
            {
                return std::unexpected(slug_rows.error());
            }
            for (const auto& row : *slug_rows)
            {
                std::optional<std::int64_t> workspace_id;
                if (row.id)
                {
                    auto exists = workspace_exists(db, *row.id);
                    if (!exists)
                    {
                        return std::unexpected(exists.error());
                    }
                    if (*exists)
                    {
                        workspace_id = *row.id;
                    }
                }
                else
                {
                    auto found = find_live_workspace_id(db, row.new_value);
                    if (!found)
                    {
                        return std::unexpected(found.error());
                    }
                    workspace_id = *found;
                }
                if (!workspace_id)
                {
                    continue;
                }
                auto live = find_live_repo_in_workspace(db, *workspace_id, parts->second);
                if (!live)
                {
                    return std::unexpected(live.error());
                }
                if (*live)
                {
                    return live;
                }
            }
            return std::optional<std::int64_t>{};
        }
    } // namespace

    std::expected<std::optional<ResolvedRepoName>, Error> resolve_repo_name(Database& db, std::string_view name)
    {
        if (name.empty())
        {
            return std::optional<ResolvedRepoName>{};
        }
        RepoNameMatch matched_by = RepoNameMatch::Live;
        auto repo_id = find_live_repo(db, name);
        if (repo_id && !*repo_id)
        {
            matched_by = RepoNameMatch::RenameMap;
            repo_id = find_mapped_repo(db, name);
        }
        if (repo_id && !*repo_id)
        {
            matched_by = RepoNameMatch::Legacy;
            repo_id = find_repo_id(db, name); // repo.root_path = name: the frozen seed, i.e. the old name string
        }
        if (!repo_id)
        {
            return std::unexpected(repo_id.error());
        }
        if (!*repo_id)
        {
            return std::optional<ResolvedRepoName>{};
        }
        auto row = load_repo_name_row(db, **repo_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<ResolvedRepoName>{};
        }
        ResolvedRepoName out{
            .repo_id = (*row)->repo_id,
            .workspace_id = (*row)->workspace_id,
            .root_path = std::move((*row)->root_path),
            .repo_key = std::move((*row)->repo_key),
            .live_name = std::move((*row)->live_name),
            .matched_by = matched_by,
            .note = {},
        };
        if (out.live_name != name)
        {
            out.note = "\"" + std::string(name) + "\" is now called \"" + out.live_name + "\"";
        }
        return std::optional<ResolvedRepoName>{std::move(out)};
    }

    std::expected<std::optional<std::string>, Error> live_repo_name(Database& db, std::int64_t repo_id)
    {
        auto row = load_repo_name_row(db, repo_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{std::move((*row)->live_name)};
    }

    std::expected<std::optional<ResolvedRepoName>, Error> find_repo_by_seed_or_name(Database& db, std::string_view text)
    {
        if (text.empty())
        {
            return std::optional<ResolvedRepoName>{};
        }
        auto seed_id = find_repo_id(db, text);
        if (!seed_id)
        {
            return std::unexpected(seed_id.error());
        }
        if (!*seed_id)
        {
            return resolve_repo_name(db, text);
        }
        auto row = load_repo_name_row(db, **seed_id);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<ResolvedRepoName>{};
        }
        const bool live = (*row)->live_name == text;
        ResolvedRepoName out{
            .repo_id = (*row)->repo_id,
            .workspace_id = (*row)->workspace_id,
            .root_path = std::move((*row)->root_path),
            .repo_key = std::move((*row)->repo_key),
            .live_name = std::move((*row)->live_name),
            .matched_by = live ? RepoNameMatch::Live : RepoNameMatch::Legacy,
            .note = {},
        };
        if (!live)
        {
            out.note = "\"" + std::string(text) + "\" is now called \"" + out.live_name + "\"";
        }
        return std::optional<ResolvedRepoName>{std::move(out)};
    }

    std::expected<std::optional<ResolvedWorkspaceSlug>, Error> resolve_workspace_slug(Database& db, std::string_view slug)
    {
        if (slug.empty())
        {
            return std::optional<ResolvedWorkspaceSlug>{};
        }
        auto live = find_live_workspace_id(db, slug);
        if (!live)
        {
            return std::unexpected(live.error());
        }
        if (*live)
        {
            return std::optional<ResolvedWorkspaceSlug>{ResolvedWorkspaceSlug{.workspace_id = **live, .slug = std::string(slug)}};
        }
        auto rows = map_rows(db, "workspace_slug", slug);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        for (const auto& row : *rows)
        {
            std::optional<std::int64_t> workspace_id;
            if (row.id)
            {
                auto exists = workspace_exists(db, *row.id);
                if (!exists)
                {
                    return std::unexpected(exists.error());
                }
                if (*exists)
                {
                    workspace_id = *row.id;
                }
            }
            else
            {
                auto found = find_live_workspace_id(db, row.new_value);
                if (!found)
                {
                    return std::unexpected(found.error());
                }
                workspace_id = *found;
            }
            if (!workspace_id)
            {
                continue; // that workspace is gone: an older row may still lead somewhere
            }
            auto summary = find_workspace_summary(db, *workspace_id);
            if (!summary)
            {
                return std::unexpected(summary.error());
            }
            if (!*summary)
            {
                continue;
            }
            ResolvedWorkspaceSlug out{.workspace_id = *workspace_id, .slug = (*summary)->slug, .renamed = true};
            out.note = "\"" + std::string(slug) + "\" is now called \"" + out.slug + "\"";
            return std::optional<ResolvedWorkspaceSlug>{std::move(out)};
        }
        return std::optional<ResolvedWorkspaceSlug>{};
    }

    std::expected<std::int64_t, Error> add_rename(Database& db, const RenameMapEntry& entry)
    {
        auto insert = Statement::create(db,
                                        "INSERT INTO rename_map (kind, old_value, new_value, workspace_id, repo_id, job_id, created_at) "
                                        "VALUES (?, ?, ?, ?, ?, ?, ?) RETURNING rename_id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, entry.kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, entry.old_value); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, entry.new_value); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = entry.workspace_id ? insert->bind(4, *entry.workspace_id) : insert->bind_null(4); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = entry.repo_id ? insert->bind(5, *entry.repo_id) : insert->bind_null(5); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = entry.job_id ? insert->bind(6, std::string_view(*entry.job_id)) : insert->bind_null(6); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(7, entry.created_at); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = insert->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::unexpected(Error{.code = 0, .message = "add_rename: the insert returned no rename_id"});
        }
        return insert->column_int64(0);
    }

    std::expected<void, Error> upsert_member(Database& db, std::string_view workspace_slug, std::string_view principal_slug, Role role)
    {
        auto workspace_id = find_workspace_id(db, workspace_slug);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        if (!*workspace_id)
        {
            return std::unexpected(
                Error{.code = 0, .message = "upsert_member: no workspace with slug \"" + std::string(workspace_slug) + "\""});
        }

        auto principal_id = find_principal_id(db, principal_slug);
        if (!principal_id)
        {
            return std::unexpected(principal_id.error());
        }
        if (!*principal_id)
        {
            return std::unexpected(
                Error{.code = 0, .message = "upsert_member: no principal with slug \"" + std::string(principal_slug) + "\""});
        }

        auto upsert = Statement::create(
            db,
            "INSERT INTO workspace_member (workspace_id, principal_id, role) VALUES (?, ?, ?) "
            "ON CONFLICT(workspace_id, principal_id) DO UPDATE SET role = excluded.role");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        if (auto r = upsert->bind(1, **workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(2, **principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(3, role_to_string(role)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<RemoveMemberOutcome, Error> remove_member(Database& db, std::string_view workspace_slug, std::string_view principal_slug)
    {
        auto workspace_id = find_workspace_id(db, workspace_slug);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        if (!*workspace_id)
        {
            return RemoveMemberOutcome::NoWorkspace;
        }
        auto principal_id = find_principal_id(db, principal_slug);
        if (!principal_id)
        {
            return std::unexpected(principal_id.error());
        }
        if (!*principal_id)
        {
            return RemoveMemberOutcome::NoPrincipal;
        }
        auto role = membership_role(db, **workspace_id, **principal_id);
        if (!role)
        {
            return std::unexpected(role.error());
        }
        if (!*role)
        {
            return RemoveMemberOutcome::NotMember;
        }

        // One guarded statement: the row goes only while the principal holds
        // at least one other membership.
        auto del = Statement::create(
            db,
            "DELETE FROM workspace_member WHERE workspace_id = ?1 AND principal_id = ?2 "
            "AND (SELECT COUNT(*) FROM workspace_member WHERE principal_id = ?2) > 1");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, **workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, **principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0 ? RemoveMemberOutcome::Removed : RemoveMemberOutcome::LastMembership;
    }

    std::expected<std::optional<Role>, Error> membership_role(Database& db, std::int64_t workspace_id, std::int64_t principal_id)
    {
        auto select = Statement::create(
            db, "SELECT role FROM workspace_member WHERE workspace_id = ? AND principal_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<Role>{};
        }

        const std::string role_text = select->column_text(0);
        auto role = role_from_string(role_text);
        if (!role)
        {
            // The CHECK constraint on workspace_member.role should make
            // this unreachable — defensive, not expected to ever fire.
            return std::unexpected(Error{.code = 0, .message = "membership_role: unrecognized role \"" + role_text + "\" in storage"});
        }
        return role;
    }

    std::expected<bool, Error> workspace_visible_to(Database& db, std::int64_t workspace_id, std::int64_t principal_id)
    {
        auto select = Statement::create(
            db,
            "SELECT EXISTS(SELECT 1 FROM workspace_member WHERE workspace_id = ? AND principal_id = ?) "
            "OR EXISTS(SELECT 1 FROM workspace_link wl JOIN workspace_member wm ON wm.workspace_id = wl.from_workspace_id "
            "          WHERE wl.to_workspace_id = ? AND wm.principal_id = ?)");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(3, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(4, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return false; // no rows at all from a bare SELECT expression is never expected, but false is the safe default
        }
        return select->column_int64(0) != 0;
    }

    std::expected<std::optional<Role>, Error> highest_role(Database& db, std::int64_t principal_id)
    {
        auto select = Statement::create(db, "SELECT role FROM workspace_member WHERE principal_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::optional<Role> highest;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }

            const std::string role_text = select->column_text(0);
            auto role = role_from_string(role_text);
            if (!role)
            {
                return std::unexpected(Error{.code = 0, .message = "highest_role: unrecognized role \"" + role_text + "\" in storage"});
            }
            if (!highest || *role > *highest)
            {
                highest = role;
            }
        }
        return highest;
    }

    std::expected<std::vector<WorkspaceSummary>, Error> list_workspaces(Database& db)
    {
        auto select = Statement::create(db, std::string(kWorkspaceSummarySelect) + "ORDER BY w.slug");
        if (!select)
        {
            return std::unexpected(select.error());
        }

        std::vector<WorkspaceSummary> workspaces;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            workspaces.push_back(read_workspace_summary_row(*select));
        }
        return workspaces;
    }

    std::expected<std::optional<WorkspaceSummary>, Error> find_workspace_summary(Database& db, std::int64_t workspace_id)
    {
        auto select = Statement::create(db, std::string(kWorkspaceSummarySelect) + "WHERE w.workspace_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<WorkspaceSummary>{};
        }
        return std::optional<WorkspaceSummary>{read_workspace_summary_row(*select)};
    }

    std::expected<bool, Error> update_workspace_label(Database& db, std::string_view slug, std::string_view label)
    {
        auto update = Statement::create(db, "UPDATE workspace SET label = ? WHERE slug = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, slug); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }

        return db.changes() > 0;
    }

    std::expected<bool, Error> refuse_self_close_tasks_enabled(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(db, "SELECT refuse_self_close_tasks FROM workspace WHERE workspace_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row && stmt->column_int64(0) != 0;
    }

    std::expected<bool, Error> set_refuse_self_close_tasks(Database& db, std::int64_t workspace_id, bool enabled)
    {
        // Existence checked first (Database exposes no sqlite3_changes
        // wrapper): "workspace unknown" must read as false, not as a
        // silently ineffective UPDATE — same shape as Staleness.cpp's
        // set_auto_repair.
        auto exists = Statement::create(db, "SELECT 1 FROM workspace WHERE workspace_id = ?");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = exists->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return false;
        }

        auto update = Statement::create(db, "UPDATE workspace SET refuse_self_close_tasks = ? WHERE workspace_id = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, static_cast<std::int64_t>(enabled ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::optional<WorkspaceDeleteSummary>, Error> delete_workspace(Database& db, std::string_view slug)
    {
        auto workspace_id = find_live_workspace_id(db, slug);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        if (!*workspace_id)
        {
            return std::optional<WorkspaceDeleteSummary>{}; // no such workspace
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        WorkspaceDeleteSummary summary;

        // Each severing step reads back SELECT changes() for the summary —
        // the same found-vs-not mechanism the by-slug UPDATE helpers use,
        // here counting rather than boolean.
        const auto run_step = [&](std::string_view sql, std::int64_t* count) -> std::expected<void, Error> {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, **workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            *count = db.changes();
            return {};
        };

        // The workspace's own repo links go with it (the FK cascades too; explicit here so the result
        // never depends on PRAGMA foreign_keys).
        std::int64_t removed_repo_links = 0;
        if (auto r = run_step("DELETE FROM repo_link WHERE from_workspace_id = ?", &removed_repo_links); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = run_step("UPDATE repo SET workspace_id = NULL WHERE workspace_id = ?", &summary.detached_repos); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = run_step("DELETE FROM workspace_member WHERE workspace_id = ?", &summary.removed_members); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = run_step("UPDATE memory SET workspace_id = NULL WHERE workspace_id = ?", &summary.unbound_memories); !r)
        {
            return std::unexpected(r.error());
        }

        std::int64_t deleted_workspaces = 0;
        if (auto r = run_step("DELETE FROM workspace WHERE workspace_id = ?", &deleted_workspaces); !r)
        {
            return std::unexpected(r.error());
        }

        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return std::optional<WorkspaceDeleteSummary>{summary};
    }

    std::expected<std::vector<PrincipalWorkspace>, Error> workspaces_for_principal(Database& db, std::int64_t principal_id)
    {
        auto select = Statement::create(
            db,
            "SELECT w.slug, COALESCE(w.label, ''), m.role FROM workspace_member m "
            "JOIN workspace w ON w.workspace_id = m.workspace_id "
            "WHERE m.principal_id = ? ORDER BY w.slug");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<PrincipalWorkspace> workspaces;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }

            const std::string role_text = select->column_text(2);
            auto role = role_from_string(role_text);
            if (!role)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "workspaces_for_principal: unrecognized role \"" + role_text + "\" in storage"});
            }
            workspaces.push_back(PrincipalWorkspace{
                .slug = select->column_text(0),
                .label = select->column_text(1),
                .role = *role,
            });
        }
        return workspaces;
    }

    std::expected<void, Error> assign_repo(Database& db, std::string_view workspace_slug, std::string_view root_path)
    {
        auto workspace_id = find_workspace_id(db, workspace_slug);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        if (!*workspace_id)
        {
            return std::unexpected(
                Error{.code = 0, .message = "assign_repo: no workspace with slug \"" + std::string(workspace_slug) + "\""});
        }

        // A NULL repo_key is filled with the key root_path implies; a set key is kept.
        // root_path, the id seed, is never written.
        auto update = Statement::create(db, "UPDATE repo SET workspace_id = ?, repo_key = COALESCE(repo_key, ?) WHERE root_path = ?");
        if (!update)
        {
            return std::unexpected(update.error());
        }
        if (auto r = update->bind(1, **workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(2, derived_repo_key(root_path)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->bind(3, root_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = update->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // sqlite3_changes tells us whether the UPDATE actually matched a
        // row — deliberately checked rather than treating "0 rows updated"
        // as a silent success, since that would mean the workspace
        // assignment quietly did nothing for a repo that was never
        // indexed (a real, easy-to-make operator mistake: assigning a repo
        // before its first `index_directory` call).
        if (db.changes() == 0)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "assign_repo: no repo with root_path \"" + std::string(root_path) + "\" — index it first",
            });
        }

        // A repo link follows the repo, EXCEPT the one that now points
        // from the repo's own workspace to its own repo -- it means nothing, so it goes in the same operation. Every
        // other workspace's link to the repo is kept.
        auto own_link = Statement::create(
            db, "DELETE FROM repo_link WHERE from_workspace_id = ? AND to_repo_id IN (SELECT repo_id FROM repo WHERE root_path = ?)");
        if (!own_link)
        {
            return std::unexpected(own_link.error());
        }
        if (auto r = own_link->bind(1, **workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = own_link->bind(2, root_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = own_link->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::int64_t, Error> create_repo(Database& db, std::string_view workspace_slug, std::string_view repo_key)
    {
        auto workspace_id = find_live_workspace_id(db, workspace_slug);
        if (!workspace_id)
        {
            return std::unexpected(workspace_id.error());
        }
        if (!*workspace_id)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_repo: no workspace with slug \"" + std::string(workspace_slug) + "\""});
        }

        const std::string root_path = std::string(workspace_slug) + "/" + std::string(repo_key);

        auto upsert = Statement::create(
            db,
            "INSERT INTO repo (root_path, label, workspace_id, repo_key) VALUES (?, ?, ?, ?) "
            "ON CONFLICT(root_path) DO UPDATE SET workspace_id = excluded.workspace_id, "
            "repo_key = COALESCE(repo.repo_key, excluded.repo_key)");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        if (auto r = upsert->bind(1, root_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(2, repo_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(3, **workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(4, repo_key); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }

        auto id = find_repo_id(db, root_path);
        if (!id)
        {
            return std::unexpected(id.error());
        }
        if (!*id)
        {
            return std::unexpected(Error{.code = 0, .message = "create_repo: insert appeared to succeed but the row can't be found"});
        }
        // The upsert above can move an existing repo into this workspace: its own link to the repo goes (same
        // reason as assign_repo; every other workspace's link is kept).
        auto own_link = Statement::create(db, "DELETE FROM repo_link WHERE from_workspace_id = ? AND to_repo_id = ?");
        if (!own_link)
        {
            return std::unexpected(own_link.error());
        }
        if (auto r = own_link->bind(1, **workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = own_link->bind(2, **id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = own_link->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return **id;
    }

    std::expected<std::optional<std::int64_t>, Error> repo_workspace_id(Database& db, std::int64_t repo_id)
    {
        auto select = Statement::create(db, "SELECT workspace_id FROM repo WHERE repo_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row || select->column_is_null(0))
        {
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>{select->column_int64(0)};
    }

    std::expected<std::unordered_set<std::int64_t>, Error> visible_repo_ids(Database& db, std::int64_t principal_id)
    {
        auto select = Statement::create(
            db,
            "SELECT repo_id FROM repo WHERE workspace_id IS NULL "
            "UNION "
            "SELECT r.repo_id FROM repo r JOIN workspace_member wm ON wm.workspace_id = r.workspace_id WHERE wm.principal_id = ? "
            "UNION "
            // One-hop read expansion into
            // every workspace any of this principal's own workspaces
            // links to.
            "SELECT r.repo_id FROM repo r "
            "JOIN workspace_link wl ON wl.to_workspace_id = r.workspace_id "
            "JOIN workspace_member wm2 ON wm2.workspace_id = wl.from_workspace_id "
            "WHERE wm2.principal_id = ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::unordered_set<std::int64_t> ids;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            ids.insert(select->column_int64(0));
        }
        return ids;
    }

    std::expected<std::unordered_set<std::int64_t>, Error> linked_repo_ids(Database& db, std::int64_t principal_id)
    {
        auto select = Statement::create(
            db,
            "SELECT r.repo_id FROM repo r "
            "JOIN workspace_link wl ON wl.to_workspace_id = r.workspace_id "
            "JOIN workspace_member wm ON wm.workspace_id = wl.from_workspace_id "
            "WHERE wm.principal_id = ? "
            "AND r.repo_id NOT IN ("
            "  SELECT repo_id FROM repo WHERE workspace_id IS NULL "
            "  UNION "
            "  SELECT r2.repo_id FROM repo r2 JOIN workspace_member wm2 ON wm2.workspace_id = r2.workspace_id WHERE wm2.principal_id = ?"
            ")");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }

        std::unordered_set<std::int64_t> ids;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            ids.insert(select->column_int64(0));
        }
        return ids;
    }

    std::expected<void, Error> create_workspace_link(
        Database& db, std::string_view from_slug, std::string_view to_slug, std::string_view created_by_slug)
    {
        auto from_id = find_workspace_id(db, from_slug);
        if (!from_id)
        {
            return std::unexpected(from_id.error());
        }
        if (!*from_id)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_workspace_link: no workspace with slug \"" + std::string(from_slug) + "\""});
        }
        auto to_id = find_workspace_id(db, to_slug);
        if (!to_id)
        {
            return std::unexpected(to_id.error());
        }
        if (!*to_id)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_workspace_link: no workspace with slug \"" + std::string(to_slug) + "\""});
        }
        if (**from_id == **to_id)
        {
            return std::unexpected(Error{.code = 0, .message = "create_workspace_link: a workspace cannot link to itself"});
        }

        auto created_by_id = find_principal_id(db, created_by_slug);
        if (!created_by_id)
        {
            return std::unexpected(created_by_id.error());
        }
        if (!*created_by_id)
        {
            return std::unexpected(Error{
                .code = 0, .message = "create_workspace_link: no principal with slug \"" + std::string(created_by_slug) + "\""});
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO workspace_link (from_workspace_id, to_workspace_id, created_by, created_at) "
            "VALUES (?, ?, ?, {NOW}) "
            "ON CONFLICT(from_workspace_id, to_workspace_id) DO UPDATE SET created_by = excluded.created_by, created_at = excluded.created_at");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, **from_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, **to_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, **created_by_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> remove_workspace_link(Database& db, std::string_view from_slug, std::string_view to_slug)
    {
        auto from_id = find_workspace_id(db, from_slug);
        if (!from_id)
        {
            return std::unexpected(from_id.error());
        }
        if (!*from_id)
        {
            return false;
        }
        auto to_id = find_workspace_id(db, to_slug);
        if (!to_id)
        {
            return std::unexpected(to_id.error());
        }
        if (!*to_id)
        {
            return false;
        }

        auto count_select = Statement::create(
            db, "SELECT COUNT(*) FROM workspace_link WHERE from_workspace_id = ? AND to_workspace_id = ?");
        if (!count_select)
        {
            return std::unexpected(count_select.error());
        }
        if (auto r = count_select->bind(1, **from_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = count_select->bind(2, **to_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = count_select->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row || count_select->column_int64(0) == 0)
        {
            return false;
        }

        auto del = Statement::create(db, "DELETE FROM workspace_link WHERE from_workspace_id = ? AND to_workspace_id = ?");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, **from_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, **to_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::vector<WorkspaceLinkRow>, Error> list_workspace_links(Database& db, std::string_view from_slug)
    {
        auto select = Statement::create(
            db,
            "SELECT tw.slug, COALESCE(tw.label, ''), COALESCE(p.slug, ''), COALESCE(wl.created_at, '') "
            "FROM workspace_link wl "
            "JOIN workspace fw ON fw.workspace_id = wl.from_workspace_id "
            "JOIN workspace tw ON tw.workspace_id = wl.to_workspace_id "
            "LEFT JOIN principal p ON p.principal_id = wl.created_by "
            "WHERE fw.slug = ? ORDER BY tw.slug");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, from_slug); !r)
        {
            return std::unexpected(r.error());
        }

        std::vector<WorkspaceLinkRow> links;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            links.push_back(WorkspaceLinkRow{
                .to_slug = select->column_text(0),
                .to_label = select->column_text(1),
                .created_by = select->column_text(2),
                .created_at = select->column_text(3),
            });
        }
        return links;
    }

    std::expected<void, Error> create_repo_link(
        Database& db, std::string_view from_slug, std::int64_t repo_id, std::string_view created_by_slug)
    {
        auto from_id = find_workspace_id(db, from_slug);
        if (!from_id)
        {
            return std::unexpected(from_id.error());
        }
        if (!*from_id)
        {
            return std::unexpected(Error{.code = 0, .message = "create_repo_link: no workspace with slug \"" + std::string(from_slug) + "\""});
        }

        // The repo and the workspace it belongs to, read whole before the write.
        bool repo_found = false;
        std::optional<std::int64_t> repo_workspace;
        {
            auto select = Statement::create(db, "SELECT workspace_id FROM repo WHERE repo_id = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, repo_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                repo_found = true;
                if (!select->column_is_null(0))
                {
                    repo_workspace = select->column_int64(0);
                }
            }
        }
        if (!repo_found)
        {
            return std::unexpected(Error{.code = 0, .message = "create_repo_link: no repo with id " + std::to_string(repo_id)});
        }
        if (!repo_workspace)
        {
            return std::unexpected(Error{.code = 0, .message = "create_repo_link: the repo belongs to no workspace, so every workspace sees it already"});
        }
        if (*repo_workspace == **from_id)
        {
            return std::unexpected(Error{.code = 0, .message = "create_repo_link: the repo is one of the workspace's own repos"});
        }

        auto created_by_id = find_principal_id(db, created_by_slug);
        if (!created_by_id)
        {
            return std::unexpected(created_by_id.error());
        }
        if (!*created_by_id)
        {
            return std::unexpected(Error{.code = 0, .message = "create_repo_link: no principal with slug \"" + std::string(created_by_slug) + "\""});
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO repo_link (from_workspace_id, to_repo_id, created_by, created_at) "
            "VALUES (?, ?, ?, {NOW}) "
            "ON CONFLICT(from_workspace_id, to_repo_id) DO UPDATE SET created_by = excluded.created_by, created_at = excluded.created_at");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, **from_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, **created_by_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<bool, Error> remove_repo_link(Database& db, std::string_view from_slug, std::int64_t repo_id)
    {
        auto from_id = find_workspace_id(db, from_slug);
        if (!from_id)
        {
            return std::unexpected(from_id.error());
        }
        if (!*from_id)
        {
            return false;
        }
        auto del = Statement::create(db, "DELETE FROM repo_link WHERE from_workspace_id = ? AND to_repo_id = ?");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, **from_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return db.changes() > 0;
    }

    std::expected<std::vector<RepoLinkRow>, Error> list_repo_links(Database& db, std::string_view from_slug)
    {
        std::vector<RepoLinkRow> links;
        {
            auto select = Statement::create(
                db,
                "SELECT rl.to_repo_id, COALESCE(w.slug, ''), COALESCE(r.label, ''), COALESCE(p.slug, ''), rl.created_at "
                "FROM repo_link rl "
                "JOIN workspace fw ON fw.workspace_id = rl.from_workspace_id "
                "JOIN repo r ON r.repo_id = rl.to_repo_id "
                "LEFT JOIN workspace w ON w.workspace_id = r.workspace_id "
                "LEFT JOIN principal p ON p.principal_id = rl.created_by "
                "WHERE fw.slug = ? ORDER BY rl.to_repo_id");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, from_slug); !r)
            {
                return std::unexpected(r.error());
            }
            for (;;)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                links.push_back(RepoLinkRow{
                    .repo_id = select->column_int64(0),
                    .repo_name = {},
                    .workspace_slug = select->column_text(1),
                    .label = select->column_text(2),
                    .created_by = select->column_text(3),
                    .created_at = select->column_text(4),
                });
            }
        }
        // The live name per row, read once the list statement is done.
        for (auto& link : links)
        {
            auto name = live_repo_name(db, link.repo_id);
            if (!name)
            {
                return std::unexpected(name.error());
            }
            link.repo_name = name->value_or(std::to_string(link.repo_id));
        }
        std::sort(links.begin(), links.end(), [](const RepoLinkRow& a, const RepoLinkRow& b) { return a.repo_name < b.repo_name; });
        return links;
    }

    std::expected<std::unordered_set<std::int64_t>, Error> repo_link_repo_ids(Database& db, std::int64_t principal_id)
    {
        std::unordered_set<std::int64_t> linked;
        {
            auto select = Statement::create(
                db,
                "SELECT rl.to_repo_id FROM repo_link rl "
                "JOIN workspace_member wm ON wm.workspace_id = rl.from_workspace_id "
                "WHERE wm.principal_id = ?");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, principal_id); !r)
            {
                return std::unexpected(r.error());
            }
            for (;;)
            {
                auto row = select->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                linked.insert(select->column_int64(0));
            }
        }
        if (linked.empty())
        {
            return linked;
        }
        auto visible = visible_repo_ids(db, principal_id);
        if (!visible)
        {
            return std::unexpected(visible.error());
        }
        std::erase_if(linked, [&](std::int64_t repo_id) { return visible->contains(repo_id); });
        return linked;
    }

    std::expected<std::unordered_set<std::int64_t>, Error> file_visible_repo_ids(Database& db, std::int64_t principal_id)
    {
        auto visible = visible_repo_ids(db, principal_id);
        if (!visible)
        {
            return std::unexpected(visible.error());
        }
        auto linked = repo_link_repo_ids(db, principal_id);
        if (!linked)
        {
            return std::unexpected(linked.error());
        }
        visible->insert(linked->begin(), linked->end());
        return std::move(*visible);
    }

    std::expected<std::vector<std::int64_t>, Error> repo_link_targets(Database& db, std::int64_t workspace_id)
    {
        auto select = Statement::create(db, "SELECT to_repo_id FROM repo_link WHERE from_workspace_id = ? ORDER BY to_repo_id");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::int64_t> out;
        for (;;)
        {
            auto row = select->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(select->column_int64(0));
        }
        return out;
    }

    std::expected<WorkspaceOverviewCounts, Error> workspace_overview_counts(Database& db, std::int64_t workspace_id, std::int64_t principal_id)
    {
        auto counts = Statement::create(
            db,
            "SELECT "
            "(SELECT COUNT(*) FROM repo WHERE workspace_id = ?1), "
            "(SELECT COUNT(*) FROM repo WHERE workspace_id = ?1 AND local_root IS NOT NULL AND local_root <> ''), "
            "(SELECT COUNT(*) FROM file f JOIN repo r ON r.repo_id = f.repo_id WHERE r.workspace_id = ?1), "
            "(SELECT COUNT(*) FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id JOIN repo r ON r.repo_id = f.repo_id "
            " WHERE r.workspace_id = ?1), "
            "(SELECT COUNT(*) FROM plan WHERE workspace_id = ?1 AND status = 'active'), "
            "(SELECT COUNT(*) FROM plan WHERE workspace_id = ?1 AND status = 'draft'), "
            "(SELECT COUNT(*) FROM plan WHERE workspace_id = ?1 AND status = 'done'), "
            "(SELECT COUNT(*) FROM task WHERE workspace_id = ?1 AND status IN ('pending','in_progress')), "
            "(SELECT COUNT(*) FROM task WHERE workspace_id = ?1 AND status = 'blocked'), "
            "(SELECT COUNT(*) FROM memory WHERE workspace_id = ?1 AND superseded_by IS NULL "
            " AND (visibility = 'workspace' OR author_id = ?2))");
        if (!counts)
        {
            return std::unexpected(counts.error());
        }
        if (auto r = counts->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = counts->bind(2, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = counts->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        WorkspaceOverviewCounts out;
        if (*row)
        {
            out.repos_total = counts->column_int64(0);
            out.repos_local = counts->column_int64(1);
            out.repos_vault = out.repos_total - out.repos_local;
            out.files = counts->column_int64(2);
            out.symbols = counts->column_int64(3);
            out.plans_active = counts->column_int64(4);
            out.plans_draft = counts->column_int64(5);
            out.plans_done = counts->column_int64(6);
            out.tasks_open = counts->column_int64(7);
            out.tasks_blocked = counts->column_int64(8);
            out.memories = counts->column_int64(9);
        }

        auto running = Statement::create(
            db, "SELECT session_id FROM agent_session WHERE workspace_id = ? AND status = 'running' AND is_quick = 0");
        if (!running)
        {
            return std::unexpected(running.error());
        }
        if (auto r = running->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        for (;;)
        {
            auto step = running->step();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (!*step)
            {
                break;
            }
            out.running_session_ids.push_back(running->column_text(0));
        }
        return out;
    }
} // namespace kaarne::Storage
