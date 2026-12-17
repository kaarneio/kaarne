// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/GateAttestationStore.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <cctype>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::string to_lower_copy(std::string_view value)
        {
            std::string out(value);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] std::string short_sha(std::string_view sha) { return std::string(sha.substr(0, std::min<std::size_t>(sha.size(), 12))); }

        constexpr std::string_view kSelect =
            "SELECT attestation_id, session_id, commit_sha, source, log_path, cases_total, cases_failed, repo_id, "
            "build_job_id, created_at, scope, base_sha FROM gate_attestation ";

        // created_at has millisecond precision; rowid breaks a same-ms tie
        // in insertion order (attestation_id is a random TEXT key, not a
        // rowid alias, so it can't serve as one).
        constexpr std::string_view kNewestFirst = " ORDER BY created_at DESC, {SEQ} DESC";

        [[nodiscard]] GateAttestationRow row_from_statement(Statement& stmt)
        {
            GateAttestationRow row;
            row.attestation_id = stmt.column_text(0);
            row.session_id = stmt.column_text(1);
            row.commit_sha = stmt.column_text(2);
            row.source = stmt.column_text(3);
            row.log_path = stmt.column_text(4);
            if (!stmt.column_is_null(5))
            {
                row.cases_total = stmt.column_int64(5);
            }
            row.cases_failed = stmt.column_int64(6);
            if (!stmt.column_is_null(7))
            {
                row.repo_id = stmt.column_int64(7);
            }
            if (!stmt.column_is_null(8))
            {
                row.build_job_id = stmt.column_text(8);
            }
            row.created_at = stmt.column_text(9);
            row.scope = stmt.column_text(10);
            if (!stmt.column_is_null(11))
            {
                row.base_sha = stmt.column_text(11);
            }
            return row;
        }

        [[nodiscard]] std::expected<std::vector<GateAttestationRow>, Error> collect(Statement& stmt)
        {
            std::vector<GateAttestationRow> rows;
            for (;;)
            {
                auto has_row = stmt.step();
                if (!has_row)
                {
                    return std::unexpected(has_row.error());
                }
                if (!*has_row)
                {
                    break;
                }
                rows.push_back(row_from_statement(stmt));
            }
            return rows;
        }

        // v97 -- rows of ONE scope for exactly `commit_sha` (case-insensitive)
        // and, when `session_id` is non-empty, exactly that session; newest
        // first, at most `limit` rows (<= 0: unbounded).
        [[nodiscard]] std::expected<std::vector<GateAttestationRow>, Error> list_scoped_for_commit(
            Database& db, std::string_view scope, std::string_view commit_sha, std::string_view session_id, int limit)
        {
            std::string sql = std::string(kSelect) + "WHERE scope = ? AND commit_sha = ?" +
                (session_id.empty() ? std::string() : std::string(" AND session_id = ?")) + std::string(kNewestFirst);
            if (limit > 0)
            {
                sql += " LIMIT " + std::to_string(limit);
            }
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, scope); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, to_lower_copy(commit_sha)); !r)
            {
                return std::unexpected(r.error());
            }
            if (!session_id.empty())
            {
                if (auto r = stmt->bind(3, session_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return collect(*stmt);
        }

        // v97 -- `session_id`'s newest FULL-scope row (0 or 1 rows).
        [[nodiscard]] std::expected<std::vector<GateAttestationRow>, Error> latest_full_for_session(Database& db, std::string_view session_id)
        {
            auto stmt =
                Statement::create(db, std::string(kSelect) + "WHERE scope = 'full' AND session_id = ?" + std::string(kNewestFirst) + " LIMIT 1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, session_id); !r)
            {
                return std::unexpected(r.error());
            }
            return collect(*stmt);
        }
    } // namespace

    bool is_full_commit_sha(std::string_view value)
    {
        return value.size() == 40 && std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
    }

    std::string format_rebased_web_only_marker(const RebasedWebOnlyMarker& marker)
    {
        return std::string(kRebasedWebOnlyMarker) + " gate=" + marker.gate_job_id + " web=" + marker.web_job_id + " old=" + to_lower_copy(marker.old_sha) +
            " base=" + to_lower_copy(marker.old_base_sha);
    }

    std::optional<RebasedWebOnlyMarker> parse_rebased_web_only_marker(std::string_view build_job_id)
    {
        std::vector<std::string_view> tokens;
        std::size_t at = 0;
        while (at <= build_job_id.size())
        {
            const std::size_t space = build_job_id.find(' ', at);
            const std::size_t end = space == std::string_view::npos ? build_job_id.size() : space;
            tokens.push_back(build_job_id.substr(at, end - at));
            if (space == std::string_view::npos)
            {
                break;
            }
            at = space + 1;
        }
        if (tokens.size() != 5 || tokens[0] != kRebasedWebOnlyMarker)
        {
            return std::nullopt;
        }
        static constexpr std::string_view kKeys[] = {"gate=", "web=", "old=", "base="};
        std::string values[4];
        for (std::size_t i = 0; i < 4; ++i)
        {
            const std::string_view token = tokens[i + 1];
            if (!token.starts_with(kKeys[i]) || token.size() == kKeys[i].size())
            {
                return std::nullopt;
            }
            values[i] = std::string(token.substr(kKeys[i].size()));
        }
        if (!is_full_commit_sha(values[2]) || !is_full_commit_sha(values[3]))
        {
            return std::nullopt;
        }
        return RebasedWebOnlyMarker{.gate_job_id = values[0], .web_job_id = values[1], .old_sha = to_lower_copy(values[2]),
            .old_base_sha = to_lower_copy(values[3])};
    }

    std::expected<std::string, Error> create_gate_attestation(Database& db, const GateAttestationDraft& draft)
    {
        if (draft.session_id.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_gate_attestation: session_id is required"});
        }
        if (!is_full_commit_sha(draft.commit_sha))
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_gate_attestation: commit \"" + draft.commit_sha + "\" is not a full 40-character hex sha"});
        }
        if (draft.source != "build_job" && draft.source != "manual")
        {
            return std::unexpected(Error{.code = 0, .message = "create_gate_attestation: unknown source \"" + draft.source + "\""});
        }
        if (draft.log_path.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "create_gate_attestation: log_path is required"});
        }
        if (draft.scope != "full" && draft.scope != "web" && draft.scope != "lane")
        {
            return std::unexpected(Error{.code = 0, .message = "create_gate_attestation: unknown scope \"" + draft.scope + "\""});
        }
        if (draft.scope == "web" || draft.scope == "lane")
        {
            // Only a daemon job writes a web row (a `webtest` job) or a lane
            // row (a light-tier `test` job, v109); `build action=attest`
            // (source="manual") can only ever produce "full".
            if (draft.source != "build_job")
            {
                return std::unexpected(Error{.code = 0,
                    .message = "create_gate_attestation: a \"" + draft.scope + "\" attestation comes only from a build job, never source \"" +
                        draft.source + "\""});
            }
            if (!is_full_commit_sha(draft.base_sha))
            {
                return std::unexpected(Error{.code = 0,
                    .message = "create_gate_attestation: a \"" + draft.scope + "\" attestation needs the " +
                        (draft.scope == "web" ? std::string("primary tip it was classified against") : std::string("lane tip it was gated against")) +
                        " (base_sha \"" + draft.base_sha + "\" is not a full 40-character hex sha)"});
            }
        }
        else if (!draft.base_sha.empty())
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_gate_attestation: base_sha is only recorded on a \"web\" or \"lane\" attestation"});
        }
        if (draft.cases_failed != 0)
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "create_gate_attestation: refusing a red gate (" + std::to_string(draft.cases_failed) +
                    " failed) -- an attestation only ever records a green one"});
        }

        {
            auto exists = Statement::create(db, "SELECT 1 FROM agent_session WHERE session_id = ?");
            if (!exists)
            {
                return std::unexpected(exists.error());
            }
            if (auto r = exists->bind(1, draft.session_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto found = exists->step();
            if (!found)
            {
                return std::unexpected(found.error());
            }
            if (!*found)
            {
                return std::unexpected(Error{.code = 0, .message = "create_gate_attestation: no session \"" + draft.session_id + "\""});
            }
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO gate_attestation (session_id, commit_sha, source, log_path, cases_total, cases_failed, repo_id, "
            "build_job_id, scope, base_sha) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?) RETURNING attestation_id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, draft.session_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, to_lower_copy(draft.commit_sha)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, draft.source); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(4, draft.log_path); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = draft.cases_total ? insert->bind(5, *draft.cases_total) : insert->bind_null(5); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(6, draft.cases_failed); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = draft.repo_id ? insert->bind(7, *draft.repo_id) : insert->bind_null(7); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = draft.build_job_id.empty() ? insert->bind_null(8) : insert->bind(8, draft.build_job_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(9, draft.scope); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = draft.base_sha.empty() ? insert->bind_null(10) : insert->bind(10, to_lower_copy(draft.base_sha)); !r)
        {
            return std::unexpected(r.error());
        }
        auto stepped = insert->step();
        if (!stepped)
        {
            return std::unexpected(stepped.error());
        }
        if (!*stepped)
        {
            return std::unexpected(Error{.code = 0, .message = "create_gate_attestation: INSERT ... RETURNING produced no row"});
        }
        std::string id = insert->column_text(0);
        // Drain the statement so the INSERT is fully complete before the
        // Statement is finalized (RETURNING yields exactly one row here).
        (void)insert->step();
        return id;
    }

    std::expected<std::vector<GateAttestationRow>, Error> list_gate_attestations_for_session(
        Database& db, std::string_view session_id, int limit)
    {
        std::string sql = std::string(kSelect) + "WHERE session_id = ?" + std::string(kNewestFirst);
        if (limit > 0)
        {
            sql += " LIMIT " + std::to_string(limit);
        }
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, session_id); !r)
        {
            return std::unexpected(r.error());
        }
        return collect(*stmt);
    }

    std::expected<std::vector<GateAttestationRow>, Error> list_gate_attestations_for_commit(Database& db, std::string_view commit_sha)
    {
        auto stmt = Statement::create(db, std::string(kSelect) + "WHERE commit_sha = ?" + std::string(kNewestFirst));
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, to_lower_copy(commit_sha)); !r)
        {
            return std::unexpected(r.error());
        }
        return collect(*stmt);
    }

    std::expected<std::optional<std::int64_t>, Error> latest_gate_attestation_case_count(
        Database& db, const std::optional<std::int64_t>& repo_id)
    {
        auto stmt = Statement::create(
            db,
            repo_id ? "SELECT cases_total FROM gate_attestation WHERE scope = 'full' AND repo_id = ? AND cases_total IS NOT NULL "
                      "ORDER BY created_at DESC, {SEQ} DESC LIMIT 1"
                    : "SELECT cases_total FROM gate_attestation WHERE scope = 'full' AND repo_id IS NULL AND cases_total IS NOT NULL "
                      "ORDER BY created_at DESC, {SEQ} DESC LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (repo_id)
        {
            if (auto r = stmt->bind(1, *repo_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        auto has_row = stmt->step();
        if (!has_row)
        {
            return std::unexpected(has_row.error());
        }
        if (!*has_row)
        {
            return std::optional<std::int64_t>{};
        }
        return std::optional<std::int64_t>(stmt->column_int64(0));
    }

    std::expected<std::vector<GateAttestationRow>, Error> list_gate_attestations_above_count(
        Database& db, const std::optional<std::int64_t>& repo_id, std::int64_t above, int limit)
    {
        std::string sql = std::string(kSelect) + "WHERE scope = 'full' AND " + (repo_id ? "repo_id = ?" : "repo_id IS NULL") +
            " AND cases_total IS NOT NULL AND cases_total > ? ORDER BY cases_total DESC, created_at DESC, {SEQ} DESC";
        if (limit > 0)
        {
            sql += " LIMIT " + std::to_string(limit);
        }
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (repo_id)
        {
            if (auto r = stmt->bind(index++, *repo_id); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(index, above); !r)
        {
            return std::unexpected(r.error());
        }
        return collect(*stmt);
    }

    std::expected<GateAttestationVerdict, Error> check_gate_attestation(Database& db, std::string_view commit_sha, std::string_view session_id)
    {
        GateAttestationVerdict verdict;
        if (!is_full_commit_sha(commit_sha))
        {
            verdict.reason = "\"" + std::string(commit_sha) + "\" is not a full 40-character commit sha";
            return verdict;
        }
        if (session_id.empty())
        {
            verdict.reason = "no session id to check the attestation against (KAARNE_AGENT_SESSION_ID unset?)";
            return verdict;
        }
        const std::string sha = to_lower_copy(commit_sha);

        // v97: every read below is scope='full' -- a web row neither allows
        // nor shapes a reason (it would otherwise read as "gated only by
        // other sessions" or "your latest gate is for another commit").
        auto for_commit = list_scoped_for_commit(db, "full", sha, "", 0);
        if (!for_commit)
        {
            return std::unexpected(for_commit.error());
        }
        for (const auto& row : *for_commit)
        {
            if (row.session_id == session_id && row.cases_failed == 0)
            {
                verdict.allowed = true;
                verdict.matching = row;
                return verdict;
            }
        }

        // v109: a lane row for exactly (sha, session) and no full row -- the
        // most specific refusal for this session, so it comes first.
        auto lane = list_scoped_for_commit(db, "lane", sha, session_id, 1);
        if (!lane)
        {
            return std::unexpected(lane.error());
        }
        if (!lane->empty())
        {
            verdict.lane = lane->front();
            verdict.reason = lane_attestation_refusal(lane->front(), "");
            return verdict;
        }

        const std::string how_to_fix =
            " Run the full gate yourself in your own worktree at exactly this commit -- `build action=test` records the "
            "attestation automatically, or run it by hand under the GATE PROTOCOL and then `build action=attest commit=" +
            sha + " gateLog=<your own log>`.";

        if (!for_commit->empty())
        {
            std::string others;
            for (const auto& row : *for_commit)
            {
                if (others.find(row.session_id) == std::string::npos)
                {
                    others += (others.empty() ? "" : ", ") + row.session_id;
                }
            }
            verdict.reason = "commit " + short_sha(sha) + " was gated only by other session(s) (" + others + "), not by session " +
                std::string(session_id) + " -- reading another session's gate log is not a gate." + how_to_fix;
            return verdict;
        }

        auto own = latest_full_for_session(db, session_id);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        if (!own->empty())
        {
            verdict.reason = "session " + std::string(session_id) + "'s latest gate attestation is for commit " +
                short_sha(own->front().commit_sha) + ", not " + short_sha(sha) +
                " -- an attestation is keyed to the EXACT commit, so a rebase or any new commit invalidates it." + how_to_fix;
            return verdict;
        }

        verdict.reason = "no green gate attestation exists for commit " + short_sha(sha) + " at all." + how_to_fix;
        return verdict;
    }

    std::expected<std::optional<GateAttestationRow>, Error> find_web_attestation(
        Database& db, std::string_view commit_sha, std::string_view session_id)
    {
        if (!is_full_commit_sha(commit_sha) || session_id.empty())
        {
            return std::optional<GateAttestationRow>{};
        }
        auto rows = list_scoped_for_commit(db, "web", commit_sha, session_id, 1);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        if (rows->empty())
        {
            return std::optional<GateAttestationRow>{};
        }
        return std::optional<GateAttestationRow>(std::move(rows->front()));
    }

    std::expected<std::optional<GateAttestationRow>, Error> find_lane_attestation(
        Database& db, std::string_view commit_sha, std::string_view session_id)
    {
        if (!is_full_commit_sha(commit_sha) || session_id.empty())
        {
            return std::optional<GateAttestationRow>{};
        }
        auto rows = list_scoped_for_commit(db, "lane", commit_sha, session_id, 1);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        if (rows->empty())
        {
            return std::optional<GateAttestationRow>{};
        }
        return std::optional<GateAttestationRow>(std::move(rows->front()));
    }

    std::string lane_attestation_refusal(const GateAttestationRow& lane_row, std::string_view lane_name)
    {
        const std::string where = lane_name.empty()
            ? "a " + std::string(Brand::kActiveBranchPrefix) + "lane-* branch (lane tip " + short_sha(lane_row.base_sha) + ")"
            : "lane " + std::string(lane_name);
        return "scope=lane attestation " + lane_row.attestation_id + " admits a merge into " + where +
            ", not into main -- the lane lands by a full sweep of its rebased tip.";
    }

    std::expected<Statement, Error> prepare_attestation_owner_query(Database& db, std::string_view attestation_id)
    {
        auto owner = Statement::create(db, "SELECT session_id FROM gate_attestation WHERE attestation_id = ?");
        if (!owner)
        {
            return std::unexpected(owner.error());
        }
        if (auto bound = owner->bind(1, attestation_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        return std::move(*owner);
    }
} // namespace kaarne::Storage
