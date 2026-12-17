// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/PromptMacros.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace kaarne::Orchestrator::PromptMacros
{
    namespace
    {
        enum class Form
        {
            plain,    // {{x}}
            optional, // {{x?}}
            fallback, // {{x|d}}
            native,   // {{x|native}}
        };

        struct Segment
        {
            enum class Kind
            {
                literal,
                macro,
                malformed,
            };
            Kind kind = Kind::literal;
            std::string text;     // literal: escape-resolved text; malformed: a short snippet of the source
            std::string name;     // macro
            std::string fallback; // macro, Form::fallback
            Form form = Form::plain;
            std::size_t offset = 0;
            std::size_t length = 0; // source extent of a macro / malformed `{{`
            std::string source;     // macro: the source text, for leaving a failed macro in place
            std::string problem;    // malformed: why
        };

        [[nodiscard]] bool is_ws(char c) { return c == ' ' || c == '\t'; }
        [[nodiscard]] bool is_lower(char c) { return c >= 'a' && c <= 'z'; }
        [[nodiscard]] bool is_name_char(char c) { return is_lower(c) || (c >= '0' && c <= '9') || c == '_'; }

        [[nodiscard]] std::size_t line_of(std::string_view raw, std::size_t offset)
        {
            offset = std::min(offset, raw.size());
            return static_cast<std::size_t>(std::count(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(offset), '\n')) + 1;
        }

        [[nodiscard]] std::string snippet_at(std::string_view raw, std::size_t offset)
        {
            constexpr std::size_t kMax = 24;
            std::size_t end = offset;
            while (end < raw.size() && end - offset < kMax && raw[end] != '\n' && raw[end] != '\r')
            {
                ++end;
            }
            return std::string(raw.substr(offset, end - offset));
        }

        [[nodiscard]] std::string join(const std::vector<std::string>& items, std::string_view sep)
        {
            std::string out;
            for (const auto& s : items)
            {
                if (!out.empty())
                {
                    out += sep;
                }
                out += s;
            }
            return out;
        }

        // Tries to parse a macro that starts at raw[at] == '{' '{'. On success returns the segment (kind macro)
        // and its source extent; on failure a malformed segment describing why.
        [[nodiscard]] Segment parse_macro(std::string_view raw, std::size_t at)
        {
            Segment seg;
            seg.offset = at;
            const auto fail = [&](std::string why)
            {
                seg.kind = Segment::Kind::malformed;
                seg.length = 2;
                seg.text = snippet_at(raw, at);
                seg.problem = std::move(why);
                return seg;
            };

            std::size_t j = at + 2;
            while (j < raw.size() && is_ws(raw[j]))
            {
                ++j;
            }
            if (j >= raw.size() || !is_lower(raw[j]))
            {
                return fail("expected a lowercase macro name after '{{'");
            }
            const std::size_t name_begin = j;
            while (j < raw.size() && is_name_char(raw[j]))
            {
                ++j;
            }
            while (j + 1 < raw.size() && raw[j] == '.' && is_name_char(raw[j + 1]))
            {
                j += 2;
                while (j < raw.size() && is_name_char(raw[j]))
                {
                    ++j;
                }
            }
            seg.name = std::string(raw.substr(name_begin, j - name_begin));

            if (j < raw.size() && raw[j] == '?')
            {
                seg.form = Form::optional;
                ++j;
            }
            else if (j < raw.size() && raw[j] == '|')
            {
                const std::size_t close = raw.find("}}", j + 1);
                if (close == std::string_view::npos)
                {
                    return fail("no closing '}}' after the fallback");
                }
                const std::string_view fb = raw.substr(j + 1, close - (j + 1));
                if (fb.find("{{") != std::string_view::npos)
                {
                    return fail("a fallback may not contain '{{' (macros do not nest)");
                }
                if (fb == "native")
                {
                    seg.form = Form::native;
                }
                else
                {
                    seg.form = Form::fallback;
                    seg.fallback = std::string(fb);
                }
                j = close;
            }
            else
            {
                seg.form = Form::plain;
            }

            if (seg.form != Form::fallback && seg.form != Form::native)
            {
                while (j < raw.size() && is_ws(raw[j]))
                {
                    ++j;
                }
            }
            if (j + 1 >= raw.size() || raw[j] != '}' || raw[j + 1] != '}')
            {
                return fail("expected '}}' to close the macro");
            }
            j += 2;
            seg.kind = Segment::Kind::macro;
            seg.length = j - at;
            seg.source = std::string(raw.substr(at, seg.length));
            return seg;
        }

        // Single scan: literal runs (escapes resolved), well-formed macros, malformed `{{`.
        [[nodiscard]] std::vector<Segment> parse(std::string_view raw)
        {
            std::vector<Segment> out;
            std::string literal;
            const auto flush = [&]()
            {
                if (!literal.empty())
                {
                    Segment s;
                    s.kind = Segment::Kind::literal;
                    s.text = std::move(literal);
                    out.push_back(std::move(s));
                    literal.clear();
                }
            };

            std::size_t pos = 0;
            while (pos < raw.size())
            {
                const std::size_t i = raw.find("{{", pos);
                if (i == std::string_view::npos)
                {
                    literal.append(raw.substr(pos));
                    break;
                }
                if (i > pos && raw[i - 1] == '\\')
                {
                    literal.append(raw.substr(pos, i - 1 - pos));
                    literal += "{{";
                    pos = i + 2;
                    continue;
                }
                literal.append(raw.substr(pos, i - pos));
                flush();
                Segment seg = parse_macro(raw, i);
                pos = i + seg.length;
                out.push_back(std::move(seg));
            }
            flush();
            return out;
        }

        void add_unique(std::vector<std::string>& list, const std::string& v)
        {
            if (std::find(list.begin(), list.end(), v) == list.end())
            {
                list.push_back(v);
            }
        }

        [[nodiscard]] std::string render_path(std::string value, bool native, bool native_windows)
        {
            const char want = (native && native_windows) ? '\\' : '/';
            const char other = (want == '/') ? '\\' : '/';
            std::replace(value.begin(), value.end(), other, want);
            return value;
        }

        // ----- the section 7.1 warning ---------------------------------------------------------------------

        [[nodiscard]] char lower_ascii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

        [[nodiscard]] bool is_alnum(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }

        struct Word
        {
            std::size_t begin = 0;
            std::size_t end = 0; // exclusive
        };

        [[nodiscard]] std::optional<Word> next_word(const std::string& low, std::size_t from)
        {
            std::size_t b = from;
            while (b < low.size() && (low[b] == ' ' || low[b] == '\t'))
            {
                ++b;
            }
            if (b >= low.size() || low[b] == '\n' || low[b] == '\r')
            {
                return std::nullopt;
            }
            std::size_t e = b;
            while (e < low.size() && low[e] != ' ' && low[e] != '\t' && low[e] != '\n' && low[e] != '\r')
            {
                ++e;
            }
            return Word{b, e};
        }

        [[nodiscard]] bool is_edge_punct(char c)
        {
            return c == '`' || c == '"' || c == '\'' || c == '(' || c == ')' || c == ',' || c == ':' || c == ';' || c == '.' ||
                   c == '!' || c == '?' || c == '*' || c == '[' || c == ']';
        }

        // The word without surrounding quotes, backticks, brackets, emphasis marks and sentence punctuation.
        [[nodiscard]] std::string strip_edges(std::string_view w)
        {
            std::size_t b = 0;
            std::size_t e = w.size();
            while (b < e && is_edge_punct(w[b]) && w[b] != '.')
            {
                ++b;
            }
            while (e > b && is_edge_punct(w[e - 1]))
            {
                --e;
            }
            return std::string(w.substr(b, e - b));
        }

        [[nodiscard]] bool ends_with(std::string_view s, std::string_view suffix)
        {
            return s.size() > suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
        }

        [[nodiscard]] bool looks_like_executable(std::string_view token)
        {
            for (const std::string_view ext : {".exe", ".bat", ".cmd", ".ps1", ".sh"})
            {
                if (ends_with(token, ext))
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool word_is_sentence_end(std::string_view w)
        {
            return !w.empty() && (w.back() == '.' || w.back() == '!' || w.back() == '?' || w.back() == ';');
        }

        void lint_negative_run_sentences(std::string_view raw, std::vector<LintIssue>& issues)
        {
            std::string low(raw);
            std::transform(low.begin(), low.end(), low.begin(), lower_ascii);

            static constexpr std::string_view kNegations[] = {"never", "do not", "don't", "must not", "mustn't",
                                                               "should not", "shouldn't", "not to"};
            static constexpr std::string_view kVerbs[] = {"run", "execute", "invoke", "launch", "start"};

            std::size_t pos = 0;
            while (pos < low.size())
            {
                std::size_t best = std::string::npos;
                std::string_view best_neg;
                for (const auto neg : kNegations)
                {
                    const std::size_t at = low.find(neg, pos);
                    if (at == std::string::npos)
                    {
                        continue;
                    }
                    const bool left_ok = at == 0 || !is_alnum(low[at - 1]);
                    const std::size_t after = at + neg.size();
                    const bool right_ok = after >= low.size() || !is_alnum(low[after]);
                    if (left_ok && right_ok && at < best)
                    {
                        best = at;
                        best_neg = neg;
                    }
                }
                if (best == std::string::npos)
                {
                    break;
                }
                std::size_t cursor = best + best_neg.size();
                pos = cursor;

                // The verb: one of the next three words.
                bool verb_found = false;
                for (int k = 0; k < 3 && !verb_found; ++k)
                {
                    const auto w = next_word(low, cursor);
                    if (!w)
                    {
                        break;
                    }
                    const std::string stripped = strip_edges(std::string_view(low).substr(w->begin, w->end - w->begin));
                    for (const auto verb : kVerbs)
                    {
                        if (stripped == verb)
                        {
                            verb_found = true;
                        }
                    }
                    cursor = w->end;
                }
                if (!verb_found)
                {
                    continue;
                }

                // The object: an executable-shaped word within the same sentence.
                std::string exe;
                for (int k = 0; k < 14; ++k)
                {
                    const auto w = next_word(low, cursor);
                    if (!w)
                    {
                        break;
                    }
                    const std::string_view raw_word = std::string_view(low).substr(w->begin, w->end - w->begin);
                    const std::string token = strip_edges(raw_word);
                    cursor = w->end;
                    if (looks_like_executable(token))
                    {
                        // Report the spelling the author used, not the lowercased copy.
                        exe = std::string(raw.substr(w->begin, w->end - w->begin));
                        exe = strip_edges(exe);
                        break;
                    }
                    if (word_is_sentence_end(raw_word))
                    {
                        break;
                    }
                }
                if (exe.empty())
                {
                    continue;
                }

                LintIssue issue;
                issue.severity = LintSeverity::warning;
                issue.code = LintCode::negative_run_sentence;
                issue.offset = best;
                issue.line = line_of(raw, best);
                issue.macro = exe;
                issue.message =
                    "a prohibition on running '" + exe +
                    "' can make the auto-mode classifier deny the session's own sanctioned runs (it reads the expanded text). "
                    "State the allowed path positively instead, e.g. 'FULL gates only via the build tool; targeted runs of " + exe +
                    " under the gate lock'.";
                issues.push_back(std::move(issue));
                pos = cursor;
            }
        }

        // ----- one_line ------------------------------------------------------------------------------------

        void append_utf8(std::string& out, std::uint32_t cp)
        {
            if (cp < 0x80)
            {
                out += static_cast<char>(cp);
            }
            else if (cp < 0x800)
            {
                out += static_cast<char>(0xC0 | (cp >> 6));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
            else if (cp < 0x10000)
            {
                out += static_cast<char>(0xE0 | (cp >> 12));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
            else
            {
                out += static_cast<char>(0xF0 | (cp >> 18));
                out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
        }

        // Decodes the entity that starts at s[i] == '&'; returns the new index, or i when it is not an entity.
        [[nodiscard]] std::size_t decode_entity(std::string_view s, std::size_t i, std::string& out)
        {
            const std::size_t semi = s.find(';', i);
            if (semi == std::string_view::npos || semi - i > 10)
            {
                return i;
            }
            const std::string_view body = s.substr(i + 1, semi - i - 1);
            if (body == "amp")
            {
                out += '&';
            }
            else if (body == "lt")
            {
                out += '<';
            }
            else if (body == "gt")
            {
                out += '>';
            }
            else if (body == "quot")
            {
                out += '"';
            }
            else if (body == "apos")
            {
                out += '\'';
            }
            else if (body == "nbsp")
            {
                out += ' ';
            }
            else if (body.size() >= 2 && body[0] == '#')
            {
                std::uint32_t cp = 0;
                const bool hex = body[1] == 'x' || body[1] == 'X';
                const std::size_t from = hex ? 2 : 1;
                if (from >= body.size())
                {
                    return i;
                }
                for (std::size_t k = from; k < body.size(); ++k)
                {
                    const char c = body[k];
                    std::uint32_t digit = 0;
                    if (c >= '0' && c <= '9')
                    {
                        digit = static_cast<std::uint32_t>(c - '0');
                    }
                    else if (hex && c >= 'a' && c <= 'f')
                    {
                        digit = static_cast<std::uint32_t>(c - 'a' + 10);
                    }
                    else if (hex && c >= 'A' && c <= 'F')
                    {
                        digit = static_cast<std::uint32_t>(c - 'A' + 10);
                    }
                    else
                    {
                        return i;
                    }
                    cp = cp * (hex ? 16U : 10U) + digit;
                }
                if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                {
                    return i;
                }
                append_utf8(out, cp);
            }
            else
            {
                return i;
            }
            return semi + 1;
        }
    } // namespace

    std::span<const MacroDef> macro_table()
    {
        return std::span<const MacroDef>(kMacroTable);
    }

    const MacroDef* find_macro(std::string_view name)
    {
        for (const auto& def : kMacroTable)
        {
            if (def.name == name)
            {
                return &def;
            }
        }
        return nullptr;
    }

    std::vector<std::string> known_macro_names()
    {
        std::vector<std::string> names;
        names.reserve(kMacroTable.size());
        for (const auto& def : kMacroTable)
        {
            names.emplace_back(def.name);
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    Expansion expand_prompt_macros(std::string_view raw, const MacroContext& ctx, Channel ch, const ExpandOptions& options)
    {
        Expansion result;
        if (raw.find("{{") == std::string_view::npos)
        {
            result.text.assign(raw); // identity: not one byte changes
            return result;
        }

        for (const Segment& seg : parse(raw))
        {
            switch (seg.kind)
            {
            case Segment::Kind::literal:
                result.text += seg.text;
                break;
            case Segment::Kind::malformed:
                result.malformed.push_back("line " + std::to_string(line_of(raw, seg.offset)) + ": '" + seg.text + "' (" + seg.problem + ")");
                result.text += "{{"; // best-effort text only; the refusal below is what callers act on
                break;
            case Segment::Kind::macro:
            {
                const MacroDef* def = find_macro(seg.name);
                if (def == nullptr)
                {
                    add_unique(result.unknown, seg.name);
                    result.text += seg.source;
                    break;
                }
                add_unique(result.used, seg.name);
                if (!allows(def->channels, ch))
                {
                    add_unique(result.misplaced, seg.name);
                    result.text += seg.source;
                    break;
                }
                const auto it = ctx.values.find(seg.name);
                if (it != ctx.values.end())
                {
                    if (def->is_path)
                    {
                        result.text += render_path(it->second, seg.form == Form::native, options.native_windows);
                    }
                    else
                    {
                        result.text += it->second;
                    }
                }
                else if (seg.form == Form::optional)
                {
                    // renders empty
                }
                else if (seg.form == Form::fallback)
                {
                    result.text += seg.fallback;
                }
                else
                {
                    add_unique(result.unavailable, seg.name);
                    result.text += seg.source;
                }
                break;
            }
            }
        }

        std::string error;
        const auto section = [&](const std::string& s)
        {
            if (!error.empty())
            {
                error += "; ";
            }
            error += s;
        };
        if (!result.malformed.empty())
        {
            section("malformed macro (write \\{{ for a literal '{{'): " + join(result.malformed, ", "));
        }
        if (!result.unknown.empty())
        {
            section("unknown macro(s): " + join(result.unknown, ", ") + " -- known macros: " + join(known_macro_names(), ", "));
        }
        if (!result.misplaced.empty())
        {
            section("macro(s) not valid in the " + std::string(ch == Channel::system ? "system" : "prompt") +
                    " channel: " + join(result.misplaced, ", "));
        }
        if (!result.unavailable.empty())
        {
            section("macro(s) unavailable here (use {{name?}} or {{name|fallback}} to make them optional): " +
                    join(result.unavailable, ", "));
        }
        result.error = std::move(error);
        return result;
    }

    std::vector<LintIssue> lint_prompt_macros(std::string_view raw, Scope allowed, Channel ch)
    {
        std::vector<LintIssue> issues;
        if (raw.find("{{") != std::string_view::npos)
        {
            for (const Segment& seg : parse(raw))
            {
                if (seg.kind == Segment::Kind::literal)
                {
                    continue;
                }
                LintIssue issue;
                issue.offset = seg.offset;
                issue.line = line_of(raw, seg.offset);
                if (seg.kind == Segment::Kind::malformed)
                {
                    issue.code = LintCode::malformed_macro;
                    issue.message = "'{{' does not start a well-formed macro at '" + seg.text + "': " + seg.problem +
                                    ". Write {{name}}, {{name?}}, {{name|fallback}} or {{name|native}}, or \\{{ for a literal '{{'.";
                    issues.push_back(std::move(issue));
                    continue;
                }
                issue.macro = seg.name;
                const MacroDef* def = find_macro(seg.name);
                if (def == nullptr)
                {
                    issue.code = LintCode::unknown_macro;
                    issue.message = "unknown macro '" + seg.name + "'; known macros: " + join(known_macro_names(), ", ");
                    issues.push_back(std::move(issue));
                    continue;
                }
                if (!allows(def->channels, ch))
                {
                    issue.code = LintCode::channel_not_allowed;
                    issue.message = "macro '" + seg.name + "' is valid in the " + std::string(ch == Channel::system ? "prompt" : "system") +
                                    " channel only, not here";
                    issues.push_back(std::move(issue));
                    continue;
                }
                if (!intersects(def->scope, allowed))
                {
                    issue.code = LintCode::scope_not_allowed;
                    issue.message = "macro '" + seg.name + "' is not available in this kind of text (its scope is not allowed here)";
                    issues.push_back(std::move(issue));
                    continue;
                }
                if (seg.form == Form::native && !def->is_path)
                {
                    issue.code = LintCode::native_on_non_path;
                    issue.message = "'|native' only applies to path macros; '" + seg.name + "' is not a path";
                    issues.push_back(std::move(issue));
                }
            }
        }
        lint_negative_run_sentences(raw, issues);
        std::stable_sort(issues.begin(), issues.end(), [](const LintIssue& a, const LintIssue& b) { return a.offset < b.offset; });
        return issues;
    }

    bool has_errors(const std::vector<LintIssue>& issues)
    {
        return std::any_of(issues.begin(), issues.end(), [](const LintIssue& i) { return i.severity == LintSeverity::error; });
    }

    std::string one_line(std::string_view value, std::size_t cap)
    {
        // 1. entities decoded (one pass: "&amp;lt;" becomes "&lt;", not "<").
        std::string decoded;
        decoded.reserve(value.size());
        for (std::size_t i = 0; i < value.size();)
        {
            if (value[i] == '&')
            {
                const std::size_t next = decode_entity(value, i, decoded);
                if (next != i)
                {
                    i = next;
                    continue;
                }
            }
            decoded += value[i++];
        }

        // 2. tags dropped (after decoding, so an entity-encoded tag is dropped too).
        std::string untagged;
        untagged.reserve(decoded.size());
        for (std::size_t i = 0; i < decoded.size();)
        {
            if (decoded[i] == '<')
            {
                const std::size_t close = decoded.find('>', i);
                if (close != std::string::npos)
                {
                    untagged += ' ';
                    i = close + 1;
                    continue;
                }
            }
            untagged += decoded[i++];
        }

        // 3. whitespace and control characters collapsed, trimmed.
        std::string line;
        line.reserve(untagged.size());
        bool pending_space = false;
        for (const char c : untagged)
        {
            const auto u = static_cast<unsigned char>(c);
            if (u <= 0x20 || u == 0x7F)
            {
                pending_space = !line.empty();
                continue;
            }
            if (pending_space)
            {
                line += ' ';
                pending_space = false;
            }
            line += c;
        }

        // 4. capped at `cap` characters, never inside a UTF-8 sequence.
        std::size_t chars = 0;
        std::size_t cut = line.size();
        for (std::size_t i = 0; i < line.size(); ++i)
        {
            if ((static_cast<unsigned char>(line[i]) & 0xC0) != 0x80)
            {
                if (chars == cap)
                {
                    cut = i;
                    break;
                }
                ++chars;
            }
        }
        line.resize(cut);
        while (!line.empty() && line.back() == ' ')
        {
            line.pop_back();
        }
        return line;
    }
} // namespace kaarne::Orchestrator::PromptMacros
