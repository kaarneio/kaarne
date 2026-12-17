// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/FileLineIndex.hpp"

#include "kaarne/Storage/SearchIndex.hpp"

#include <vector>

namespace kaarne::Storage
{
    std::expected<void, Error> forget_file_lines(Database& db, std::int64_t file_id)
    {
        return search_index(db).delete_file_lines(db, file_id);
    }

    std::expected<void, Error> index_file_lines(Database& db, std::int64_t file_id, std::string_view content)
    {
        if (auto r = forget_file_lines(db, file_id); !r)
        {
            return r;
        }

        std::vector<FileLineDocument> lines;

        // 1-indexed, matching symbol_current.start_line/end_line's own
        // convention. Empty lines are skipped — they can never match a
        // search and just cost a row for nothing; skipping them means a
        // hit's line_no is real content, never a blank the caller has to
        // scroll past. A trailing '\r' (CRLF source) is trimmed the same
        // way a plain line-oriented text search would expect.
        std::int64_t line_no = 1;
        std::size_t start = 0;
        while (start <= content.size())
        {
            const auto end = content.find('\n', start);
            std::string_view line = content.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            if (!line.empty())
            {
                lines.push_back(FileLineDocument{.line_no = line_no, .text = line});
            }

            ++line_no;
            if (end == std::string_view::npos)
            {
                break;
            }
            start = end + 1;
        }
        return search_index(db).index_file_lines(db, file_id, lines);
    }
} // namespace kaarne::Storage
