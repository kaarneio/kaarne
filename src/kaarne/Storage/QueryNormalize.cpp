// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/QueryNormalize.hpp"

#include <algorithm>
#include <cctype>

namespace kaarne::Storage
{
    namespace
    {
        [[nodiscard]] std::string to_lower(std::string_view s)
        {
            std::string out(s);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }
    } // namespace

    // Splits a query into lowercase words on three signals —
    // non-alphanumeric characters (spaces, underscores, hyphens — an
    // already-separated query like "register api routes" or
    // "register_api_routes" round-trips through this unchanged, just
    // lowercased), lower-to-upper transitions (camelCase: "registerApi" ->
    // "register", "Api"), and an acronym-to-word transition (upper-run
    // followed by a lowercase letter: "HTTPServer" -> "HTTP", "Server", not
    // "H","T","T","P","Server"). Mirrors what the FTS5 tokenizer already
    // does to indexed identifiers: an
    // underscored identifier tokenizes into separate words on its own, a
    // camelCase one doesn't, which is exactly the asymmetry this closes on
    // the QUERY side instead of asking every caller to word-split by hand.
    std::vector<std::string> split_query_words(std::string_view query)
    {
        std::vector<std::string> words;
        std::string current;
        auto flush = [&]() {
            if (!current.empty())
            {
                words.push_back(to_lower(current));
                current.clear();
            }
        };
        for (std::size_t i = 0; i < query.size(); ++i)
        {
            const unsigned char c = static_cast<unsigned char>(query[i]);
            if (std::isalnum(c) == 0)
            {
                flush();
                continue;
            }
            if (std::isupper(c) != 0 && !current.empty())
            {
                const unsigned char prev = static_cast<unsigned char>(current.back());
                const bool prev_is_lower = std::islower(prev) != 0;
                const bool next_is_lower = (i + 1 < query.size()) && std::islower(static_cast<unsigned char>(query[i + 1])) != 0;
                if (prev_is_lower || (std::isupper(prev) != 0 && next_is_lower))
                {
                    flush();
                }
            }
            current.push_back(static_cast<char>(c));
        }
        flush();
        return words;
    }
} // namespace kaarne::Storage
