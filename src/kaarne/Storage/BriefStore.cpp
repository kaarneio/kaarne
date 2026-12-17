// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/BriefStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <ctime>
#include <map>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error refused(std::string message)
        {
            return Error{.code = kBriefRefusedCode, .message = std::move(message)};
        }

        // "YYYY-MM-DD HH:MM:SS" UTC, computed here and bound (portable
        // subset: no datetime('now') in the SQL).
        [[nodiscard]] std::string now_text()
        {
            std::tm tm{};
            if (!Platform::utc_tm(std::time(nullptr), tm))
            {
                return "1970-01-01 00:00:00";
            }
            char buffer[32] = {};
            const auto n = std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
            return std::string(buffer, n);
        }

        [[nodiscard]] bool is_name_start(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        }

        [[nodiscard]] std::expected<void, Error> check_text(std::string_view name, std::string_view text)
        {
            if (text.size() > kMaxBriefRevisionBytes)
            {
                return std::unexpected(refused("brief \"" + std::string(name) + "\": " + std::to_string(text.size()) +
                                               " bytes, over the " + std::to_string(kMaxBriefRevisionBytes) + "-byte brief limit"));
            }
            return {};
        }

        [[nodiscard]] std::expected<void, Error> check_name(std::string_view name)
        {
            if (!is_valid_brief_name(name))
            {
                std::string shown;
                for (const char c : name.substr(0, 80))
                {
                    shown += (c >= 0x20 && c < 0x7F) ? c : '?';
                }
                return std::unexpected(
                    refused("brief name \"" + shown + "\" is invalid -- expected [A-Za-z0-9][A-Za-z0-9_-]* (at most 200 bytes)"));
            }
            return {};
        }

        // Joins the caller's transaction when one is open (Transaction does
        // not nest), else opens one -- the ChannelStore idiom.
        [[nodiscard]] std::expected<std::optional<Transaction>, Error> own_transaction(Database& db)
        {
            std::optional<Transaction> own;
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                own.emplace(std::move(*begun));
            }
            return own;
        }

        [[nodiscard]] std::expected<void, Error> commit(std::optional<Transaction>& own)
        {
            if (own)
            {
                return own->commit();
            }
            return {};
        }

        [[nodiscard]] std::expected<std::optional<std::int64_t>, Error> find_brief_id(
            Database& db, std::int64_t workspace_id, std::string_view name)
        {
            auto stmt = Statement::create(db, "SELECT id FROM brief WHERE workspace_id = ? AND name = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, name); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::int64_t>{};
            }
            return std::optional<std::int64_t>(stmt->column_int64(0));
        }

        [[nodiscard]] std::expected<std::int64_t, Error> ensure_brief(
            Database& db, std::int64_t workspace_id, std::string_view name, const std::string& now)
        {
            auto existing = find_brief_id(db, workspace_id, name);
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            if (*existing)
            {
                return **existing;
            }
            auto insert = Statement::create(
                db, "INSERT INTO brief (workspace_id, name, created_at) VALUES (?, ?, ?) RETURNING id");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            if (auto r = insert->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(2, name); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = insert->bind(3, std::string_view(now)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = insert->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            const std::int64_t id = insert->column_int64(0);
            if (auto done = insert->step(); !done)
            {
                return std::unexpected(done.error());
            }
            return id;
        }

        struct InsertRevision
        {
            std::int64_t brief_id = 0;
            std::int64_t revision = 0;
            std::string_view text;
            std::string_view sha256;
            std::optional<std::int64_t> author_id;
            std::string_view created_at;
            std::string_view note;
        };

        [[nodiscard]] std::expected<void, Error> insert_revision(Database& db, const InsertRevision& in)
        {
            auto insert = Statement::create(db,
                "INSERT INTO brief_revision (brief_id, revision, text, sha256, author_id, created_at, note) VALUES (?, ?, ?, ?, ?, ?, ?)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            std::expected<void, Error> r = insert->bind(1, in.brief_id);
            if (r)
            {
                r = insert->bind(2, in.revision);
            }
            if (r)
            {
                r = insert->bind_blob(3, in.text);
            }
            if (r)
            {
                r = insert->bind(4, in.sha256);
            }
            if (r)
            {
                r = in.author_id ? insert->bind(5, *in.author_id) : insert->bind_null(5);
            }
            if (r)
            {
                r = insert->bind(6, in.created_at);
            }
            if (r)
            {
                r = in.note.empty() ? insert->bind_null(7) : insert->bind(7, in.note);
            }
            if (!r)
            {
                return r;
            }
            if (auto done = insert->step(); !done)
            {
                return std::unexpected(done.error());
            }
            return {};
        }

        constexpr std::string_view kRevisionColumns =
            "SELECT r.brief_id, b.name, r.revision, length(r.text), r.sha256, r.author_id, r.created_at, COALESCE(r.note, '') ";

        [[nodiscard]] BriefRevisionRow read_revision(const Statement& stmt)
        {
            BriefRevisionRow row;
            row.brief_id = stmt.column_int64(0);
            row.name = stmt.column_text(1);
            row.revision = stmt.column_int64(2);
            row.bytes = stmt.column_int64(3);
            row.sha256 = stmt.column_text(4);
            if (!stmt.column_is_null(5))
            {
                row.author_id = stmt.column_int64(5);
            }
            row.created_at = stmt.column_text(6);
            row.note = stmt.column_text(7);
            return row;
        }
    } // namespace

    bool is_valid_brief_name(std::string_view name)
    {
        if (name.empty() || name.size() > 200 || !is_name_start(name.front()))
        {
            return false;
        }
        return std::all_of(name.begin(), name.end(), [](char c) { return is_name_start(c) || c == '_' || c == '-'; });
    }

    std::string brief_ref_of(std::string_view name, std::int64_t revision)
    {
        return std::string(name) + "@v" + std::to_string(revision);
    }

    std::expected<BriefRevisionRow, Error> append_brief_revision(Database& db, std::int64_t workspace_id, const BriefRevisionDraft& draft)
    {
        if (auto ok = check_name(draft.name); !ok)
        {
            return std::unexpected(ok.error());
        }
        if (auto ok = check_text(draft.name, draft.text); !ok)
        {
            return std::unexpected(ok.error());
        }
        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        const std::string now = now_text();
        auto brief_id = ensure_brief(db, workspace_id, draft.name, now);
        if (!brief_id)
        {
            return std::unexpected(brief_id.error());
        }
        std::int64_t next = 1;
        {
            auto stmt = Statement::create(db, "SELECT COALESCE(MAX(revision), 0) FROM brief_revision WHERE brief_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, *brief_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            next = stmt->column_int64(0) + 1;
        }
        if (next > kMaxBriefRevision)
        {
            return std::unexpected(refused("brief \"" + draft.name + "\" is at its last revision number (" +
                                           std::to_string(kMaxBriefRevision) + ")"));
        }
        BriefRevisionRow row;
        row.brief_id = *brief_id;
        row.name = draft.name;
        row.revision = next;
        row.text = draft.text;
        row.bytes = static_cast<std::int64_t>(draft.text.size());
        row.sha256 = sha256_hex(draft.text);
        row.author_id = draft.author_id;
        row.created_at = now;
        row.note = draft.note;
        if (auto r = insert_revision(db, InsertRevision{.brief_id = row.brief_id,
                                             .revision = row.revision,
                                             .text = row.text,
                                             .sha256 = row.sha256,
                                             .author_id = row.author_id,
                                             .created_at = row.created_at,
                                             .note = row.note});
            !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = commit(*own); !r)
        {
            return std::unexpected(r.error());
        }
        return row;
    }

    std::expected<BriefImportResult, Error> import_brief_revisions(Database& db, std::int64_t workspace_id,
        std::span<const BriefImportItem> items, std::optional<std::int64_t> author_id, std::string_view note)
    {
        // Validate the whole batch before any write.
        std::vector<std::string> problems;
        std::map<std::pair<std::string, std::int64_t>, std::string> batch; // (name, N) -> sha256
        for (const auto& item : items)
        {
            const std::string ref = brief_ref_of(item.name, item.revision);
            if (auto ok = check_name(item.name); !ok)
            {
                problems.push_back(ok.error().message);
                continue;
            }
            if (item.revision < 1 || item.revision > kMaxBriefRevision)
            {
                problems.push_back(ref + ": revision must be 1.." + std::to_string(kMaxBriefRevision));
                continue;
            }
            if (auto ok = check_text(ref, item.text); !ok)
            {
                problems.push_back(ok.error().message);
                continue;
            }
            const std::string sha = sha256_hex(item.text);
            auto [it, inserted] = batch.emplace(std::make_pair(item.name, item.revision), sha);
            if (!inserted && it->second != sha)
            {
                problems.push_back(ref + ": given twice with different bytes (sha256 " + it->second + " vs " + sha + ")");
            }
        }
        if (!problems.empty())
        {
            std::string message = "brief import refused, nothing written:";
            for (const auto& p : problems)
            {
                message += "\n  " + p;
            }
            return std::unexpected(refused(std::move(message)));
        }

        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        BriefImportResult result;
        std::vector<const BriefImportItem*> to_write;
        std::map<std::pair<std::string, std::int64_t>, bool> planned;
        for (const auto& item : items)
        {
            const auto key = std::make_pair(item.name, item.revision);
            if (planned.contains(key))
            {
                continue; // the same (name, N, sha) twice in one batch: once
            }
            planned.emplace(key, true);
            auto stored = find_brief_revision(db, workspace_id, item.name, item.revision);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            const std::string ref = brief_ref_of(item.name, item.revision);
            const std::string& sha = batch.at(key);
            if (!*stored)
            {
                to_write.push_back(&item);
            }
            else if ((*stored)->sha256 == sha)
            {
                result.unchanged.push_back(ref);
            }
            else
            {
                problems.push_back(ref + " is already stored with sha256 " + (*stored)->sha256 + "; the given bytes hash to " + sha +
                                   " -- a revision is immutable, publish the change as a new revision");
            }
        }
        if (!problems.empty())
        {
            std::string message = "brief import refused, nothing written:";
            for (const auto& p : problems)
            {
                message += "\n  " + p;
            }
            return std::unexpected(refused(std::move(message))); // own transaction rolls back (nothing was written anyway)
        }
        const std::string now = now_text();
        for (const auto* item : to_write)
        {
            auto brief_id = ensure_brief(db, workspace_id, item->name, now);
            if (!brief_id)
            {
                return std::unexpected(brief_id.error());
            }
            const std::string& sha = batch.at(std::make_pair(item->name, item->revision));
            if (auto r = insert_revision(db, InsertRevision{.brief_id = *brief_id,
                                                 .revision = item->revision,
                                                 .text = item->text,
                                                 .sha256 = sha,
                                                 .author_id = author_id,
                                                 .created_at = now,
                                                 .note = note});
                !r)
            {
                return std::unexpected(r.error());
            }
            result.imported.push_back(brief_ref_of(item->name, item->revision));
        }
        if (auto r = commit(*own); !r)
        {
            return std::unexpected(r.error());
        }
        return result;
    }

    std::expected<std::optional<BriefRevisionRow>, Error> find_brief_revision(
        Database& db, std::int64_t workspace_id, std::string_view name, std::int64_t revision)
    {
        auto stmt = Statement::create(db, std::string(kRevisionColumns) +
                                                       ", r.text FROM brief_revision r JOIN brief b ON b.id = r.brief_id "
                                                       "WHERE b.workspace_id = ? AND b.name = ? AND r.revision = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, revision); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<BriefRevisionRow>{};
        }
        BriefRevisionRow out = read_revision(*stmt);
        out.text = stmt->column_blob(8);
        return std::optional<BriefRevisionRow>(std::move(out));
    }

    std::expected<std::vector<BriefSummaryRow>, Error> list_briefs(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(db,
            "SELECT b.id, b.name, r.revision, (SELECT COUNT(*) FROM brief_revision c WHERE c.brief_id = b.id), r.sha256, b.created_at, "
            "r.created_at FROM brief b JOIN brief_revision r ON r.brief_id = b.id "
            "WHERE b.workspace_id = ? AND r.revision = (SELECT MAX(m.revision) FROM brief_revision m WHERE m.brief_id = b.id) "
            "ORDER BY b.name");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<BriefSummaryRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(BriefSummaryRow{
                .brief_id = stmt->column_int64(0),
                .name = stmt->column_text(1),
                .latest_revision = stmt->column_int64(2),
                .revision_count = stmt->column_int64(3),
                .latest_sha256 = stmt->column_text(4),
                .created_at = stmt->column_text(5),
                .latest_created_at = stmt->column_text(6),
            });
        }
        return out;
    }

    std::expected<std::vector<BriefRevisionRow>, Error> list_brief_revisions(Database& db, std::int64_t workspace_id, std::string_view name)
    {
        auto stmt = Statement::create(db, std::string(kRevisionColumns) +
                                                       "FROM brief_revision r JOIN brief b ON b.id = r.brief_id "
                                                       "WHERE b.workspace_id = ? AND b.name = ? ORDER BY r.revision");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, name); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<BriefRevisionRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(read_revision(*stmt));
        }
        return out;
    }

    std::expected<std::vector<std::string>, Error> list_brief_refs(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(db,
            "SELECT b.name, r.revision FROM brief_revision r JOIN brief b ON b.id = r.brief_id WHERE b.workspace_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            out.push_back(brief_ref_of(stmt->column_text(0), stmt->column_int64(1)));
        }
        std::sort(out.begin(), out.end());
        return out;
    }
} // namespace kaarne::Storage
