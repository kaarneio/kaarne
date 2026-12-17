// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/ReviewStore.hpp"

#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <initializer_list>
#include <unordered_set>
#include <variant>

namespace kaarne::Storage
{
    namespace
    {
        using Bindable = std::variant<std::monostate, std::string_view, std::int64_t>;

        [[nodiscard]] Bindable text_or_null(std::string_view value)
        {
            if (value.empty())
            {
                return std::monostate{};
            }
            return value;
        }

        [[nodiscard]] std::expected<void, Error> bind_values(Statement& stmt, std::initializer_list<Bindable> values)
        {
            int index = 1;
            for (const auto& value : values)
            {
                std::expected<void, Error> r;
                if (std::holds_alternative<std::monostate>(value))
                {
                    r = stmt.bind_null(index);
                }
                else if (const auto* text = std::get_if<std::string_view>(&value))
                {
                    r = stmt.bind(index, *text);
                }
                else
                {
                    r = stmt.bind(index, std::get<std::int64_t>(value));
                }
                if (!r)
                {
                    return r;
                }
                ++index;
            }
            return {};
        }

        constexpr std::string_view kSelect =
            "SELECT review_id, subject_kind, subject_id, reviewer_id, COALESCE(session_id, ''), verdict, COALESCE(note, ''), "
            "COALESCE(attestation_id, ''), created_at FROM review ";

        [[nodiscard]] std::expected<std::vector<ReviewRow>, Error> collect(Statement& stmt)
        {
            std::vector<ReviewRow> out;
            while (true)
            {
                auto row = stmt.step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                out.push_back(ReviewRow{
                    .review_id = stmt.column_text(0),
                    .subject_kind = stmt.column_text(1),
                    .subject_id = stmt.column_text(2),
                    .reviewer_id = stmt.column_int64(3),
                    .session_id = stmt.column_text(4),
                    .verdict = stmt.column_text(5),
                    .note = stmt.column_text(6),
                    .attestation_id = stmt.column_text(7),
                    .created_at = stmt.column_text(8),
                });
            }
            return out;
        }

        [[nodiscard]] std::expected<bool, Error> exists(Database& db, std::string_view sql, Bindable id)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = bind_values(*stmt, {id}); !r)
            {
                return std::unexpected(r.error());
            }
            return stmt->step();
        }

        [[nodiscard]] std::expected<std::vector<ReviewRow>, Error> newest_per_reviewer(
            Database& db, std::string_view subject_kind, std::string_view subject_id)
        {
            auto all = list_reviews(db, subject_kind, subject_id);
            if (!all)
            {
                return std::unexpected(all.error());
            }
            std::vector<ReviewRow> out;
            std::unordered_set<std::int64_t> seen;
            for (auto& row : *all) // newest first: the first row per reviewer is that reviewer's newest verdict
            {
                if (seen.insert(row.reviewer_id).second)
                {
                    out.push_back(std::move(row));
                }
            }
            return out;
        }
    } // namespace

    std::expected<std::string, Error> add_review(Database& db, const ReviewDraft& draft)
    {
        const char* subject_sql = nullptr;
        if (draft.subject_kind == "goal")
        {
            subject_sql = "SELECT 1 FROM goal WHERE goal_id = ?";
        }
        else if (draft.subject_kind == "stage")
        {
            subject_sql = "SELECT 1 FROM goal_stage WHERE stage_id = ?";
        }
        else if (draft.subject_kind == "task")
        {
            subject_sql = "SELECT 1 FROM task WHERE task_id = ?";
        }
        else
        {
            return std::unexpected(Error{
                .code = 0, .message = "review: subject kind must be goal, stage or task — got '" + draft.subject_kind + "'"});
        }
        if (draft.verdict != "approve" && draft.verdict != "request_changes")
        {
            return std::unexpected(Error{
                .code = 0, .message = "review: verdict must be approve or request_changes — got '" + draft.verdict + "'"});
        }
        auto subject = exists(db, subject_sql, std::string_view(draft.subject_id));
        if (!subject)
        {
            return std::unexpected(subject.error());
        }
        if (!*subject)
        {
            return std::unexpected(Error{
                .code = 0, .message = "review: no " + draft.subject_kind + " with id `" + draft.subject_id + "`"});
        }
        auto reviewer = exists(db, "SELECT 1 FROM principal WHERE principal_id = ?", draft.reviewer_id);
        if (!reviewer)
        {
            return std::unexpected(reviewer.error());
        }
        if (!*reviewer)
        {
            return std::unexpected(Error{
                .code = 0, .message = "review: no principal with id " + std::to_string(draft.reviewer_id) + " (a review needs a real reviewer)"});
        }
        auto insert = Statement::create(
            db,
            "INSERT INTO review (subject_kind, subject_id, reviewer_id, session_id, verdict, note, attestation_id) "
            "VALUES (?, ?, ?, ?, ?, ?, ?) RETURNING review_id");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = bind_values(
                *insert, {std::string_view(draft.subject_kind), std::string_view(draft.subject_id), draft.reviewer_id,
                          text_or_null(draft.session_id), std::string_view(draft.verdict), text_or_null(draft.note),
                          text_or_null(draft.attestation_id)});
            !r)
        {
            return std::unexpected(r.error());
        }
        auto row = insert->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        std::string review_id = insert->column_text(0);
        // RETURNING: step to completion so the statement finishes cleanly.
        if (auto done = insert->step(); !done)
        {
            return std::unexpected(done.error());
        }
        return review_id;
    }

    std::expected<std::vector<ReviewRow>, Error> list_reviews(Database& db, std::string_view subject_kind, std::string_view subject_id)
    {
        auto stmt = Statement::create(
            db, std::string(kSelect) + "WHERE subject_kind = ? AND subject_id = ? ORDER BY created_at DESC, {SEQ} DESC");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_values(*stmt, {subject_kind, subject_id}); !r)
        {
            return std::unexpected(r.error());
        }
        return collect(*stmt);
    }

    std::expected<ReviewSummary, Error> summarize_reviews(Database& db, std::string_view subject_kind, std::string_view subject_id)
    {
        auto newest = newest_per_reviewer(db, subject_kind, subject_id);
        if (!newest)
        {
            return std::unexpected(newest.error());
        }
        ReviewSummary summary;
        for (const auto& row : *newest)
        {
            if (row.verdict == "approve")
            {
                ++summary.approvals;
            }
            else
            {
                ++summary.requests;
            }
        }
        summary.newest_per_reviewer = std::move(*newest);
        return summary;
    }

    std::expected<bool, Error> principal_is_maintainer(Database& db, std::int64_t principal_id)
    {
        auto admin = Statement::create(db, "SELECT is_admin FROM principal WHERE principal_id = ?");
        if (!admin)
        {
            return std::unexpected(admin.error());
        }
        if (auto r = admin->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = admin->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return false;
        }
        if (admin->column_int64(0) != 0)
        {
            return true;
        }
        auto highest = highest_role(db, principal_id);
        if (!highest)
        {
            return std::unexpected(highest.error());
        }
        return highest->has_value() && **highest >= Role::Maintainer;
    }

    std::expected<std::optional<ReviewRow>, Error> find_maintainer_approval(
        Database& db, std::string_view subject_kind, std::string_view subject_id)
    {
        auto newest = newest_per_reviewer(db, subject_kind, subject_id);
        if (!newest)
        {
            return std::unexpected(newest.error());
        }
        for (auto& row : *newest)
        {
            if (row.verdict != "approve")
            {
                continue;
            }
            auto maintainer = principal_is_maintainer(db, row.reviewer_id);
            if (!maintainer)
            {
                return std::unexpected(maintainer.error());
            }
            if (*maintainer)
            {
                return std::optional<ReviewRow>{std::move(row)};
            }
        }
        return std::optional<ReviewRow>{};
    }

    std::expected<std::vector<ReviewRow>, Error> list_recent_task_reviews_for_goal(Database& db, std::string_view goal_id, std::int64_t limit)
    {
        auto stmt = Statement::create(
            db,
            "SELECT r.review_id, r.subject_id, r.reviewer_id, COALESCE(r.session_id, ''), r.verdict, COALESCE(r.note, ''), "
            "COALESCE(r.attestation_id, ''), r.created_at FROM review r JOIN task t ON t.task_id = r.subject_id "
            "LEFT JOIN plan p ON p.plan_id = t.plan_id WHERE r.subject_kind = 'task' AND COALESCE(t.goal_id, p.goal_id) = ?1 "
            "ORDER BY r.created_at DESC, r.{SEQ} DESC LIMIT ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto bound = stmt->bind(1, goal_id); !bound)
        {
            return std::unexpected(bound.error());
        }
        if (auto bound = stmt->bind(2, limit); !bound)
        {
            return std::unexpected(bound.error());
        }
        std::vector<ReviewRow> out;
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
            ReviewRow review;
            review.review_id = stmt->column_text(0);
            review.subject_kind = "task";
            review.subject_id = stmt->column_text(1);
            review.reviewer_id = stmt->column_int64(2);
            review.session_id = stmt->column_text(3);
            review.verdict = stmt->column_text(4);
            review.note = stmt->column_text(5);
            review.attestation_id = stmt->column_text(6);
            review.created_at = stmt->column_text(7);
            out.push_back(std::move(review));
        }
        return out;
    }
} // namespace kaarne::Storage
