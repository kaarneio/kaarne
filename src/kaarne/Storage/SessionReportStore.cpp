// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/SessionReportStore.hpp"

#include "kaarne/Storage/Statement.hpp"

namespace kaarne::Storage
{
    namespace
    {
        // Same small per-file helpers every other store in this
        // directory duplicates rather than shares — five lines apiece
        // isn't worth a shared header (AgentProfileStore.cpp's own
        // identical copy, and its own comment on why).
        [[nodiscard]] std::expected<bool, Error> row_exists(Database& db, const char* sql, std::string_view id)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row;
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        [[nodiscard]] std::expected<std::string, Error> generate_session_report_id(Database& db)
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

        [[nodiscard]] SessionReportRow row_from_statement(Statement& stmt)
        {
            SessionReportRow row;
            row.report_id = stmt.column_text(0);
            row.session_id = stmt.column_text(1);
            row.outcome = stmt.column_text(2);
            if (!stmt.column_is_null(3))
            {
                row.summary = stmt.column_text(3);
            }
            if (!stmt.column_is_null(4))
            {
                row.files_changed_json = stmt.column_text(4);
            }
            if (!stmt.column_is_null(5))
            {
                row.tests_run = stmt.column_text(5);
            }
            if (!stmt.column_is_null(6))
            {
                row.open_questions_json = stmt.column_text(6);
            }
            if (!stmt.column_is_null(7))
            {
                row.author_id = stmt.column_int64(7);
            }
            row.created_at = stmt.column_text(8);
            if (!stmt.column_is_null(9))
            {
                row.merged_tip = stmt.column_text(9);
            }
            if (!stmt.column_is_null(10))
            {
                row.gate_log = stmt.column_text(10);
            }
            if (!stmt.column_is_null(11))
            {
                row.reporter_session_id = stmt.column_text(11);
            }
            if (!stmt.column_is_null(12))
            {
                row.filed_task_ids_json = stmt.column_text(12);
            }
            if (!stmt.column_is_null(13))
            {
                row.evidence_paths_json = stmt.column_text(13);
            }
            return row;
        }

        constexpr std::string_view kSessionReportSelect =
            "SELECT report_id, session_id, outcome, summary, files_changed, tests_run, open_questions, author_id, "
            "created_at, merged_tip, gate_log, reporter_session_id, filed_task_ids, evidence_paths FROM session_report ";
    } // namespace

    std::expected<std::string, Error> create_session_report(
        Database& db, std::string_view session_id, const SessionReportDraft& draft, const SessionReportProvenance& provenance)
    {
        if (draft.outcome.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a session report needs an outcome"});
        }
        auto session_exists = row_exists(db, "SELECT 1 FROM agent_session WHERE session_id = ?", session_id);
        if (!session_exists)
        {
            return std::unexpected(session_exists.error());
        }
        if (!*session_exists)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_session_report: no session \"" + std::string(session_id) + "\""});
        }

        auto report_id = generate_session_report_id(db);
        if (!report_id)
        {
            return std::unexpected(report_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO session_report (report_id, session_id, outcome, summary, files_changed, tests_run, "
            "open_questions, author_id, created_at, merged_tip, gate_log, reporter_session_id, filed_task_ids, "
            "evidence_paths) VALUES (?, ?, ?, ?, ?, ?, ?, ?, {NOW}, ?, ?, ?, ?, ?)");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *report_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, draft.outcome); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 4, draft.summary); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 5, draft.files_changed_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 6, draft.tests_run); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 7, draft.open_questions_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 8, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 9, draft.merged_tip); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 10, draft.gate_log); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 11, provenance.reporter_session_id.value_or("")); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 12, draft.filed_task_ids_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 13, draft.evidence_paths_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *report_id;
    }

    std::expected<std::vector<SessionReportRow>, Error> list_session_reports(Database& db, std::string_view session_id)
    {
        // rowid (session_report has an implicit one -- report_id is a
        // TEXT PRIMARY KEY, not a rowid alias) is the tiebreaker, not
        // report_id itself: report_id is a random hex string uncorrelated
        // with insertion order, and created_at's second-granularity ties
        // easily for two reports filed moments apart -- rowid is the
        // ONLY column here that's genuinely, strictly insertion-ordered
        // (TranscriptStore's own event_id precedent for this exact
        // reasoning).
        auto stmt =
            Statement::create(db, std::string(kSessionReportSelect) + "WHERE session_id = ? ORDER BY created_at, {SEQ}");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<SessionReportRow> out;
        for (;;)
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
            out.push_back(row_from_statement(*stmt));
        }
        return out;
    }

    std::expected<std::optional<SessionReportRow>, Error> get_latest_session_report(Database& db, std::string_view session_id)
    {
        // Same rowid-tiebreak reasoning as list_session_reports above.
        auto stmt = Statement::create(
            db, std::string(kSessionReportSelect) + "WHERE session_id = ? ORDER BY created_at DESC, {SEQ} DESC LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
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
            return std::optional<SessionReportRow>{};
        }
        return std::optional<SessionReportRow>{row_from_statement(*stmt)};
    }
} // namespace kaarne::Storage
