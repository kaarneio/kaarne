// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PgSchema.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// See PgSchema.hpp. A small SQL
// lexer, then two passes per statement: a structural pass for CREATE TABLE /
// CREATE VIRTUAL TABLE / CREATE VIEW, and the generic expression rewrite every
// statement gets. Pure functions over text: no driver, no server, no libpq --
// tests/storage_pg_render_test.cpp runs them on every gate.

namespace kaarne::Storage::Pg
{
    namespace
    {
        enum class Kind
        {
            Space,
            Comment,
            Word,
            Quoted, // an identifier, already normalised to "..."
            String, // a '...' literal, verbatim
            Number,
            Param,  // ? or ?N
            Punct,
            Raw,    // text this file inserted; emitted verbatim, never re-read
        };

        struct Tok
        {
            Kind kind = Kind::Punct;
            std::string text;
            int param = 0; // Param: the explicit N of ?N, 0 for a bare ?
        };

        [[nodiscard]] bool is_word_char(char c)
        {
            const auto u = static_cast<unsigned char>(c);
            return std::isalnum(u) != 0 || c == '_' || c == '$' || u >= 0x80;
        }

        [[nodiscard]] std::string upper(std::string_view text)
        {
            std::string out(text);
            for (char& c : out)
            {
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            }
            return out;
        }

        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            for (char& c : out)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return out;
        }

        // One past the end of the quoted run at `at` (doubled quote = escaped).
        [[nodiscard]] std::size_t skip_quoted(std::string_view sql, std::size_t at, char close)
        {
            std::size_t j = at + 1;
            while (j < sql.size())
            {
                if (sql[j] == close)
                {
                    if (close != ']' && j + 1 < sql.size() && sql[j + 1] == close)
                    {
                        j += 2;
                        continue;
                    }
                    return j + 1;
                }
                ++j;
            }
            return sql.size();
        }

        // `body` (the identifier text between its quotes, quotes undoubled)
        // as a Postgres "..." identifier.
        [[nodiscard]] std::string pg_quoted_identifier(std::string_view body)
        {
            std::string out = "\"";
            for (const char c : body)
            {
                out += c;
                if (c == '"')
                {
                    out += '"';
                }
            }
            out += '"';
            return out;
        }

        [[nodiscard]] std::vector<Tok> lex(std::string_view sql)
        {
            std::vector<Tok> out;
            std::size_t i = 0;
            const std::size_t n = sql.size();
            while (i < n)
            {
                const char c = sql[i];
                const char next = i + 1 < n ? sql[i + 1] : '\0';
                std::size_t j = i + 1;
                Tok tok;
                if (std::isspace(static_cast<unsigned char>(c)) != 0)
                {
                    while (j < n && std::isspace(static_cast<unsigned char>(sql[j])) != 0)
                    {
                        ++j;
                    }
                    tok.kind = Kind::Space;
                }
                else if (c == '-' && next == '-')
                {
                    const std::size_t eol = sql.find('\n', i);
                    j = eol == std::string_view::npos ? n : eol + 1;
                    tok.kind = Kind::Comment;
                }
                else if (c == '/' && next == '*')
                {
                    const std::size_t end = sql.find("*/", i + 2);
                    j = end == std::string_view::npos ? n : end + 2;
                    tok.kind = Kind::Comment;
                }
                else if (c == '\'')
                {
                    j = skip_quoted(sql, i, '\'');
                    tok.kind = Kind::String;
                }
                else if (c == '"' || c == '`' || c == '[')
                {
                    const char close = c == '[' ? ']' : c;
                    j = skip_quoted(sql, i, close);
                    std::string body;
                    const std::size_t body_end = j > i + 1 && sql[j - 1] == close ? j - 1 : j;
                    for (std::size_t k = i + 1; k < body_end; ++k)
                    {
                        body += sql[k];
                        if (close != ']' && sql[k] == close && k + 1 < body_end && sql[k + 1] == close)
                        {
                            ++k; // a doubled quote is one character of the name
                        }
                    }
                    out.push_back(Tok{Kind::Quoted, pg_quoted_identifier(body), 0});
                    i = j;
                    continue;
                }
                else if (std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_' || static_cast<unsigned char>(c) >= 0x80)
                {
                    while (j < n && is_word_char(sql[j]))
                    {
                        ++j;
                    }
                    tok.kind = Kind::Word;
                }
                else if (std::isdigit(static_cast<unsigned char>(c)) != 0 || (c == '.' && std::isdigit(static_cast<unsigned char>(next)) != 0))
                {
                    if (c == '0' && (next == 'x' || next == 'X'))
                    {
                        j = i + 2;
                        while (j < n && std::isxdigit(static_cast<unsigned char>(sql[j])) != 0)
                        {
                            ++j;
                        }
                    }
                    else
                    {
                        while (j < n && (std::isdigit(static_cast<unsigned char>(sql[j])) != 0 || sql[j] == '.'))
                        {
                            ++j;
                        }
                        if (j < n && (sql[j] == 'e' || sql[j] == 'E'))
                        {
                            std::size_t k = j + 1;
                            if (k < n && (sql[k] == '+' || sql[k] == '-'))
                            {
                                ++k;
                            }
                            if (k < n && std::isdigit(static_cast<unsigned char>(sql[k])) != 0)
                            {
                                j = k;
                                while (j < n && std::isdigit(static_cast<unsigned char>(sql[j])) != 0)
                                {
                                    ++j;
                                }
                            }
                        }
                    }
                    tok.kind = Kind::Number;
                }
                else if (c == '?')
                {
                    int number = 0;
                    while (j < n && std::isdigit(static_cast<unsigned char>(sql[j])) != 0)
                    {
                        number = number * 10 + (sql[j] - '0');
                        ++j;
                    }
                    tok.kind = Kind::Param;
                    tok.param = number;
                }
                else
                {
                    static constexpr std::array<std::string_view, 9> kTwo{"||", "<=", ">=", "<>", "!=", "==", "<<", ">>", "::"};
                    const std::string_view two = sql.substr(i, 2);
                    if (std::find(kTwo.begin(), kTwo.end(), two) != kTwo.end())
                    {
                        j = i + 2;
                    }
                    tok.kind = Kind::Punct;
                }
                tok.text = std::string(sql.substr(i, j - i));
                out.push_back(std::move(tok));
                i = j;
            }
            return out;
        }

        [[nodiscard]] bool insignificant(const Tok& t)
        {
            return t.kind == Kind::Space || t.kind == Kind::Comment;
        }

        [[nodiscard]] bool is_word(const Tok& t, std::string_view word_upper)
        {
            if (t.kind != Kind::Word || t.text.size() != word_upper.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < word_upper.size(); ++i)
            {
                if (std::toupper(static_cast<unsigned char>(t.text[i])) != static_cast<unsigned char>(word_upper[i]))
                {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool is_punct(const Tok& t, std::string_view text)
        {
            return t.kind == Kind::Punct && t.text == text;
        }

        // The first significant index in [from, end), or end.
        [[nodiscard]] std::size_t sig(const std::vector<Tok>& toks, std::size_t from, std::size_t end)
        {
            while (from < end && insignificant(toks[from]))
            {
                ++from;
            }
            return from;
        }

        // The index of the ')' matching the '(' at `open`, or `end` when unbalanced.
        [[nodiscard]] std::size_t matching_paren(const std::vector<Tok>& toks, std::size_t open, std::size_t end)
        {
            int depth = 0;
            for (std::size_t i = open; i < end; ++i)
            {
                if (is_punct(toks[i], "("))
                {
                    ++depth;
                }
                else if (is_punct(toks[i], ")"))
                {
                    --depth;
                    if (depth == 0)
                    {
                        return i;
                    }
                }
            }
            return end;
        }

        struct Range
        {
            std::size_t begin = 0;
            std::size_t end = 0;
        };

        // The top-level comma-separated pieces of (open, close).
        [[nodiscard]] std::vector<Range> split_top(const std::vector<Tok>& toks, std::size_t begin, std::size_t end)
        {
            std::vector<Range> out;
            int depth = 0;
            std::size_t start = begin;
            for (std::size_t i = begin; i < end; ++i)
            {
                if (is_punct(toks[i], "("))
                {
                    ++depth;
                }
                else if (is_punct(toks[i], ")"))
                {
                    --depth;
                }
                else if (depth == 0 && is_punct(toks[i], ","))
                {
                    out.push_back(Range{start, i});
                    start = i + 1;
                }
            }
            if (start < end || !out.empty())
            {
                out.push_back(Range{start, end});
            }
            return out;
        }

        // `r` without leading/trailing insignificant tokens.
        [[nodiscard]] Range trimmed(const std::vector<Tok>& toks, Range r)
        {
            while (r.begin < r.end && insignificant(toks[r.begin]))
            {
                ++r.begin;
            }
            while (r.end > r.begin && insignificant(toks[r.end - 1]))
            {
                --r.end;
            }
            return r;
        }

        [[nodiscard]] std::string raw_text(const std::vector<Tok>& toks, Range r)
        {
            std::string out;
            for (std::size_t i = r.begin; i < r.end; ++i)
            {
                out += toks[i].text;
            }
            return out;
        }

        // r (trimmed) is exactly one string literal whose value is `value`.
        [[nodiscard]] std::optional<std::string> string_value(const std::vector<Tok>& toks, Range r)
        {
            r = trimmed(toks, r);
            if (r.end != r.begin + 1 || toks[r.begin].kind != Kind::String)
            {
                return std::nullopt;
            }
            const std::string& t = toks[r.begin].text;
            if (t.size() < 2)
            {
                return std::nullopt;
            }
            std::string value;
            for (std::size_t i = 1; i + 1 < t.size(); ++i)
            {
                value += t[i];
                if (t[i] == '\'' && i + 2 < t.size() && t[i + 1] == '\'')
                {
                    ++i;
                }
            }
            return value;
        }

        [[nodiscard]] std::string sql_string(std::string_view value)
        {
            std::string out = "'";
            for (const char c : value)
            {
                out += c;
                if (c == '\'')
                {
                    out += '\'';
                }
            }
            out += '\'';
            return out;
        }

        // Words that end an operand of LIKE / GLOB at its own depth.
        [[nodiscard]] bool ends_operand(const Tok& t)
        {
            static constexpr std::array<std::string_view, 30> kStop{
                "AND", "OR", "THEN", "WHEN", "ELSE", "END", "ESCAPE", "ORDER", "GROUP", "LIMIT",
                "UNION", "EXCEPT", "INTERSECT", "HAVING", "WINDOW", "OFFSET", "ON", "WHERE", "FROM", "AS",
                "COLLATE", "IS", "LIKE", "GLOB", "ILIKE", "RETURNING", "DO", "BETWEEN", "IN", "NOT"};
            if (t.kind == Kind::Word)
            {
                const std::string u = upper(t.text);
                return std::find(kStop.begin(), kStop.end(), u) != kStop.end();
            }
            if (t.kind == Kind::Punct)
            {
                static constexpr std::array<std::string_view, 10> kOps{",", ";", ")", "=", "==", "<", ">", "<=", ">=", "<>"};
                return std::find(kOps.begin(), kOps.end(), std::string_view(t.text)) != kOps.end() || t.text == "!=";
            }
            return false;
        }

        // [from, end) cut at the first operand-ending token at depth 0, trimmed.
        [[nodiscard]] Range operand(const std::vector<Tok>& toks, std::size_t from, std::size_t end)
        {
            int depth = 0;
            std::size_t i = from;
            for (; i < end; ++i)
            {
                if (is_punct(toks[i], "("))
                {
                    ++depth;
                    continue;
                }
                if (is_punct(toks[i], ")"))
                {
                    if (depth == 0)
                    {
                        break;
                    }
                    --depth;
                    continue;
                }
                if (depth == 0 && i > sig(toks, from, end) && ends_operand(toks[i]))
                {
                    break;
                }
            }
            Range r{from, i};
            while (r.end > r.begin && insignificant(toks[r.end - 1]))
            {
                --r.end;
            }
            return r;
        }

        struct Ctx
        {
            int largest_param = 0;
            std::vector<int> used_params; // every $N written (repeats allowed)
            // The store parameter behind each probe written so far; the probe is
            // written as kProbeMark<k>kProbeMark and numbered by render() once param_count is known.
            bool probe_null_tests = true;
            std::vector<int> null_probes;
            bool on_conflict_ignore = false;
            std::optional<std::string> error;
        };

        // A unit separator never occurs in Kaarne's SQL; render() turns probing off for a text that has one.
        inline constexpr char kProbeMark = '\x1F';

        // The parameter at `at` is the whole operand of a following IS [NOT] NULL --
        // `?2 IS NULL`, `(?3 IS NOT NULL AND ...`, `WHEN ?3 IS NULL` -- and not the tail of a larger
        // operand (`a = ?1 IS NULL` tests `a = ?1`, `x || ?1 IS NULL` tests the concatenation): the
        // token before it starts an operand, so splitting the parameter changes nothing but its typing.
        [[nodiscard]] bool bare_null_test_operand(const std::vector<Tok>& toks, std::size_t at)
        {
            std::size_t k = sig(toks, at + 1, toks.size());
            if (k >= toks.size() || !is_word(toks[k], "IS"))
            {
                return false;
            }
            k = sig(toks, k + 1, toks.size());
            if (k < toks.size() && is_word(toks[k], "NOT"))
            {
                k = sig(toks, k + 1, toks.size());
            }
            if (k >= toks.size() || !is_word(toks[k], "NULL"))
            {
                return false;
            }
            std::size_t p = at;
            while (p > 0 && insignificant(toks[p - 1]))
            {
                --p;
            }
            if (p == 0)
            {
                return true;
            }
            const Tok& before = toks[p - 1];
            if (is_punct(before, "(") || is_punct(before, ","))
            {
                return true;
            }
            static constexpr std::array<std::string_view, 10> kStarts{"WHERE", "AND", "OR", "NOT", "WHEN", "THEN", "ELSE", "ON", "SELECT", "HAVING"};
            return std::any_of(kStarts.begin(), kStarts.end(), [&](std::string_view w) { return is_word(before, w); });
        }

        // strftime's format -> to_char's; nullopt for a conversion SQLite has
        // and to_char does not (the caller reports it).
        [[nodiscard]] std::optional<std::string> to_char_format(std::string_view fmt, bool& uses_fraction)
        {
            std::string out;
            std::string literal;
            const auto flush = [&] {
                if (literal.empty())
                {
                    return;
                }
                const bool letters = std::any_of(literal.begin(), literal.end(), [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; });
                out += letters ? "\"" + literal + "\"" : literal;
                literal.clear();
            };
            for (std::size_t i = 0; i < fmt.size(); ++i)
            {
                if (fmt[i] != '%' || i + 1 >= fmt.size())
                {
                    literal += fmt[i];
                    continue;
                }
                const char spec = fmt[++i];
                if (spec == '%')
                {
                    literal += '%';
                    continue;
                }
                flush();
                switch (spec)
                {
                case 'Y': out += "YYYY"; break;
                case 'm': out += "MM"; break;
                case 'd': out += "DD"; break;
                case 'H': out += "HH24"; break;
                case 'M': out += "MI"; break;
                case 'S': out += "SS"; break;
                case 'f':
                    out += "SS.MS";
                    uses_fraction = true;
                    break;
                case 'j': out += "DDD"; break;
                default: return std::nullopt;
                }
            }
            flush();
            return out;
        }

        class Emitter
        {
        public:
            Emitter(const std::vector<Tok>& toks, Ctx& ctx, bool top_level) : toks_(toks), ctx_(ctx), top_level_(top_level) {}

            [[nodiscard]] std::string emit(Range r)
            {
                std::string out;
                int depth = 0;
                bool conflict_done = false;
                std::size_t i = r.begin;
                while (i < r.end)
                {
                    const Tok& t = toks_[i];
                    switch (t.kind)
                    {
                    case Kind::Param:
                    {
                        const int n = t.param > 0 ? t.param : ctx_.largest_param + 1;
                        ctx_.largest_param = std::max(ctx_.largest_param, n);
                        if (ctx_.probe_null_tests && bare_null_test_operand(toks_, i))
                        {
                            out += kProbeMark + std::to_string(ctx_.null_probes.size()) + kProbeMark;
                            ctx_.null_probes.push_back(n);
                            ++i;
                            continue;
                        }
                        ctx_.used_params.push_back(n);
                        out += "$" + std::to_string(n);
                        ++i;
                        continue;
                    }
                    case Kind::Punct:
                        if (t.text == "==")
                        {
                            out += "=";
                        }
                        else
                        {
                            depth += t.text == "(" ? 1 : (t.text == ")" ? -1 : 0);
                            out += t.text;
                        }
                        ++i;
                        continue;
                    case Kind::Word:
                        break;
                    default:
                        out += t.text;
                        ++i;
                        continue;
                    }

                    const std::string u = upper(t.text);
                    const std::size_t j = sig(toks_, i + 1, r.end);

                    // A type word (INTEGER, INT, REAL, BLOB) is mapped only in a TYPE position. In a
                    // name position -- a table called `blob`: CREATE TABLE blob, FROM blob, INTO blob,
                    // ON blob(...), blob.content -- it is an identifier and stays as written. Mapping it
                    // there created the table as BYTEA, so every FK to blob(blob_id) waited forever.
                    if ((u == "INTEGER" || u == "INT" || u == "REAL" || u == "BLOB") && identifier_position(r, i, j))
                    {
                        out += t.text;
                        ++i;
                        continue;
                    }
                    if (u == "INTEGER" || u == "INT")
                    {
                        out += "BIGINT";
                        ++i;
                        continue;
                    }
                    if (u == "REAL")
                    {
                        out += "DOUBLE PRECISION";
                        ++i;
                        continue;
                    }
                    if (u == "BLOB")
                    {
                        out += "BYTEA";
                        ++i;
                        continue;
                    }
                    if (u == "AUTOINCREMENT")
                    {
                        ++i;
                        continue;
                    }
                    if (u == "CURRENT_TIMESTAMP")
                    {
                        out += "to_char(now() AT TIME ZONE 'UTC', 'YYYY-MM-DD HH24:MI:SS')";
                        ++i;
                        continue;
                    }
                    if (u == "CURRENT_DATE")
                    {
                        out += "to_char(now() AT TIME ZONE 'UTC', 'YYYY-MM-DD')";
                        ++i;
                        continue;
                    }
                    if (u == "INSERT" && j < r.end && is_word(toks_[j], "OR"))
                    {
                        const std::size_t k = sig(toks_, j + 1, r.end);
                        if (k < r.end && is_word(toks_[k], "IGNORE"))
                        {
                            ctx_.on_conflict_ignore = true;
                            out += t.text;
                            i = k + 1;
                            continue;
                        }
                        if (k < r.end && is_word(toks_[k], "ABORT"))
                        {
                            out += t.text; // ABORT is the default conflict resolution
                            i = k + 1;
                            continue;
                        }
                        fail("INSERT OR " + (k < r.end ? toks_[k].text : std::string()) + " has no Postgres rendering");
                        return out;
                    }
                    if (u == "PRAGMA")
                    {
                        fail("PRAGMA has no Postgres rendering (" + raw_text(toks_, Range{i, std::min(r.end, i + 4)}) + "...)");
                        return out;
                    }
                    if (u == "IS")
                    {
                        bool negated = false;
                        std::size_t k = j;
                        if (k < r.end && is_word(toks_[k], "NOT"))
                        {
                            negated = true;
                            k = sig(toks_, k + 1, r.end);
                        }
                        const bool keyword_rhs = k < r.end && (is_word(toks_[k], "NULL") || is_word(toks_[k], "TRUE") || is_word(toks_[k], "FALSE") ||
                                                               is_word(toks_[k], "DISTINCT") || is_word(toks_[k], "UNKNOWN"));
                        if (keyword_rhs)
                        {
                            out += t.text;
                            ++i;
                            continue;
                        }
                        out += negated ? "IS DISTINCT FROM " : "IS NOT DISTINCT FROM ";
                        i = k;
                        continue;
                    }
                    if (u == "LIKE" || u == "ILIKE")
                    {
                        const Range rhs = operand(toks_, i + 1, r.end);
                        out += "ILIKE";
                        out += sub(rhs);
                        const std::size_t after = sig(toks_, rhs.end, r.end);
                        if (!(after < r.end && is_word(toks_[after], "ESCAPE")))
                        {
                            out += " ESCAPE ''";
                        }
                        i = rhs.end;
                        continue;
                    }
                    if (u == "GLOB")
                    {
                        const Range rhs = operand(toks_, i + 1, r.end);
                        // `x NOT GLOB p`: NOT was already written; Postgres spells the negated
                        // regex match `!~` (`NOT ~` is a syntax error, 42601).
                        strip_trailing_not(out);
                        if (const auto literal = string_value(toks_, rhs))
                        {
                            out += "~ " + sql_string(glob_to_regex(*literal));
                        }
                        else
                        {
                            out += "~ kaarne_glob(" + sub(trimmed(toks_, rhs)) + ")";
                        }
                        i = rhs.end;
                        continue;
                    }
                    if (u == "ORDER" && j < r.end && is_word(toks_[j], "BY"))
                    {
                        out += t.text;
                        out += raw_text(toks_, Range{i + 1, j + 1});
                        i = emit_order_by(j + 1, r.end, out);
                        continue;
                    }
                    if (u == "RETURNING" && top_level_ && depth == 0 && ctx_.on_conflict_ignore && !conflict_done)
                    {
                        out += "ON CONFLICT DO NOTHING ";
                        conflict_done = true;
                        out += t.text;
                        ++i;
                        continue;
                    }
                    if (j < r.end && is_punct(toks_[j], "("))
                    {
                        const std::size_t close = matching_paren(toks_, j, r.end);
                        if (close < r.end)
                        {
                            if (auto call = emit_call(u, j, close))
                            {
                                out += *call;
                                i = close + 1;
                                continue;
                            }
                        }
                    }
                    out += t.text;
                    ++i;
                }
                if (top_level_ && ctx_.on_conflict_ignore && !conflict_done)
                {
                    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())) != 0)
                    {
                        out.pop_back();
                    }
                    out += " ON CONFLICT DO NOTHING";
                }
                return out;
            }

        private:
            // True when the word at `i` names something (table / qualifier) rather than a type:
            // followed or preceded by '.', or preceded by a keyword that takes a table name.
            [[nodiscard]] bool identifier_position(Range r, std::size_t i, std::size_t next) const
            {
                if (next < r.end && is_punct(toks_[next], "."))
                {
                    return true;
                }
                std::size_t k = i;
                while (k > r.begin)
                {
                    --k;
                    if (insignificant(toks_[k]))
                    {
                        continue;
                    }
                    if (is_punct(toks_[k], "."))
                    {
                        return true;
                    }
                    for (const char* keyword : {"TABLE", "EXISTS", "FROM", "JOIN", "INTO", "UPDATE", "REFERENCES", "ON"})
                    {
                        if (is_word(toks_[k], keyword))
                        {
                            return true;
                        }
                    }
                    return false;
                }
                return false;
            }

            // Turns a just-written trailing "NOT" (a whole word) into "!" so that the "~" that
            // follows reads "!~". Leaves `out` alone when it does not end with the word NOT.
            static void strip_trailing_not(std::string& out)
            {
                std::size_t e = out.size();
                while (e > 0 && std::isspace(static_cast<unsigned char>(out[e - 1])) != 0)
                {
                    --e;
                }
                if (e < 3)
                {
                    return;
                }
                const std::string word = upper(out.substr(e - 3, 3));
                const bool boundary = e == 3 || !(std::isalnum(static_cast<unsigned char>(out[e - 4])) != 0 || out[e - 4] == '_');
                if (word == "NOT" && boundary)
                {
                    out.erase(e - 3);
                    out += "!";
                }
            }

            void fail(std::string message)
            {
                if (!ctx_.error)
                {
                    ctx_.error = std::move(message);
                }
            }

            [[nodiscard]] std::string sub(Range r)
            {
                Emitter inner(toks_, ctx_, false);
                return inner.emit(r);
            }

            // ORDER BY items from `from`: each item without NULLS gets
            // SQLite's NULL placement. Returns the index the caller resumes at.
            [[nodiscard]] std::size_t emit_order_by(std::size_t from, std::size_t end, std::string& out)
            {
                static constexpr std::array<std::string_view, 9> kEnd{"LIMIT", "OFFSET", "UNION", "EXCEPT", "INTERSECT", "ROWS", "RANGE", "GROUPS", "FETCH"};
                int depth = 0;
                std::size_t stop = from;
                for (; stop < end; ++stop)
                {
                    const Tok& t = toks_[stop];
                    if (is_punct(t, "("))
                    {
                        ++depth;
                    }
                    else if (is_punct(t, ")"))
                    {
                        if (depth == 0)
                        {
                            break;
                        }
                        --depth;
                    }
                    else if (depth == 0 && (is_punct(t, ";") || (t.kind == Kind::Word && std::find(kEnd.begin(), kEnd.end(), upper(t.text)) != kEnd.end())))
                    {
                        break;
                    }
                }
                const std::vector<Range> items = split_top(toks_, from, stop);
                for (std::size_t n = 0; n < items.size(); ++n)
                {
                    if (n > 0)
                    {
                        out += ",";
                    }
                    Range item = items[n];
                    std::size_t content_end = item.end;
                    while (content_end > item.begin && insignificant(toks_[content_end - 1]))
                    {
                        --content_end;
                    }
                    out += sub(Range{item.begin, content_end});
                    bool has_nulls = false;
                    bool descending = false;
                    int d = 0;
                    for (std::size_t k = item.begin; k < content_end; ++k)
                    {
                        if (is_punct(toks_[k], "("))
                        {
                            ++d;
                        }
                        else if (is_punct(toks_[k], ")"))
                        {
                            --d;
                        }
                        else if (d == 0 && is_word(toks_[k], "NULLS"))
                        {
                            has_nulls = true;
                        }
                    }
                    const std::size_t last = content_end > item.begin ? content_end - 1 : item.begin;
                    descending = content_end > item.begin && is_word(toks_[last], "DESC");
                    if (!has_nulls && content_end > item.begin)
                    {
                        out += descending ? " NULLS LAST" : " NULLS FIRST";
                    }
                    out += raw_text(toks_, Range{content_end, item.end});
                }
                return stop;
            }

            // A timestamp expression for SQLite's (time-value, modifier...) args.
            [[nodiscard]] std::optional<std::string> timestamp(const std::vector<Range>& args, bool fraction)
            {
                const std::string now = fraction ? "(clock_timestamp() AT TIME ZONE 'UTC')" : "(now() AT TIME ZONE 'UTC')";
                if (args.empty())
                {
                    return now;
                }
                std::vector<Range> mods;
                for (std::size_t n = 1; n < args.size(); ++n)
                {
                    mods.push_back(trimmed(toks_, args[n]));
                }
                std::string base;
                const auto value = string_value(toks_, args[0]);
                const auto unixepoch = std::find_if(mods.begin(), mods.end(), [&](Range m) {
                    const auto v = string_value(toks_, m);
                    return v && lower(*v) == "unixepoch";
                });
                if (value && lower(*value) == "now")
                {
                    base = now;
                }
                else if (unixepoch != mods.end())
                {
                    base = "(to_timestamp(CAST(" + sub(trimmed(toks_, args[0])) + " AS DOUBLE PRECISION)) AT TIME ZONE 'UTC')";
                    mods.erase(unixepoch);
                }
                else
                {
                    base = "CAST(" + sub(trimmed(toks_, args[0])) + " AS timestamp)";
                }
                for (const Range m : mods)
                {
                    if (const auto v = string_value(toks_, m))
                    {
                        const std::string mod = lower(*v);
                        if (mod == "utc" || mod == "localtime")
                        {
                            continue; // every Kaarne session runs TimeZone=UTC
                        }
                        if (mod == "start of day" || mod == "start of month" || mod == "start of year")
                        {
                            base = "date_trunc('" + mod.substr(9) + "', " + base + ")";
                            continue;
                        }
                        base = "(" + base + " + CAST(" + sql_string(*v) + " AS interval))";
                        continue;
                    }
                    base = "(" + base + " + CAST(" + sub(trimmed(toks_, m)) + " AS interval))";
                }
                return base;
            }

            // A rewritten call `name(args)`, or nullopt to emit it unchanged.
            [[nodiscard]] std::optional<std::string> emit_call(const std::string& name, std::size_t open, std::size_t close)
            {
                const std::vector<Range> args = split_top(toks_, open + 1, close);
                const auto arg = [&](std::size_t n) { return sub(args[n]); };
                const auto is_random16 = [&](Range r, std::string_view outer) {
                    // r is `outer(randomblob(16))`
                    r = trimmed(toks_, r);
                    std::vector<const Tok*> s;
                    for (std::size_t k = r.begin; k < r.end; ++k)
                    {
                        if (!insignificant(toks_[k]))
                        {
                            s.push_back(&toks_[k]);
                        }
                    }
                    return s.size() == 7 && is_word(*s[0], outer) && is_punct(*s[1], "(") && is_word(*s[2], "RANDOMBLOB") && is_punct(*s[3], "(") &&
                           s[4]->kind == Kind::Number && s[4]->text == "16" && is_punct(*s[5], ")") && is_punct(*s[6], ")");
                };
                const auto join_args = [&](std::size_t from) {
                    std::string out;
                    for (std::size_t n = from; n < args.size(); ++n)
                    {
                        out += (n > from ? "," : "") + arg(n);
                    }
                    return out;
                };

                if (name == "DATETIME" || name == "DATE" || name == "TIME")
                {
                    const std::string fmt = name == "DATETIME" ? "YYYY-MM-DD HH24:MI:SS" : (name == "DATE" ? "YYYY-MM-DD" : "HH24:MI:SS");
                    const auto ts = timestamp(args, false);
                    return "to_char(" + *ts + ", '" + fmt + "')";
                }
                if (name == "STRFTIME" || name == "JULIANDAY" || name == "UNIXEPOCH")
                {
                    std::vector<Range> time_args = args;
                    bool fraction = false;
                    std::optional<std::string> fmt;
                    if (name == "STRFTIME")
                    {
                        const auto literal = args.empty() ? std::nullopt : string_value(toks_, args[0]);
                        if (!literal)
                        {
                            fail("strftime with a non-literal format has no Postgres rendering");
                            return std::string();
                        }
                        time_args.erase(time_args.begin());
                        if (*literal != "%s")
                        {
                            fmt = to_char_format(*literal, fraction);
                            if (!fmt)
                            {
                                fail("strftime format '" + *literal + "' has no Postgres rendering");
                                return std::string();
                            }
                        }
                    }
                    const auto ts = timestamp(time_args, fraction);
                    if (name == "JULIANDAY")
                    {
                        return "(EXTRACT(EPOCH FROM " + *ts + ") / 86400.0 + 2440587.5)";
                    }
                    if (!fmt)
                    {
                        return "CAST(EXTRACT(EPOCH FROM " + *ts + ") AS BIGINT)";
                    }
                    return "to_char(" + *ts + ", '" + *fmt + "')";
                }
                if (name == "LOWER" && args.size() == 1 && is_random16(args[0], "HEX"))
                {
                    return std::string("replace(gen_random_uuid()::text, '-', '')");
                }
                if (name == "HEX" && args.size() == 1)
                {
                    const Range a = trimmed(toks_, args[0]);
                    const std::string inner = raw_text(toks_, a);
                    if (upper(inner) == "RANDOMBLOB(16)")
                    {
                        return std::string("upper(replace(gen_random_uuid()::text, '-', ''))");
                    }
                    return std::nullopt;
                }
                if (name == "RANDOMBLOB")
                {
                    fail("randomblob outside lower(hex(randomblob(16))) has no Postgres rendering");
                    return std::string();
                }
                if (name == "INSTR")
                {
                    return "strpos(" + join_args(0) + ")";
                }
                if (name == "SUBSTR" && (args.size() == 2 || args.size() == 3))
                {
                    // Postgres has substr(text|bytea, integer[, integer]) only: a bound int64
                    // start/length arrives typed bigint (42883 substr(text, integer, bigint)).
                    // A store cannot write the cast itself -- CAST(x AS INTEGER) renders as BIGINT
                    // above -- so the int4 cast is added here, like ROUND's precision argument.
                    const auto bare = [&](std::size_t n) { return sub(trimmed(toks_, args[n])); };
                    std::string out = "substr(" + bare(0) + ", CAST(" + bare(1) + " AS INTEGER)";
                    if (args.size() == 3)
                    {
                        out += ", CAST(" + bare(2) + " AS INTEGER)";
                    }
                    return out + ")";
                }
                if (name == "IFNULL")
                {
                    return "coalesce(" + join_args(0) + ")";
                }
                if (name == "LAST_INSERT_ROWID")
                {
                    return std::string("lastval()");
                }
                if ((name == "MAX" || name == "MIN") && args.size() >= 2)
                {
                    return std::string(name == "MAX" ? "GREATEST(" : "LEAST(") + join_args(0) + ")";
                }
                if (name == "ROUND" && args.size() == 2)
                {
                    return "round(CAST(" + sub(trimmed(toks_, args[0])) + " AS NUMERIC), CAST(" + sub(trimmed(toks_, args[1])) + " AS INTEGER))";
                }
                if (name == "TOTAL" && args.size() == 1)
                {
                    return "coalesce(sum(CAST(" + sub(trimmed(toks_, args[0])) + " AS DOUBLE PRECISION)), 0.0)";
                }
                if (name == "GROUP_CONCAT" && !args.empty())
                {
                    Range first = trimmed(toks_, args[0]);
                    std::string distinct;
                    if (first.begin < first.end && is_word(toks_[first.begin], "DISTINCT"))
                    {
                        distinct = "DISTINCT ";
                        first.begin = sig(toks_, first.begin + 1, first.end);
                    }
                    const std::string separator = args.size() > 1 ? arg(1) : std::string("','");
                    return "string_agg(" + distinct + "CAST(" + sub(first) + " AS TEXT), " + separator + ")";
                }
                return std::nullopt;
            }

            const std::vector<Tok>& toks_;
            Ctx& ctx_;
            bool top_level_ = false;
        };

        // `at` is IF of "IF NOT EXISTS": the index of the first significant
        // token after EXISTS.
        [[nodiscard]] std::size_t skip_if_not_exists(const std::vector<Tok>& toks, std::size_t at)
        {
            const std::size_t not_at = sig(toks, at + 1, toks.size());
            const std::size_t exists_at = sig(toks, not_at + 1, toks.size());
            return sig(toks, exists_at + 1, toks.size());
        }

        [[nodiscard]] Tok raw(std::string text)
        {
            return Tok{Kind::Raw, std::move(text), 0};
        }

        // The words after CREATE (TEMP, TABLE, VIRTUAL...), uppercased, with
        // their indices.
        struct Head
        {
            std::vector<std::pair<std::string, std::size_t>> words;
        };

        [[nodiscard]] Head head_words(const std::vector<Tok>& toks, std::size_t count)
        {
            Head h;
            std::size_t i = sig(toks, 0, toks.size());
            while (i < toks.size() && h.words.size() < count && toks[i].kind == Kind::Word)
            {
                h.words.emplace_back(upper(toks[i].text), i);
                i = sig(toks, i + 1, toks.size());
            }
            return h;
        }

        [[nodiscard]] bool fk_tail_word(const Tok& t)
        {
            // No FK `MATCH` clause: Kaarne's schema has none, and SQLite parses but ignores it while Postgres
            // would enforce it, so it is deliberately not carried over -- were one ever written, its words
            // stay in the column text and the server refuses the statement by name (never a silent change).
            static constexpr std::array<std::string_view, 13> kWords{
                "ON", "DELETE", "UPDATE", "CASCADE", "RESTRICT", "NO", "ACTION", "SET", "NULL", "DEFAULT", "DEFERRABLE", "INITIALLY", "DEFERRED"};
            if (t.kind != Kind::Word)
            {
                return false;
            }
            const std::string u = upper(t.text);
            if (u == "IMMEDIATE") // INITIALLY IMMEDIATE
            {
                return true;
            }
            if (u == "NOT")
            {
                return true; // NOT DEFERRABLE (a NOT NULL never follows a REFERENCES clause's own words... see the caller)
            }
            return std::find(kWords.begin(), kWords.end(), u) != kWords.end();
        }

        // The end of a REFERENCES clause starting at `ref` (the REFERENCES word).
        [[nodiscard]] std::size_t references_end(const std::vector<Tok>& toks, std::size_t ref, std::size_t end)
        {
            std::size_t i = sig(toks, ref + 1, end); // the table name
            if (i >= end)
            {
                return end;
            }
            std::size_t last = i + 1;
            std::size_t k = sig(toks, last, end);
            if (k < end && is_punct(toks[k], "("))
            {
                last = matching_paren(toks, k, end) + 1;
                k = sig(toks, last, end);
            }
            while (k < end && fk_tail_word(toks[k]))
            {
                // NOT NULL after a REFERENCES clause is a column constraint, not FK syntax.
                if (is_word(toks[k], "NOT"))
                {
                    const std::size_t n = sig(toks, k + 1, end);
                    if (!(n < end && is_word(toks[n], "DEFERRABLE")))
                    {
                        break;
                    }
                }
                // SET NULL / SET DEFAULT only follow ON DELETE|UPDATE; DEFAULT alone starts a column default.
                if (is_word(toks[k], "DEFAULT") || is_word(toks[k], "NULL"))
                {
                    const std::size_t p = [&] {
                        std::size_t q = k;
                        while (q > ref && insignificant(toks[q - 1]))
                        {
                            --q;
                        }
                        return q > ref ? q - 1 : ref;
                    }();
                    if (!is_word(toks[p], "SET"))
                    {
                        break;
                    }
                }
                last = k + 1;
                k = sig(toks, last, end);
            }
            return last;
        }

        [[nodiscard]] std::string ident_text(const Tok& t)
        {
            return t.kind == Kind::Quoted ? t.text : lower(t.text);
        }

        [[nodiscard]] std::string unquoted_lower(const Tok& t)
        {
            if (t.kind == Kind::Quoted && t.text.size() >= 2)
            {
                return lower(t.text.substr(1, t.text.size() - 2));
            }
            return lower(t.text);
        }

        struct Rendered
        {
            std::vector<std::string> statements;
            std::vector<ForeignKey> fks;
            int param_count = 0;
            std::vector<int> used_params;
            std::vector<int> null_probes; // See Ctx::null_probes
        };

        // CREATE [TEMP] TABLE [IF NOT EXISTS] name ( ... ) [STRICT] [, WITHOUT ROWID]
        [[nodiscard]] std::optional<Rendered> render_create_table(const std::vector<Tok>& toks, Ctx& ctx)
        {
            // The table name follows TABLE [IF NOT EXISTS].
            std::size_t i = sig(toks, 0, toks.size());
            while (i < toks.size() && !is_word(toks[i], "TABLE"))
            {
                i = sig(toks, i + 1, toks.size());
            }
            std::size_t name_at = sig(toks, i + 1, toks.size());
            if (name_at < toks.size() && is_word(toks[name_at], "IF"))
            {
                name_at = skip_if_not_exists(toks, name_at);
            }
            if (name_at >= toks.size())
            {
                return std::nullopt;
            }
            std::size_t name_end = name_at + 1;
            // schema.table
            if (name_end + 1 < toks.size() && is_punct(toks[name_end], "."))
            {
                name_end += 2;
                name_at = name_end - 1;
            }
            const std::string table = unquoted_lower(toks[name_at]);
            const std::size_t open = sig(toks, name_end, toks.size());
            if (open >= toks.size() || !is_punct(toks[open], "("))
            {
                return std::nullopt; // CREATE TABLE ... AS SELECT: generic only
            }
            const std::size_t close = matching_paren(toks, open, toks.size());
            if (close >= toks.size())
            {
                ctx.error = "CREATE TABLE " + table + ": unbalanced parentheses";
                return std::nullopt;
            }

            bool without_rowid = false;
            for (std::size_t k = close + 1; k < toks.size(); ++k)
            {
                const Tok& t = toks[k];
                if (insignificant(t) || is_punct(t, ",") || is_punct(t, ";") || is_word(t, "STRICT"))
                {
                    continue;
                }
                if (is_word(t, "WITHOUT"))
                {
                    without_rowid = true;
                    continue;
                }
                if (is_word(t, "ROWID"))
                {
                    continue;
                }
                ctx.error = "CREATE TABLE " + table + ": table option '" + t.text + "' has no Postgres rendering";
                return std::nullopt;
            }

            Rendered rendered;
            struct Element
            {
                std::vector<Tok> toks;
            };
            std::vector<Element> elements;
            std::vector<std::string> column_names;
            std::optional<std::string> rowid_alias;
            std::optional<std::size_t> alias_element;
            std::vector<std::pair<std::string, std::string>> column_types; // name -> declared type (upper)

            for (const Range piece : split_top(toks, open + 1, close))
            {
                const Range r = trimmed(toks, piece);
                if (r.begin >= r.end)
                {
                    continue;
                }
                const Tok& first = toks[r.begin];
                const bool constraint = is_word(first, "CONSTRAINT") || is_word(first, "PRIMARY") || is_word(first, "UNIQUE") || is_word(first, "CHECK") ||
                                        is_word(first, "FOREIGN");
                if (constraint)
                {
                    // A table-level foreign key leaves the CREATE TABLE.
                    std::size_t ref = r.end;
                    bool is_fk = false;
                    for (std::size_t k = r.begin; k < r.end; ++k)
                    {
                        if (is_word(toks[k], "FOREIGN"))
                        {
                            is_fk = true;
                        }
                        if (is_word(toks[k], "REFERENCES"))
                        {
                            ref = k;
                            break;
                        }
                    }
                    if (is_fk && ref < r.end)
                    {
                        const std::size_t target = sig(toks, ref + 1, r.end);
                        std::vector<Tok> clause(toks.begin() + static_cast<std::ptrdiff_t>(r.begin), toks.begin() + static_cast<std::ptrdiff_t>(r.end));
                        Emitter e(clause, ctx, false);
                        rendered.fks.push_back(ForeignKey{table, target < r.end ? unquoted_lower(toks[target]) : std::string(), e.emit(Range{0, clause.size()})});
                        continue;
                    }
                    // PRIMARY KEY (x) over one INTEGER column: SQLite's rowid alias.
                    if (is_word(first, "PRIMARY") && !without_rowid)
                    {
                        const std::size_t p = [&] {
                            for (std::size_t k = r.begin; k < r.end; ++k)
                            {
                                if (is_punct(toks[k], "("))
                                {
                                    return k;
                                }
                            }
                            return r.end;
                        }();
                        if (p < r.end)
                        {
                            const std::size_t q = matching_paren(toks, p, r.end);
                            const std::vector<Range> cols = split_top(toks, p + 1, q);
                            if (cols.size() == 1)
                            {
                                const Range c = trimmed(toks, cols[0]);
                                if (c.end == c.begin + 1)
                                {
                                    const std::string col = unquoted_lower(toks[c.begin]);
                                    for (std::size_t e = 0; e < column_types.size(); ++e)
                                    {
                                        if (column_types[e].first == col && column_types[e].second == "INTEGER")
                                        {
                                            rowid_alias = col;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    elements.push_back(Element{std::vector<Tok>(toks.begin() + static_cast<std::ptrdiff_t>(r.begin), toks.begin() + static_cast<std::ptrdiff_t>(r.end))});
                    continue;
                }

                // A column definition.
                const std::string column = unquoted_lower(first);
                column_names.push_back(column);
                std::size_t k = sig(toks, r.begin + 1, r.end);
                std::string type;
                std::vector<std::size_t> type_tokens;
                static constexpr std::array<std::string_view, 13> kConstraintWords{
                    "CONSTRAINT", "PRIMARY", "NOT", "NULL", "UNIQUE", "CHECK", "DEFAULT", "COLLATE", "REFERENCES", "GENERATED", "AS", "AUTOINCREMENT", "ON"};
                while (k < r.end && toks[k].kind == Kind::Word && std::find(kConstraintWords.begin(), kConstraintWords.end(), upper(toks[k].text)) == kConstraintWords.end())
                {
                    type += (type.empty() ? "" : " ") + upper(toks[k].text);
                    type_tokens.push_back(k);
                    k = sig(toks, k + 1, r.end);
                }
                column_types.emplace_back(column, type);

                std::vector<Tok> element;
                bool primary_key = false;
                std::size_t ref_begin = r.end;
                std::size_t ref_end = r.end;
                for (std::size_t m = r.begin; m < r.end; ++m)
                {
                    if (is_word(toks[m], "PRIMARY"))
                    {
                        primary_key = true;
                    }
                    if (is_word(toks[m], "REFERENCES") && ref_begin == r.end)
                    {
                        ref_begin = m;
                        ref_end = references_end(toks, m, r.end);
                        // a preceding "CONSTRAINT name" belongs to the reference
                    }
                }
                const bool alias = type == "INTEGER" && primary_key && !without_rowid;
                for (std::size_t m = r.begin; m < r.end; ++m)
                {
                    if (m >= ref_begin && m < ref_end)
                    {
                        continue;
                    }
                    if (alias && !type_tokens.empty() && m == type_tokens.front())
                    {
                        element.push_back(raw("BIGINT GENERATED BY DEFAULT AS IDENTITY"));
                        continue;
                    }
                    element.push_back(toks[m]);
                }
                if (type.empty())
                {
                    // A column with no declared type: TEXT (SQLite's "ANY" affinity has no Postgres twin).
                    element.insert(element.begin() + 1, raw(" TEXT"));
                }
                else if (type == "ANY")
                {
                    for (Tok& t : element)
                    {
                        if (is_word(t, "ANY"))
                        {
                            t = raw("TEXT");
                        }
                    }
                }
                if (alias)
                {
                    rowid_alias = column;
                    alias_element = elements.size();
                }
                if (ref_begin < r.end)
                {
                    std::vector<Tok> clause(toks.begin() + static_cast<std::ptrdiff_t>(ref_begin), toks.begin() + static_cast<std::ptrdiff_t>(ref_end));
                    Emitter e(clause, ctx, false);
                    const std::size_t target = sig(toks, ref_begin + 1, ref_end);
                    rendered.fks.push_back(ForeignKey{table, target < ref_end ? unquoted_lower(toks[target]) : std::string(),
                                                      "FOREIGN KEY (" + ident_text(first) + ") " + e.emit(Range{0, clause.size()})});
                }
                elements.push_back(Element{std::move(element)});
            }

            // A table-level PRIMARY KEY (id) over an INTEGER column makes id
            // the rowid alias too: its type becomes the identity.
            if (rowid_alias && !alias_element)
            {
                for (Element& e : elements)
                {
                    const std::size_t f = sig(e.toks, 0, e.toks.size());
                    if (f < e.toks.size() && unquoted_lower(e.toks[f]) == *rowid_alias)
                    {
                        const std::size_t t = sig(e.toks, f + 1, e.toks.size());
                        if (t < e.toks.size() && is_word(e.toks[t], "INTEGER"))
                        {
                            e.toks[t] = raw("BIGINT GENERATED BY DEFAULT AS IDENTITY");
                        }
                    }
                }
            }

            const bool has_seq = std::find(column_names.begin(), column_names.end(), "seq") != column_names.end();
            std::string body;
            for (std::size_t e = 0; e < elements.size(); ++e)
            {
                Emitter emitter(elements[e].toks, ctx, false);
                body += (e == 0 ? "\n    " : ",\n    ") + emitter.emit(Range{0, elements[e].toks.size()});
            }
            if (!without_rowid && !has_seq)
            {
                body += rowid_alias ? ",\n    seq BIGINT GENERATED ALWAYS AS (" + *rowid_alias + ") STORED"
                                    : std::string(",\n    seq BIGINT GENERATED ALWAYS AS IDENTITY");
            }
            // Everything up to the '(' (CREATE [TEMP] TABLE [IF NOT EXISTS] name), generically.
            Emitter head(toks, ctx, false);
            std::string prefix = head.emit(Range{sig(toks, 0, toks.size()), open});
            while (!prefix.empty() && std::isspace(static_cast<unsigned char>(prefix.back())) != 0)
            {
                prefix.pop_back();
            }
            rendered.statements.push_back(prefix + " (" + body + "\n)");
            return rendered;
        }

        [[nodiscard]] std::expected<Rendered, std::string> render_one(std::string_view statement, bool probe_null_tests)
        {
            const std::vector<Tok> toks = lex(statement);
            Ctx ctx;
            ctx.probe_null_tests = probe_null_tests;
            Rendered out;
            const Head head = head_words(toks, 7);
            const auto word = [&](std::size_t n) { return n < head.words.size() ? head.words[n].first : std::string(); };

            if (word(0) == "REPLACE")
            {
                return std::unexpected("REPLACE INTO has no Postgres rendering (use INSERT ... ON CONFLICT DO UPDATE)");
            }
            const bool create = word(0) == "CREATE";
            const std::size_t after_temp = (word(1) == "TEMP" || word(1) == "TEMPORARY") ? 2 : 1;
            if (create && word(after_temp) == "TABLE")
            {
                if (auto r = render_create_table(toks, ctx))
                {
                    out = std::move(*r);
                }
                else if (!ctx.error)
                {
                    Emitter e(toks, ctx, true);
                    out.statements.push_back(e.emit(Range{0, toks.size()}));
                }
            }
            else if (create && word(1) == "VIRTUAL" && word(2) == "TABLE")
            {
                // A search table is the search engine's
                // own (SearchIndex::create_tables -- PgSearchIndex on Postgres).
                return std::unexpected("CREATE VIRTUAL TABLE has no Postgres rendering (search tables belong to SearchIndex::create_tables)");
            }
            else if (create && word(after_temp) == "VIEW")
            {
                // CREATE [TEMP] VIEW [IF NOT EXISTS] v AS ... -> CREATE OR REPLACE [TEMP] VIEW v AS ...
                const std::size_t view_at = head.words[after_temp].second;
                std::size_t rest = sig(toks, view_at + 1, toks.size());
                if (rest < toks.size() && is_word(toks[rest], "IF"))
                {
                    rest = skip_if_not_exists(toks, rest);
                }
                Emitter e(toks, ctx, true);
                out.statements.push_back(std::string("CREATE OR REPLACE ") + (after_temp == 2 ? "TEMP " : "") + "VIEW " + e.emit(Range{rest, toks.size()}));
            }
            else
            {
                Emitter e(toks, ctx, true);
                out.statements.push_back(e.emit(Range{0, toks.size()}));
            }
            if (ctx.error)
            {
                return std::unexpected(*ctx.error);
            }
            out.param_count = ctx.largest_param;
            out.used_params = ctx.used_params;
            out.null_probes = ctx.null_probes;
            return out;
        }
    } // namespace

    std::vector<std::string> split_statements(std::string_view sql)
    {
        std::vector<std::string> out;
        const std::vector<Tok> toks = lex(sql);
        std::string current;
        bool significant = false;
        for (const Tok& t : toks)
        {
            if (is_punct(t, ";"))
            {
                if (significant)
                {
                    out.push_back(current);
                }
                current.clear();
                significant = false;
                continue;
            }
            current += t.text;
            significant = significant || !insignificant(t);
        }
        if (significant)
        {
            out.push_back(current);
        }
        return out;
    }

    std::expected<RenderedSql, std::string> render(std::string_view sql)
    {
        RenderedSql out;
        std::vector<bool> used;
        // A statement's probes are numbered after every store parameter of the
        // whole text; probe_offset[s] is the first null_probes index of statement s.
        const bool probe_null_tests = sql.find(kProbeMark) == std::string_view::npos;
        std::vector<std::size_t> probe_offset;
        for (const std::string& statement : split_statements(sql))
        {
            auto one = render_one(statement, probe_null_tests);
            if (!one)
            {
                const std::string head = statement.substr(0, std::min<std::size_t>(statement.size(), 160));
                return std::unexpected(one.error() + " [in: " + head + "]");
            }
            out.param_count = std::max(out.param_count, one->param_count);
            for (const int n : one->used_params)
            {
                if (n > 0)
                {
                    used.resize(std::max(used.size(), static_cast<std::size_t>(n)), false);
                    used[static_cast<std::size_t>(n - 1)] = true;
                }
            }
            for (std::string& s : one->statements)
            {
                out.statements.push_back(std::move(s));
                probe_offset.push_back(out.null_probes.size());
            }
            out.null_probes.insert(out.null_probes.end(), one->null_probes.begin(), one->null_probes.end());
            for (ForeignKey& fk : one->fks)
            {
                out.foreign_keys.push_back(std::move(fk));
            }
        }
        for (std::size_t s = 0; s < out.statements.size() && !out.null_probes.empty(); ++s)
        {
            std::string& text = out.statements[s];
            std::string numbered;
            std::size_t from = 0;
            for (std::size_t open = text.find(kProbeMark); open != std::string::npos; open = text.find(kProbeMark, from))
            {
                const std::size_t close = text.find(kProbeMark, open + 1);
                const std::size_t local = static_cast<std::size_t>(std::stoul(text.substr(open + 1, close - open - 1)));
                numbered += text.substr(from, open - from);
                numbered += "$" + std::to_string(out.param_count + static_cast<int>(probe_offset[s] + local) + 1);
                from = close + 1;
            }
            numbered += text.substr(from);
            text = std::move(numbered);
        }
        used.resize(static_cast<std::size_t>(out.param_count), false);
        for (std::size_t k = 0; k < used.size(); ++k)
        {
            if (!used[k])
            {
                out.unused_params.push_back(static_cast<int>(k + 1));
            }
        }
        return out;
    }

    namespace
    {
        struct TextHash
        {
            using is_transparent = void;
            [[nodiscard]] std::size_t operator()(std::string_view s) const noexcept
            {
                return std::hash<std::string_view>{}(s);
            }
        };

        struct RenderCache
        {
            std::mutex mu;
            std::unordered_map<std::string, RenderedSql, TextHash, std::equal_to<>> entries;
            RenderCacheStats stats;
        };

        [[nodiscard]] RenderCache& render_cache()
        {
            // Process-wide and deliberately never destroyed: a connection used during static
            // destruction (a daemon thread still stepping at exit) must not find it gone.
            static RenderCache* const cache = new RenderCache();
            return *cache;
        }

        [[nodiscard]] std::size_t held_bytes(std::string_view sql, const RenderedSql& r)
        {
            std::size_t n = sql.size();
            for (const std::string& s : r.statements)
            {
                n += s.size();
            }
            for (const ForeignKey& fk : r.foreign_keys)
            {
                n += fk.table.size() + fk.referenced_table.size() + fk.clause.size();
            }
            return n;
        }
    } // namespace

    std::expected<RenderedSql, std::string> render_cached(std::string_view sql)
    {
        RenderCache& cache = render_cache();
        {
            const std::lock_guard<std::mutex> lock(cache.mu);
            if (const auto it = cache.entries.find(sql); it != cache.entries.end())
            {
                ++cache.stats.hits;
                return it->second;
            }
            ++cache.stats.misses;
        }
        auto rendered = render(sql); // outside the lock: pure, and the expensive part
        if (!rendered || sql.size() > kRenderCacheMaxTextBytes)
        {
            return rendered;
        }
        const std::size_t bytes = held_bytes(sql, *rendered);
        const std::lock_guard<std::mutex> lock(cache.mu);
        if (cache.entries.contains(sql))
        {
            return rendered; // another thread cached the same text meanwhile (the same result)
        }
        if (cache.entries.size() >= kRenderCacheMaxEntries || cache.stats.bytes + bytes > kRenderCacheMaxBytes)
        {
            cache.entries.clear();
            cache.stats.bytes = 0;
            ++cache.stats.resets;
        }
        cache.entries.emplace(std::string(sql), *rendered);
        cache.stats.bytes += bytes;
        cache.stats.entries = cache.entries.size();
        return rendered;
    }

    RenderCacheStats render_cache_stats()
    {
        RenderCache& cache = render_cache();
        const std::lock_guard<std::mutex> lock(cache.mu);
        RenderCacheStats out = cache.stats;
        out.entries = cache.entries.size();
        return out;
    }

    bool render_cache_holds(std::string_view sql)
    {
        RenderCache& cache = render_cache();
        const std::lock_guard<std::mutex> lock(cache.mu);
        return cache.entries.contains(sql);
    }

    std::string foreign_key_ddl(const ForeignKey& fk)
    {
        return "ALTER TABLE " + fk.table + " ADD " + fk.clause;
    }

    std::string glob_to_regex(std::string_view glob)
    {
        // Mirrors kaarne_glob() in kCompatibilityDdl, character for character.
        std::string out = "^";
        bool in_bracket = false;
        for (std::size_t i = 0; i < glob.size(); ++i)
        {
            const char c = glob[i];
            if (in_bracket)
            {
                if (c == ']')
                {
                    in_bracket = false;
                    out += c;
                }
                else if (c == '\\')
                {
                    out += "\\\\";
                }
                else
                {
                    out += c;
                }
                continue;
            }
            if (c == '*')
            {
                out += ".*";
            }
            else if (c == '?')
            {
                out += '.';
            }
            else if (c == '[')
            {
                in_bracket = true;
                out += c;
                if (i + 1 < glob.size() && glob[i + 1] == '^')
                {
                    out += '^';
                    ++i;
                }
                if (i + 1 < glob.size() && glob[i + 1] == ']')
                {
                    out += "\\]";
                    ++i;
                }
            }
            else if (std::string_view(".+(){}|^$\\").find(c) != std::string_view::npos)
            {
                out += '\\';
                out += c;
            }
            else
            {
                out += c;
            }
        }
        out += '$';
        return out;
    }

    // Postgres-native: never passed through render(). `$f$` bodies are
    // dollar-quoted; CREATE OR REPLACE makes it idempotent (ensure_schema
    // runs it on every open of a Postgres database).
    const std::string_view kCompatibilityDdl = R"sql(
CREATE OR REPLACE FUNCTION kaarne_glob(p text) RETURNS text LANGUAGE plpgsql IMMUTABLE STRICT AS $f$
DECLARE
    r text := '^';
    i int := 1;
    n int := length(p);
    c text;
    inb boolean := false;
BEGIN
    WHILE i <= n LOOP
        c := substr(p, i, 1);
        IF inb THEN
            IF c = ']' THEN
                inb := false;
                r := r || c;
            ELSIF c = E'\\' THEN
                r := r || E'\\\\';
            ELSE
                r := r || c;
            END IF;
        ELSIF c = '*' THEN
            r := r || '.*';
        ELSIF c = '?' THEN
            r := r || '.';
        ELSIF c = '[' THEN
            inb := true;
            r := r || c;
            IF substr(p, i + 1, 1) = '^' THEN
                r := r || '^';
                i := i + 1;
            END IF;
            IF substr(p, i + 1, 1) = ']' THEN
                r := r || E'\\]';
                i := i + 1;
            END IF;
        ELSIF strpos(E'.+(){}|^$\\', c) > 0 THEN
            r := r || E'\\' || c;
        ELSE
            r := r || c;
        END IF;
        i := i + 1;
    END LOOP;
    RETURN r || '$';
END
$f$;

CREATE OR REPLACE VIEW sqlite_master AS
    SELECT CASE c.relkind WHEN 'r' THEN 'table' WHEN 'p' THEN 'table' WHEN 'i' THEN 'index' WHEN 'v' THEN 'view' END AS type,
           c.relname::text AS name,
           COALESCE(t.relname, c.relname)::text AS tbl_name,
           0::bigint AS rootpage,
           NULL::text AS sql
    FROM pg_class c
    JOIN pg_namespace n ON n.oid = c.relnamespace
    LEFT JOIN pg_index x ON x.indexrelid = c.oid
    LEFT JOIN pg_class t ON t.oid = x.indrelid
    WHERE n.nspname = current_schema()
      AND c.relkind IN ('r', 'p', 'i', 'v')
      AND c.relname <> 'sqlite_master';

CREATE OR REPLACE FUNCTION pragma_table_info(tbl text)
RETURNS TABLE(cid bigint, name text, type text, "notnull" bigint, dflt_value text, pk bigint)
LANGUAGE sql STABLE AS $f$
    SELECT (row_number() OVER (ORDER BY a.attnum) - 1)::bigint,
           a.attname::text,
           upper(format_type(a.atttypid, a.atttypmod)),
           (CASE WHEN a.attnotnull THEN 1 ELSE 0 END)::bigint,
           pg_get_expr(d.adbin, d.adrelid),
           COALESCE((SELECT k.ord FROM pg_index i, unnest(i.indkey) WITH ORDINALITY AS k(attnum, ord)
                     WHERE i.indrelid = c.oid AND i.indisprimary AND k.attnum = a.attnum), 0)::bigint
    FROM pg_class c
    JOIN pg_namespace n ON n.oid = c.relnamespace AND n.nspname = current_schema()
    JOIN pg_attribute a ON a.attrelid = c.oid AND a.attnum > 0 AND NOT a.attisdropped
    LEFT JOIN pg_attrdef d ON d.adrelid = c.oid AND d.adnum = a.attnum
    WHERE c.relname = tbl
      AND a.attgenerated = ''
      AND a.attidentity <> 'a'
    ORDER BY a.attnum
$f$;
)sql";
} // namespace kaarne::Storage::Pg
