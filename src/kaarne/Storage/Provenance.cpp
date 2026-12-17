// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Provenance.hpp"

#include "kaarne/Parsing/Languages.hpp"
#include "kaarne/Parsing/TreeSitterParser.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/FileContent.hpp"
#include "kaarne/Storage/PathNormalize.hpp"
#include "kaarne/Storage/Staleness.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] bool is_alnum(char c) noexcept
        {
            return std::isalnum(static_cast<unsigned char>(c)) != 0;
        }

        [[nodiscard]] bool is_hex(char c) noexcept
        {
            return std::isxdigit(static_cast<unsigned char>(c)) != 0;
        }

        [[nodiscard]] bool is_digit(char c) noexcept
        {
            return std::isdigit(static_cast<unsigned char>(c)) != 0;
        }

        [[nodiscard]] bool is_space(char c) noexcept
        {
            return c == ' ' || c == '\t';
        }

        [[nodiscard]] char lower(char c) noexcept
        {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }

        [[nodiscard]] std::string lowered(std::string_view s)
        {
            std::string out(s);
            std::ranges::transform(out, out.begin(), lower);
            return out;
        }

        [[nodiscard]] bool equals_nocase(std::string_view a, std::string_view b) noexcept
        {
            return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) { return lower(x) == lower(y); });
        }

        [[nodiscard]] bool is_hex_id(std::string_view s) noexcept
        {
            return s.size() >= 8 && s.size() <= 32 && std::ranges::all_of(s, is_hex);
        }

        [[nodiscard]] bool is_ordinal(std::string_view s) noexcept
        {
            return !s.empty() && s.size() <= 4 && std::ranges::all_of(s, is_digit);
        }

        // Validates a raw alnum token for `kind`; returns the normalised token or "".
        [[nodiscard]] std::string accept_token(CommitRefKind kind, std::string_view raw)
        {
            if (is_hex_id(raw))
            {
                return lowered(raw);
            }
            if (kind == CommitRefKind::Plan && is_ordinal(raw))
            {
                return std::string(raw);
            }
            return {};
        }

        void add(std::vector<CommitRef>& out, CommitRefKind kind, std::string token, CommitRefSource source)
        {
            if (token.empty())
            {
                return;
            }
            const bool dup = std::ranges::any_of(
                out, [&](const CommitRef& r) { return r.kind == kind && r.token == token && r.source == source; });
            if (!dup)
            {
                out.push_back(CommitRef{.kind = kind, .token = std::move(token), .source = source});
            }
        }

        // One body line `Kaarne-Task: a, b` -> trailer refs; a non-trailer line is ignored. The keys are matched without
        // regard to case; no other key spelling is read.
        void parse_trailer_line(std::string_view line, std::vector<CommitRef>& out, bool& saw_task, bool& saw_plan)
        {
            const auto colon = line.find(':');
            if (colon == std::string_view::npos)
            {
                return;
            }
            const std::string_view key = line.substr(0, colon);
            CommitRefKind kind = CommitRefKind::Task;
            if (equals_nocase(key, "Kaarne-Task"))
            {
                saw_task = true;
            }
            else if (equals_nocase(key, "Kaarne-Plan"))
            {
                kind = CommitRefKind::Plan;
                saw_plan = true;
            }
            else
            {
                return;
            }
            const std::string_view rest = line.substr(colon + 1);
            std::size_t i = 0;
            while (i < rest.size())
            {
                while (i < rest.size() && !is_alnum(rest[i]))
                {
                    ++i;
                }
                const std::size_t start = i;
                while (i < rest.size() && is_alnum(rest[i]))
                {
                    ++i;
                }
                if (i > start)
                {
                    add(out, kind, accept_token(kind, rest.substr(start, i - start)), CommitRefSource::Trailer);
                }
            }
        }

        struct SubjectKeyword
        {
            std::string_view word;
            CommitRefKind kind;
            bool ordinal_only;
        };

        constexpr SubjectKeyword kSubjectKeywords[] = {
            {"task", CommitRefKind::Task, false},
            {"plan", CommitRefKind::Plan, false},
            {"doc", CommitRefKind::Plan, true}, // `Doc 12:` -- a plan ordinal, never a hex id
        };

        void parse_subject(std::string_view subject, std::vector<CommitRef>& out)
        {
            std::size_t i = 0;
            while (i < subject.size())
            {
                // A keyword is an alnum run that starts at a word boundary.
                if (!is_alnum(subject[i]) || (i > 0 && is_alnum(subject[i - 1])))
                {
                    ++i;
                    continue;
                }
                std::size_t end = i;
                while (end < subject.size() && is_alnum(subject[end]))
                {
                    ++end;
                }
                const std::string_view word = subject.substr(i, end - i);
                const SubjectKeyword* hit = nullptr;
                for (const auto& kw : kSubjectKeywords)
                {
                    if (equals_nocase(word, kw.word))
                    {
                        hit = &kw;
                        break;
                    }
                }
                std::size_t next = end;
                if (hit != nullptr && end < subject.size() && is_space(subject[end]))
                {
                    std::size_t tok_start = end;
                    while (tok_start < subject.size() && is_space(subject[tok_start]))
                    {
                        ++tok_start;
                    }
                    std::size_t tok_end = tok_start;
                    while (tok_end < subject.size() && is_alnum(subject[tok_end]))
                    {
                        ++tok_end;
                    }
                    if (tok_end > tok_start)
                    {
                        const std::string_view raw = subject.substr(tok_start, tok_end - tok_start);
                        std::string token = hit->ordinal_only ? (is_ordinal(raw) ? std::string(raw) : std::string())
                                                              : accept_token(hit->kind, raw);
                        add(out, hit->kind, std::move(token), CommitRefSource::Subject);
                        next = tok_end;
                    }
                }
                i = next;
            }
        }
    } // namespace

    std::vector<CommitRef> parse_commit_refs(std::string_view subject, std::string_view body)
    {
        std::vector<CommitRef> out;
        bool saw_task = false;
        bool saw_plan = false;
        std::size_t pos = 0;
        while (pos <= body.size())
        {
            std::size_t eol = body.find('\n', pos);
            if (eol == std::string_view::npos)
            {
                eol = body.size();
            }
            std::string_view line = body.substr(pos, eol - pos);
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            while (!line.empty() && is_space(line.front()))
            {
                line.remove_prefix(1);
            }
            parse_trailer_line(line, out, saw_task, saw_plan);
            pos = eol + 1;
        }

        std::vector<CommitRef> from_subject;
        parse_subject(subject, from_subject);
        for (auto& r : from_subject)
        {
            if ((r.kind == CommitRefKind::Task && saw_task) || (r.kind == CommitRefKind::Plan && saw_plan))
            {
                continue; // a trailer is authoritative for its kind
            }
            out.push_back(std::move(r));
        }
        return out;
    }

    std::string_view to_string(CommitRefKind kind) noexcept
    {
        switch (kind)
        {
        case CommitRefKind::Task:
            return "task";
        case CommitRefKind::Plan:
            return "plan";
        case CommitRefKind::Question:
            return "question";
        }
        return "task";
    }

    std::string_view to_string(CommitRefSource source) noexcept
    {
        return source == CommitRefSource::Trailer ? "trailer" : "subject";
    }
} // namespace kaarne::Storage

// ==========================================================================
// The "why does this code exist" trail.
// ==========================================================================
namespace kaarne::Storage
{
    namespace
    {
        using SqlParam = std::variant<std::string_view, std::int64_t>;
        using SqlRow = std::vector<std::optional<std::string>>; // NULL -> nullopt

        // Runs one query to completion and returns `columns` columns of every
        // row as text. The statement is finalized before this returns, so no
        // statement is ever open across why_trail's git call.
        [[nodiscard]] std::expected<std::vector<SqlRow>, Error> query_rows(
            Database& db, std::string_view sql, const std::vector<SqlParam>& params, int columns)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            int index = 1;
            for (const auto& param : params)
            {
                auto bound = std::holds_alternative<std::int64_t>(param) ? stmt->bind(index, std::get<std::int64_t>(param))
                                                                         : stmt->bind(index, std::get<std::string_view>(param));
                if (!bound)
                {
                    return std::unexpected(bound.error());
                }
                ++index;
            }
            std::vector<SqlRow> rows;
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
                SqlRow out;
                out.reserve(static_cast<std::size_t>(columns));
                for (int c = 0; c < columns; ++c)
                {
                    out.push_back(stmt->column_is_null(c) ? std::nullopt : std::optional<std::string>(stmt->column_text(c)));
                }
                rows.push_back(std::move(out));
            }
            return rows;
        }

        [[nodiscard]] std::string text_or(const std::optional<std::string>& value, std::string_view fallback = {})
        {
            return value ? *value : std::string(fallback);
        }

        [[nodiscard]] std::int64_t int_or(const std::optional<std::string>& value, std::int64_t fallback = 0)
        {
            if (!value || value->empty())
            {
                return fallback;
            }
            try
            {
                return std::stoll(*value);
            }
            catch (...)
            {
                return fallback;
            }
        }

        [[nodiscard]] std::optional<std::int64_t> opt_int(const std::optional<std::string>& value)
        {
            return value ? std::optional<std::int64_t>(int_or(value)) : std::nullopt;
        }

        [[nodiscard]] std::string short_id(std::string_view id)
        {
            return std::string(id.substr(0, std::min<std::size_t>(8, id.size())));
        }

        // "78 — The Provenance Map" -> "78"; "" when the title has no ordinal.
        [[nodiscard]] std::string plan_ordinal(std::string_view title)
        {
            std::size_t i = 0;
            while (i < title.size() && i < 4 && is_digit(title[i]))
            {
                ++i;
            }
            return (i > 0 && (i == title.size() || title[i] == ' ')) ? std::string(title.substr(0, i)) : std::string();
        }

        [[nodiscard]] bool contains_nocase(std::string_view hay, std::string_view needle)
        {
            if (needle.empty() || needle.size() > hay.size())
            {
                return false;
            }
            return !std::ranges::search(hay, needle, [](char x, char y) { return lower(x) == lower(y); }).empty();
        }

        [[nodiscard]] std::string tail_text(std::string_view text, std::size_t max_bytes = 300)
        {
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
            {
                text.remove_suffix(1);
            }
            if (text.size() <= max_bytes)
            {
                return std::string(text);
            }
            std::size_t start = text.size() - max_bytes;
            while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80)
            {
                ++start;
            }
            return "…" + std::string(text.substr(start));
        }

        struct TrailSymbol
        {
            std::string symbol_id;
            std::string name;
            std::string path;
            std::int64_t start_line = 0;
            std::int64_t end_line = 0;
            std::int64_t repo_id = 0;
            std::string entity_id;
        };

        constexpr int kSymbolColumnCount = 7;
        constexpr std::string_view kSymbolSelect =
            "SELECT sc.symbol_id, COALESCE(sc.name, sc.qualified_name, ''), sc.path, sc.start_line, sc.end_line, f.repo_id, "
            "COALESCE(sc.entity_id, '') FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id ";

        [[nodiscard]] TrailSymbol to_symbol(const SqlRow& row)
        {
            return TrailSymbol{.symbol_id = text_or(row[0]),
                .name = text_or(row[1]),
                .path = text_or(row[2]),
                .start_line = int_or(row[3]),
                .end_line = int_or(row[4]),
                .repo_id = int_or(row[5]),
                .entity_id = text_or(row[6])};
        }

        // Accumulates nodes/edges (deduplicated) and applies every visibility
        // rule: repos via the viewer's visible_repo_ids, work rows and
        // sessions via workspace_visible_to, memories via the private/
        // workspace rule memories_for_target uses. No viewer = unscoped.
        class TrailBuilder
        {
        public:
            TrailBuilder(Database& db, std::optional<std::int64_t> viewer, const std::optional<std::unordered_set<std::int64_t>>& visible_repos,
                const TrailCaps& caps, ProvenanceTrail& trail, std::string symbol_name, std::string file_base)
                : db_(db), viewer_(viewer), visible_repos_(visible_repos), caps_(caps), trail_(trail), symbol_name_(std::move(symbol_name)),
                  file_base_(std::move(file_base))
            {
            }

            void add_node(TrailNode node)
            {
                if (node_ids_.insert(node.id).second)
                {
                    trail_.nodes.push_back(std::move(node));
                }
            }

            void add_edge(std::string src, std::string dst, std::string kind, std::string basis, std::string source)
            {
                if (edge_keys_.insert(src + "\n" + dst + "\n" + kind).second)
                {
                    trail_.edges.push_back(TrailEdge{
                        .src = std::move(src), .dst = std::move(dst), .kind = std::move(kind), .basis = std::move(basis), .source = std::move(source)});
                }
            }

            void count_truncated(const std::string& kind, std::int64_t n)
            {
                trail_.truncated[kind] += n;
            }

            // A plan drawn only as a task's
            // container does not pull its other questions in, and the
            // hook's worked_in guess is not drawn (only spawned/closed_by).
            void set_draw_plan_questions(bool on)
            {
                draw_plan_questions_ = on;
            }

            void set_include_worked_in(bool on)
            {
                include_worked_in_ = on;
            }

            [[nodiscard]] bool has_node(const std::string& node_id) const
            {
                return node_ids_.contains(node_id);
            }

            [[nodiscard]] std::string plan_title(const std::string& plan_id) const
            {
                const auto found = plan_titles_.find(plan_id);
                return found == plan_titles_.end() ? std::string() : found->second;
            }

            // The memory rule add_rulings applies: a private memory only to
            // its author, a workspace memory to the workspace's members (and
            // its author).
            [[nodiscard]] std::expected<bool, Error> memory_visible(
                const std::optional<std::string>& visibility, const std::optional<std::string>& author_id, const std::optional<std::string>& workspace_id)
            {
                if (!viewer_)
                {
                    return true;
                }
                const bool own = author_id && int_or(author_id) == *viewer_;
                if (text_or(visibility) == "private" && !own)
                {
                    return false;
                }
                auto visible = workspace_visible(opt_int(workspace_id));
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                return *visible || own;
            }

            [[nodiscard]] std::expected<bool, Error> task_visible(const std::string& task_id)
            {
                auto rows = query_rows(db_, "SELECT workspace_id FROM task WHERE task_id = ?", {task_id}, 1);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                if (rows->empty())
                {
                    return false;
                }
                return workspace_visible(opt_int(rows->front()[0]));
            }

            [[nodiscard]] bool repo_visible(std::optional<std::int64_t> repo_id) const
            {
                return !visible_repos_ || !repo_id || visible_repos_->contains(*repo_id);
            }

            [[nodiscard]] std::expected<bool, Error> workspace_visible(std::optional<std::int64_t> workspace_id)
            {
                if (!viewer_ || !workspace_id)
                {
                    return true;
                }
                if (auto found = workspace_memo_.find(*workspace_id); found != workspace_memo_.end())
                {
                    return found->second;
                }
                auto visible = workspace_visible_to(db_, *workspace_id, *viewer_);
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                workspace_memo_.emplace(*workspace_id, *visible);
                return *visible;
            }

            // Each add_* returns the node id, or "" when the row is missing or
            // not visible to the viewer.
            [[nodiscard]] std::expected<std::string, Error> add_plan(const std::string& plan_id)
            {
                const std::string node_id = "plan:" + plan_id;
                if (node_ids_.contains(node_id))
                {
                    return node_id;
                }
                auto rows = query_rows(db_, "SELECT title, status, workspace_id FROM plan WHERE plan_id = ?", {plan_id}, 3);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                if (rows->empty())
                {
                    return std::string();
                }
                const SqlRow row = rows->front();
                auto visible = workspace_visible(opt_int(row[2]));
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                if (!*visible)
                {
                    return std::string();
                }
                auto counts = query_rows(db_,
                    "SELECT COUNT(*), COALESCE(SUM(CASE WHEN status = 'done' THEN 1 ELSE 0 END), 0) FROM task WHERE plan_id = ?", {plan_id}, 2);
                if (!counts)
                {
                    return std::unexpected(counts.error());
                }
                const std::string status = text_or(row[1]);
                plan_titles_[plan_id] = text_or(row[0]);
                std::string subtitle = status;
                if (!counts->empty() && int_or(counts->front()[0]) > 0)
                {
                    subtitle += " " + std::to_string(int_or(counts->front()[1])) + "/" + std::to_string(int_or(counts->front()[0]));
                }
                add_node(TrailNode{
                    .id = node_id, .kind = "plan", .title = text_or(row[0]), .subtitle = subtitle, .status = status, .href = "#/work/plans/" + plan_id});
                if (draw_plan_questions_)
                {
                    if (auto questions = add_plan_questions(plan_id, node_id); !questions)
                    {
                        return std::unexpected(questions.error());
                    }
                }
                return node_id;
            }

            [[nodiscard]] std::expected<std::string, Error> add_task(const std::string& task_id)
            {
                const std::string node_id = "task:" + task_id;
                if (node_ids_.contains(node_id))
                {
                    return node_id;
                }
                auto rows = query_rows(db_, "SELECT title, status, plan_id, workspace_id FROM task WHERE task_id = ?", {task_id}, 4);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                if (rows->empty())
                {
                    return std::string();
                }
                const SqlRow row = rows->front();
                auto visible = workspace_visible(opt_int(row[3]));
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                if (!*visible)
                {
                    return std::string();
                }
                const std::string plan_id = text_or(row[2]);
                std::string plan_node;
                if (!plan_id.empty())
                {
                    auto added = add_plan(plan_id);
                    if (!added)
                    {
                        return std::unexpected(added.error());
                    }
                    plan_node = *added;
                }
                std::string subtitle = "task " + short_id(task_id);
                if (!plan_node.empty())
                {
                    subtitle = plan_label(plan_id) + " · " + subtitle;
                }
                add_node(TrailNode{.id = node_id,
                    .kind = "task",
                    .title = text_or(row[0]),
                    .subtitle = subtitle,
                    .status = text_or(row[1]),
                    .href = plan_node.empty() ? std::optional<std::string>{} : std::optional<std::string>("#/work/plans/" + plan_id)});
                if (!plan_node.empty())
                {
                    add_edge(node_id, plan_node, "in", "stored", "task.plan_id");
                }
                if (auto sessions = add_task_sessions(task_id, node_id); !sessions)
                {
                    return std::unexpected(sessions.error());
                }
                return node_id;
            }

            // A question a commit names directly: drawn on its plan, never
            // capped away (a loose question with no plan is drawn alone).
            [[nodiscard]] std::expected<std::string, Error> add_question(const std::string& question_id)
            {
                auto rows = query_rows(db_, std::string(kQuestionSelect) + "WHERE question_id = ?", {question_id}, kQuestionColumnCount);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                if (rows->empty())
                {
                    return std::string();
                }
                const SqlRow row = rows->front();
                auto visible = workspace_visible(opt_int(row[6]));
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                if (!*visible)
                {
                    return std::string();
                }
                pinned_questions_.insert(question_id);
                const std::string plan_id = text_or(row[7]);
                std::string plan_node;
                if (!plan_id.empty())
                {
                    auto added = add_plan(plan_id); // draws it when the plan is new
                    if (!added)
                    {
                        return std::unexpected(added.error());
                    }
                    plan_node = *added;
                }
                const std::string node_id = "question:" + question_id;
                if (!node_ids_.contains(node_id))
                {
                    // The plan was drawn earlier and capped this one away.
                    if (truncated_questions_.erase(question_id) > 0)
                    {
                        count_truncated("question", -1);
                    }
                    if (auto drawn = draw_question(row, plan_id, plan_node); !drawn)
                    {
                        return std::unexpected(drawn.error());
                    }
                }
                return node_id;
            }

        private:
            static constexpr int kQuestionColumnCount = 8;
            static constexpr std::string_view kQuestionSelect =
                "SELECT question_id, title, status, ordinal, COALESCE(body, ''), COALESCE(answer, ''), workspace_id, plan_id FROM question ";

            [[nodiscard]] std::string plan_label(const std::string& plan_id)
            {
                const std::string ordinal = plan_ordinal(plan_titles_[plan_id]);
                return ordinal.empty() ? "plan " + short_id(plan_id) : "plan " + ordinal;
            }

            [[nodiscard]] std::expected<void, Error> draw_question(const SqlRow& row, const std::string& plan_id, const std::string& plan_node)
            {
                const std::string question_id = text_or(row[0]);
                const std::string node_id = "question:" + question_id;
                std::string subtitle = plan_node.empty() ? std::string("loose question") : plan_label(plan_id);
                if (row[3])
                {
                    subtitle += " · Q" + std::to_string(int_or(row[3]) + 1); // ordinals are 0-based; the board says Q1 for the first
                }
                add_node(TrailNode{.id = node_id,
                    .kind = "question",
                    .title = text_or(row[1]),
                    .subtitle = subtitle,
                    .status = text_or(row[2]),
                    .href = plan_node.empty() ? std::optional<std::string>{} : std::optional<std::string>("#/work/plans/" + plan_id)});
                if (!plan_node.empty())
                {
                    add_edge(node_id, plan_node, "asked_on", "stored", "question.plan_id");
                }
                return add_rulings(question_id, node_id);
            }

            [[nodiscard]] std::expected<void, Error> add_plan_questions(const std::string& plan_id, const std::string& plan_node)
            {
                auto rows = query_rows(db_, std::string(kQuestionSelect) + "WHERE plan_id = ? ORDER BY ordinal, created_at, question_id", {plan_id},
                    kQuestionColumnCount);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                struct Candidate
                {
                    SqlRow row;
                    bool pinned = false;
                    bool mentions = false;
                    bool answered = false;
                };
                std::vector<Candidate> candidates;
                for (auto& row : *rows)
                {
                    auto visible = workspace_visible(opt_int(row[6]));
                    if (!visible)
                    {
                        return std::unexpected(visible.error());
                    }
                    if (!*visible)
                    {
                        continue;
                    }
                    const std::string text = text_or(row[1]) + "\n" + text_or(row[4]) + "\n" + text_or(row[5]);
                    Candidate c;
                    c.pinned = pinned_questions_.contains(text_or(row[0]));
                    c.mentions = (symbol_name_.size() >= 4 && contains_nocase(text, symbol_name_)) ||
                        (file_base_.size() >= 4 && contains_nocase(text, file_base_));
                    c.answered = text_or(row[2]) == "answered";
                    c.row = std::move(row);
                    candidates.push_back(std::move(c));
                }
                // Most relevant first: named by a commit, then mentions the
                // symbol or its file, then answered; ties keep ordinal order.
                std::ranges::stable_sort(candidates, [](const Candidate& a, const Candidate& b) {
                    return std::tuple(!a.pinned, !a.mentions, !a.answered) < std::tuple(!b.pinned, !b.mentions, !b.answered);
                });
                const auto cap = static_cast<std::size_t>(std::max(0, caps_.questions_per_plan));
                std::size_t shown = 0;
                for (const auto& c : candidates)
                {
                    if (shown >= cap && !c.pinned)
                    {
                        truncated_questions_.insert(text_or(c.row[0]));
                        count_truncated("question", 1);
                        continue;
                    }
                    ++shown;
                    if (auto drawn = draw_question(c.row, plan_id, plan_node); !drawn)
                    {
                        return drawn;
                    }
                }
                return {};
            }

            [[nodiscard]] std::expected<void, Error> add_rulings(const std::string& question_id, const std::string& question_node)
            {
                auto rows = query_rows(db_,
                    "SELECT m.memory_id, m.title, m.superseded_by, m.visibility, m.author_id, m.workspace_id "
                    "FROM work_link wl JOIN memory m ON m.memory_id = wl.target_id "
                    "WHERE wl.owner_kind = 'question' AND wl.owner_id = ? AND wl.target_kind = 'memory' AND wl.relation = 'produced' "
                    "ORDER BY (m.superseded_by IS NULL) DESC, m.created_at DESC, m.memory_id",
                    {question_id}, 6);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                int shown = 0;
                for (const auto& row : *rows)
                {
                    if (viewer_)
                    {
                        const bool own = row[4] && int_or(row[4]) == *viewer_;
                        if (text_or(row[3]) == "private" && !own)
                        {
                            continue;
                        }
                        auto visible = workspace_visible(opt_int(row[5]));
                        if (!visible)
                        {
                            return std::unexpected(visible.error());
                        }
                        if (!*visible && !own)
                        {
                            continue;
                        }
                    }
                    if (shown >= caps_.rulings_per_question)
                    {
                        count_truncated("ruling", 1);
                        continue;
                    }
                    ++shown;
                    const std::string memory_id = text_or(row[0]);
                    const bool superseded = row[2].has_value();
                    const std::string node_id = "memory:" + memory_id;
                    add_node(TrailNode{.id = node_id,
                        .kind = "ruling",
                        .title = text_or(row[1]),
                        .subtitle = "memory " + short_id(memory_id) + (superseded ? " · superseded" : ""),
                        .status = superseded ? std::optional<std::string>("superseded") : std::nullopt});
                    add_edge(question_node, node_id, "ruled", "stored", "produced link");
                }
                return {};
            }

            [[nodiscard]] std::expected<void, Error> add_task_sessions(const std::string& task_id, const std::string& task_node)
            {
                auto links = list_links(db_, "task", task_id);
                if (!links)
                {
                    return std::unexpected(links.error());
                }
                std::vector<std::string> order;
                std::unordered_map<std::string, std::vector<std::string>> relations;
                for (const auto& link : *links)
                {
                    if (link.target_kind != "session" || (link.relation != "spawned" && link.relation != "closed_by" && link.relation != "worked_in"))
                    {
                        continue;
                    }
                    if (link.relation == "worked_in" && !include_worked_in_)
                    {
                        continue;
                    }
                    if (!relations.contains(link.target_id))
                    {
                        order.push_back(link.target_id);
                    }
                    relations[link.target_id].push_back(link.relation);
                }
                int shown = 0;
                for (const auto& session_id : order)
                {
                    auto rows = query_rows(db_,
                        "SELECT COALESCE(title, ''), COALESCE(role, ''), status, workspace_id FROM agent_session WHERE session_id = ?", {session_id}, 4);
                    if (!rows)
                    {
                        return std::unexpected(rows.error());
                    }
                    if (!rows->empty())
                    {
                        auto visible = workspace_visible(opt_int(rows->front()[3]));
                        if (!visible)
                        {
                            return std::unexpected(visible.error());
                        }
                        if (!*visible)
                        {
                            continue;
                        }
                    }
                    if (shown >= caps_.sessions_per_task)
                    {
                        count_truncated("session", 1);
                        continue;
                    }
                    ++shown;
                    const std::string node_id = "session:" + session_id;
                    TrailNode node{.id = node_id, .kind = "session", .title = "session " + short_id(session_id)};
                    if (!rows->empty())
                    {
                        const SqlRow& row = rows->front();
                        if (!text_or(row[0]).empty())
                        {
                            node.title = text_or(row[0]);
                        }
                        node.subtitle = (text_or(row[1]).empty() ? std::string() : text_or(row[1]) + " · ") + "session " + short_id(session_id);
                        node.status = text_or(row[2]);
                    }
                    else
                    {
                        node.subtitle = "no orchestrated session row";
                    }
                    add_node(std::move(node));
                    for (const auto& relation : relations[session_id])
                    {
                        // spawned/closed_by are written by the launch and the
                        // close themselves; worked_in is the hook's guess.
                        add_edge(task_node, node_id, "ran_in", relation == "worked_in" ? "heuristic" : "stored", "work_link " + relation);
                    }
                }
                return {};
            }

            Database& db_;
            std::optional<std::int64_t> viewer_;
            const std::optional<std::unordered_set<std::int64_t>>& visible_repos_;
            const TrailCaps& caps_;
            ProvenanceTrail& trail_;
            std::string symbol_name_;
            std::string file_base_;
            std::unordered_set<std::string> node_ids_;
            std::unordered_set<std::string> edge_keys_;
            std::unordered_map<std::int64_t, bool> workspace_memo_;
            std::unordered_map<std::string, std::string> plan_titles_;
            std::unordered_set<std::string> pinned_questions_;
            std::unordered_set<std::string> truncated_questions_;
            bool draw_plan_questions_ = true;
            bool include_worked_in_ = true;
        };

        // Results at exactly this sha: gate attestations and build jobs
        // (why_trail and caused_trail draw them the same way).
        [[nodiscard]] std::expected<void, Error> add_commit_results(
            Database& db, TrailBuilder& builder, const TrailCaps& caps, const std::string& sha, const std::string& commit_node)
        {
            // Results: gate attestations and build jobs at exactly this sha.
            auto gates = query_rows(db,
                "SELECT attestation_id, scope, cases_total, created_at, repo_id FROM gate_attestation WHERE commit_sha = ? "
                "ORDER BY created_at DESC, attestation_id",
                {sha}, 5);
            if (!gates)
            {
                return std::unexpected(gates.error());
            }
            int gates_shown = 0;
            for (const auto& row : *gates)
            {
                if (!builder.repo_visible(opt_int(row[4])))
                {
                    continue;
                }
                if (gates_shown >= caps.results_per_commit)
                {
                    builder.count_truncated("gate", 1);
                    continue;
                }
                ++gates_shown;
                const std::string node_id = "gate:" + text_or(row[0]);
                std::string subtitle = short_id(sha);
                if (row[2])
                {
                    subtitle += " · " + *row[2] + " cases";
                }
                subtitle += " · " + text_or(row[3]).substr(0, 10);
                builder.add_node(TrailNode{.id = node_id,
                    .kind = "gate",
                    .title = text_or(row[1], "full") == "web" ? "web gate green" : "gate green",
                    .subtitle = subtitle,
                    .status = "green"});
                builder.add_edge(node_id, commit_node, "of", "stored", "gate_attestation.commit_sha");
            }

            auto builds = query_rows(db,
                "SELECT job_id, action, status, verdict, COALESCE(finished_at, queued_at), repo_id FROM build_job WHERE head_sha = ? "
                "ORDER BY queued_at DESC, job_id",
                {sha}, 6);
            if (!builds)
            {
                return std::unexpected(builds.error());
            }
            int builds_shown = 0;
            for (const auto& row : *builds)
            {
                if (!builder.repo_visible(opt_int(row[5])))
                {
                    continue;
                }
                if (builds_shown >= caps.results_per_commit)
                {
                    builder.count_truncated("build", 1);
                    continue;
                }
                ++builds_shown;
                const std::string verdict = text_or(row[3]);
                const std::string status = verdict.empty() ? text_or(row[2]) : verdict;
                const std::string node_id = "build:" + text_or(row[0]);
                builder.add_node(TrailNode{.id = node_id,
                    .kind = "build",
                    .title = "build " + text_or(row[1]) + " " + status,
                    .subtitle = short_id(sha) + " · " + text_or(row[4]).substr(0, 10),
                    .status = status});
                builder.add_edge(node_id, commit_node, "of", "stored", "build_job.head_sha");
            }
            return {};
        }

        // Resolves one commit reference to a work item: a plan ordinal through
        // resolve_plan_ref (the `work` tool's plan="44" path), hex through
        // resolve_work_id_prefix (exactly one match, never a guess).
        [[nodiscard]] std::expected<std::optional<WorkIdPrefixHit>, Error> resolve_commit_ref(
            Database& db, const CommitRef& ref, const std::string& commit_sha, std::vector<std::string>& warnings)
        {
            if (ref.kind == CommitRefKind::Plan && std::ranges::all_of(ref.token, is_digit))
            {
                auto plan_id = resolve_plan_ref(db, ref.token);
                if (!plan_id)
                {
                    return std::unexpected(plan_id.error());
                }
                return *plan_id ? std::optional<WorkIdPrefixHit>(WorkIdPrefixHit{.kind = "plan", .id = **plan_id}) : std::nullopt;
            }
            auto resolved = resolve_work_id_prefix(db, ref.token);
            if (!resolved)
            {
                return std::unexpected(resolved.error());
            }
            if (!resolved->match && resolved->candidates.size() > 1)
            {
                warnings.push_back("commit " + short_id(commit_sha) + ": `" + std::string(to_string(ref.kind)) + " " + ref.token + "` matches " +
                    std::to_string(resolved->candidates.size()) + " work items; not linked");
            }
            return resolved->match;
        }
    } // namespace

    std::vector<TrailCommit> parse_trail_git_log(std::string_view output)
    {
        std::vector<TrailCommit> commits;
        std::size_t pos = output.find('\x1e');
        while (pos != std::string_view::npos)
        {
            const std::size_t next = output.find('\x1e', pos + 1);
            const std::string_view record = output.substr(pos + 1, next == std::string_view::npos ? std::string_view::npos : next - pos - 1);
            std::vector<std::string_view> fields;
            std::size_t f = 0;
            while (fields.size() < 4)
            {
                const std::size_t end = record.find('\x1f', f);
                if (end == std::string_view::npos)
                {
                    break;
                }
                fields.push_back(record.substr(f, end - f));
                f = end + 1;
            }
            if (fields.size() == 4 && fields[0].size() == 40 && std::ranges::all_of(fields[0], is_hex))
            {
                std::string body(fields[3]);
                while (!body.empty() && (body.back() == '\n' || body.back() == '\r'))
                {
                    body.pop_back();
                }
                commits.push_back(
                    TrailCommit{.sha = lowered(fields[0]), .date = std::string(fields[1]), .subject = std::string(fields[2]), .body = std::move(body)});
            }
            pos = next;
        }
        return commits;
    }

    std::expected<std::optional<ProvenanceTrail>, Error> why_trail(Database& db, const TrailQuery& query,
        std::optional<std::int64_t> viewer_principal_id, const TrailCaps& caps, const TrailGitRunner& run_git)
    {
        // ---- Phase A (DB): the symbol, its repo, the viewer's scope. --------
        std::optional<std::unordered_set<std::int64_t>> visible_repos;
        if (viewer_principal_id)
        {
            auto visible = visible_repo_ids(db, *viewer_principal_id);
            if (!visible)
            {
                return std::unexpected(visible.error());
            }
            visible_repos = std::move(*visible);
        }
        const auto repo_ok = [&](std::int64_t repo_id) {
            return (!visible_repos || visible_repos->contains(repo_id)) && (!query.repo_id || *query.repo_id == repo_id);
        };

        std::optional<TrailSymbol> root;
        if (query.symbol_id)
        {
            auto rows = query_rows(db, std::string(kSymbolSelect) + "WHERE sc.symbol_id = ?", {*query.symbol_id}, kSymbolColumnCount);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            if (!rows->empty())
            {
                root = to_symbol(rows->front());
            }
        }
        else if (query.path && query.line)
        {
            // Tightest containing range first (walk_graph's rule); the first
            // one in a repo the viewer may see wins.
            const std::string normalized = normalize_path(*query.path);
            const auto line = static_cast<std::int64_t>(*query.line);
            auto rows = query_rows(db,
                std::string(kSymbolSelect) +
                    "WHERE sc.path = ? AND sc.start_line <= ? AND sc.end_line >= ? ORDER BY (sc.end_line - sc.start_line) ASC, sc.symbol_id LIMIT 64",
                {normalized, line, line}, kSymbolColumnCount);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            for (const auto& row : *rows)
            {
                if (repo_ok(int_or(row[5])))
                {
                    root = to_symbol(row);
                    break;
                }
            }
        }
        if (!root || !repo_ok(root->repo_id))
        {
            return std::optional<ProvenanceTrail>{}; // not found and not visible read the same
        }

        auto repo_rows = query_rows(db, "SELECT root_path, COALESCE(label, ''), local_root FROM repo WHERE repo_id = ?", {root->repo_id}, 3);
        if (!repo_rows)
        {
            return std::unexpected(repo_rows.error());
        }
        const std::string repo_root_path = repo_rows->empty() ? std::string() : text_or(repo_rows->front()[0]);
        const std::string label = repo_rows->empty() ? std::string() : text_or(repo_rows->front()[1]);
        const std::string repo_label = label.empty() ? repo_root_path : label;
        const std::string local_root = repo_rows->empty() ? std::string() : text_or(repo_rows->front()[2]);

        ProvenanceTrail trail;
        trail.root_id = root->symbol_id;
        bool stale = false;
        if (auto verdict = path_is_stale(db, root->path, repo_root_path); verdict && verdict->has_value())
        {
            stale = **verdict;
        }
        TrailBuilder builder(db, viewer_principal_id, visible_repos, caps, trail, root->name, utf8_string(path_from_utf8(root->path).filename()));
        const std::string root_node = "symbol:" + root->symbol_id;
        builder.add_node(TrailNode{.id = root_node,
            .kind = "symbol",
            .title = root->name,
            .subtitle = root->path + ":" + std::to_string(root->start_line) + "-" + std::to_string(root->end_line),
            .stale = stale});
        if (stale)
        {
            trail.warnings.push_back("the symbol's file changed on disk since it was indexed: its line range, and so the commits, may be off (re-index)");
        }

        // ---- Phase B (no DB): one git call, no statement open. --------------
        std::vector<TrailCommit> commits;
        bool git_read = false;
        const std::string not_read = ": commits were not read, the trail shows stored links only";
        if (local_root.empty())
        {
            trail.warnings.push_back("no local checkout for repo `" + repo_label + "`" + not_read);
        }
        else
        {
            const std::filesystem::path checkout = path_from_utf8(local_root);
            std::error_code ec;
            if (!std::filesystem::is_directory(checkout, ec))
            {
                trail.warnings.push_back("the local checkout `" + local_root + "` of repo `" + repo_label + "` is missing" + not_read);
            }
            else if (!run_git)
            {
                trail.warnings.push_back("git is not available here" + not_read);
            }
            else
            {
                std::filesystem::path relative = path_from_utf8(root->path);
                if (relative.is_absolute())
                {
                    relative = relative.lexically_relative(checkout);
                }
                std::string rel = utf8_string(relative);
                std::ranges::replace(rel, '\\', '/');
                const std::string line_range = std::to_string(root->start_line) + "," + std::to_string(root->end_line) + ":" + rel;
                const std::vector<std::string> args{"--no-optional-locks", "-c", "core.quotepath=false", "-c", "color.ui=false", "-c",
                    "core.fsmonitor=false", "-c", "gc.auto=0", "log", "--no-patch", "--no-color", "--date=short", "-n",
                    std::to_string(std::max(1, caps.commit_scan)), "--format=" + std::string(kTrailGitFormat), "-L", line_range};
                auto ran = run_git(checkout, args, caps.git_timeout_ms);
                if (!ran)
                {
                    trail.warnings.push_back("git could not run in `" + local_root + "` (" + ran.error().message + ")" + not_read);
                }
                else if (ran->first != 0)
                {
                    trail.warnings.push_back("`git log -L " + line_range + "` failed (exit " + std::to_string(ran->first) + "): " + tail_text(ran->second));
                }
                else
                {
                    commits = parse_trail_git_log(ran->second);
                    git_read = true;
                }
            }
        }

        // ---- Phase C (DB): work, questions, rulings, sessions, results. -----
        if (git_read && static_cast<int>(commits.size()) >= caps.commit_scan)
        {
            trail.warnings.push_back("history scan stopped at " + std::to_string(caps.commit_scan) + " commits; older ones are not counted");
        }
        std::vector<const TrailCommit*> shown;
        const auto cap = static_cast<std::size_t>(std::max(0, caps.commits));
        if (commits.size() <= cap)
        {
            for (const auto& c : commits)
            {
                shown.push_back(&c);
            }
        }
        else if (cap > 0)
        {
            // The newest cap-1, plus always the oldest: the commit that wrote it.
            for (std::size_t i = 0; i + 1 < cap; ++i)
            {
                shown.push_back(&commits[i]);
            }
            shown.push_back(&commits.back());
        }
        trail.truncated["commit"] = static_cast<std::int64_t>(commits.size() - shown.size());

        for (const TrailCommit* commit : shown)
        {
            const std::string commit_node = "commit:" + short_id(commit->sha);
            builder.add_node(TrailNode{.id = commit_node, .kind = "commit", .title = commit->subject, .subtitle = short_id(commit->sha) + " · " + commit->date});
            builder.add_edge(root_node, commit_node, "written_by", "derived", "git log -L");

            for (const auto& ref : parse_commit_refs(commit->subject, commit->body))
            {
                auto hit = resolve_commit_ref(db, ref, commit->sha, trail.warnings);
                if (!hit)
                {
                    return std::unexpected(hit.error());
                }
                if (!*hit)
                {
                    continue;
                }
                std::expected<std::string, Error> target = std::string();
                if ((*hit)->kind == "task")
                {
                    target = builder.add_task((*hit)->id);
                }
                else if ((*hit)->kind == "plan")
                {
                    target = builder.add_plan((*hit)->id);
                }
                else if ((*hit)->kind == "question")
                {
                    target = builder.add_question((*hit)->id);
                }
                if (!target)
                {
                    return std::unexpected(target.error());
                }
                if (!target->empty())
                {
                    builder.add_edge(commit_node, *target, "for", "derived", ref.source == CommitRefSource::Trailer ? "commit trailer" : "commit subject");
                }
            }

            if (auto results = add_commit_results(db, builder, caps, commit->sha, commit_node); !results)
            {
                return std::unexpected(results.error());
            }
        }

        // One hop of callers -- of this symbol, or of its declaration/
        // definition twin (a call edge may resolve to either).
        auto callers = query_rows(db,
            "SELECT DISTINCT ec.src_symbol_id FROM edge_current ec WHERE ec.kind = 'calls' AND (ec.dst_symbol_id = ? OR "
            "(? <> '' AND ec.dst_symbol_id IN (SELECT symbol_id FROM symbol_current WHERE entity_id = ?))) ORDER BY ec.src_symbol_id",
            {root->symbol_id, root->entity_id, root->entity_id}, 1);
        if (!callers)
        {
            return std::unexpected(callers.error());
        }
        trail.truncated["symbol"] = 0;
        int callers_shown = 0;
        for (const auto& row : *callers)
        {
            const std::string caller_id = text_or(row[0]);
            if (caller_id == root->symbol_id)
            {
                continue;
            }
            auto caller_rows = query_rows(db, std::string(kSymbolSelect) + "WHERE sc.symbol_id = ?", {caller_id}, kSymbolColumnCount);
            if (!caller_rows)
            {
                return std::unexpected(caller_rows.error());
            }
            if (caller_rows->empty())
            {
                continue;
            }
            const TrailSymbol caller = to_symbol(caller_rows->front());
            if (!builder.repo_visible(caller.repo_id))
            {
                continue;
            }
            if (callers_shown >= caps.callers)
            {
                builder.count_truncated("symbol", 1);
                continue;
            }
            ++callers_shown;
            const std::string node_id = "symbol:" + caller.symbol_id;
            builder.add_node(
                TrailNode{.id = node_id, .kind = "symbol", .title = caller.name, .subtitle = "caller · " + caller.path + ":" + std::to_string(caller.start_line)});
            builder.add_edge(node_id, root_node, "calls", "stored", "edge_current");
        }

        for (const char* kind : {"question", "ruling", "session", "gate", "build"})
        {
            trail.truncated.try_emplace(kind, 0);
        }
        return std::optional<ProvenanceTrail>{std::move(trail)};
    }
} // namespace kaarne::Storage

// ==========================================================================
// The forward trail "what did this decision
// cause". Phases alternate DB and git exactly as why_trail does: every
// query_rows call finalizes its statement before returning, so no statement
// or transaction is open while the injected runner runs git (the Mcp layer
// releases the dispatch mutex inside the runner). The commit cache's mutex
// is held only inside CommitHistoryCache's own methods.
// ==========================================================================
namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::string_view trim_line(std::string_view line)
        {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
            {
                line.remove_suffix(1);
            }
            while (!line.empty() && (line.front() == ' ' || line.front() == '\n' || line.front() == '\r'))
            {
                line.remove_prefix(1);
            }
            return line;
        }

        // git quotes a path holding unusual bytes ("a\tb"); the quotes are
        // dropped, escapes are left as they are (such a path then simply
        // matches nothing indexed -- file-level fallback).
        [[nodiscard]] std::string unquote_path(std::string_view path)
        {
            if (path.size() >= 2 && path.front() == '"' && path.back() == '"')
            {
                path = path.substr(1, path.size() - 2);
            }
            return std::string(path);
        }

        template <typename Fn>
        void for_each_line(std::string_view text, Fn&& fn)
        {
            std::size_t pos = 0;
            while (pos < text.size())
            {
                std::size_t eol = text.find('\n', pos);
                if (eol == std::string_view::npos)
                {
                    eol = text.size();
                }
                std::string_view line = text.substr(pos, eol - pos);
                if (!line.empty() && line.back() == '\r')
                {
                    line.remove_suffix(1);
                }
                fn(line);
                pos = eol + 1;
            }
        }

        [[nodiscard]] bool parse_int_prefix(std::string_view s, std::size_t& i, std::int64_t& out)
        {
            const std::size_t start = i;
            std::int64_t value = 0;
            while (i < s.size() && is_digit(s[i]) && i - start < 12)
            {
                value = value * 10 + (s[i] - '0');
                ++i;
            }
            out = value;
            return i > start;
        }

        // "#/wiki?repo=3&path=src%2Fa.cpp": the wiki's own address for a file.
        [[nodiscard]] std::string url_encode(std::string_view text)
        {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out;
            for (const char ch : text)
            {
                const auto c = static_cast<unsigned char>(ch);
                if (is_alnum(ch) || c == '-' || c == '_' || c == '.' || c == '~')
                {
                    out.push_back(ch);
                }
                else
                {
                    out.push_back('%');
                    out.push_back(kHex[c >> 4]);
                    out.push_back(kHex[c & 0x0F]);
                }
            }
            return out;
        }

        [[nodiscard]] std::vector<std::string> git_prefix_args()
        {
            return {"--no-optional-locks", "-c", "core.quotepath=false", "-c", "color.ui=false", "-c", "core.fsmonitor=false", "-c", "gc.auto=0"};
        }
    } // namespace

    CommitHistory parse_history_git_log(std::string_view output)
    {
        CommitHistory history;
        std::size_t pos = output.find('\x1e');
        while (pos != std::string_view::npos)
        {
            const std::size_t next = output.find('\x1e', pos + 1);
            const std::string_view record = output.substr(pos + 1, next == std::string_view::npos ? std::string_view::npos : next - pos - 1);
            pos = next;
            std::vector<std::string_view> fields;
            std::size_t f = 0;
            while (fields.size() < 4)
            {
                const std::size_t end = record.find('\x1f', f);
                if (end == std::string_view::npos)
                {
                    break;
                }
                fields.push_back(record.substr(f, end - f));
                f = end + 1;
            }
            if (fields.size() != 4 || fields[0].size() != 40 || !std::ranges::all_of(fields[0], is_hex))
            {
                continue;
            }
            HistoryCommit commit{.sha = lowered(fields[0]), .date = std::string(fields[1]), .subject = std::string(fields[2])};
            commit.refs = parse_commit_refs(fields[2], fields[3]);
            // After the format's last field: the --name-status block.
            for_each_line(record.substr(f), [&](std::string_view line) {
                const std::size_t tab = line.find('\t');
                if (line.empty() || tab == std::string_view::npos || tab == 0 || std::isupper(static_cast<unsigned char>(line.front())) == 0)
                {
                    return;
                }
                const std::size_t last_tab = line.rfind('\t'); // a rename/copy line lists old and new; the new one counts
                std::string path = unquote_path(line.substr(last_tab + 1));
                if (!path.empty())
                {
                    commit.files.emplace_back(line.front(), std::move(path));
                }
            });
            history.commits.push_back(std::move(commit));
        }
        for (std::size_t i = 0; i < history.commits.size(); ++i)
        {
            for (const auto& ref : history.commits[i].refs)
            {
                auto& indices = history.by_token[ref.token];
                if (indices.empty() || indices.back() != i)
                {
                    indices.push_back(i);
                }
            }
            for (const auto& file : history.commits[i].files)
            {
                history.newest_touch.try_emplace(file.second, i); // newest first: the first one wins
            }
        }
        return history;
    }

    std::unordered_map<std::string, CommitHunks> parse_show_hunks(std::string_view output)
    {
        std::unordered_map<std::string, CommitHunks> out;
        std::size_t pos = output.find('\x1e');
        while (pos != std::string_view::npos)
        {
            const std::size_t next = output.find('\x1e', pos + 1);
            const std::string_view record = output.substr(pos + 1, next == std::string_view::npos ? std::string_view::npos : next - pos - 1);
            pos = next;
            const std::size_t eol = record.find('\n');
            const std::string sha = lowered(trim_line(record.substr(0, eol)));
            if (sha.size() != 40 || !std::ranges::all_of(sha, is_hex))
            {
                continue;
            }
            CommitHunks& hunks = out[sha];
            if (eol == std::string_view::npos)
            {
                continue;
            }
            std::string current;
            bool after_minus_header = false;
            for_each_line(record.substr(eol + 1), [&](std::string_view line) {
                const bool minus_header = line.starts_with("--- ");
                if (line.starts_with("+") && !current.empty() && !(line.starts_with("+++ ") && after_minus_header))
                {
                    // An added line of the current file.
                    auto& added = hunks[current].added;
                    const std::string_view text = trim_line(line.substr(1));
                    if (text.size() >= 12 && added.size() < kMaxAddedLinesPerFile)
                    {
                        added.emplace_back(text);
                    }
                }
                else if (line.starts_with("+++ ") && after_minus_header)
                {
                    std::string path = unquote_path(line.substr(4));
                    current = path.starts_with("b/") ? path.substr(2) : std::string();
                }
                else if (line.starts_with("@@ -") && !current.empty())
                {
                    // "@@ -a[,b] +c[,d] @@": the new side, [c, c+d-1]; d == 0
                    // (a pure deletion) is the point just after line c.
                    const std::size_t plus = line.find(" +", 3);
                    std::size_t i = plus == std::string_view::npos ? line.size() : plus + 2;
                    std::int64_t first = 0;
                    std::int64_t count = 1;
                    if (parse_int_prefix(line, i, first))
                    {
                        if (i < line.size() && line[i] == ',')
                        {
                            ++i;
                            if (!parse_int_prefix(line, i, count))
                            {
                                count = 1;
                            }
                        }
                        const std::int64_t lo = std::max<std::int64_t>(1, first);
                        hunks[current].ranges.emplace_back(lo, count == 0 ? lo : first + count - 1);
                    }
                }
                after_minus_header = minus_header;
            });
        }
        return out;
    }

    CommitHistoryCache::CommitHistoryCache(std::size_t max_repos, std::size_t max_hunk_commits)
        : max_repos_(std::max<std::size_t>(1, max_repos)), max_hunk_commits_(std::max<std::size_t>(1, max_hunk_commits))
    {
    }

    std::shared_ptr<const CommitHistory> CommitHistoryCache::find(const std::string& checkout, const std::string& head_sha)
    {
        const std::scoped_lock lock(mutex_);
        const auto it = std::ranges::find_if(entries_, [&](const Entry& e) { return e.checkout == checkout; });
        if (it == entries_.end() || it->head_sha != head_sha)
        {
            return nullptr;
        }
        entries_.splice(entries_.begin(), entries_, it);
        ++hits_;
        return entries_.front().history;
    }

    void CommitHistoryCache::put(const std::string& checkout, const std::string& head_sha, std::shared_ptr<const CommitHistory> history)
    {
        const std::scoped_lock lock(mutex_);
        ++builds_;
        // One entry per checkout: a moved HEAD replaces the old history.
        std::erase_if(entries_, [&](const Entry& e) { return e.checkout == checkout; });
        entries_.push_front(Entry{.checkout = checkout, .head_sha = head_sha, .history = std::move(history)});
        while (entries_.size() > max_repos_)
        {
            entries_.pop_back(); // the least recently used checkout
        }
    }

    std::optional<CommitHunks> CommitHistoryCache::find_hunks(const std::string& checkout, const std::string& sha)
    {
        const std::scoped_lock lock(mutex_);
        const auto it = hunks_.find(checkout + "\n" + sha);
        if (it == hunks_.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    void CommitHistoryCache::put_hunks(const std::string& checkout, const std::string& sha, CommitHunks hunks)
    {
        const std::scoped_lock lock(mutex_);
        std::string key = checkout + "\n" + sha;
        if (hunks_.insert_or_assign(key, std::move(hunks)).second)
        {
            hunk_order_.push_back(std::move(key));
        }
        while (hunk_order_.size() > max_hunk_commits_)
        {
            hunks_.erase(hunk_order_.front()); // the oldest inserted first
            hunk_order_.pop_front();
        }
    }

    std::size_t CommitHistoryCache::size() const
    {
        const std::scoped_lock lock(mutex_);
        return entries_.size();
    }

    std::uint64_t CommitHistoryCache::builds() const
    {
        const std::scoped_lock lock(mutex_);
        return builds_;
    }

    std::uint64_t CommitHistoryCache::hits() const
    {
        const std::scoped_lock lock(mutex_);
        return hits_;
    }

    CommitHistoryCache& default_commit_history_cache()
    {
        static CommitHistoryCache cache;
        return cache;
    }

    namespace
    {
        // The full id of a `kind` row: exact, or the one row whose id starts
        // with a >= 8-hex prefix. Zero or several -> nullopt (never a guess).
        [[nodiscard]] std::expected<std::optional<std::string>, Error> resolve_caused_root_id(Database& db, const std::string& kind, const std::string& id)
        {
            std::string table = "memory";
            if (kind == "question" || kind == "task" || kind == "plan")
            {
                table = kind;
            }
            const std::string column = table + "_id";
            const std::string base = "SELECT " + column + " FROM " + table + " WHERE " + column;
            auto exact = query_rows(db, base + " = ?", {id}, 1);
            if (!exact)
            {
                return std::unexpected(exact.error());
            }
            if (!exact->empty())
            {
                return std::optional<std::string>(text_or(exact->front()[0]));
            }
            if (id.size() < 8 || id.size() > 32 || !std::ranges::all_of(id, is_hex))
            {
                return std::optional<std::string>{};
            }
            const std::string prefix = lowered(id);
            const std::string upper = prefix + "\x7f";
            auto rows = query_rows(db, base + " >= ? AND " + column + " < ? ORDER BY 1 LIMIT 2", {prefix, upper}, 1);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            if (rows->size() != 1)
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>(text_or(rows->front()[0]));
        }

        struct ScanRepo
        {
            std::int64_t repo_id = 0;
            std::string label;
            std::string root_path; // the repo's identity (path_is_stale's disambiguator)
            std::string local_root;
            std::string key; // normalized local_root: the cache key
            std::shared_ptr<const CommitHistory> history;
        };

        struct TaskPick
        {
            std::string task_id;
            int rank = 2;       // 0 stored link, 1 mentions, 2 same plan
            std::string target; // the motivated_by edge's dst ("" = no such edge)
            std::string source;
        };

        struct DrawnFile
        {
            std::size_t repo = 0;
            std::string path;
            std::string node;
            std::vector<std::size_t> commits; // history indices of the shown commits that touched it
        };

        struct CausedItem
        {
            std::string kind; // "plan" | "task"
            std::string id;
            std::string node;
            int cap = 0;
        };

        using CommitKey = std::pair<std::size_t, std::size_t>; // (index into repos, index into its history)
    } // namespace

    std::expected<std::optional<ProvenanceTrail>, Error> caused_trail(Database& db, const CausedQuery& query,
        std::optional<std::int64_t> viewer_principal_id, const TrailCaps& caps, const TrailGitRunner& run_git, CommitHistoryCache* cache)
    {
        if (query.kind != "question" && query.kind != "memory" && query.kind != "task" && query.kind != "plan")
        {
            return std::unexpected(Error{.code = 0, .message = "caused_trail: kind must be question, memory, task or plan, not `" + query.kind + "`"});
        }
        CommitHistoryCache& history_cache = cache != nullptr ? *cache : default_commit_history_cache();

        // ---- Phase A (DB): the root, its rulings, plan, tasks, sessions. ----
        std::optional<std::unordered_set<std::int64_t>> visible_repos;
        if (viewer_principal_id)
        {
            auto visible = visible_repo_ids(db, *viewer_principal_id);
            if (!visible)
            {
                return std::unexpected(visible.error());
            }
            visible_repos = std::move(*visible);
        }
        auto resolved = resolve_caused_root_id(db, query.kind, query.id);
        if (!resolved)
        {
            return std::unexpected(resolved.error());
        }
        if (!*resolved)
        {
            return std::optional<ProvenanceTrail>{};
        }
        const std::string root_id = **resolved;

        ProvenanceTrail trail;
        trail.direction = "caused";
        trail.root_kind = query.kind;
        trail.root_id = root_id;
        TrailBuilder builder(db, viewer_principal_id, visible_repos, caps, trail, std::string(), std::string());
        builder.set_draw_plan_questions(query.kind == "plan");
        builder.set_include_worked_in(false);

        std::string root_node;
        std::string question_id; // the anchor question, if any
        std::string anchor_plan; // its own citing commits count too
        bool motivated = false;  // question/ruling flow: tasks get a motivated_by edge
        std::optional<std::int64_t> root_workspace;
        std::vector<std::pair<std::string, std::string>> anchor_memories; // memory id, its node

        if (query.kind == "memory")
        {
            auto rows = query_rows(db, "SELECT memory_id, title, superseded_by, visibility, author_id, workspace_id FROM memory WHERE memory_id = ?",
                {root_id}, 6);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            if (rows->empty())
            {
                return std::optional<ProvenanceTrail>{};
            }
            const SqlRow row = rows->front();
            auto visible = builder.memory_visible(row[3], row[4], row[5]);
            if (!visible)
            {
                return std::unexpected(visible.error());
            }
            if (!*visible)
            {
                return std::optional<ProvenanceTrail>{};
            }
            root_workspace = opt_int(row[5]);
            auto producer = query_rows(db,
                "SELECT owner_kind, owner_id FROM work_link WHERE target_kind = 'memory' AND target_id = ? AND relation = 'produced' "
                "AND owner_kind IN ('question', 'plan') ORDER BY owner_kind DESC, owner_id LIMIT 1",
                {root_id}, 2);
            if (!producer)
            {
                return std::unexpected(producer.error());
            }
            std::string node_kind = "memory";
            if (!producer->empty() && text_or(producer->front()[0]) == "question")
            {
                question_id = text_or(producer->front()[1]);
                node_kind = "ruling";
                motivated = true;
            }
            else if (!producer->empty())
            {
                anchor_plan = text_or(producer->front()[1]); // a "Plan shipped" decision: forward from its plan
                node_kind = "result";
            }
            else
            {
                motivated = true; // a plain decision: the tasks that link it
            }
            const bool superseded = row[2].has_value();
            root_node = "memory:" + root_id;
            trail.root_kind = node_kind;
            std::optional<std::string> status;
            if (superseded)
            {
                status = "superseded";
            }
            else if (node_kind == "result")
            {
                status = "shipped";
            }
            builder.add_node(TrailNode{.id = root_node,
                .kind = node_kind,
                .title = text_or(row[1]),
                .subtitle = "memory " + short_id(root_id) + (superseded ? " · superseded" : ""),
                .status = status});
            anchor_memories.emplace_back(root_id, root_node);
        }
        else if (query.kind == "question")
        {
            question_id = root_id;
            motivated = true;
        }

        std::string question_node;
        if (!question_id.empty())
        {
            auto qrow = query_rows(db, "SELECT COALESCE(plan_id, ''), workspace_id FROM question WHERE question_id = ?", {question_id}, 2);
            if (!qrow)
            {
                return std::unexpected(qrow.error());
            }
            auto added = builder.add_question(question_id); // draws its plan and rulings; "" = invisible
            if (!added)
            {
                return std::unexpected(added.error());
            }
            question_node = *added;
            if (query.kind == "question")
            {
                if (question_node.empty() || qrow->empty())
                {
                    return std::optional<ProvenanceTrail>{};
                }
                root_node = question_node;
                root_workspace = opt_int(qrow->front()[1]);
            }
            if (!question_node.empty() && !qrow->empty())
            {
                anchor_plan = text_or(qrow->front()[0]);
                auto rulings = query_rows(db,
                    "SELECT target_id FROM work_link WHERE owner_kind = 'question' AND owner_id = ? AND target_kind = 'memory' "
                    "AND relation = 'produced' ORDER BY target_id",
                    {question_id}, 1);
                if (!rulings)
                {
                    return std::unexpected(rulings.error());
                }
                for (const auto& r : *rulings)
                {
                    const std::string memory_id = text_or(r[0]);
                    if (memory_id != root_id && builder.has_node("memory:" + memory_id))
                    {
                        anchor_memories.emplace_back(memory_id, "memory:" + memory_id);
                    }
                }
            }
        }
        else if (query.kind == "task")
        {
            auto trow = query_rows(db, "SELECT workspace_id FROM task WHERE task_id = ?", {root_id}, 1);
            if (!trow)
            {
                return std::unexpected(trow.error());
            }
            auto added = builder.add_task(root_id);
            if (!added)
            {
                return std::unexpected(added.error());
            }
            if (added->empty() || trow->empty())
            {
                return std::optional<ProvenanceTrail>{};
            }
            root_node = *added;
            root_workspace = opt_int(trow->front()[0]);
        }
        else if (query.kind == "plan")
        {
            auto prow = query_rows(db, "SELECT workspace_id FROM plan WHERE plan_id = ?", {root_id}, 1);
            if (!prow)
            {
                return std::unexpected(prow.error());
            }
            auto added = builder.add_plan(root_id);
            if (!added)
            {
                return std::unexpected(added.error());
            }
            if (added->empty() || prow->empty())
            {
                return std::optional<ProvenanceTrail>{};
            }
            root_node = *added;
            root_workspace = opt_int(prow->front()[0]);
            anchor_plan = root_id;
        }
        if (!anchor_plan.empty())
        {
            auto added = builder.add_plan(anchor_plan); // already drawn for a question/plan root; "" = invisible
            if (!added)
            {
                return std::unexpected(added.error());
            }
            if (added->empty())
            {
                anchor_plan.clear();
            }
        }

        // Tasks: those that link the question or a ruling (stored), then the
        // plan's tasks naming one of their 8-hex ids (derived: mentions),
        // then the rest of the plan (derived: same plan).
        std::vector<TaskPick> picks;
        std::unordered_set<std::string> picked;
        if (query.kind == "task")
        {
            picks.push_back(TaskPick{.task_id = root_id});
        }
        else
        {
            if (motivated)
            {
                std::vector<std::tuple<std::string, std::string, std::string>> anchors; // target_kind, target_id, node
                if (!question_node.empty())
                {
                    anchors.emplace_back("question", question_id, question_node);
                }
                for (const auto& [memory_id, node] : anchor_memories)
                {
                    anchors.emplace_back("memory", memory_id, node);
                }
                for (const auto& [target_kind, target_id, node] : anchors)
                {
                    auto links = query_rows(db,
                        "SELECT owner_id, relation FROM work_link WHERE owner_kind = 'task' AND target_kind = ? AND target_id = ? ORDER BY owner_id, relation",
                        {target_kind, target_id}, 2);
                    if (!links)
                    {
                        return std::unexpected(links.error());
                    }
                    for (const auto& link : *links)
                    {
                        const std::string task_id = text_or(link[0]);
                        if (picked.insert(task_id).second)
                        {
                            picks.push_back(TaskPick{.task_id = task_id, .rank = 0, .target = node, .source = "work_link " + text_or(link[1])});
                        }
                    }
                }
            }
            if (!anchor_plan.empty())
            {
                auto tasks = query_rows(db,
                    "SELECT task_id, title, COALESCE(body, '') FROM task WHERE plan_id = ? ORDER BY ordinal IS NULL, ordinal, created_at, task_id",
                    {anchor_plan}, 3);
                if (!tasks)
                {
                    return std::unexpected(tasks.error());
                }
                std::vector<std::pair<std::string, std::string>> mentionable; // 8-hex id, its node
                if (motivated)
                {
                    if (!question_node.empty())
                    {
                        mentionable.emplace_back(short_id(question_id), question_node);
                    }
                    for (const auto& [memory_id, node] : anchor_memories)
                    {
                        mentionable.emplace_back(short_id(memory_id), node);
                    }
                }
                for (const auto& row : *tasks)
                {
                    const std::string task_id = text_or(row[0]);
                    if (!picked.insert(task_id).second)
                    {
                        continue;
                    }
                    TaskPick pick{.task_id = task_id, .rank = 2};
                    if (motivated)
                    {
                        pick.target = question_node.empty() ? root_node : question_node;
                        pick.source = "same plan";
                        const std::string text = text_or(row[1]) + "\n" + text_or(row[2]);
                        for (const auto& [prefix, node] : mentionable)
                        {
                            if (prefix.size() == 8 && contains_nocase(text, prefix))
                            {
                                pick.rank = 1;
                                pick.target = node;
                                pick.source = "mentions " + prefix;
                                break;
                            }
                        }
                    }
                    picks.push_back(std::move(pick));
                }
            }
        }
        std::ranges::stable_sort(picks, [](const TaskPick& a, const TaskPick& b) { return a.rank < b.rank; });
        std::vector<std::pair<std::string, std::string>> shown_tasks; // task id, its node
        for (const auto& pick : picks)
        {
            if (static_cast<int>(shown_tasks.size()) >= caps.tasks && pick.task_id != root_id)
            {
                auto visible = builder.task_visible(pick.task_id);
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                if (*visible)
                {
                    builder.count_truncated("task", 1);
                }
                continue;
            }
            auto node = builder.add_task(pick.task_id);
            if (!node)
            {
                return std::unexpected(node.error());
            }
            if (node->empty())
            {
                continue;
            }
            shown_tasks.emplace_back(pick.task_id, *node);
            if (!pick.target.empty() && pick.target != *node)
            {
                builder.add_edge(*node, pick.target, "motivated_by", pick.rank == 0 ? "stored" : "derived", pick.source);
            }
        }

        // The checkouts to scan: the work items' own repos, then the root's
        // workspace's repos, then repos in no workspace -- visible ones with
        // a local checkout only.
        std::vector<std::int64_t> item_repos;
        {
            std::vector<std::pair<std::string, std::string>> owners;
            if (!anchor_plan.empty())
            {
                owners.emplace_back("plan", anchor_plan);
            }
            for (const auto& [task_id, node] : shown_tasks)
            {
                owners.emplace_back("task", task_id);
            }
            for (const auto& [kind, id] : owners)
            {
                auto rows = query_rows(db,
                    kind == "plan" ? "SELECT repo_id FROM plan WHERE plan_id = ? AND repo_id IS NOT NULL"
                                   : "SELECT repo_id FROM task WHERE task_id = ? AND repo_id IS NOT NULL",
                    {id}, 1);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                for (const auto& r : *rows)
                {
                    const std::int64_t repo_id = int_or(r[0]);
                    if (std::ranges::find(item_repos, repo_id) == item_repos.end())
                    {
                        item_repos.push_back(repo_id);
                    }
                }
            }
        }
        auto repo_rows = query_rows(db,
            "SELECT repo_id, root_path, COALESCE(label, ''), local_root, workspace_id FROM repo WHERE local_root IS NOT NULL AND local_root <> '' "
            "ORDER BY repo_id",
            {}, 5);
        if (!repo_rows)
        {
            return std::unexpected(repo_rows.error());
        }
        std::vector<std::pair<std::size_t, ScanRepo>> ranked_repos;
        for (const auto& row : *repo_rows)
        {
            const std::int64_t repo_id = int_or(row[0]);
            if (!builder.repo_visible(repo_id))
            {
                continue;
            }
            const auto workspace = opt_int(row[4]);
            std::size_t rank = 0;
            if (const auto it = std::ranges::find(item_repos, repo_id); it != item_repos.end())
            {
                rank = static_cast<std::size_t>(it - item_repos.begin());
            }
            else if (workspace && root_workspace && *workspace == *root_workspace)
            {
                rank = 1000000;
            }
            else if (!workspace)
            {
                rank = 2000000;
            }
            else
            {
                continue;
            }
            const std::string label = text_or(row[2]);
            ranked_repos.emplace_back(rank, ScanRepo{.repo_id = repo_id,
                                                .label = label.empty() ? text_or(row[1]) : label,
                                                .root_path = text_or(row[1]),
                                                .local_root = text_or(row[3]),
                                                .key = normalize_path(text_or(row[3]))});
        }
        std::ranges::stable_sort(ranked_repos, [](const auto& a, const auto& b) { return a.first < b.first; });

        // ---- Phase B (no DB): per checkout `rev-parse HEAD`; `log` on a miss.
        const std::string not_read = ": commits were not read, the trail shows stored links only";
        std::vector<ScanRepo> repos; // the ones whose history was read
        int candidates = 0;
        int skipped_for_cap = 0;
        bool git_missing_warned = false;
        for (auto& ranked : ranked_repos)
        {
            ScanRepo& repo = ranked.second;
            const std::filesystem::path checkout = path_from_utf8(repo.local_root);
            std::error_code ec;
            if (!std::filesystem::is_directory(checkout, ec))
            {
                trail.warnings.push_back("the local checkout `" + repo.local_root + "` of repo `" + repo.label + "` is missing" + not_read);
                continue;
            }
            if (!std::filesystem::exists(checkout / ".git", ec))
            {
                continue; // not a git repository: it has no commits to read
            }
            if (candidates >= caps.repos)
            {
                ++skipped_for_cap;
                continue;
            }
            ++candidates;
            if (!run_git)
            {
                if (!git_missing_warned)
                {
                    trail.warnings.push_back("git is not available here" + not_read);
                    git_missing_warned = true;
                }
                continue;
            }
            std::vector<std::string> head_args = git_prefix_args();
            head_args.insert(head_args.end(), {"rev-parse", "--verify", "HEAD"});
            auto head = run_git(checkout, head_args, caps.git_timeout_ms);
            if (!head)
            {
                trail.warnings.push_back("git could not run in `" + repo.local_root + "` (" + head.error().message + ")" + not_read);
                continue;
            }
            const std::string head_sha = lowered(trim_line(head->second));
            if (head->first != 0 || head_sha.size() != 40 || !std::ranges::all_of(head_sha, is_hex))
            {
                trail.warnings.push_back("`git rev-parse HEAD` failed in `" + repo.local_root + "` (exit " + std::to_string(head->first) +
                    "): " + tail_text(head->second) + not_read);
                continue;
            }
            repo.history = history_cache.find(repo.key, head_sha);
            if (!repo.history)
            {
                const int scan = std::max(1, caps.history_scan);
                std::vector<std::string> log_args = git_prefix_args();
                log_args.insert(log_args.end(), {"log", "--no-color", "--no-renames", "--date=short", "-n", std::to_string(scan), "--name-status",
                                                    "--format=" + std::string(kTrailGitFormat), head_sha});
                auto log = run_git(checkout, log_args, caps.git_timeout_ms);
                if (!log)
                {
                    trail.warnings.push_back("git could not run in `" + repo.local_root + "` (" + log.error().message + ")" + not_read);
                    continue;
                }
                if (log->first != 0)
                {
                    trail.warnings.push_back("`git log --name-status` failed in `" + repo.local_root + "` (exit " + std::to_string(log->first) +
                        "): " + tail_text(log->second) + not_read);
                    continue;
                }
                auto parsed = std::make_shared<CommitHistory>(parse_history_git_log(log->second));
                parsed->scan_capped = static_cast<int>(parsed->commits.size()) >= scan;
                repo.history = parsed;
                history_cache.put(repo.key, head_sha, repo.history);
            }
            if (repo.history->scan_capped)
            {
                trail.warnings.push_back("history scan of repo `" + repo.label + "` stopped at " + std::to_string(repo.history->commits.size()) +
                    " commits; older ones are not counted");
            }
            repos.push_back(repo);
        }
        if (skipped_for_cap > 0)
        {
            trail.warnings.push_back(
                std::to_string(skipped_for_cap) + " more repo checkout(s) were not scanned (cap " + std::to_string(caps.repos) + ")");
        }
        if (candidates == 0 && trail.warnings.empty())
        {
            trail.warnings.push_back("no local git checkout for this work's repos" + not_read);
        }

        // ---- Phase C (DB): commits citing the anchor plan or a shown task. --
        std::vector<CausedItem> items;
        if (!anchor_plan.empty())
        {
            items.push_back(CausedItem{.kind = "plan", .id = anchor_plan, .node = "plan:" + anchor_plan, .cap = caps.commits_per_plan});
        }
        for (const auto& [task_id, node] : shown_tasks)
        {
            items.push_back(CausedItem{.kind = "task", .id = task_id, .node = node, .cap = caps.commits_per_task});
        }
        std::map<std::string, std::optional<WorkIdPrefixHit>> resolved_refs; // "<kind>\n<token>" -> its one work item
        std::set<CommitKey> matched_all;
        std::vector<CommitKey> shown_commits; // in draw order
        std::set<CommitKey> shown_set;
        const auto commit_node_of = [&](const CommitKey& key) { return "commit:" + short_id(repos[key.first].history->commits[key.second].sha); };
        for (const auto& item : items)
        {
            std::vector<std::string> tokens;
            for (std::size_t n = 8; n <= std::min<std::size_t>(32, item.id.size()); ++n)
            {
                tokens.push_back(lowered(std::string_view(item.id).substr(0, n)));
            }
            if (item.kind == "plan")
            {
                if (std::string ordinal = plan_ordinal(builder.plan_title(item.id)); !ordinal.empty())
                {
                    tokens.push_back(std::move(ordinal));
                }
            }
            std::map<CommitKey, std::string> matched; // -> the strongest ref's source (a trailer wins)
            for (std::size_t r = 0; r < repos.size(); ++r)
            {
                const CommitHistory& history = *repos[r].history;
                for (const auto& token : tokens)
                {
                    const auto found = history.by_token.find(token);
                    if (found == history.by_token.end())
                    {
                        continue;
                    }
                    for (const std::size_t index : found->second)
                    {
                        const HistoryCommit& commit = history.commits[index];
                        for (const auto& ref : commit.refs)
                        {
                            if (ref.token != token)
                            {
                                continue;
                            }
                            const std::string memo_key = std::string(to_string(ref.kind)) + "\n" + ref.token;
                            auto memo = resolved_refs.find(memo_key);
                            if (memo == resolved_refs.end())
                            {
                                auto hit = resolve_commit_ref(db, ref, commit.sha, trail.warnings);
                                if (!hit)
                                {
                                    return std::unexpected(hit.error());
                                }
                                memo = resolved_refs.emplace(memo_key, *hit).first;
                            }
                            if (!memo->second || memo->second->kind != item.kind || memo->second->id != item.id)
                            {
                                continue;
                            }
                            const std::string source = ref.source == CommitRefSource::Trailer ? "commit trailer" : "commit subject";
                            auto [it, inserted] = matched.try_emplace(CommitKey{r, index}, source);
                            if (!inserted && ref.source == CommitRefSource::Trailer)
                            {
                                it->second = source;
                            }
                        }
                    }
                }
            }
            // Newest first within a repo (history order); over the cap: the
            // newest cap-1 plus always the oldest (the commit that began it).
            std::vector<CommitKey> ordered;
            for (const auto& [key, source] : matched)
            {
                ordered.push_back(key);
                matched_all.insert(key);
            }
            std::set<CommitKey> kept;
            const auto cap = static_cast<std::size_t>(std::max(0, item.cap));
            if (ordered.size() <= cap)
            {
                kept.insert(ordered.begin(), ordered.end());
            }
            else if (cap > 0)
            {
                kept.insert(ordered.begin(), ordered.begin() + static_cast<std::ptrdiff_t>(cap - 1));
                kept.insert(ordered.back());
            }
            for (const auto& key : ordered)
            {
                const bool drawn = shown_set.contains(key);
                if (!drawn && (!kept.contains(key) || static_cast<int>(shown_commits.size()) >= caps.commits))
                {
                    continue;
                }
                if (!drawn)
                {
                    const HistoryCommit& commit = repos[key.first].history->commits[key.second];
                    std::string subtitle = short_id(commit.sha) + " · " + commit.date;
                    if (repos.size() > 1)
                    {
                        subtitle += " · " + repos[key.first].label;
                    }
                    builder.add_node(TrailNode{.id = commit_node_of(key), .kind = "commit", .title = commit.subject, .subtitle = subtitle});
                    shown_commits.push_back(key);
                    shown_set.insert(key);
                }
                builder.add_edge(commit_node_of(key), item.node, "for", "derived", matched.at(key));
            }
        }
        trail.truncated["commit"] = static_cast<std::int64_t>(matched_all.size() - shown_set.size());

        // Files the shown commits touched: the first files_per_commit of each
        // (name-status order), at most caps.files in all.
        std::vector<DrawnFile> files;
        std::map<std::pair<std::size_t, std::string>, std::size_t> file_index;
        std::set<std::pair<std::size_t, std::string>> touched_all;
        for (const auto& key : shown_commits)
        {
            const auto [r, i] = key;
            const HistoryCommit& commit = repos[r].history->commits[i];
            int taken = 0;
            for (const auto& [letter, path] : commit.files)
            {
                touched_all.insert({r, path});
                if (taken >= caps.files_per_commit)
                {
                    continue;
                }
                auto found = file_index.find({r, path});
                if (found == file_index.end())
                {
                    if (static_cast<int>(files.size()) >= caps.files)
                    {
                        continue;
                    }
                    const CommitHistory& history = *repos[r].history;
                    bool deleted = false;
                    if (const auto newest = history.newest_touch.find(path); newest != history.newest_touch.end())
                    {
                        for (const auto& [l, p] : history.commits[newest->second].files)
                        {
                            if (p == path)
                            {
                                deleted = l == 'D';
                            }
                        }
                    }
                    const std::string node_id = "file:" + std::to_string(repos[r].repo_id) + ":" + path;
                    builder.add_node(TrailNode{.id = node_id,
                        .kind = "file",
                        .title = path,
                        .subtitle = repos[r].label + (deleted ? " · deleted since" : ""),
                        .status = deleted ? std::optional<std::string>("deleted") : std::nullopt,
                        .href = "#/wiki?repo=" + std::to_string(repos[r].repo_id) + "&path=" + url_encode(path)});
                    found = file_index.emplace(std::pair{r, path}, files.size()).first;
                    files.push_back(DrawnFile{.repo = r, .path = path, .node = node_id});
                }
                ++taken;
                files[found->second].commits.push_back(i);
                builder.add_edge(commit_node_of(key), files[found->second].node, "touches", "derived", std::string("git log --name-status: ") + letter);
            }
        }
        trail.truncated["file"] = static_cast<std::int64_t>(touched_all.size() - files.size());

        // ---- Phase D (no DB): hunks of the shown commits -- one `git show
        // -U0` per repo for the shas not cached yet, limited to each commit's
        // first files_per_commit paths (the same set on every call).
        std::map<CommitKey, CommitHunks> hunks;
        bool hunks_missing = false;
        for (std::size_t r = 0; r < repos.size(); ++r)
        {
            std::vector<std::string> shas;
            std::set<std::string> paths;
            for (const auto& key : shown_commits)
            {
                if (key.first != r)
                {
                    continue;
                }
                const HistoryCommit& commit = repos[r].history->commits[key.second];
                if (auto cached = history_cache.find_hunks(repos[r].key, commit.sha))
                {
                    hunks[key] = std::move(*cached);
                    continue;
                }
                shas.push_back(commit.sha);
                for (std::size_t f = 0; f < commit.files.size() && static_cast<int>(f) < caps.files_per_commit; ++f)
                {
                    paths.insert(commit.files[f].second);
                }
            }
            if (shas.empty())
            {
                continue;
            }
            std::unordered_map<std::string, CommitHunks> parsed;
            if (!paths.empty())
            {
                if (!run_git)
                {
                    hunks_missing = true;
                    continue;
                }
                std::vector<std::string> show_args = git_prefix_args();
                show_args.insert(show_args.end(), {"show", "--no-color", "--no-ext-diff", "--no-renames", "-U0", "--format=%x1e%H"});
                show_args.insert(show_args.end(), shas.begin(), shas.end());
                show_args.emplace_back("--");
                show_args.insert(show_args.end(), paths.begin(), paths.end());
                auto shown = run_git(path_from_utf8(repos[r].local_root), show_args, caps.git_timeout_ms);
                if (!shown || shown->first != 0)
                {
                    hunks_missing = true;
                    continue;
                }
                parsed = parse_show_hunks(shown->second);
            }
            for (const auto& key : shown_commits)
            {
                const std::string& sha = repos[r].history->commits[key.second].sha;
                if (key.first != r || std::ranges::find(shas, sha) == shas.end())
                {
                    continue;
                }
                CommitHunks commit_hunks = parsed.contains(sha) ? parsed.at(sha) : CommitHunks{};
                history_cache.put_hunks(repos[r].key, sha, commit_hunks);
                hunks[key] = std::move(commit_hunks);
            }
        }
        if (hunks_missing)
        {
            trail.warnings.push_back("`git show -U0` failed: some files are shown without the symbols their commits changed");
        }

        // ---- Phase E (DB): symbols now in those files that the hunks
        // overlap, results on the commits, each plan's "Plan shipped". -----
        int symbols_drawn = 0;
        trail.truncated["symbol"] = 0;
        for (const auto& file : files)
        {
            const ScanRepo& repo = repos[file.repo];
            const std::string absolute = normalize_path(utf8_string(path_from_utf8(repo.local_root) / path_from_utf8(file.path)));
            auto rows = query_rows(db,
                std::string(kSymbolSelect) + "WHERE f.repo_id = ? AND sc.path IN (?, ?) ORDER BY sc.start_line, sc.symbol_id",
                {repo.repo_id, file.path, absolute}, kSymbolColumnCount);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            if (rows->empty())
            {
                continue; // not indexed: the file node is the finest grain
            }
            std::vector<TrailSymbol> symbols;
            for (const auto& row : *rows)
            {
                symbols.push_back(to_symbol(row));
            }
            bool stale = false;
            if (auto verdict = path_is_stale(db, symbols.front().path, repo.root_path); verdict && verdict->has_value())
            {
                stale = **verdict;
            }
            const CommitHistory& history = *repo.history;
            const auto newest = history.newest_touch.find(file.path);
            // Today's indexed text of the file, line -> its number, for lines
            // that occur exactly once (read lazily: only an older commit
            // needs it). The symbols' line numbers come from this same text.
            std::optional<std::unordered_map<std::string, std::int64_t>> unique_lines;
            const auto load_unique_lines = [&]() -> std::expected<void, Error> {
                unique_lines.emplace();
                auto content = read_file_content(db, repo.repo_id, symbols.front().path);
                if (!content)
                {
                    return std::unexpected(content.error());
                }
                if (!*content || !(*content)->content_stored)
                {
                    return {};
                }
                std::unordered_map<std::string, std::int64_t> seen; // -1 = more than once
                std::int64_t number = 0;
                for_each_line((*content)->content, [&](std::string_view line) {
                    ++number;
                    const std::string_view text = trim_line(line);
                    if (text.size() < 12)
                    {
                        return;
                    }
                    auto [it, inserted] = seen.try_emplace(std::string(text), number);
                    if (!inserted)
                    {
                        it->second = -1;
                    }
                });
                for (auto& [text, at] : seen)
                {
                    if (at > 0)
                    {
                        unique_lines->emplace(text, at);
                    }
                }
                return {};
            };
            // (symbol index, history index, how many of the commit's lines it holds)
            std::vector<std::tuple<std::size_t, std::size_t, std::size_t>> changed;
            std::map<std::pair<std::size_t, std::size_t>, bool> tracked; // (symbol, commit) -> found via the added lines
            for (const std::size_t ci : file.commits)
            {
                const auto h = hunks.find(CommitKey{file.repo, ci});
                if (h == hunks.end())
                {
                    continue;
                }
                const auto file_hunks = h->second.find(file.path);
                if (file_hunks == h->second.end())
                {
                    continue;
                }
                // The newest commit to touch the file (index fresh): its
                // hunk lines ARE today's lines. An older one: find its added
                // lines in today's text; none found -> file level only.
                const bool current = newest != history.newest_touch.end() && newest->second == ci && !stale;
                std::vector<std::pair<std::int64_t, std::int64_t>> today = file_hunks->second.ranges;
                if (!current)
                {
                    if (!unique_lines)
                    {
                        if (auto loaded = load_unique_lines(); !loaded)
                        {
                            return std::unexpected(loaded.error());
                        }
                    }
                    today.clear();
                    for (const auto& text : file_hunks->second.added)
                    {
                        if (const auto at = unique_lines->find(text); at != unique_lines->end())
                        {
                            today.emplace_back(at->second, at->second);
                        }
                    }
                }
                std::vector<std::size_t> overlapping;
                std::map<std::size_t, std::size_t> weight;
                for (std::size_t s = 0; s < symbols.size(); ++s)
                {
                    const auto hits = static_cast<std::size_t>(std::ranges::count_if(today, [&](const auto& range) {
                        return symbols[s].start_line <= range.second && symbols[s].end_line >= range.first;
                    }));
                    if (hits > 0)
                    {
                        overlapping.push_back(s);
                        weight[s] = hits;
                    }
                }
                // Innermost only: a namespace or class around another
                // overlapping symbol is not "the code this commit changed".
                for (const std::size_t s : overlapping)
                {
                    const bool holds_another = std::ranges::any_of(overlapping, [&](std::size_t t) {
                        return t != s && symbols[s].start_line <= symbols[t].start_line && symbols[t].end_line <= symbols[s].end_line &&
                            (symbols[t].end_line - symbols[t].start_line) < (symbols[s].end_line - symbols[s].start_line);
                    });
                    if (!holds_another)
                    {
                        changed.emplace_back(s, ci, weight[s]);
                        tracked[{s, ci}] = !current;
                    }
                }
            }
            // The symbols holding most of the changed lines first.
            std::map<std::size_t, std::size_t> total_weight;
            for (const auto& [s, ci, w] : changed)
            {
                total_weight[s] += w;
            }
            std::vector<std::size_t> wanted;
            for (const auto& [s, w] : total_weight)
            {
                wanted.push_back(s);
            }
            std::ranges::stable_sort(wanted, [&](std::size_t a, std::size_t b) { return total_weight[a] > total_weight[b]; });
            std::set<std::size_t> kept;
            for (const std::size_t s : wanted)
            {
                if (static_cast<int>(kept.size()) >= caps.symbols_per_file || symbols_drawn >= caps.symbols)
                {
                    builder.count_truncated("symbol", 1);
                    continue;
                }
                kept.insert(s);
                ++symbols_drawn;
                const TrailSymbol& symbol = symbols[s];
                const std::string node_id = "symbol:" + symbol.symbol_id;
                builder.add_node(TrailNode{.id = node_id,
                    .kind = "symbol",
                    .title = symbol.name,
                    .subtitle = file.path + ":" + std::to_string(symbol.start_line) + "-" + std::to_string(symbol.end_line),
                    .href = "#/wiki?repo=" + std::to_string(repo.repo_id) + "&path=" + url_encode(file.path) + "&trail=" + url_encode(symbol.symbol_id),
                    .stale = stale});
                builder.add_edge(file.node, node_id, "contains", "stored", "symbol_current");
            }
            for (const auto& [s, ci, w] : changed)
            {
                if (!kept.contains(s))
                {
                    continue;
                }
                // The hunk's own lines are today's only for the newest commit
                // to touch the file (derived); an older commit's lines were
                // found by their text in today's file (a heuristic).
                const bool by_text = tracked[{s, ci}];
                builder.add_edge(commit_node_of(CommitKey{file.repo, ci}), "symbol:" + symbols[s].symbol_id, "changed", by_text ? "heuristic" : "derived",
                    by_text ? "git show -U0: its added lines found in today's file" : "git show -U0 hunks");
            }
        }

        for (const auto& key : shown_commits)
        {
            if (auto results = add_commit_results(db, builder, caps, repos[key.first].history->commits[key.second].sha, commit_node_of(key)); !results)
            {
                return std::unexpected(results.error());
            }
        }

        std::vector<std::string> plan_ids;
        for (const auto& node : trail.nodes)
        {
            if (node.kind == "plan")
            {
                plan_ids.push_back(node.id.substr(5));
            }
        }
        for (const auto& plan_id : plan_ids)
        {
            auto rows = query_rows(db,
                "SELECT m.memory_id, m.title, COALESCE(m.created_at, ''), m.visibility, m.author_id, m.workspace_id FROM work_link wl "
                "JOIN memory m ON m.memory_id = wl.target_id WHERE wl.owner_kind = 'plan' AND wl.owner_id = ? AND wl.target_kind = 'memory' "
                "AND wl.relation = 'produced' AND m.title LIKE 'Plan shipped:%' ORDER BY m.created_at DESC, m.memory_id LIMIT 1",
                {plan_id}, 6);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            for (const auto& row : *rows)
            {
                auto visible = builder.memory_visible(row[3], row[4], row[5]);
                if (!visible)
                {
                    return std::unexpected(visible.error());
                }
                if (!*visible)
                {
                    continue;
                }
                const std::string memory_id = text_or(row[0]);
                const std::string node_id = "memory:" + memory_id;
                const std::string created = text_or(row[2]);
                builder.add_node(TrailNode{.id = node_id,
                    .kind = "result",
                    .title = text_or(row[1]),
                    .subtitle = "memory " + short_id(memory_id) + (created.empty() ? std::string() : " · " + created.substr(0, 10)),
                    .status = "shipped"});
                builder.add_edge("plan:" + plan_id, node_id, "shipped", "stored", "produced link");
            }
        }

        // A drawn ruling that replaced another drawn ruling.
        std::vector<std::string> ruling_nodes;
        for (const auto& node : trail.nodes)
        {
            if (node.kind == "ruling" && node.id.starts_with("memory:"))
            {
                ruling_nodes.push_back(node.id);
            }
        }
        for (const auto& node_id : ruling_nodes)
        {
            auto rows = query_rows(db, "SELECT superseded_by FROM memory WHERE memory_id = ? AND superseded_by IS NOT NULL", {node_id.substr(7)}, 1);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            for (const auto& row : *rows)
            {
                const std::string newer = "memory:" + text_or(row[0]);
                if (builder.has_node(newer))
                {
                    builder.add_edge(newer, node_id, "replaced", "stored", "memory.superseded_by");
                }
            }
        }

        // The root first: a client that cannot match root.kind to the node
        // (a ruling root is node "memory:<id>") still finds it at [0].
        if (const auto it = std::ranges::find_if(trail.nodes, [&](const TrailNode& n) { return n.id == root_node; }); it != trail.nodes.end())
        {
            std::rotate(trail.nodes.begin(), it, it + 1);
        }
        for (const char* kind : {"task", "commit", "file", "symbol", "question", "ruling", "session", "gate", "build"})
        {
            trail.truncated.try_emplace(kind, 0);
        }
        return std::optional<ProvenanceTrail>{std::move(trail)};
    }
} // namespace kaarne::Storage

// ==========================================================================
// The code-tree work overlay. Same phase
// discipline as caused_trail: DB reads finalize their statements before the
// injected git runner runs, and the commit cache is caused_trail's.
// ==========================================================================

namespace kaarne::Storage
{
    namespace
    {
        // What one commit cites, after resolving and filtering by visibility.
        struct OverlayCite
        {
            std::vector<std::string> tasks;
            std::vector<std::string> plans; // cited directly, or the plan of a cited task
            std::string last_kind;          // "task" if it cites one, else "plan"
            std::string last_id;
            [[nodiscard]] bool empty() const
            {
                return tasks.empty() && plans.empty();
            }
        };

        struct OverlayTaskInfo
        {
            bool visible = false;
            std::string plan_id;
            std::string title;
        };

        struct OverlayPlanInfo
        {
            bool visible = false;
            std::string title;
            std::optional<std::vector<std::string>> rulings; // loaded lazily
        };

        struct OverlayFileAcc
        {
            bool alive = true;
            std::vector<std::size_t> commits; // history indices, newest first, only commits with a counted citation
        };

        void push_unique(std::vector<std::string>& into, const std::string& value)
        {
            if (std::ranges::find(into, value) == into.end())
            {
                into.push_back(value);
            }
        }

        [[nodiscard]] std::string overlay_prefix(std::string_view raw)
        {
            std::string out(raw);
            std::ranges::replace(out, '\\', '/');
            while (out.starts_with("./"))
            {
                out.erase(0, 2);
            }
            while (out.starts_with('/'))
            {
                out.erase(0, 1);
            }
            while (out.ends_with('/'))
            {
                out.pop_back();
            }
            return out;
        }

        [[nodiscard]] bool overlay_under(std::string_view path, std::string_view prefix)
        {
            return prefix.empty() || (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/');
        }
    } // namespace

    std::expected<std::optional<ProvenanceOverlay>, Error> provenance_overlay(Database& db, std::int64_t repo_id, std::string_view prefix_raw,
        std::optional<std::int64_t> viewer_principal_id, const OverlayCaps& caps, const TrailGitRunner& run_git, CommitHistoryCache* cache)
    {
        const auto started = std::chrono::steady_clock::now();
        CommitHistoryCache& history_cache = cache != nullptr ? *cache : default_commit_history_cache();

        // ---- Phase A (DB): the repo, as the viewer sees it. ----------------
        std::optional<std::unordered_set<std::int64_t>> visible_repos;
        if (viewer_principal_id)
        {
            auto visible = visible_repo_ids(db, *viewer_principal_id);
            if (!visible)
            {
                return std::unexpected(visible.error());
            }
            if (!visible->contains(repo_id))
            {
                return std::optional<ProvenanceOverlay>{};
            }
            visible_repos = std::move(*visible);
        }
        auto repo_rows = query_rows(db, "SELECT root_path, COALESCE(local_root, '') FROM repo WHERE repo_id = ?", {repo_id}, 2);
        if (!repo_rows)
        {
            return std::unexpected(repo_rows.error());
        }
        if (repo_rows->empty())
        {
            return std::optional<ProvenanceOverlay>{};
        }
        const std::string root_path = text_or(repo_rows->front()[0]);
        const std::string local_root = text_or(repo_rows->front()[1]);

        ProvenanceOverlay overlay;
        overlay.repo_id = repo_id;
        overlay.prefix = overlay_prefix(prefix_raw);
        const auto finish = [&]() {
            overlay.computed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            return std::optional<ProvenanceOverlay>(std::move(overlay));
        };
        const std::string not_read = ": no commits were read, so the overlay is empty";

        // ---- Phase B (no DB): HEAD, and the history on a cache miss. -------
        if (local_root.empty())
        {
            overlay.warnings.push_back("this repo has no local checkout" + not_read);
            return finish();
        }
        const std::filesystem::path checkout = path_from_utf8(local_root);
        std::error_code ec;
        if (!std::filesystem::is_directory(checkout, ec))
        {
            overlay.warnings.push_back("the local checkout `" + local_root + "` is missing" + not_read);
            return finish();
        }
        if (!std::filesystem::exists(checkout / ".git", ec))
        {
            overlay.warnings.push_back("the local checkout `" + local_root + "` is not a git repository" + not_read);
            return finish();
        }
        if (!run_git)
        {
            overlay.warnings.push_back("git is not available here" + not_read);
            return finish();
        }
        std::vector<std::string> head_args = git_prefix_args();
        head_args.insert(head_args.end(), {"rev-parse", "--verify", "HEAD"});
        auto head = run_git(checkout, head_args, caps.git_timeout_ms);
        if (!head)
        {
            overlay.warnings.push_back("git could not run in `" + local_root + "` (" + head.error().message + ")" + not_read);
            return finish();
        }
        const std::string head_sha = lowered(trim_line(head->second));
        if (head->first != 0 || head_sha.size() != 40 || !std::ranges::all_of(head_sha, is_hex))
        {
            overlay.warnings.push_back(
                "`git rev-parse HEAD` failed in `" + local_root + "` (exit " + std::to_string(head->first) + "): " + tail_text(head->second) + not_read);
            return finish();
        }
        overlay.head_sha = head_sha;
        const std::string key = normalize_path(local_root);
        std::shared_ptr<const CommitHistory> history = history_cache.find(key, head_sha);
        overlay.history_cached = history != nullptr;
        if (!history)
        {
            const int scan = std::max(1, caps.history_scan);
            std::vector<std::string> log_args = git_prefix_args();
            log_args.insert(log_args.end(), {"log", "--no-color", "--no-renames", "--date=short", "-n", std::to_string(scan), "--name-status",
                                                "--format=" + std::string(kTrailGitFormat), head_sha});
            auto log = run_git(checkout, log_args, caps.git_timeout_ms);
            if (!log)
            {
                overlay.warnings.push_back("git could not run in `" + local_root + "` (" + log.error().message + ")" + not_read);
                return finish();
            }
            if (log->first != 0)
            {
                overlay.warnings.push_back(
                    "`git log --name-status` failed in `" + local_root + "` (exit " + std::to_string(log->first) + "): " + tail_text(log->second) + not_read);
                return finish();
            }
            auto parsed = std::make_shared<CommitHistory>(parse_history_git_log(log->second));
            parsed->scan_capped = static_cast<int>(parsed->commits.size()) >= scan;
            history = parsed;
            history_cache.put(key, head_sha, history);
        }
        overlay.history_commits = history->commits.size();
        overlay.scan_capped = history->scan_capped;
        if (history->scan_capped)
        {
            overlay.warnings.push_back("history scan stopped at " + std::to_string(history->commits.size()) + " commits; older ones are not counted");
        }

        // ---- Phase C (DB): resolve the cited work, per file and commit. ----
        ProvenanceTrail scratch; // TrailBuilder's visibility rules, none of its drawing
        const TrailCaps trail_caps;
        TrailBuilder visibility(db, viewer_principal_id, visible_repos, trail_caps, scratch, std::string(), std::string());

        std::map<std::string, std::optional<WorkIdPrefixHit>> resolved_refs; // "<kind>\n<token>"
        std::unordered_map<std::string, OverlayTaskInfo> tasks;
        std::unordered_map<std::string, OverlayPlanInfo> plans;
        std::vector<std::optional<OverlayCite>> cites(history->commits.size());

        const auto plan_info = [&](const std::string& plan_id) -> std::expected<OverlayPlanInfo*, Error> {
            auto found = plans.find(plan_id);
            if (found == plans.end())
            {
                auto rows = query_rows(db, "SELECT workspace_id, title FROM plan WHERE plan_id = ?", {plan_id}, 2);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                OverlayPlanInfo info;
                if (!rows->empty())
                {
                    auto visible = visibility.workspace_visible(opt_int(rows->front()[0]));
                    if (!visible)
                    {
                        return std::unexpected(visible.error());
                    }
                    info.visible = *visible;
                    info.title = text_or(rows->front()[1]);
                }
                found = plans.emplace(plan_id, std::move(info)).first;
            }
            return &found->second;
        };
        const auto task_info = [&](const std::string& task_id) -> std::expected<OverlayTaskInfo*, Error> {
            auto found = tasks.find(task_id);
            if (found == tasks.end())
            {
                auto rows = query_rows(db, "SELECT workspace_id, COALESCE(plan_id, ''), title FROM task WHERE task_id = ?", {task_id}, 3);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                OverlayTaskInfo info;
                if (!rows->empty())
                {
                    auto visible = visibility.workspace_visible(opt_int(rows->front()[0]));
                    if (!visible)
                    {
                        return std::unexpected(visible.error());
                    }
                    info.visible = *visible;
                    info.plan_id = text_or(rows->front()[1]);
                    info.title = text_or(rows->front()[2]);
                }
                found = tasks.emplace(task_id, std::move(info)).first;
            }
            return &found->second;
        };
        // The citation of commit `index`, resolved once.
        const auto cite_of = [&](std::size_t index) -> std::expected<const OverlayCite*, Error> {
            if (!cites[index])
            {
                const HistoryCommit& commit = history->commits[index];
                OverlayCite cite;
                for (const auto& ref : commit.refs)
                {
                    if (ref.kind == CommitRefKind::Question)
                    {
                        continue;
                    }
                    const std::string memo_key = std::string(to_string(ref.kind)) + "\n" + ref.token;
                    auto memo = resolved_refs.find(memo_key);
                    if (memo == resolved_refs.end())
                    {
                        auto hit = resolve_commit_ref(db, ref, commit.sha, overlay.warnings);
                        if (!hit)
                        {
                            return std::unexpected(hit.error());
                        }
                        memo = resolved_refs.emplace(memo_key, *hit).first;
                    }
                    if (!memo->second)
                    {
                        continue;
                    }
                    if (memo->second->kind == "task")
                    {
                        auto info = task_info(memo->second->id);
                        if (!info)
                        {
                            return std::unexpected(info.error());
                        }
                        if (!(*info)->visible)
                        {
                            continue;
                        }
                        push_unique(cite.tasks, memo->second->id);
                        if (!(*info)->plan_id.empty())
                        {
                            auto plan = plan_info((*info)->plan_id);
                            if (!plan)
                            {
                                return std::unexpected(plan.error());
                            }
                            if ((*plan)->visible)
                            {
                                push_unique(cite.plans, (*info)->plan_id);
                            }
                        }
                    }
                    else if (memo->second->kind == "plan")
                    {
                        auto plan = plan_info(memo->second->id);
                        if (!plan)
                        {
                            return std::unexpected(plan.error());
                        }
                        if ((*plan)->visible)
                        {
                            push_unique(cite.plans, memo->second->id);
                        }
                    }
                }
                if (!cite.tasks.empty())
                {
                    cite.last_kind = "task";
                    cite.last_id = cite.tasks.front();
                }
                else if (!cite.plans.empty())
                {
                    cite.last_kind = "plan";
                    cite.last_id = cite.plans.front();
                }
                cites[index] = std::move(cite);
            }
            return &*cites[index];
        };

        // Every path in scope, newest commit first: the first sighting decides
        // whether the path still exists; a commit counts for it only when it
        // cites visible work.
        std::map<std::string, OverlayFileAcc> accs;
        std::unordered_set<std::string> seen;
        for (std::size_t index = 0; index < history->commits.size(); ++index)
        {
            for (const auto& [letter, path] : history->commits[index].files)
            {
                if (!overlay_under(path, overlay.prefix))
                {
                    continue;
                }
                if (seen.insert(path).second)
                {
                    accs[path].alive = letter != 'D';
                }
                OverlayFileAcc& acc = accs[path];
                if (!history->commits[index].refs.empty())
                {
                    auto cite = cite_of(index);
                    if (!cite)
                    {
                        return std::unexpected(cite.error());
                    }
                    if (!(*cite)->empty() && (acc.commits.empty() || acc.commits.back() != index))
                    {
                        acc.commits.push_back(index);
                    }
                }
            }
        }

        const auto ruling_ids = [&](const std::string& plan_id) -> std::expected<const std::vector<std::string>*, Error> {
            auto plan = plan_info(plan_id);
            if (!plan)
            {
                return std::unexpected(plan.error());
            }
            OverlayPlanInfo& info = **plan;
            if (!info.rulings)
            {
                auto rows = query_rows(db,
                    "SELECT DISTINCT m.memory_id, m.visibility, m.author_id, m.workspace_id "
                    "FROM question q JOIN work_link wl ON wl.owner_kind = 'question' AND wl.owner_id = q.question_id "
                    "AND wl.target_kind = 'memory' AND wl.relation = 'produced' "
                    "JOIN memory m ON m.memory_id = wl.target_id WHERE q.plan_id = ? ORDER BY m.memory_id",
                    {plan_id}, 4);
                if (!rows)
                {
                    return std::unexpected(rows.error());
                }
                std::vector<std::string> ids;
                for (const auto& row : *rows)
                {
                    auto visible = visibility.memory_visible(row[1], row[2], row[3]);
                    if (!visible)
                    {
                        return std::unexpected(visible.error());
                    }
                    if (*visible)
                    {
                        ids.push_back(text_or(row[0]));
                    }
                }
                info.rulings = std::move(ids);
            }
            return &*info.rulings;
        };

        // The numbers for a set of counted commits (history indices, any order).
        const auto count_commits = [&](const std::vector<std::size_t>& indices) -> std::expected<OverlayCounts, Error> {
            OverlayCounts counts;
            counts.commits = static_cast<std::int64_t>(indices.size());
            std::unordered_set<std::string> task_ids;
            std::unordered_set<std::string> plan_ids;
            std::unordered_set<std::string> ruling_set;
            std::size_t newest = history->commits.size();
            for (const std::size_t index : indices)
            {
                const OverlayCite& cite = *cites[index];
                task_ids.insert(cite.tasks.begin(), cite.tasks.end());
                for (const auto& plan_id : cite.plans)
                {
                    if (plan_ids.insert(plan_id).second)
                    {
                        auto rulings = ruling_ids(plan_id);
                        if (!rulings)
                        {
                            return std::unexpected(rulings.error());
                        }
                        ruling_set.insert((*rulings)->begin(), (*rulings)->end());
                    }
                }
                newest = std::min(newest, index);
            }
            counts.tasks = static_cast<std::int64_t>(task_ids.size());
            counts.plans = static_cast<std::int64_t>(plan_ids.size());
            counts.rulings = static_cast<std::int64_t>(ruling_set.size());
            if (newest < history->commits.size())
            {
                const OverlayCite& cite = *cites[newest];
                const HistoryCommit& commit = history->commits[newest];
                counts.last_ref = OverlayRef{.kind = cite.last_kind,
                    .id = cite.last_id,
                    .title = cite.last_kind == "task" ? tasks[cite.last_id].title : plans[cite.last_id].title,
                    .sha = commit.sha,
                    .date = commit.date};
            }
            return counts;
        };

        auto links = backlink_counts(db, "file");
        if (!links)
        {
            return std::unexpected(links.error());
        }

        std::map<std::string, std::unordered_set<std::size_t>> dir_commits; // directory -> counted commits under it
        std::map<std::string, std::pair<std::int64_t, std::int64_t>> dir_files; // directory -> files, stale files
        std::vector<std::pair<std::string, std::vector<std::size_t>>> listed;  // file, its commits
        for (const auto& [path, acc] : accs)
        {
            if (acc.commits.empty() || !acc.alive)
            {
                continue;
            }
            listed.emplace_back(path, acc.commits);
        }

        // Staleness: one pass over the repo's tracked paths (the existing
        // stat comparison), changed or missing = stale.
        std::unordered_set<std::string> stale_set;
        if (!listed.empty())
        {
            auto reports = stale_paths(db, root_path, std::string_view());
            if (!reports)
            {
                return std::unexpected(reports.error());
            }
            for (const auto& report : *reports)
            {
                if (report.repo_id != repo_id)
                {
                    continue;
                }
                for (const auto& p : report.changed)
                {
                    stale_set.insert(normalize_path(p));
                }
                for (const auto& p : report.missing)
                {
                    stale_set.insert(normalize_path(p));
                }
            }
        }

        for (const auto& [path, indices] : listed)
        {
            auto counts = count_commits(indices);
            if (!counts)
            {
                return std::unexpected(counts.error());
            }
            const std::string absolute = normalize_path(utf8_string(checkout / path_from_utf8(path)));
            OverlayFile file;
            file.path = path;
            file.counts = std::move(*counts);
            file.stale = stale_set.contains(normalize_path(path)) || stale_set.contains(absolute);
            if (const auto found = links->find(path); found != links->end())
            {
                file.links = found->second;
            }
            else if (const auto abs_found = links->find(absolute); abs_found != links->end())
            {
                file.links = abs_found->second;
            }
            // Roll up into every ancestor directory at or below the prefix.
            std::string directory = path;
            for (;;)
            {
                const auto slash = directory.rfind('/');
                directory = slash == std::string::npos ? std::string() : directory.substr(0, slash);
                if (overlay.prefix.empty() || directory == overlay.prefix || overlay_under(directory, overlay.prefix))
                {
                    dir_commits[directory].insert(indices.begin(), indices.end());
                    auto& tally = dir_files[directory];
                    ++tally.first;
                    tally.second += file.stale ? 1 : 0;
                }
                if (slash == std::string::npos)
                {
                    break;
                }
            }
            overlay.files.push_back(std::move(file));
        }
        for (const auto& [directory, commit_set] : dir_commits)
        {
            auto counts = count_commits(std::vector<std::size_t>(commit_set.begin(), commit_set.end()));
            if (!counts)
            {
                return std::unexpected(counts.error());
            }
            const auto& tally = dir_files[directory];
            overlay.directories.push_back(
                OverlayDirectory{.path = directory, .counts = std::move(*counts), .files = tally.first, .stale_files = tally.second});
        }
        return finish();
    }

    // ======================================================================
    // Changed and impacted symbols since a
    // ref. The header has the contract; the decisions that matter here:
    //  - symbols come from parsing BOTH sides of ONE full-context `git diff`
    //    (the index holds one tree and cannot answer for base, nor for a head
    //    ref); the index gives identity (symbol ids) and callers only.
    //  - git runs only through `run_git` (the caller's per-call unlock), with
    //    no statement open; the parse runs inside `slow_phase` and touches
    //    neither the DB nor git.
    // ======================================================================
    namespace
    {
        // A context run long enough that the one hunk of a file IS the file.
        constexpr std::string_view kWholeFileContext = "--unified=99999999";

        [[nodiscard]] std::vector<std::string> changes_git_args()
        {
            std::vector<std::string> args = git_prefix_args();
            // No CRLF warnings on stderr (combined into the output we parse),
            // empty context lines keep their leading space, and pathspecs are
            // literal paths (a `[` in a file name is not a glob).
            args.insert(args.end(), {"-c", "core.safecrlf=false", "-c", "diff.suppressBlankEmpty=false", "--literal-pathspecs"});
            return args;
        }

        // "@@ -a[,b] +c[,d] @@ ..." -> the four numbers (a count defaults to 1).
        [[nodiscard]] bool parse_hunk_header(
            std::string_view line, std::int64_t& old_start, std::int64_t& old_count, std::int64_t& new_start, std::int64_t& new_count)
        {
            if (!line.starts_with("@@ -"))
            {
                return false;
            }
            std::size_t i = 4;
            if (!parse_int_prefix(line, i, old_start))
            {
                return false;
            }
            old_count = 1;
            if (i < line.size() && line[i] == ',')
            {
                ++i;
                if (!parse_int_prefix(line, i, old_count))
                {
                    return false;
                }
            }
            if (i + 1 >= line.size() || line[i] != ' ' || line[i + 1] != '+')
            {
                return false;
            }
            i += 2;
            if (!parse_int_prefix(line, i, new_start))
            {
                return false;
            }
            new_count = 1;
            if (i < line.size() && line[i] == ',')
            {
                ++i;
                if (!parse_int_prefix(line, i, new_count))
                {
                    return false;
                }
            }
            return i < line.size() && line[i] == ' ';
        }

        // "--- a/x" / "+++ b/x" / "/dev/null" -> "x" / "".
        [[nodiscard]] std::string diff_side_path(std::string_view rest, std::string_view prefix)
        {
            if (rest == "/dev/null")
            {
                return {};
            }
            std::string path = unquote_path(rest);
            if (path.starts_with(prefix))
            {
                path.erase(0, prefix.size());
            }
            return path;
        }

        // A parsed symbol of one side, kept only when the indexer would keep
        // it (IndexFile.cpp's is_real_symbol: a name and an indexable kind).
        struct SideSymbol
        {
            std::string name;
            std::string qualified_name;
            std::string kind;
            std::string header; // the text before the body, whitespace collapsed: tells overloads apart
            std::int64_t start_line = 0;
            std::int64_t end_line = 0;
        };

        [[nodiscard]] std::string symbol_header(std::string_view text)
        {
            const std::size_t stop = text.find_first_of("{;");
            text = text.substr(0, std::min<std::size_t>(stop == std::string_view::npos ? text.size() : stop, 400));
            std::string out;
            bool gap = false;
            for (const char c : text)
            {
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                {
                    gap = !out.empty();
                    continue;
                }
                if (gap)
                {
                    out.push_back(' ');
                    gap = false;
                }
                out.push_back(c);
            }
            return out;
        }

        struct SideParse
        {
            std::vector<SideSymbol> symbols;
            bool has_error = false;
        };

        [[nodiscard]] std::expected<SideParse, Error> parse_side(const Parsing::Parser& parser, const Parsing::LanguageSpec& spec, std::string_view text)
        {
            SideParse out;
            if (text.empty())
            {
                return out;
            }
            auto parsed = parser.parse_symbols(text);
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }
            out.has_error = parsed->has_error;
            for (const auto& symbol : parsed->symbols)
            {
                if (symbol.name.empty() || std::ranges::find(spec.indexable_kinds, std::string_view(symbol.kind)) == spec.indexable_kinds.end())
                {
                    continue;
                }
                out.symbols.push_back(SideSymbol{.name = symbol.name,
                    .qualified_name = symbol.qualified_name.empty() ? symbol.name : symbol.qualified_name,
                    .kind = symbol.kind,
                    .header = symbol_header(symbol.text),
                    .start_line = symbol.start_line,
                    .end_line = symbol.end_line});
            }
            return out;
        }

        // How many of the ascending `lines` fall in [first, last].
        [[nodiscard]] std::int64_t count_in(const std::vector<std::int64_t>& lines, std::int64_t first, std::int64_t last)
        {
            const auto lo = std::ranges::lower_bound(lines, first);
            const auto hi = std::ranges::upper_bound(lines, last);
            return hi > lo ? static_cast<std::int64_t>(hi - lo) : 0;
        }

        // Pairs base and head symbols and classifies them. Pass 1 pairs by
        // (kind, qualified name, header) -- overloads stay apart; pass 2 pairs
        // what is left by (kind, qualified name), in file order -- a changed
        // signature is still the same function. Unpaired = removed / added.
        [[nodiscard]] std::vector<ChangedSymbol> classify_symbols(const SideParse& base, const SideParse& head, const FileDiffSides& sides)
        {
            std::vector<std::optional<std::size_t>> head_of_base(base.symbols.size());
            std::vector<bool> head_taken(head.symbols.size(), false);
            for (int pass = 0; pass < 2; ++pass)
            {
                std::map<std::string, std::deque<std::size_t>> open; // key -> unpaired head indices, in order
                const auto key_of = [&](const SideSymbol& s) {
                    return s.kind + '\n' + s.qualified_name + (pass == 0 ? '\n' + s.header : std::string());
                };
                for (std::size_t h = 0; h < head.symbols.size(); ++h)
                {
                    if (!head_taken[h])
                    {
                        open[key_of(head.symbols[h])].push_back(h);
                    }
                }
                for (std::size_t b = 0; b < base.symbols.size(); ++b)
                {
                    if (head_of_base[b])
                    {
                        continue;
                    }
                    auto found = open.find(key_of(base.symbols[b]));
                    if (found == open.end() || found->second.empty())
                    {
                        continue;
                    }
                    head_of_base[b] = found->second.front();
                    head_taken[found->second.front()] = true;
                    found->second.pop_front();
                }
            }

            // Candidates with their sides: (status, base index?, head index?).
            struct Candidate
            {
                ChangedSymbol symbol;
                std::optional<std::size_t> b;
                std::optional<std::size_t> h;
            };
            std::vector<Candidate> candidates;
            for (std::size_t b = 0; b < base.symbols.size(); ++b)
            {
                const SideSymbol& bs = base.symbols[b];
                const std::int64_t removed_lines = count_in(sides.old_changed, bs.start_line, bs.end_line);
                if (!head_of_base[b])
                {
                    candidates.push_back(Candidate{.symbol = ChangedSymbol{.name = bs.name,
                                                       .qualified_name = bs.qualified_name,
                                                       .kind = bs.kind,
                                                       .status = "removed",
                                                       .start_line = bs.start_line,
                                                       .end_line = bs.end_line,
                                                       .lines_removed = removed_lines},
                        .b = b});
                    continue;
                }
                const SideSymbol& hs = head.symbols[*head_of_base[b]];
                const std::int64_t added_lines = count_in(sides.new_changed, hs.start_line, hs.end_line);
                if (added_lines + removed_lines == 0)
                {
                    continue;
                }
                candidates.push_back(Candidate{.symbol = ChangedSymbol{.name = hs.name,
                                                   .qualified_name = hs.qualified_name,
                                                   .kind = hs.kind,
                                                   .status = "modified",
                                                   .start_line = hs.start_line,
                                                   .end_line = hs.end_line,
                                                   .base_lines = std::pair<std::int64_t, std::int64_t>{bs.start_line, bs.end_line},
                                                   .lines_added = added_lines,
                                                   .lines_removed = removed_lines},
                    .b = b,
                    .h = *head_of_base[b]});
            }
            for (std::size_t h = 0; h < head.symbols.size(); ++h)
            {
                if (head_taken[h])
                {
                    continue;
                }
                const SideSymbol& hs = head.symbols[h];
                candidates.push_back(Candidate{.symbol = ChangedSymbol{.name = hs.name,
                                                   .qualified_name = hs.qualified_name,
                                                   .kind = hs.kind,
                                                   .status = "added",
                                                   .start_line = hs.start_line,
                                                   .end_line = hs.end_line,
                                                   .lines_added = count_in(sides.new_changed, hs.start_line, hs.end_line)},
                    .h = h});
            }

            // Innermost wins: a modified symbol strictly containing another
            // changed one (on the side both have) is not itself listed.
            const auto strictly_holds = [](const SideSymbol& outer, const SideSymbol& inner) {
                if (outer.start_line > inner.start_line || inner.end_line > outer.end_line)
                {
                    return false;
                }
                const auto outer_extent = outer.end_line - outer.start_line;
                const auto inner_extent = inner.end_line - inner.start_line;
                return outer_extent > inner_extent || (outer_extent == inner_extent && outer.qualified_name.size() < inner.qualified_name.size());
            };
            std::vector<ChangedSymbol> out;
            for (std::size_t i = 0; i < candidates.size(); ++i)
            {
                const Candidate& a = candidates[i];
                if (a.symbol.status == "modified")
                {
                    const bool holds = std::ranges::any_of(candidates, [&](const Candidate& other) {
                        if (&other == &a)
                        {
                            return false;
                        }
                        if (other.h)
                        {
                            return strictly_holds(head.symbols[*a.h], head.symbols[*other.h]);
                        }
                        return strictly_holds(base.symbols[*a.b], base.symbols[*other.b]);
                    });
                    if (holds)
                    {
                        continue;
                    }
                }
                out.push_back(a.symbol);
            }
            // Head-side symbols by position, then removed ones by their base position.
            std::ranges::stable_sort(out, [](const ChangedSymbol& x, const ChangedSymbol& y) {
                const bool xr = x.status == "removed";
                const bool yr = y.status == "removed";
                if (xr != yr)
                {
                    return !xr;
                }
                return x.start_line < y.start_line;
            });
            return out;
        }

        [[nodiscard]] std::string changed_status_name(char letter)
        {
            switch (letter)
            {
            case 'A':
                return "added";
            case 'D':
                return "removed";
            default:
                return "modified"; // M, T (type change), U, X
            }
        }

        [[nodiscard]] std::string path_extension(std::string_view path)
        {
            const std::size_t slash = path.find_last_of('/');
            const std::size_t dot = path.find_last_of('.');
            if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash) || dot + 1 == path.size())
            {
                return {};
            }
            return std::string(path.substr(dot));
        }

        // Per file, what the parse phase found.
        struct FileWork
        {
            std::size_t file = 0; // index into result.files
            std::optional<Parsing::LanguageSpec> spec;
            const FileDiffSides* sides = nullptr;
        };
    } // namespace

    bool is_safe_git_ref(std::string_view ref) noexcept
    {
        if (ref.empty() || ref.size() > 200 || ref.front() == '-' || ref.find("..") != std::string_view::npos)
        {
            return false;
        }
        constexpr std::string_view kExtra = "._/~^@{}-";
        return std::ranges::all_of(ref, [&](char c) { return is_alnum(c) || kExtra.find(c) != std::string_view::npos; });
    }

    bool is_test_path(std::string_view path) noexcept
    {
        std::size_t start = 0;
        std::string_view file = path;
        while (start <= path.size())
        {
            std::size_t slash = path.find('/', start);
            const bool last = slash == std::string_view::npos;
            const std::string_view segment = path.substr(start, (last ? path.size() : slash) - start);
            if (last)
            {
                file = segment;
                break;
            }
            if (equals_nocase(segment, "test") || equals_nocase(segment, "tests") || segment == "__tests__" || equals_nocase(segment, "spec"))
            {
                return true;
            }
            start = slash + 1;
        }
        const std::size_t dot = file.find_last_of('.');
        const std::string_view stem = dot == std::string_view::npos || dot == 0 ? file : file.substr(0, dot);
        const std::string lower_stem = lowered(stem);
        for (const std::string_view suffix : {"_test", "_tests", ".test", "_spec", ".spec"})
        {
            if (lower_stem.ends_with(suffix))
            {
                return true;
            }
        }
        return stem.ends_with("Test") || stem.ends_with("Tests") || lower_stem.starts_with("test_");
    }

    std::map<std::string, FileDiffSides> parse_full_diff(std::string_view output)
    {
        std::map<std::string, FileDiffSides> out;
        std::optional<FileDiffSides> current;
        bool in_header = false;
        bool in_hunk = false;
        std::int64_t old_left = 0;
        std::int64_t new_left = 0;
        std::int64_t old_line = 0;
        std::int64_t new_line = 0;
        std::int64_t old_next = 1; // the line the next hunk must start at (contiguity)
        std::int64_t new_next = 1;

        const auto flush = [&]() {
            if (!current)
            {
                return;
            }
            if (in_hunk && (old_left != 0 || new_left != 0))
            {
                current->complete = false;
            }
            const std::string key = !current->new_path.empty() ? current->new_path : current->old_path;
            if (!key.empty())
            {
                out.insert_or_assign(key, std::move(*current));
            }
            current.reset();
            in_hunk = false;
        };

        for_each_line(output, [&](std::string_view line) {
            if (line.starts_with("diff --git "))
            {
                flush();
                current.emplace();
                in_header = true;
                old_next = 1;
                new_next = 1;
                // "a/P b/P" (no renames: both halves are the same path). The
                // ---/+++ lines refine it; a binary or empty file has none.
                const std::string_view rest = line.substr(11);
                if (rest.size() >= 7 && rest.starts_with("a/") && (rest.size() - 5) % 2 == 0)
                {
                    const std::size_t len = (rest.size() - 5) / 2;
                    if (rest.substr(2 + len, 3) == " b/" && rest.substr(2, len) == rest.substr(5 + len))
                    {
                        current->old_path = std::string(rest.substr(2, len));
                        current->new_path = current->old_path;
                    }
                }
                return;
            }
            if (!current)
            {
                return;
            }
            if (line.starts_with("\\"))
            {
                return; // "\ No newline at end of file"
            }
            if (in_header)
            {
                if (line.starts_with("--- "))
                {
                    current->old_path = diff_side_path(line.substr(4), "a/");
                }
                else if (line.starts_with("+++ "))
                {
                    current->new_path = diff_side_path(line.substr(4), "b/");
                }
                else if (line.starts_with("new file mode"))
                {
                    current->old_path.clear();
                }
                else if (line.starts_with("deleted file mode"))
                {
                    current->new_path.clear();
                }
                else if (line.starts_with("Binary files ") || line == "GIT binary patch")
                {
                    current->binary = true;
                }
                if (!line.starts_with("@@ "))
                {
                    return;
                }
                in_header = false;
            }
            if (line.starts_with("@@ "))
            {
                if (in_hunk && (old_left != 0 || new_left != 0))
                {
                    current->complete = false;
                }
                std::int64_t os = 0;
                std::int64_t oc = 0;
                std::int64_t ns = 0;
                std::int64_t nc = 0;
                if (!parse_hunk_header(line, os, oc, ns, nc))
                {
                    current->complete = false;
                    in_hunk = false;
                    return;
                }
                // A zero-count side names the line BEFORE the (empty) range.
                const std::int64_t o_first = oc == 0 ? os + 1 : os;
                const std::int64_t n_first = nc == 0 ? ns + 1 : ns;
                if (o_first != old_next || n_first != new_next)
                {
                    current->complete = false; // a gap: some lines of the file are not in the output
                }
                old_line = o_first;
                new_line = n_first;
                old_left = oc;
                new_left = nc;
                old_next = o_first + oc;
                new_next = n_first + nc;
                in_hunk = true;
                return;
            }
            if (!in_hunk || line.empty())
            {
                if (in_hunk || !line.empty())
                {
                    current->complete = false; // a stray line where only hunk lines may be
                }
                return;
            }
            const char tag = line.front();
            const std::string_view text = line.substr(1);
            if (tag == ' ' && old_left > 0 && new_left > 0)
            {
                current->old_text.append(text).push_back('\n');
                current->new_text.append(text).push_back('\n');
                ++old_line;
                ++new_line;
                --old_left;
                --new_left;
            }
            else if (tag == '-' && old_left > 0)
            {
                current->old_text.append(text).push_back('\n');
                current->old_changed.push_back(old_line++);
                --old_left;
            }
            else if (tag == '+' && new_left > 0)
            {
                current->new_text.append(text).push_back('\n');
                current->new_changed.push_back(new_line++);
                --new_left;
            }
            else
            {
                current->complete = false;
            }
            if (old_left == 0 && new_left == 0)
            {
                in_hunk = false;
            }
        });
        flush();
        return out;
    }

    std::expected<std::optional<ProvenanceChanges>, Error> provenance_changes(Database& db, std::int64_t repo_id, std::string_view base,
        std::optional<std::string_view> head, std::optional<std::int64_t> viewer_principal_id, const ChangesCaps& caps, const TrailGitRunner& run_git,
        const SlowPhaseRunner& slow_phase)
    {
        const auto started = std::chrono::steady_clock::now();
        if (head && head->empty())
        {
            head.reset();
        }
        if (!is_safe_git_ref(base) || (head && !is_safe_git_ref(*head)))
        {
            return std::unexpected(Error{.code = kProvenanceBadRequest,
                .message = "base/head must be a git ref or sha: 1-200 chars of letters, digits and ._/~^@{}-, not starting with '-', no '..'"});
        }

        // ---- Phase A (DB): the repo, as the viewer sees it. ----------------
        std::optional<std::unordered_set<std::int64_t>> visible_repos;
        if (viewer_principal_id)
        {
            auto visible = visible_repo_ids(db, *viewer_principal_id);
            if (!visible)
            {
                return std::unexpected(visible.error());
            }
            if (!visible->contains(repo_id))
            {
                return std::optional<ProvenanceChanges>{};
            }
            visible_repos = std::move(*visible);
        }
        auto repo_rows = query_rows(db, "SELECT root_path, COALESCE(local_root, '') FROM repo WHERE repo_id = ?", {repo_id}, 2);
        if (!repo_rows)
        {
            return std::unexpected(repo_rows.error());
        }
        if (repo_rows->empty())
        {
            return std::optional<ProvenanceChanges>{};
        }
        const std::string root_path = text_or(repo_rows->front()[0]);
        const std::string local_root = text_or(repo_rows->front()[1]);

        ProvenanceChanges result;
        result.repo_id = repo_id;
        result.base_ref = std::string(base);
        result.head_ref = head ? std::string(*head) : std::string();
        result.working_tree = !head;
        for (const char* kind : {"files", "symbols", "impacted", "refs"})
        {
            result.truncated[kind] = 0;
        }
        const auto finish = [&]() {
            result.computed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            return std::optional<ProvenanceChanges>(std::move(result));
        };
        const std::string not_read = ": no changes were read";

        // ---- Phase B (git, each call through run_git; no statement open). --
        if (local_root.empty())
        {
            result.warnings.push_back("this repo has no local checkout" + not_read);
            return finish();
        }
        const std::filesystem::path checkout = path_from_utf8(local_root);
        std::error_code ec;
        if (!std::filesystem::is_directory(checkout, ec))
        {
            result.warnings.push_back("the local checkout `" + local_root + "` is missing" + not_read);
            return finish();
        }
        if (!std::filesystem::exists(checkout / ".git", ec))
        {
            result.warnings.push_back("the local checkout `" + local_root + "` is not a git repository" + not_read);
            return finish();
        }
        if (!run_git)
        {
            result.warnings.push_back("git is not available here" + not_read);
            return finish();
        }
        const auto git = [&](std::vector<std::string> tail) {
            std::vector<std::string> args = changes_git_args();
            args.insert(args.end(), std::make_move_iterator(tail.begin()), std::make_move_iterator(tail.end()));
            return run_git(checkout, args, caps.git_timeout_ms);
        };
        // A ref -> its commit sha; nullopt + a warning when git itself failed.
        std::optional<Error> bad_ref;
        const auto resolve = [&](std::string_view ref, const char* role) -> std::optional<std::string> {
            auto out = git({"rev-parse", "--verify", "--quiet", std::string(ref) + "^{commit}"});
            if (!out)
            {
                result.warnings.push_back("git could not run in `" + local_root + "` (" + out.error().message + ")" + not_read);
                return std::nullopt;
            }
            const std::string sha = lowered(trim_line(out->second));
            if (out->first != 0 || sha.size() != 40 || !std::ranges::all_of(sha, is_hex))
            {
                bad_ref = Error{.code = kProvenanceBadRequest, .message = std::string(role) + " `" + std::string(ref) + "` is not a commit in this repo"};
                return std::nullopt;
            }
            return sha;
        };
        const auto base_sha = resolve(base, "base");
        if (bad_ref)
        {
            return std::unexpected(*bad_ref);
        }
        if (!base_sha)
        {
            return finish();
        }
        result.base_sha = *base_sha;
        const auto head_sha = resolve(head ? *head : std::string_view("HEAD"), head ? "head" : "HEAD");
        if (bad_ref)
        {
            if (head)
            {
                return std::unexpected(*bad_ref);
            }
            result.warnings.push_back("the checkout has no HEAD commit" + not_read);
            return finish();
        }
        if (!head_sha)
        {
            return finish();
        }
        result.head_sha = *head_sha;

        if (auto ancestor = git({"merge-base", "--is-ancestor", result.base_sha, result.head_sha}); ancestor && ancestor->first == 1)
        {
            result.warnings.push_back("base is not an ancestor of head: files and symbols compare the two trees directly; refs come from the "
                                      "commits reachable from head but not from base");
        }

        std::vector<std::string> diff_tail{"diff", "--no-color", "--no-ext-diff", "--no-renames", "--name-status", "-z", result.base_sha};
        if (head)
        {
            diff_tail.push_back(result.head_sha);
        }
        diff_tail.emplace_back("--");
        auto name_status = git(diff_tail);
        if (!name_status || name_status->first != 0)
        {
            result.warnings.push_back(name_status ? "`git diff --name-status` failed (exit " + std::to_string(name_status->first) + "): " +
                        tail_text(name_status->second) + not_read
                                                  : "git could not run in `" + local_root + "` (" + name_status.error().message + ")" + not_read);
            return finish();
        }
        {
            // -z: "<status>\0<path>\0" per file.
            std::vector<std::string_view> tokens;
            std::string_view rest = name_status->second;
            while (!rest.empty())
            {
                const std::size_t nul = rest.find('\0');
                tokens.push_back(rest.substr(0, nul));
                rest = nul == std::string_view::npos ? std::string_view() : rest.substr(nul + 1);
            }
            for (std::size_t i = 0; i + 1 < tokens.size();)
            {
                const std::string_view status = trim_line(tokens[i]);
                const bool looks_like_status = !status.empty() && status.size() <= 4 &&
                    std::ranges::all_of(status, [](char c) { return (c >= 'A' && c <= 'Z') || is_digit(c); });
                if (!looks_like_status)
                {
                    ++i;
                    continue;
                }
                ++result.files_total;
                if (static_cast<int>(result.files.size()) < caps.files)
                {
                    result.files.push_back(ChangedFile{.path = std::string(tokens[i + 1]), .status = changed_status_name(status.front())});
                }
                i += 2;
            }
        }
        result.truncated["files"] = result.files_total - static_cast<std::int64_t>(result.files.size());

        // Which files get symbols: a known language, up to the parse cap.
        std::vector<FileWork> work;
        std::vector<std::string> parse_paths;
        std::int64_t over_parse_cap = 0;
        for (std::size_t i = 0; i < result.files.size(); ++i)
        {
            auto spec = Parsing::Languages::find_by_extension(path_extension(result.files[i].path));
            if (!spec)
            {
                result.files[i].symbols_note = "unsupported language";
                continue;
            }
            if (static_cast<int>(work.size()) >= caps.parsed_files)
            {
                result.files[i].symbols_note = "over the parse cap";
                ++over_parse_cap;
                continue;
            }
            work.push_back(FileWork{.file = i, .spec = std::move(spec)});
            parse_paths.push_back(result.files[i].path);
        }

        std::map<std::string, FileDiffSides> sides;
        if (!parse_paths.empty())
        {
            std::vector<std::string> full_tail{"diff", "--no-color", "--no-ext-diff", "--no-textconv", "--no-renames", "--src-prefix=a/",
                "--dst-prefix=b/", std::string(kWholeFileContext), result.base_sha};
            if (head)
            {
                full_tail.push_back(result.head_sha);
            }
            full_tail.emplace_back("--");
            full_tail.insert(full_tail.end(), parse_paths.begin(), parse_paths.end());
            auto full = git(full_tail);
            if (!full || full->first != 0)
            {
                result.warnings.push_back(full ? "the full-context `git diff` failed (exit " + std::to_string(full->first) + "): " + tail_text(full->second) +
                            "; files are listed without symbols"
                                               : "git could not run for the full-context diff (" + full.error().message + "); files are listed without symbols");
            }
            else
            {
                sides = parse_full_diff(full->second);
            }
        }

        // The commits of the range, for the refs (head = HEAD for the working tree).
        CommitHistory range;
        {
            const int scan = std::max(1, caps.log_scan);
            auto log = git({"log", "--no-color", "--no-renames", "--date=short", "-n", std::to_string(scan), "--name-status",
                "--format=" + std::string(kTrailGitFormat), result.base_sha + ".." + result.head_sha, "--"});
            if (!log || log->first != 0)
            {
                result.warnings.push_back(log ? "`git log` of the range failed (exit " + std::to_string(log->first) + "): " + tail_text(log->second) +
                            "; no refs are listed"
                                              : "git could not run for the range log (" + log.error().message + "); no refs are listed");
            }
            else
            {
                range = parse_history_git_log(log->second);
                range.scan_capped = static_cast<int>(range.commits.size()) >= scan;
                if (range.scan_capped)
                {
                    result.warnings.push_back("the range log stopped at " + std::to_string(range.commits.size()) + " commits; older commits' refs are not listed");
                }
            }
        }

        // ---- Phase C (slow_phase: no DB, no git): parse both sides. --------
        const auto parse_all = [&]() {
            std::map<std::string, std::optional<Parsing::Parser>> parsers; // language name -> parser (nullopt = could not be created)
            for (FileWork& item : work)
            {
                ChangedFile& file = result.files[item.file];
                const auto found = sides.find(file.path);
                if (found == sides.end())
                {
                    file.symbols_note = sides.empty() ? "diff unreadable" : "no diff text";
                    continue;
                }
                item.sides = &found->second;
                if (found->second.binary)
                {
                    file.symbols_note = "binary";
                    continue;
                }
                if (!found->second.complete)
                {
                    file.symbols_note = "diff unreadable";
                    continue;
                }
                if (found->second.old_text.size() > caps.max_parse_bytes || found->second.new_text.size() > caps.max_parse_bytes)
                {
                    file.symbols_note = "too large";
                    continue;
                }
                auto parser_slot = parsers.find(std::string(item.spec->name));
                if (parser_slot == parsers.end())
                {
                    auto created = Parsing::Parser::create(*item.spec);
                    parser_slot = parsers.emplace(std::string(item.spec->name), created ? std::optional<Parsing::Parser>(std::move(*created)) : std::nullopt).first;
                }
                if (!parser_slot->second)
                {
                    file.symbols_note = "parser unavailable";
                    continue;
                }
                auto old_side = parse_side(*parser_slot->second, *item.spec, found->second.old_text);
                auto new_side = parse_side(*parser_slot->second, *item.spec, found->second.new_text);
                if (!old_side || !new_side)
                {
                    file.symbols_note = "parse failed";
                    continue;
                }
                file.parse_error = old_side->has_error || new_side->has_error;
                file.symbols = classify_symbols(*old_side, *new_side, found->second);
                file.symbols_known = true;
            }
        };
        if (slow_phase)
        {
            slow_phase(parse_all);
        }
        else
        {
            parse_all();
        }

        // ---- Phase D (DB): index identity, staleness, callers, refs. -------
        const std::string root_norm = normalize_path(root_path);
        const auto absolute_of = [&](const std::string& path) { return normalize_path(utf8_string(checkout / path_from_utf8(path))); };
        const auto relative_of = [&](const std::string& stored) -> std::string {
            if (auto rel = repo_relative_path(local_root, stored))
            {
                return *rel;
            }
            const std::string norm = normalize_path(stored);
            if (!root_norm.empty() && norm.size() > root_norm.size() + 1 && norm.starts_with(root_norm) && norm[root_norm.size()] == '/')
            {
                return norm.substr(root_norm.size() + 1);
            }
            return norm;
        };
        std::unordered_map<std::string, bool> stale_memo; // stored path -> stale
        const auto stale_of = [&](const std::string& stored) -> bool {
            auto found = stale_memo.find(stored);
            if (found == stale_memo.end())
            {
                bool stale = false;
                if (auto verdict = path_is_stale(db, stored, root_path); verdict && verdict->has_value())
                {
                    stale = **verdict;
                }
                found = stale_memo.emplace(stored, stale).first;
            }
            return found->second;
        };

        struct Target
        {
            std::string id;
            std::string entity_id;
            std::string label; // "path::qualified_name"
        };
        std::vector<Target> targets;
        std::unordered_set<std::string> changed_ids;
        std::int64_t symbols_listed = 0;
        std::int64_t stale_files = 0;
        std::int64_t unindexed_files = 0;
        std::int64_t parse_error_files = 0;
        std::map<std::string, std::vector<std::string>> without_symbols; // note -> paths
        for (ChangedFile& file : result.files)
        {
            if (!file.symbols_known)
            {
                without_symbols[file.symbols_note.empty() ? std::string("no symbols") : file.symbols_note].push_back(file.path);
            }
            parse_error_files += file.parse_error ? 1 : 0;
            auto stored = query_rows(db, "SELECT path FROM file WHERE repo_id = ? AND path IN (?, ?) ORDER BY path LIMIT 1",
                {repo_id, file.path, absolute_of(file.path)}, 1);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            file.indexed = !stored->empty();
            if (file.indexed)
            {
                file.stale = stale_of(text_or(stored->front()[0]));
                stale_files += file.stale ? 1 : 0;
            }
            else if (file.status != "removed")
            {
                ++unindexed_files;
            }

            for (const ChangedSymbol& s : file.symbols)
            {
                if (s.status == "added")
                {
                    ++result.added;
                }
                else if (s.status == "modified")
                {
                    ++result.modified;
                }
                else
                {
                    ++result.removed;
                }
            }
            if (file.symbols.empty())
            {
                continue;
            }
            auto rows = query_rows(db,
                "SELECT sc.symbol_id, COALESCE(sc.qualified_name, sc.name, ''), sc.kind, sc.start_line, COALESCE(sc.entity_id, '') "
                "FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id WHERE f.repo_id = ? AND sc.path IN (?, ?) ORDER BY sc.start_line",
                {repo_id, file.path, absolute_of(file.path)}, 5);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            std::vector<ChangedSymbol> kept;
            for (ChangedSymbol& s : file.symbols)
            {
                // The index's row: same qualified name and kind, nearest start line.
                const SqlRow* best = nullptr;
                std::int64_t best_distance = 0;
                for (const auto& row : *rows)
                {
                    if (text_or(row[1]) != s.qualified_name || text_or(row[2]) != s.kind)
                    {
                        continue;
                    }
                    const std::int64_t distance = std::abs(int_or(row[3]) - s.start_line);
                    if (best == nullptr || distance < best_distance)
                    {
                        best = &row;
                        best_distance = distance;
                    }
                }
                if (best != nullptr)
                {
                    s.symbol_id = text_or((*best)[0]);
                    changed_ids.insert(*s.symbol_id);
                    targets.push_back(Target{.id = *s.symbol_id, .entity_id = text_or((*best)[4]), .label = file.path + "::" + s.qualified_name});
                }
                if (symbols_listed >= caps.symbols)
                {
                    ++result.truncated["symbols"];
                    continue;
                }
                ++symbols_listed;
                kept.push_back(std::move(s));
            }
            file.symbols = std::move(kept);
        }

        // Callers one `calls` hop upstream (the row or its entity twin).
        std::map<std::string, std::size_t> impacted_index; // caller id -> index in result.impacted
        std::unordered_set<std::string> impacted_dropped;
        for (const Target& target : targets)
        {
            auto callers = query_rows(db,
                "SELECT DISTINCT ec.src_symbol_id FROM edge_current ec WHERE ec.kind = 'calls' AND (ec.dst_symbol_id = ? OR "
                "(? <> '' AND ec.dst_symbol_id IN (SELECT symbol_id FROM symbol_current WHERE entity_id = ?))) ORDER BY ec.src_symbol_id",
                {target.id, target.entity_id, target.entity_id}, 1);
            if (!callers)
            {
                return std::unexpected(callers.error());
            }
            for (const auto& row : *callers)
            {
                const std::string caller_id = text_or(row[0]);
                if (caller_id.empty() || changed_ids.contains(caller_id))
                {
                    continue;
                }
                if (const auto at = impacted_index.find(caller_id); at != impacted_index.end())
                {
                    push_unique(result.impacted[at->second].calls, target.label);
                    continue;
                }
                if (impacted_dropped.contains(caller_id))
                {
                    continue;
                }
                auto caller_rows = query_rows(db,
                    "SELECT sc.symbol_id, COALESCE(sc.name, sc.qualified_name, ''), COALESCE(sc.qualified_name, sc.name, ''), sc.kind, sc.path, "
                    "sc.start_line, sc.end_line, f.repo_id FROM symbol_current sc JOIN file f ON f.file_id = sc.file_id WHERE sc.symbol_id = ?",
                    {caller_id}, 8);
                if (!caller_rows)
                {
                    return std::unexpected(caller_rows.error());
                }
                if (caller_rows->empty())
                {
                    continue;
                }
                const SqlRow& c = caller_rows->front();
                if (visible_repos && !visible_repos->contains(int_or(c[7])))
                {
                    continue;
                }
                if (static_cast<int>(result.impacted.size()) >= caps.impacted)
                {
                    impacted_dropped.insert(caller_id);
                    continue;
                }
                const std::string stored_path = text_or(c[4]);
                const std::string rel = int_or(c[7]) == repo_id ? relative_of(stored_path) : normalize_path(stored_path);
                impacted_index.emplace(caller_id, result.impacted.size());
                result.impacted.push_back(ImpactedSymbol{.symbol_id = caller_id,
                    .name = text_or(c[1]),
                    .qualified_name = text_or(c[2]),
                    .kind = text_or(c[3]),
                    .path = rel,
                    .start_line = int_or(c[5]),
                    .end_line = int_or(c[6]),
                    .test = is_test_path(rel),
                    .stale = stale_of(stored_path),
                    .calls = {target.label}});
            }
        }
        result.truncated["impacted"] = static_cast<std::int64_t>(impacted_dropped.size());

        // Refs: the commits of the range that touched each listed file.
        if (!range.commits.empty())
        {
            ProvenanceTrail scratch; // TrailBuilder's visibility rules, none of its drawing
            const TrailCaps trail_caps;
            TrailBuilder visibility(db, viewer_principal_id, visible_repos, trail_caps, scratch, std::string(), std::string());
            std::map<std::string, std::optional<WorkIdPrefixHit>> resolved_refs; // "<kind>\n<token>"
            std::map<std::string, std::pair<bool, std::string>> titles;          // "<kind>\n<id>" -> (visible, title)
            const auto work_title = [&](const std::string& kind, const std::string& id) -> std::expected<std::pair<bool, std::string>, Error> {
                const std::string key = kind + "\n" + id;
                auto found = titles.find(key);
                if (found == titles.end())
                {
                    auto rows = query_rows(db,
                        kind == "task" ? "SELECT workspace_id, title FROM task WHERE task_id = ?" : "SELECT workspace_id, title FROM plan WHERE plan_id = ?",
                        {id}, 2);
                    if (!rows)
                    {
                        return std::unexpected(rows.error());
                    }
                    std::pair<bool, std::string> info{false, std::string()};
                    if (!rows->empty())
                    {
                        auto visible = visibility.workspace_visible(opt_int(rows->front()[0]));
                        if (!visible)
                        {
                            return std::unexpected(visible.error());
                        }
                        info = {*visible, text_or(rows->front()[1])};
                    }
                    found = titles.emplace(key, std::move(info)).first;
                }
                return found->second;
            };
            std::unordered_map<std::string, std::size_t> file_at;
            for (std::size_t i = 0; i < result.files.size(); ++i)
            {
                file_at.emplace(result.files[i].path, i);
            }
            std::vector<std::set<std::string>> seen_refs(result.files.size());
            for (const HistoryCommit& commit : range.commits) // newest first
            {
                for (const auto& [letter, path] : commit.files)
                {
                    const auto at = file_at.find(path);
                    if (at == file_at.end())
                    {
                        continue;
                    }
                    ChangedFile& file = result.files[at->second];
                    ++file.commits;
                    for (const auto& ref : commit.refs)
                    {
                        if (ref.kind == CommitRefKind::Question)
                        {
                            continue;
                        }
                        const std::string kind(to_string(ref.kind));
                        const std::string memo_key = kind + "\n" + ref.token;
                        auto memo = resolved_refs.find(memo_key);
                        if (memo == resolved_refs.end())
                        {
                            auto hit = resolve_commit_ref(db, ref, commit.sha, result.warnings);
                            if (!hit)
                            {
                                return std::unexpected(hit.error());
                            }
                            memo = resolved_refs.emplace(memo_key, *hit).first;
                        }
                        ChangeRef out{.kind = kind, .token = ref.token, .sha = commit.sha, .date = commit.date};
                        if (memo->second && (memo->second->kind == "task" || memo->second->kind == "plan"))
                        {
                            auto info = work_title(memo->second->kind, memo->second->id);
                            if (!info)
                            {
                                return std::unexpected(info.error());
                            }
                            if (info->first)
                            {
                                out.kind = memo->second->kind;
                                out.id = memo->second->id;
                                out.title = info->second;
                            }
                        }
                        const std::string dedupe = out.kind + "\n" + (out.id.empty() ? "token:" + out.token : out.id);
                        if (!seen_refs[at->second].insert(dedupe).second)
                        {
                            continue;
                        }
                        if (static_cast<int>(file.refs.size()) >= caps.refs_per_file)
                        {
                            ++result.truncated["refs"];
                            continue;
                        }
                        file.refs.push_back(std::move(out));
                    }
                }
            }
        }

        // ---- Warnings: every limit, the standing ones always. --------------
        result.warnings.push_back("a symbol that moved to another file or was renamed reads as removed plus added; renamed files are not "
                                  "followed (--no-renames: a removal plus an addition)");
        result.warnings.push_back("symbol status is line-based: an edit to a comment or whitespace inside a symbol marks it modified");
        if (result.working_tree)
        {
            result.warnings.push_back("head is the working tree: untracked files are not listed (git diff sees tracked files only); refs come from "
                                      "base..HEAD, so uncommitted edits have none");
            result.warnings.push_back("impacted callers come from the index (edge_current)" +
                (stale_files > 0 ? ", which is behind the working tree for " + std::to_string(stale_files) + " changed file(s) (stale): their calls may be out of date"
                                 : std::string(", which may be behind the working tree")));
        }
        else
        {
            result.warnings.push_back("symbols are parsed from the base and head commits; symbol ids and impacted callers come from the index of the "
                                      "checkout's current tree, which may differ from head" +
                (stale_files > 0 ? " (" + std::to_string(stale_files) + " changed file(s) are also stale on disk)" : std::string()));
        }
        if (result.removed > 0)
        {
            result.warnings.push_back("callers of a removed symbol are found only while the index still holds it (before re-indexing)");
        }
        if (unindexed_files > 0)
        {
            result.warnings.push_back(std::to_string(unindexed_files) + " changed file(s) are not in the index: no symbol ids or callers for them");
        }
        for (const auto& [note, paths] : without_symbols)
        {
            std::string list;
            for (std::size_t i = 0; i < paths.size() && i < 3; ++i)
            {
                list += (i == 0 ? "" : ", ") + paths[i];
            }
            if (paths.size() > 3)
            {
                list += ", +" + std::to_string(paths.size() - 3) + " more";
            }
            result.warnings.push_back(std::to_string(paths.size()) + " file(s) listed without symbols (" + note + "): " + list);
        }
        if (parse_error_files > 0)
        {
            result.warnings.push_back(std::to_string(parse_error_files) + " file(s) parsed with syntax errors: their symbols may be incomplete");
        }
        if (over_parse_cap > 0)
        {
            result.warnings.push_back("only the first " + std::to_string(caps.parsed_files) + " supported files are parsed for symbols");
        }
        if (result.truncated["files"] > 0)
        {
            result.warnings.push_back(std::to_string(result.truncated["files"]) + " changed file(s) over the cap of " + std::to_string(caps.files) + " are not listed");
        }
        if (result.truncated["symbols"] > 0)
        {
            result.warnings.push_back(std::to_string(result.truncated["symbols"]) + " changed symbol(s) over the cap of " + std::to_string(caps.symbols) +
                " are counted but not listed");
        }
        if (result.truncated["impacted"] > 0)
        {
            result.warnings.push_back(std::to_string(result.truncated["impacted"]) + " caller(s) over the cap of " + std::to_string(caps.impacted) + " are not listed");
        }
        return finish();
    }
} // namespace kaarne::Storage
