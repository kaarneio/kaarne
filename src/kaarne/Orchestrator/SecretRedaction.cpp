// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/SecretRedaction.hpp"

#include <algorithm>
#include <cctype>
#include <array>
#include <vector>

namespace kaarne::Orchestrator
{
    namespace
    {
        constexpr std::string_view kMarkerPrefix = "[redacted";

        [[nodiscard]] char lower(char c)
        {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }

        [[nodiscard]] bool is_space(char c)
        {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        }

        [[nodiscard]] bool is_alnum(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) != 0;
        }

        [[nodiscard]] bool is_ident(char c)
        {
            return is_alnum(c) || c == '_' || c == '-';
        }

        [[nodiscard]] bool already_redacted(std::string_view text, std::size_t at)
        {
            return text.substr(at, kMarkerPrefix.size()) == kMarkerPrefix;
        }

        [[nodiscard]] std::string marker(SecretKind kind)
        {
            return "[redacted:" + std::string(secret_kind_name(kind)) + "]";
        }

        // Case-insensitive ASCII compare of text[at, at+word.size()) with a lowercase word.
        [[nodiscard]] bool matches_at(std::string_view text, std::size_t at, std::string_view word)
        {
            if (at + word.size() > text.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < word.size(); ++i)
            {
                if (lower(text[at + i]) != word[i])
                {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool ends_with_lower(std::string_view lowered, std::string_view suffix)
        {
            return lowered.size() >= suffix.size() && lowered.substr(lowered.size() - suffix.size()) == suffix;
        }

        // A JSON key whose STRING value is a credential. Substring match: api_key,
        // accessToken, client_secret, Authorization, x-api-key ...
        [[nodiscard]] bool secret_key_name(std::string_view lowered)
        {
            for (const auto needle : {"key", "token", "secret", "password", "passwd", "authorization", "credential"})
            {
                if (lowered.find(needle) != std::string_view::npos)
                {
                    return true;
                }
            }
            return false;
        }

        // Sentence punctuation after a value ("... Bearer abc123.") is not part of it.
        [[nodiscard]] std::size_t trim_trailing_dots(std::string_view text, std::size_t begin, std::size_t end)
        {
            while (end > begin && text[end - 1] == '.')
            {
                --end;
            }
            return end;
        }

        struct Spans
        {
            std::string_view text;
            std::string out;
            std::size_t copied = 0;
            std::size_t hits = 0;

            explicit Spans(std::string_view source) : text(source) {}

            // Replace [begin, end) (begin >= everything already replaced).
            void replace(std::size_t begin, std::size_t end, const std::string& with)
            {
                out.append(text.substr(copied, begin - copied));
                out += with;
                copied = end;
                ++hits;
            }

            std::string finish()
            {
                out.append(text.substr(copied));
                return std::move(out);
            }
        };

        // Number of consecutive backslashes immediately before `at`.
        [[nodiscard]] std::size_t backslashes_before(std::string_view text, std::size_t at)
        {
            std::size_t n = 0;
            while (at > n && text[at - n - 1] == '\\')
            {
                ++n;
            }
            return n;
        }

        // ---- pass 1: "key": "value" (also the once-escaped \"key\":\"value\" form) -----------------
        [[nodiscard]] std::string redact_json_values(std::string_view text, std::size_t& hits)
        {
            Spans spans(text);
            const auto replacement = marker(SecretKind::JsonValue);
            std::size_t colon = 0;
            while ((colon = text.find(':', colon)) != std::string_view::npos)
            {
                const std::size_t here = colon++;
                if (here < spans.copied)
                {
                    continue;
                }
                // Backwards: ws* then the closing quote of the key.
                std::size_t p = here;
                while (p > 0 && is_space(text[p - 1]))
                {
                    --p;
                }
                if (p == 0 || text[p - 1] != '"')
                {
                    continue;
                }
                const std::size_t closing_quote = p - 1;
                const std::size_t level = backslashes_before(text, closing_quote);
                if (level > 1)
                {
                    continue; // deeper nesting than one escaped layer is not recognised
                }
                const std::size_t key_end = closing_quote - level;
                std::size_t key_begin = key_end;
                while (key_begin > 0 && (is_ident(text[key_begin - 1]) || text[key_begin - 1] == '.'))
                {
                    --key_begin;
                }
                if (key_begin == key_end || key_begin < level + 1 || text[key_begin - 1] != '"' ||
                    backslashes_before(text, key_begin - 1) != level)
                {
                    continue;
                }
                std::string key(text.substr(key_begin, key_end - key_begin));
                std::transform(key.begin(), key.end(), key.begin(), lower);
                if (!secret_key_name(key))
                {
                    continue;
                }
                // Forwards: ws*, the same number of backslashes, the opening quote.
                std::size_t f = colon;
                while (f < text.size() && is_space(text[f]))
                {
                    ++f;
                }
                std::size_t slashes = 0;
                while (f + slashes < text.size() && text[f + slashes] == '\\')
                {
                    ++slashes;
                }
                if (slashes != level || f + slashes >= text.size() || text[f + slashes] != '"')
                {
                    continue;
                }
                const std::size_t value_begin = f + slashes + 1;
                std::size_t value_end = value_begin;
                for (; value_end < text.size(); ++value_end)
                {
                    if (text[value_end] != '"')
                    {
                        continue;
                    }
                    const auto run = backslashes_before(text, value_end);
                    // level 0: a closing quote has an even backslash run; level 1: exactly one.
                    if (level == 0 ? (run % 2 == 0) : (run == 1))
                    {
                        break;
                    }
                }
                if (value_end >= text.size())
                {
                    continue; // unterminated: leave it alone (a partial frame is not a value)
                }
                const std::size_t content_end = value_end - level;
                if (content_end <= value_begin || already_redacted(text, value_begin))
                {
                    continue;
                }
                spans.replace(value_begin, content_end, replacement);
                colon = value_end;
            }
            hits += spans.hits;
            return spans.finish();
        }

        // ---- pass 2: Authorization: / Proxy-Authorization: <value> -----------------------------------
        [[nodiscard]] bool value_char(char c)
        {
            return !is_space(c) && c != '"' && c != '\'' && c != '\\' && c != ',' && c != ';';
        }

        [[nodiscard]] std::string redact_authorization(std::string_view text, std::size_t& hits)
        {
            static constexpr std::string_view kWord = "authorization";
            static constexpr std::array<std::string_view, 6> kSchemes = {"bearer", "basic", "digest", "negotiate", "ntlm", "token"};
            Spans spans(text);
            const auto replacement = marker(SecretKind::Authorization);
            std::size_t at = 0;
            while (at + kWord.size() <= text.size())
            {
                if (!matches_at(text, at, kWord))
                {
                    ++at;
                    continue;
                }
                std::size_t p = at + kWord.size();
                at = p;
                while (p < text.size() && (text[p] == ' ' || text[p] == '\t'))
                {
                    ++p;
                }
                if (p >= text.size() || text[p] != ':')
                {
                    continue;
                }
                ++p;
                while (p < text.size() && (text[p] == ' ' || text[p] == '\t'))
                {
                    ++p;
                }
                const std::size_t value_begin = p;
                while (p < text.size() && value_char(text[p]))
                {
                    ++p;
                }
                if (p == value_begin || already_redacted(text, value_begin))
                {
                    continue;
                }
                std::size_t value_end = p;
                std::string first;
                for (std::size_t i = value_begin; i < value_end; ++i)
                {
                    first += lower(text[i]);
                }
                if (std::find(kSchemes.begin(), kSchemes.end(), first) != kSchemes.end())
                {
                    std::size_t q = value_end;
                    while (q < text.size() && (text[q] == ' ' || text[q] == '\t'))
                    {
                        ++q;
                    }
                    const std::size_t token_begin = q;
                    while (q < text.size() && value_char(text[q]))
                    {
                        ++q;
                    }
                    if (q > token_begin && q > value_end && !already_redacted(text, token_begin))
                    {
                        value_end = q;
                    }
                }
                value_end = trim_trailing_dots(text, value_begin, value_end);
                if (value_end == value_begin)
                {
                    continue;
                }
                spans.replace(value_begin, value_end, replacement);
                at = value_end;
            }
            hits += spans.hits;
            return spans.finish();
        }

        // ---- pass 3: Bearer <token> ------------------------------------------------------------
        [[nodiscard]] bool bearer_char(char c)
        {
            return is_alnum(c) || c == '.' || c == '_' || c == '~' || c == '+' || c == '/' || c == '=' || c == '-';
        }

        [[nodiscard]] std::string redact_bearer(std::string_view text, std::size_t& hits)
        {
            static constexpr std::string_view kWord = "bearer";
            Spans spans(text);
            const auto replacement = marker(SecretKind::Bearer);
            std::size_t at = 0;
            while (at + kWord.size() <= text.size())
            {
                if (!matches_at(text, at, kWord) || (at > 0 && is_alnum(text[at - 1])))
                {
                    ++at;
                    continue;
                }
                std::size_t p = at + kWord.size();
                at = p;
                const std::size_t gap = p;
                while (p < text.size() && (text[p] == ' ' || text[p] == '\t'))
                {
                    ++p;
                }
                if (p == gap)
                {
                    continue;
                }
                const std::size_t token_begin = p;
                while (p < text.size() && bearer_char(text[p]))
                {
                    ++p;
                }
                p = trim_trailing_dots(text, token_begin, p);
                if (p - token_begin < 8 || already_redacted(text, token_begin))
                {
                    continue;
                }
                spans.replace(token_begin, p, replacement);
                at = p;
            }
            hits += spans.hits;
            return spans.finish();
        }

        // ---- pass 4: api_key= / apikey= / token= / secret= / password= values ------------------
        [[nodiscard]] std::string redact_parameters(std::string_view text, std::size_t& hits)
        {
            Spans spans(text);
            const auto replacement = marker(SecretKind::Parameter);
            std::size_t eq = 0;
            while ((eq = text.find('=', eq)) != std::string_view::npos)
            {
                const std::size_t here = eq++;
                if (here < spans.copied || (here + 1 < text.size() && text[here + 1] == '='))
                {
                    continue;
                }
                std::size_t name_begin = here;
                while (name_begin > 0 && is_ident(text[name_begin - 1]))
                {
                    --name_begin;
                }
                if (name_begin == here)
                {
                    continue;
                }
                std::string name(text.substr(name_begin, here - name_begin));
                std::transform(name.begin(), name.end(), name.begin(), lower);
                const bool secretish = ends_with_lower(name, "api_key") || ends_with_lower(name, "apikey") || ends_with_lower(name, "api-key") ||
                                       ends_with_lower(name, "token") || ends_with_lower(name, "secret") || ends_with_lower(name, "password") ||
                                       ends_with_lower(name, "passwd");
                if (!secretish)
                {
                    continue;
                }
                std::size_t p = here + 1;
                if (p < text.size() && (text[p] == '"' || text[p] == '\''))
                {
                    ++p;
                }
                else if (p + 1 < text.size() && text[p] == '\\' && text[p + 1] == '"')
                {
                    p += 2;
                }
                const std::size_t value_begin = p;
                while (p < text.size() && value_char(text[p]) && text[p] != '&')
                {
                    ++p;
                }
                p = trim_trailing_dots(text, value_begin, p);
                if (p == value_begin || already_redacted(text, value_begin))
                {
                    continue;
                }
                spans.replace(value_begin, p, replacement);
                eq = p;
            }
            hits += spans.hits;
            return spans.finish();
        }

        // ---- pass 5: sk-... / ghp_... key shapes -----------------------------------------------
        [[nodiscard]] std::string redact_key_shapes(std::string_view text, std::size_t& hits)
        {
            static constexpr std::array<std::string_view, 9> kPrefixes = {"sk-",  "ghp_",  "gho_",  "ghu_",        "ghs_",
                                                                          "ghr_", "xoxb-", "xoxp-", "github_pat_"};
            Spans spans(text);
            const auto replacement = marker(SecretKind::KeyShape);
            std::size_t at = 0;
            while (at < text.size())
            {
                if (at > 0 && is_ident(text[at - 1]))
                {
                    ++at;
                    continue;
                }
                std::size_t prefix_len = 0;
                for (const auto prefix : kPrefixes)
                {
                    if (text.substr(at, prefix.size()) == prefix)
                    {
                        prefix_len = prefix.size();
                        break;
                    }
                }
                if (prefix_len == 0)
                {
                    ++at;
                    continue;
                }
                std::size_t p = at + prefix_len;
                while (p < text.size() && is_ident(text[p]))
                {
                    ++p;
                }
                if (p - at - prefix_len < 8)
                {
                    ++at;
                    continue;
                }
                spans.replace(at, p, replacement);
                at = p;
            }
            hits += spans.hits;
            return spans.finish();
        }
    } // namespace

    std::string_view secret_kind_name(SecretKind kind)
    {
        switch (kind)
        {
        case SecretKind::JsonValue:
            return "json_value";
        case SecretKind::Authorization:
            return "authorization";
        case SecretKind::Bearer:
            return "bearer";
        case SecretKind::Parameter:
            return "parameter";
        case SecretKind::KeyShape:
            return "key";
        case SecretKind::Count:
            break;
        }
        return "secret";
    }

    std::string RedactionResult::summary() const
    {
        std::string out;
        for (std::size_t i = 0; i < counts.size(); ++i)
        {
            if (counts[i] == 0)
            {
                continue;
            }
            if (!out.empty())
            {
                out += ' ';
            }
            out += std::string(secret_kind_name(static_cast<SecretKind>(i))) + "=" + std::to_string(counts[i]);
        }
        return out;
    }

    RedactionResult redact_secrets(std::string_view text)
    {
        RedactionResult result;
        auto& counts = result.counts;
        std::string current = redact_json_values(text, counts[static_cast<std::size_t>(SecretKind::JsonValue)]);
        current = redact_authorization(current, counts[static_cast<std::size_t>(SecretKind::Authorization)]);
        current = redact_bearer(current, counts[static_cast<std::size_t>(SecretKind::Bearer)]);
        current = redact_parameters(current, counts[static_cast<std::size_t>(SecretKind::Parameter)]);
        current = redact_key_shapes(current, counts[static_cast<std::size_t>(SecretKind::KeyShape)]);
        result.text = std::move(current);
        return result;
    }

    std::size_t redact_literals(std::string& text, std::span<const std::string> literals, std::string_view marker)
    {
        // Longest first: a shorter literal that is a prefix of a longer one
        // must not leave the longer one's tail behind.
        std::vector<const std::string*> order;
        order.reserve(literals.size());
        for (const auto& literal : literals)
        {
            if (!literal.empty())
            {
                order.push_back(&literal);
            }
        }
        std::stable_sort(order.begin(), order.end(), [](const std::string* a, const std::string* b) { return a->size() > b->size(); });
        std::size_t count = 0;
        for (const auto* literal : order)
        {
            std::size_t at = text.find(*literal);
            while (at != std::string::npos)
            {
                text.replace(at, literal->size(), marker);
                ++count;
                at = text.find(*literal, at + marker.size());
            }
        }
        return count;
    }
} // namespace kaarne::Orchestrator
