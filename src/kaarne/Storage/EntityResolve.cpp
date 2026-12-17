// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SymbolStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/SymbolStoreInternal.hpp"

#include <unordered_map>
#include <vector>

namespace kaarne::Storage
{
    std::expected<std::size_t, Error> resolve_entity_ids(Database& db, std::string_view repo_root_path)
    {
        // The repo_id lookup used
        // to run BEFORE this BEGIN IMMEDIATE — a real TOCTOU, since the repo row (or its repo_id)
        // could change between that lookup and the clear/rebuild below,
        // which key everything off the repo_id this call resolved.
        // Transaction::begin now comes first, so the repo lookup itself
        // reads a stable, lock-protected snapshot for the rest of the call.
        //
        // "clear every entity_id, then re-derive"
        // is exactly the shape a crash midway turns into silent data loss
        // — the historical WAL-autocommit-per-statement version could
        // leave every entity_id cleared and none rebuilt.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        auto repo_select = Statement::create(db, "SELECT repo_id FROM repo WHERE root_path = ?");
        if (!repo_select)
        {
            return std::unexpected(repo_select.error());
        }
        if (auto r = repo_select->bind(1, repo_root_path); !r)
        {
            return std::unexpected(r.error());
        }
        auto repo_row = repo_select->step();
        if (!repo_row)
        {
            return std::unexpected(repo_row.error());
        }
        if (!*repo_row)
        {
            return std::size_t{0}; // never indexed — nothing to resolve
        }
        const std::int64_t repo_id = repo_select->column_int64(0);

        // Always recompute from scratch: clear every entity_id in this repo
        // first, so a group that's since become ambiguous (or stopped being
        // so) doesn't keep a stale pairing from a previous run.
        auto clear = Statement::create(
            db, "UPDATE symbol_current SET entity_id = NULL WHERE file_id IN (SELECT file_id FROM file WHERE repo_id = ?)");
        if (!clear)
        {
            return std::unexpected(clear.error());
        }
        if (auto r = clear->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = clear->step(); !r)
        {
            return std::unexpected(r.error());
        }

        // Candidates for pairing: named, and one of the two kinds C++'s
        // decl/def split actually produces (this is a C++-only concern; GDScript has
        // no `field_declaration` kind, so it never contributes a row here).
        auto select = Statement::create(
            db,
            "SELECT symbol_id, kind, path, qualified_name FROM symbol_current "
            "WHERE file_id IN (SELECT file_id FROM file WHERE repo_id = ?) "
            "AND qualified_name != '' AND kind IN ('field_declaration', 'function_definition')");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, repo_id); !r)
        {
            return std::unexpected(r.error());
        }

        struct Candidate
        {
            std::string symbol_id;
            std::string kind;
            std::string path;
        };
        std::unordered_map<std::string, std::vector<Candidate>> groups; // key: qualified_name
        while (true)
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
            groups[select->column_text(3)].push_back(Candidate{
                .symbol_id = select->column_text(0),
                .kind = select->column_text(1),
                .path = select->column_text(2),
            });
        }

        std::size_t updated = 0;
        for (const auto& [qualified_name, candidates] : groups)
        {
            // Exactly one declaration and one definition, in different
            // files — anything else (no counterpart, or an ambiguous group:
            // overloads, multiple declarations sharing this qualified_name)
            // is left unresolved on purpose rather than guessed at.
            if (candidates.size() != 2)
            {
                continue;
            }
            const bool one_decl_one_def = candidates[0].kind != candidates[1].kind;
            const bool different_files = candidates[0].path != candidates[1].path;
            if (!one_decl_one_def || !different_files)
            {
                continue;
            }

            // Deterministic, not "whichever symbol_id happened to come
            // first" — survives either side being re-indexed independently.
            // repo_root_path, not repo_id, for the same portability reason
            // as symbol_id above — repo_id is this database's own
            // autoincrement counter, never comparable across databases.
            const std::string entity_id = sha256_hex(join_fields({std::string(repo_root_path), qualified_name}));

            for (const auto& candidate : candidates)
            {
                auto update = Statement::create(db, "UPDATE symbol_current SET entity_id = ? WHERE symbol_id = ?");
                if (!update)
                {
                    return std::unexpected(update.error());
                }
                if (auto r = update->bind(1, entity_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->bind(2, candidate.symbol_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = update->step(); !r)
                {
                    return std::unexpected(r.error());
                }
                ++updated;
            }
        }

        if (auto r = transaction->commit(); !r)
        {
            return std::unexpected(r.error());
        }

        return updated;
    }
} // namespace kaarne::Storage
