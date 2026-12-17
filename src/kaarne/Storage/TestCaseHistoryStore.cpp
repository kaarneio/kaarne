// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/TestCaseHistoryStore.hpp"

#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <limits>
#include <unordered_map>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] Error store_error(std::string message)
        {
            return Error{.code = 0, .message = std::move(message)};
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            return value.empty() ? stmt.bind_null(index) : stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<void, Error> run_to_done(Statement& stmt)
        {
            while (true)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    return {};
                }
            }
        }

        constexpr std::string_view kIngestSelect =
            "SELECT id, job_id, attempt_of, repo_id, head_sha, action, scope, verdict, ingested_at, log_bytes, cases, failed, incomplete, "
            "skipped, truncated FROM test_case_ingest ";

        [[nodiscard]] std::string text_or_empty(const Statement& stmt, int index)
        {
            return stmt.column_is_null(index) ? std::string{} : stmt.column_text(index);
        }

        [[nodiscard]] TestCaseIngestRow ingest_from_statement(const Statement& stmt)
        {
            TestCaseIngestRow row;
            row.id = stmt.column_int64(0);
            row.job_id = stmt.column_text(1);
            row.attempt_of = text_or_empty(stmt, 2);
            if (!stmt.column_is_null(3))
            {
                row.repo_id = stmt.column_int64(3);
            }
            row.head_sha = text_or_empty(stmt, 4);
            row.action = stmt.column_text(5);
            row.scope = text_or_empty(stmt, 6);
            row.verdict = text_or_empty(stmt, 7);
            row.ingested_at = stmt.column_text(8);
            row.log_bytes = stmt.column_int64(9);
            row.cases = stmt.column_int64(10);
            row.failed = stmt.column_int64(11);
            row.incomplete = stmt.column_int64(12);
            row.skipped = stmt.column_int64(13);
            row.truncated = stmt.column_int64(14) != 0;
            return row;
        }

        // Deletes one ingest (its result rows first -- explicit, so this never
        // depends on the connection's foreign_keys pragma for the CASCADE).
        [[nodiscard]] std::expected<void, Error> delete_ingest_by_id(Database& db, std::int64_t id)
        {
            for (const char* sql : {"DELETE FROM test_case_result WHERE ingest_id = ?", "DELETE FROM test_case_ingest WHERE id = ?"})
            {
                auto stmt = Statement::create(db, sql);
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, id); !r)
                {
                    return r;
                }
                if (auto r = run_to_done(*stmt); !r)
                {
                    return r;
                }
            }
            return {};
        }

        // Interns `text` in test_case_text: one SELECT, an INSERT only for a
        // string never seen before. `cache` spans one record call.
        class TextInterner
        {
        public:
            explicit TextInterner(Database& db) : db_(db) {}

            [[nodiscard]] std::expected<std::int64_t, Error> id_of(const std::string& text)
            {
                if (const auto it = cache_.find(text); it != cache_.end())
                {
                    return it->second;
                }
                if (!select_)
                {
                    auto select = Statement::create(db_, "SELECT id FROM test_case_text WHERE text = ?");
                    auto insert = Statement::create(db_, "INSERT INTO test_case_text (text) VALUES (?) RETURNING id");
                    if (!select)
                    {
                        return std::unexpected(select.error());
                    }
                    if (!insert)
                    {
                        return std::unexpected(insert.error());
                    }
                    select_.emplace(std::move(*select));
                    insert_.emplace(std::move(*insert));
                }
                for (Statement* stmt : {&*select_, &*insert_})
                {
                    if (auto r = stmt->reset(); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = stmt->bind(1, std::string_view(text)); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    auto row = stmt->step();
                    if (!row)
                    {
                        return std::unexpected(row.error());
                    }
                    if (*row)
                    {
                        const std::int64_t id = stmt->column_int64(0);
                        if (auto done = run_to_done(*stmt); !done)
                        {
                            return std::unexpected(done.error());
                        }
                        cache_.emplace(text, id);
                        return id;
                    }
                }
                return std::unexpected(store_error("record_test_case_results: could not intern a string"));
            }

        private:
            Database& db_;
            std::optional<Statement> select_;
            std::optional<Statement> insert_;
            std::unordered_map<std::string, std::int64_t> cache_;
        };
    } // namespace

    std::string_view to_string(TestCaseOutcome outcome)
    {
        switch (outcome)
        {
        case TestCaseOutcome::Pass:
            return "pass";
        case TestCaseOutcome::Fail:
            return "fail";
        case TestCaseOutcome::Incomplete:
            return "incomplete";
        case TestCaseOutcome::Skip:
            return "skip";
        }
        return "pass";
    }

    std::optional<TestCaseOutcome> parse_test_case_outcome(std::string_view text)
    {
        for (const auto outcome : {TestCaseOutcome::Pass, TestCaseOutcome::Fail, TestCaseOutcome::Incomplete, TestCaseOutcome::Skip})
        {
            if (to_string(outcome) == text)
            {
                return outcome;
            }
        }
        return std::nullopt;
    }

    std::expected<TestCaseIngestRow, Error> record_test_case_results(
        Database& db, const TestCaseIngestDraft& draft, std::span<const TestCaseResult> results)
    {
        if (draft.job_id.empty() || draft.action.empty())
        {
            return std::unexpected(store_error("record_test_case_results: `job_id` and `action` are required"));
        }
        std::int64_t failed = 0;
        std::int64_t incomplete = 0;
        std::int64_t skipped = 0;
        for (const auto& result : results)
        {
            if (result.phase.empty() || result.name.empty())
            {
                return std::unexpected(store_error("record_test_case_results: every result needs a phase and a name"));
            }
            if ((result.line && *result.line <= 0) || (result.micros && *result.micros < 0))
            {
                return std::unexpected(store_error("record_test_case_results: a line must be > 0 and a duration >= 0 (case \"" + result.name + "\")"));
            }
            failed += result.outcome == TestCaseOutcome::Fail ? 1 : 0;
            incomplete += result.outcome == TestCaseOutcome::Incomplete ? 1 : 0;
            skipped += result.outcome == TestCaseOutcome::Skip ? 1 : 0;
        }

        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        // Idempotent: an earlier ingest of this job goes first.
        {
            auto existing = Statement::create(db, "SELECT id FROM test_case_ingest WHERE job_id = ?");
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            if (auto r = existing->bind(1, std::string_view(draft.job_id)); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::int64_t> ids;
            while (true)
            {
                auto row = existing->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                ids.push_back(existing->column_int64(0));
            }
            for (const auto id : ids)
            {
                if (auto r = delete_ingest_by_id(db, id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
        }

        std::int64_t ingest_id = 0;
        {
            auto insert = Statement::create(
                db,
                "INSERT INTO test_case_ingest (job_id, attempt_of, repo_id, head_sha, action, scope, verdict, ingested_at, log_bytes, cases, "
                "failed, incomplete, skipped, truncated) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, "
                "COALESCE(?8, strftime('%Y-%m-%dT%H:%M:%fZ', 'now')), ?9, ?10, ?11, ?12, ?13, ?14) RETURNING id");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            const auto log_bytes = static_cast<std::int64_t>(std::min<std::uint64_t>(draft.log_bytes, std::numeric_limits<std::int64_t>::max()));
            for (const auto& r : {
                     insert->bind(1, std::string_view(draft.job_id)),
                     bind_text_or_null(*insert, 2, draft.attempt_of),
                     draft.repo_id ? insert->bind(3, *draft.repo_id) : insert->bind_null(3),
                     bind_text_or_null(*insert, 4, draft.head_sha),
                     insert->bind(5, std::string_view(draft.action)),
                     bind_text_or_null(*insert, 6, draft.scope),
                     bind_text_or_null(*insert, 7, draft.verdict),
                     bind_text_or_null(*insert, 8, draft.ingested_at),
                     insert->bind(9, log_bytes),
                     insert->bind(10, static_cast<std::int64_t>(results.size())),
                     insert->bind(11, failed),
                     insert->bind(12, incomplete),
                     insert->bind(13, skipped),
                     insert->bind(14, static_cast<std::int64_t>(draft.truncated ? 1 : 0)),
                 })
            {
                if (!r)
                {
                    return std::unexpected(r.error());
                }
            }
            auto row = insert->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::unexpected(store_error("record_test_case_results: INSERT returned no id"));
            }
            ingest_id = insert->column_int64(0);
            if (auto done = run_to_done(*insert); !done)
            {
                return std::unexpected(done.error());
            }
        }

        if (!results.empty())
        {
            TextInterner interner(db);
            auto insert = Statement::create(
                db,
                "INSERT INTO test_case_result (ingest_id, seq, phase_id, name_id, file_id, line, outcome, micros) VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            std::int64_t seq = 0;
            for (const auto& result : results)
            {
                auto phase_id = interner.id_of(result.phase);
                if (!phase_id)
                {
                    return std::unexpected(phase_id.error());
                }
                auto name_id = interner.id_of(result.name);
                if (!name_id)
                {
                    return std::unexpected(name_id.error());
                }
                std::optional<std::int64_t> file_id;
                if (!result.file.empty())
                {
                    auto id = interner.id_of(result.file);
                    if (!id)
                    {
                        return std::unexpected(id.error());
                    }
                    file_id = *id;
                }
                if (auto r = insert->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
                for (const auto& r : {
                         insert->bind(1, ingest_id),
                         insert->bind(2, seq),
                         insert->bind(3, *phase_id),
                         insert->bind(4, *name_id),
                         file_id ? insert->bind(5, *file_id) : insert->bind_null(5),
                         result.line ? insert->bind(6, static_cast<std::int64_t>(*result.line)) : insert->bind_null(6),
                         insert->bind(7, static_cast<std::int64_t>(static_cast<int>(result.outcome))),
                         result.micros ? insert->bind(8, *result.micros) : insert->bind_null(8),
                     })
                {
                    if (!r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                if (auto r = run_to_done(*insert); !r)
                {
                    return std::unexpected(r.error());
                }
                ++seq;
            }
        }

        auto stored = get_test_case_ingest(db, draft.job_id);
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        if (!*stored)
        {
            return std::unexpected(store_error("record_test_case_results: the ingest row vanished inside its own transaction"));
        }
        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return std::move(**stored);
    }

    std::expected<std::optional<TestCaseIngestRow>, Error> get_test_case_ingest(Database& db, std::string_view job_id)
    {
        auto stmt = Statement::create(db, std::string(kIngestSelect) + "WHERE job_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, job_id); !r)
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
            return std::optional<TestCaseIngestRow>{};
        }
        return std::optional<TestCaseIngestRow>{ingest_from_statement(*stmt)};
    }

    std::expected<TestCaseResultPage, Error> list_test_case_results(Database& db, std::string_view job_id, const TestCaseResultQuery& query)
    {
        // ?1 job, ?2 outcome, ?3 phase, ?4 limit, ?5 offset (numbered, so an
        // absent filter just leaves its slot unbound).
        constexpr std::string_view kFrom =
            "FROM test_case_result r JOIN test_case_ingest i ON i.id = r.ingest_id JOIN test_case_text p ON p.id = r.phase_id ";
        std::string where = "WHERE i.job_id = ?1 ";
        if (query.not_passing)
        {
            where += "AND r.outcome IN (1, 2) ";
        }
        else if (query.outcome)
        {
            where += "AND r.outcome = ?2 ";
        }
        if (!query.phase.empty())
        {
            where += "AND p.text = ?3 ";
        }
        const auto bind_filters = [&](Statement& stmt) -> std::expected<void, Error> {
            if (auto r = stmt.bind(1, job_id); !r)
            {
                return r;
            }
            if (!query.not_passing && query.outcome)
            {
                if (auto r = stmt.bind(2, static_cast<std::int64_t>(static_cast<int>(*query.outcome))); !r)
                {
                    return r;
                }
            }
            if (!query.phase.empty())
            {
                if (auto r = stmt.bind(3, std::string_view(query.phase)); !r)
                {
                    return r;
                }
            }
            return {};
        };

        TestCaseResultPage page;
        {
            auto count = Statement::create(db, "SELECT COUNT(*) " + std::string(kFrom) + where);
            if (!count)
            {
                return std::unexpected(count.error());
            }
            if (auto r = bind_filters(*count); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = count->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            page.total = *row ? count->column_int64(0) : 0;
        }

        const int limit = std::clamp(query.limit, 1, kTestCaseResultPageMax);
        const int offset = std::max(0, query.offset);
        auto select = Statement::create(db,
            "SELECT r.seq, p.text, n.text, f.text, r.line, r.outcome, r.micros " + std::string(kFrom) +
                "JOIN test_case_text n ON n.id = r.name_id LEFT JOIN test_case_text f ON f.id = r.file_id " + where +
                "ORDER BY r.seq LIMIT ?4 OFFSET ?5");
        if (!select)
        {
            return std::unexpected(select.error());
        }
        if (auto r = bind_filters(*select); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(4, static_cast<std::int64_t>(limit)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = select->bind(5, static_cast<std::int64_t>(offset)); !r)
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
            TestCaseResult result;
            result.seq = select->column_int64(0);
            result.phase = select->column_text(1);
            result.name = select->column_text(2);
            result.file = text_or_empty(*select, 3);
            if (!select->column_is_null(4))
            {
                result.line = static_cast<int>(select->column_int64(4));
            }
            const auto outcome = select->column_int64(5);
            result.outcome = outcome >= 0 && outcome <= 3 ? static_cast<TestCaseOutcome>(outcome) : TestCaseOutcome::Fail;
            if (!select->column_is_null(6))
            {
                result.micros = select->column_int64(6);
            }
            page.rows.push_back(std::move(result));
        }
        return page;
    }

    std::expected<int, Error> purge_test_case_history(Database& db, int days, int max_jobs)
    {
        if (days <= 0)
        {
            return 0;
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        std::vector<std::int64_t> ids;
        {
            auto select = Statement::create(db,
                "SELECT id FROM test_case_ingest WHERE ingested_at < strftime('%Y-%m-%dT%H:%M:%fZ', 'now', ?1) ORDER BY ingested_at, id LIMIT ?2");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, std::string_view("-" + std::to_string(days) + " days")); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, static_cast<std::int64_t>(std::max(1, max_jobs))); !r)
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
                ids.push_back(select->column_int64(0));
            }
        }
        for (const auto id : ids)
        {
            if (auto r = delete_ingest_by_id(db, id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto committed = transaction->commit(); !committed)
        {
            return std::unexpected(committed.error());
        }
        return static_cast<int>(ids.size());
    }

    std::expected<std::vector<std::string>, Error> list_build_job_attempt_ids(Database& db, std::string_view parent_job_id)
    {
        auto stmt = Statement::create(db, "SELECT job_id FROM build_job WHERE attempt_of = ? ORDER BY queued_at, {SEQ}");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, parent_job_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<std::string> ids;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return ids;
            }
            ids.push_back(stmt->column_text(0));
        }
    }
} // namespace kaarne::Storage
