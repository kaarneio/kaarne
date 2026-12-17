// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/JournalStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>

namespace kaarne::Storage
{
    namespace
    {
        // Same shape as WorkStore's generate_work_id/MemoryStore's
        // generate_memory_id, for the same reason: a journal/entry is
        // user-authored, not content-addressed, so SQLite's own
        // randomblob is the id source rather than a UUID library.
        [[nodiscard]] std::expected<std::string, Error> generate_journal_id(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID()}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }
    } // namespace

    std::expected<std::string, Error> create_journal(Database& db, std::string_view title, const JournalProvenance& provenance)
    {
        if (title.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a journal needs a title"});
        }

        auto journal_id = generate_journal_id(db);
        if (!journal_id)
        {
            return std::unexpected(journal_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO journal (journal_id, workspace_id, title, author_id, created_at) VALUES (?, ?, ?, ?, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *journal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, provenance.workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, title); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 4, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *journal_id;
    }

    std::expected<std::optional<std::string>, Error> resolve_journal_id(
        Database& db, std::string_view id_or_title, std::int64_t workspace_id)
    {
        // An id fully disambiguates on its own (journal_id is the PRIMARY
        // KEY) — checked first, scoped to `workspace_id` so a real id from
        // a DIFFERENT workspace reads as "not found" rather than leaking
        // that it exists elsewhere.
        {
            auto by_id = Statement::create(db, "SELECT journal_id FROM journal WHERE workspace_id = ? AND journal_id = ?");
            if (!by_id)
            {
                return std::unexpected(by_id.error());
            }
            if (auto r = by_id->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = by_id->bind(2, id_or_title); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = by_id->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                return by_id->column_text(0);
            }
        }

        // Not a real id in this workspace — try it as a title. More than
        // one match is ambiguous (the schema deliberately carries no
        // UNIQUE(workspace_id, title) — see Schema.cpp's own comment), so
        // this surfaces as an Error rather than silently picking one.
        auto by_title = Statement::create(
            db, "SELECT journal_id FROM journal WHERE workspace_id = ? AND title = ?");
        if (!by_title)
        {
            return std::unexpected(by_title.error());
        }
        if (auto r = by_title->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = by_title->bind(2, id_or_title); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> matches;
        while (true)
        {
            auto row = by_title->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            matches.push_back(by_title->column_text(0));
            if (matches.size() > 1)
            {
                break; // ambiguous already proven — no need to keep scanning
            }
        }

        if (matches.empty())
        {
            return std::optional<std::string>{std::nullopt};
        }
        if (matches.size() > 1)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "journal: \"" + std::string(id_or_title) +
                    "\" names more than one journal in this workspace — pass the specific journal id instead"});
        }
        return matches.front();
    }

    std::expected<std::string, Error> append_entry(
        Database& db, std::string_view journal_id_or_title, std::string_view body, const JournalProvenance& provenance)
    {
        if (body.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a journal entry needs body text"});
        }

        auto journal_id = resolve_journal_id(db, journal_id_or_title, provenance.workspace_id);
        if (!journal_id)
        {
            return std::unexpected(journal_id.error());
        }
        if (!*journal_id)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "journal: no journal \"" + std::string(journal_id_or_title) +
                    "\" in this workspace — create it first (action=\"create\")"});
        }

        auto entry_id = generate_journal_id(db);
        if (!entry_id)
        {
            return std::unexpected(entry_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO journal_entry (entry_id, journal_id, body, created_at, author_id) VALUES (?, ?, ?, {NOW}, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *entry_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, **journal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, body); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 4, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *entry_id;
    }

    std::expected<std::vector<JournalSummary>, Error> list_journals(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT j.journal_id, j.title, j.created_at, "
            "  (SELECT COUNT(*) FROM journal_entry e WHERE e.journal_id = j.journal_id), "
            "  (SELECT MAX(e.created_at) FROM journal_entry e WHERE e.journal_id = j.journal_id) "
            "FROM journal j WHERE j.workspace_id = ? ORDER BY j.title");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<JournalSummary> out;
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
            JournalSummary summary;
            summary.journal_id = stmt->column_text(0);
            summary.title = stmt->column_text(1);
            summary.created_at = stmt->column_text(2);
            summary.entry_count = stmt->column_int64(3);
            if (!stmt->column_is_null(4))
            {
                summary.last_entry_at = stmt->column_text(4);
            }
            out.push_back(std::move(summary));
        }
        return out;
    }

    std::expected<std::optional<JournalPage>, Error> read_journal(
        Database& db, std::string_view journal_id_or_title, std::int64_t workspace_id, PageRequest page_request)
    {
        auto journal_id = resolve_journal_id(db, journal_id_or_title, workspace_id);
        if (!journal_id)
        {
            return std::unexpected(journal_id.error());
        }
        if (!*journal_id)
        {
            return std::optional<JournalPage>{std::nullopt};
        }

        auto title_stmt = Statement::create(db, "SELECT title FROM journal WHERE journal_id = ?");
        if (!title_stmt)
        {
            return std::unexpected(title_stmt.error());
        }
        if (auto r = title_stmt->bind(1, **journal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto title_row = title_stmt->step();
        if (!title_row)
        {
            return std::unexpected(title_row.error());
        }
        if (!*title_row)
        {
            return std::optional<JournalPage>{std::nullopt}; // vanished between resolve and read — treat as not found
        }
        JournalPage page;
        page.journal_id = **journal_id;
        page.title = title_stmt->column_text(0);
        page.page = page_request.page;
        page.page_size = page_request.page_size;

        auto count_stmt = Statement::create(db, "SELECT COUNT(*) FROM journal_entry WHERE journal_id = ?");
        if (!count_stmt)
        {
            return std::unexpected(count_stmt.error());
        }
        if (auto r = count_stmt->bind(1, page.journal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto count_row = count_stmt->step();
        if (!count_row)
        {
            return std::unexpected(count_row.error());
        }
        page.total = count_stmt->column_int64(0);

        const std::int64_t offset = static_cast<std::int64_t>(page_request.page - 1) * static_cast<std::int64_t>(page_request.page_size);
        // rowid, not entry_id, breaks a created_at tie — same reasoning as
        // WorkStore's list_proposals: created_at is second-granularity
        // (datetime('now')), so two entries appended within the same
        // second (routine — a fast-moving investigation, or just two
        // calls in one test) would otherwise sort by their random hex id,
        // silently reordering "which happened first." rowid is monotonic
        // insertion order for this ordinary (non-WITHOUT ROWID) table.
        auto select = Statement::create(
            db,
            "SELECT entry_id, body, author_id, created_at FROM journal_entry WHERE journal_id = ? "
            "ORDER BY created_at, {SEQ} LIMIT ? OFFSET ?");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = select->bind(1, page.journal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(2, static_cast<std::int64_t>(page_request.page_size)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(3, offset); !r)
        {
            return std::unexpected(r.error());
        }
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
            JournalEntryRow entry;
            entry.entry_id = select->column_text(0);
            entry.body = select->column_text(1);
            if (!select->column_is_null(2))
            {
                entry.author_id = select->column_int64(2);
            }
            entry.created_at = select->column_text(3);
            page.entries.push_back(std::move(entry));
        }

        return page;
    }
} // namespace kaarne::Storage
