// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/MentionResolver.hpp"

#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <optional>
#include <unordered_set>

namespace kaarne::Storage
{
    namespace
    {
        enum class TokenKind
        {
            Principal,
            Session,     // @s:<session-id-prefix>
            SessionName, // @s;<title-or-role>
        };

        struct Token
        {
            TokenKind kind{};
            std::string value; // the slug, or the session-id prefix
        };

        [[nodiscard]] bool is_ascii_alnum(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        }

        [[nodiscard]] bool is_run_char(char c)
        {
            return is_ascii_alnum(c) || c == '_' || c == '-';
        }

        // A character that glues an '@' to the word before it ("bob@x.com").
        [[nodiscard]] bool is_word_char(char c)
        {
            return is_run_char(c) || c == '.' || c == '@';
        }

        [[nodiscard]] std::string normalized(const Token& token)
        {
            switch (token.kind)
            {
            case TokenKind::Session:
                return "@s:" + token.value;
            case TokenKind::SessionName:
                return "@s;" + token.value;
            case TokenKind::Principal:
                break;
            }
            return "@" + token.value;
        }

        // The run of run-chars starting at `from`, trailing '-' trimmed.
        [[nodiscard]] std::string_view run_at(std::string_view text, std::size_t from)
        {
            std::size_t end = from;
            while (end < text.size() && is_run_char(text[end]))
            {
                ++end;
            }
            while (end > from && text[end - 1] == '-')
            {
                --end;
            }
            return text.substr(from, end - from);
        }

        // Parses one token body (what follows the '@'). nullopt = not a
        // token at all (nothing after the '@', or "s:" with nothing after).
        [[nodiscard]] std::optional<Token> parse_body(std::string_view body)
        {
            if (body.starts_with("s:"))
            {
                const auto prefix = run_at(body, 2);
                if (prefix.empty())
                {
                    return std::nullopt;
                }
                return Token{.kind = TokenKind::Session, .value = std::string(prefix)};
            }
            if (body.starts_with("s;"))
            {
                const auto name = run_at(body, 2);
                if (name.empty())
                {
                    return std::nullopt;
                }
                return Token{.kind = TokenKind::SessionName, .value = std::string(name)};
            }
            const auto run = run_at(body, 0);
            if (run.empty())
            {
                return std::nullopt;
            }
            return Token{.kind = TokenKind::Principal, .value = std::string(run)};
        }

        [[nodiscard]] std::vector<Token> scan_text(std::string_view text)
        {
            std::vector<Token> tokens;
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                if (text[i] != '@' || (i > 0 && is_word_char(text[i - 1])))
                {
                    continue;
                }
                if (auto token = parse_body(text.substr(i + 1)))
                {
                    tokens.push_back(std::move(*token));
                }
            }
            return tokens;
        }

        // An explicit mentions[] entry: the whole entry must be one token
        // (surrounding whitespace ignored, '@' optional). Anything else is
        // an unresolved token, reported as written.
        [[nodiscard]] std::expected<Token, std::string> parse_explicit(std::string_view entry)
        {
            while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t'))
            {
                entry.remove_prefix(1);
            }
            while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t'))
            {
                entry.remove_suffix(1);
            }
            if (entry.starts_with("@"))
            {
                entry.remove_prefix(1);
            }
            auto token = parse_body(entry);
            const std::size_t consumed = token ? (token->kind == TokenKind::Principal ? 0 : 2) + token->value.size() : 0;
            if (!token || consumed != entry.size())
            {
                return std::unexpected("@" + std::string(entry));
            }
            return std::move(*token);
        }

        [[nodiscard]] std::expected<std::optional<ResolvedPrincipalMention>, Error> lookup_principal(
            Database& db, std::int64_t workspace_id, std::string_view slug)
        {
            if (!is_valid_slug(slug))
            {
                return std::optional<ResolvedPrincipalMention>{};
            }
            auto select = Statement::create(
                db,
                "SELECT p.principal_id, p.slug FROM principal p JOIN workspace_member m "
                "ON m.principal_id = p.principal_id AND m.workspace_id = ? WHERE p.slug = ? AND p.revoked_at IS NULL");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, slug); !r)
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
                return std::optional<ResolvedPrincipalMention>{};
            }
            return std::optional<ResolvedPrincipalMention>{
                ResolvedPrincipalMention{.principal_id = select->column_int64(0), .slug = select->column_text(1)}};
        }

        // What a session token resolved to: one hit, or none (`ambiguous`
        // lists the candidates when several matched).
        struct SessionLookup
        {
            std::optional<ResolvedSessionMention> hit;
            std::vector<std::string> ambiguous;
        };

        // Candidate cap for the ambiguity report (and the queries' LIMIT).
        constexpr std::int64_t kMaxAmbiguousCandidates = 8;

        // The live head of `lineage_id`'s rotation chain: the running session
        // with the highest iteration (a never-rotated session is its own
        // lineage). nullopt = nobody of the lineage is running.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> live_head_of_lineage(
            Database& db, std::int64_t workspace_id, std::string_view lineage_id)
        {
            auto select = Statement::create(
                db, "SELECT session_id FROM agent_session WHERE workspace_id = ?1 AND status = 'running' "
                    "AND COALESCE(lineage_id, session_id) = ?2 "
                    "ORDER BY COALESCE(rotation_iteration, 0) DESC, created_at DESC, session_id DESC LIMIT 1");
            if (!select)
            {
                return std::unexpected(select.error());
            }
            if (auto r = select->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = select->bind(2, lineage_id); !r)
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
                return std::optional<std::string>{};
            }
            return std::optional<std::string>{select->column_text(0)};
        }

        // A session found by id: a rotated predecessor (or any member of a
        // lineage) names the lineage's LIVE head; with no live head the
        // named session stays (an explicit id prefix may name an exited one).
        [[nodiscard]] std::expected<ResolvedSessionMention, Error> redirect_to_live_head(
            Database& db, std::int64_t workspace_id, ResolvedSessionMention named)
        {
            auto head = live_head_of_lineage(db, workspace_id, named.lineage_id);
            if (!head)
            {
                return std::unexpected(head.error());
            }
            if (*head)
            {
                named.session_id = std::move(**head);
            }
            return named;
        }

        // Exact id first; else the unique prefix match (a LIMIT tells one
        // from several). substr, not LIKE: the prefix's '_' must not be a
        // wildcard.
        [[nodiscard]] std::expected<SessionLookup, Error> lookup_session(
            Database& db, std::int64_t workspace_id, std::string_view prefix)
        {
            for (const bool exact : {true, false})
            {
                auto select = Statement::create(
                    db, exact ? "SELECT session_id, COALESCE(lineage_id, session_id) FROM agent_session "
                                         "WHERE workspace_id = ?1 AND session_id = ?2"
                                       : "SELECT session_id, COALESCE(lineage_id, session_id) FROM agent_session "
                                         "WHERE workspace_id = ?1 AND substr(session_id, 1, ?3) = ?2 ORDER BY session_id LIMIT ?4");
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                if (auto r = select->bind(1, workspace_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = select->bind(2, prefix); !r)
                {
                    return std::unexpected(r.error());
                }
                if (!exact)
                {
                    if (auto r = select->bind(3, static_cast<std::int64_t>(prefix.size())); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = select->bind(4, kMaxAmbiguousCandidates); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                std::vector<ResolvedSessionMention> found;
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
                    found.push_back(ResolvedSessionMention{.session_id = select->column_text(0), .lineage_id = select->column_text(1)});
                }
                if (found.size() == 1)
                {
                    auto head = redirect_to_live_head(db, workspace_id, std::move(found.front()));
                    if (!head)
                    {
                        return std::unexpected(head.error());
                    }
                    return SessionLookup{.hit = std::move(*head), .ambiguous = {}};
                }
                if (!exact && found.size() > 1)
                {
                    SessionLookup ambiguous; // ambiguous prefix: resolves nothing
                    for (const auto& candidate : found)
                    {
                        ambiguous.ambiguous.push_back(candidate.session_id);
                    }
                    return ambiguous;
                }
            }
            return SessionLookup{};
        }

        // @s;<name>: the workspace's LIVE sessions whose role or title equals
        // `name` (case-insensitive, ASCII), else starts with it. A session
        // that matches only through an exited member of its lineage counts as
        // that lineage's live head; DISTINCT live sessions collapse the
        // lineage. Several = ambiguous = none; exited/killed never match.
        [[nodiscard]] std::expected<SessionLookup, Error> lookup_session_by_name(
            Database& db, std::int64_t workspace_id, std::string_view name)
        {
            std::string lowered(name);
            for (char& c : lowered)
            {
                c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            }
            constexpr std::string_view kSelectLive =
                "SELECT DISTINCT live.session_id, COALESCE(live.lineage_id, live.session_id) "
                "FROM agent_session s JOIN agent_session live ON live.workspace_id = s.workspace_id "
                "AND live.status = 'running' AND COALESCE(live.lineage_id, live.session_id) = COALESCE(s.lineage_id, s.session_id) "
                "WHERE s.workspace_id = ?1 AND (";
            for (const bool exact : {true, false})
            {
                const std::string sql =
                    std::string(kSelectLive) +
                    (exact ? "lower(s.role) = ?2 OR lower(s.title) = ?2"
                           : "substr(lower(s.role), 1, ?3) = ?2 OR substr(lower(s.title), 1, ?3) = ?2") +
                    ") ORDER BY live.session_id LIMIT ?4";
                auto select = Statement::create(db, sql);
                if (!select)
                {
                    return std::unexpected(select.error());
                }
                if (auto r = select->bind(1, workspace_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = select->bind(2, std::string_view(lowered)); !r)
                {
                    return std::unexpected(r.error());
                }
                if (!exact)
                {
                    if (auto r = select->bind(3, static_cast<std::int64_t>(lowered.size())); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                if (auto r = select->bind(4, kMaxAmbiguousCandidates); !r)
                {
                    return std::unexpected(r.error());
                }
                std::vector<ResolvedSessionMention> found;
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
                    found.push_back(ResolvedSessionMention{.session_id = select->column_text(0), .lineage_id = select->column_text(1)});
                }
                if (found.size() == 1)
                {
                    return SessionLookup{.hit = std::move(found.front()), .ambiguous = {}};
                }
                if (found.size() > 1)
                {
                    SessionLookup ambiguous;
                    for (const auto& candidate : found)
                    {
                        ambiguous.ambiguous.push_back(candidate.session_id);
                    }
                    return ambiguous;
                }
                // No match in the exact tier: try the prefix tier.
            }
            return SessionLookup{};
        }
    } // namespace

    std::expected<ResolvedMentions, Error> resolve_mentions(
        Database& db, std::int64_t workspace_id, std::string_view text, const std::vector<std::string>& explicit_mentions)
    {
        ResolvedMentions out;
        std::unordered_set<std::string> seen_tokens;
        std::unordered_set<std::int64_t> seen_principals;
        std::unordered_set<std::string> seen_lineages;

        const auto note_unresolved = [&](std::string token) {
            if (seen_tokens.insert(token).second)
            {
                out.unresolved.push_back(std::move(token));
            }
        };

        const auto resolve_one = [&](const Token& token) -> std::expected<void, Error> {
            auto key = normalized(token);
            if (seen_tokens.contains(key))
            {
                return {};
            }
            if (seen_tokens.size() >= kMaxMentionTokens)
            {
                return {};
            }
            seen_tokens.insert(key);
            if (token.kind == TokenKind::Principal)
            {
                auto hit = lookup_principal(db, workspace_id, token.value);
                if (!hit)
                {
                    return std::unexpected(hit.error());
                }
                if (!*hit)
                {
                    out.unresolved.push_back(std::move(key));
                }
                else if (seen_principals.insert((*hit)->principal_id).second)
                {
                    out.principals.push_back(std::move(**hit));
                }
                return {};
            }
            auto hit = token.kind == TokenKind::SessionName ? lookup_session_by_name(db, workspace_id, token.value)
                                                            : lookup_session(db, workspace_id, token.value);
            if (!hit)
            {
                return std::unexpected(hit.error());
            }
            if (!hit->hit)
            {
                if (!hit->ambiguous.empty())
                {
                    out.ambiguous.push_back(AmbiguousSessionMention{.token = key, .session_ids = std::move(hit->ambiguous)});
                }
                out.unresolved.push_back(std::move(key));
            }
            else if (seen_lineages.insert(hit->hit->lineage_id).second)
            {
                out.sessions.push_back(std::move(*hit->hit));
            }
            return {};
        };

        for (const auto& token : scan_text(text))
        {
            if (auto r = resolve_one(token); !r)
            {
                return std::unexpected(r.error());
            }
        }
        for (const auto& entry : explicit_mentions)
        {
            auto token = parse_explicit(entry);
            if (!token)
            {
                if (seen_tokens.size() < kMaxMentionTokens)
                {
                    note_unresolved(std::move(token.error()));
                }
                continue;
            }
            if (auto r = resolve_one(*token); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return out;
    }
} // namespace kaarne::Storage
