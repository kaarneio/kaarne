// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/BuildProfile/TestCaseHistory.hpp"
#include "kaarne/BuildProfile/DaemonBanner.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Storage/BuildJobStore.hpp"
#include "kaarne/Storage/WriteQueue.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>

namespace kaarne::Build
{
    namespace
    {
        using Storage::TestCaseOutcome;
        using Storage::TestCaseResult;

        // ---- small text helpers ------------------------------------------

        [[nodiscard]] bool all_digits(std::string_view s)
        {
            return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
        }

        [[nodiscard]] std::optional<long long> to_int(std::string_view s)
        {
            if (!all_digits(s) || s.size() > 12)
            {
                return std::nullopt;
            }
            long long value = 0;
            for (char c : s)
            {
                value = value * 10 + (c - '0');
            }
            return value;
        }

        // Replaces every byte that is not part of a well-formed UTF-8
        // sequence with '?' and caps the result at `max_bytes` on a code point
        // boundary -- a stored name must survive nlohmann::json::dump.
        [[nodiscard]] std::string clean_text(std::string_view in, std::size_t max_bytes)
        {
            std::string out;
            out.reserve(std::min(in.size(), max_bytes));
            std::size_t i = 0;
            while (i < in.size())
            {
                const auto c = static_cast<unsigned char>(in[i]);
                std::size_t len = 0;
                if (c < 0x80)
                {
                    len = 1;
                }
                else if ((c & 0xE0) == 0xC0 && c >= 0xC2)
                {
                    len = 2;
                }
                else if ((c & 0xF0) == 0xE0)
                {
                    len = 3;
                }
                else if ((c & 0xF8) == 0xF0 && c <= 0xF4)
                {
                    len = 4;
                }
                bool ok = len > 0 && i + len <= in.size();
                for (std::size_t k = 1; ok && k < len; ++k)
                {
                    ok = (static_cast<unsigned char>(in[i + k]) & 0xC0) == 0x80;
                }
                if (ok && len == 3)
                {
                    const auto c1 = static_cast<unsigned char>(in[i + 1]);
                    ok = !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0); // overlong / surrogate
                }
                if (ok && len == 4)
                {
                    const auto c1 = static_cast<unsigned char>(in[i + 1]);
                    ok = !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90);
                }
                const std::size_t take = ok ? len : 1;
                if (out.size() + (ok ? len : 1) > max_bytes)
                {
                    break;
                }
                if (ok)
                {
                    out.append(in.substr(i, len));
                }
                else
                {
                    out.push_back('?');
                }
                i += take;
            }
            return out;
        }

        [[nodiscard]] std::string trim(std::string_view s)
        {
            const auto first = s.find_first_not_of(" \t");
            if (first == std::string_view::npos)
            {
                return {};
            }
            const auto last = s.find_last_not_of(" \t");
            return std::string(s.substr(first, last - first + 1));
        }

        // "\tests\foo_test.cpp" -> "tests/foo_test.cpp"; "web\x.test.mjs" -> "web/x.test.mjs".
        [[nodiscard]] std::string normalize_file(std::string_view raw)
        {
            std::string path(raw);
            std::replace(path.begin(), path.end(), '\\', '/');
            // A doctest path is printed relative to the source root with a leading
            // separator ("\tests\x.cpp"); never strip the root of a real absolute
            // path ("/home/..." keeps it only when it is not a relative-looking one).
            if (path.size() > 1 && path[0] == '/' && path.find('/', 1) != std::string::npos &&
                (path.compare(1, 6, "tests/") == 0 || path.compare(1, 4, "src/") == 0 || path.compare(1, 4, "web/") == 0))
            {
                path.erase(0, 1);
            }
            return clean_text(path, kTestCaseFileBytesMax);
        }

        // `<path>(<line>):` (MSVC) or `<path>:<line>:` (GNU), the whole line.
        [[nodiscard]] std::optional<std::pair<std::string, int>> parse_location_line(std::string_view line)
        {
            if (line.size() < 4 || line.back() != ':' || line.front() == ' ')
            {
                return std::nullopt;
            }
            const std::string_view body = line.substr(0, line.size() - 1);
            if (body.back() == ')')
            {
                const auto open = body.rfind('(');
                if (open == std::string_view::npos || open == 0)
                {
                    return std::nullopt;
                }
                const auto number = to_int(body.substr(open + 1, body.size() - open - 2));
                if (!number || *number <= 0 || *number > std::numeric_limits<int>::max())
                {
                    return std::nullopt;
                }
                return std::make_pair(normalize_file(body.substr(0, open)), static_cast<int>(*number));
            }
            const auto colon = body.rfind(':');
            if (colon == std::string_view::npos || colon == 0)
            {
                return std::nullopt;
            }
            const auto number = to_int(body.substr(colon + 1));
            if (!number || *number <= 0 || *number > std::numeric_limits<int>::max())
            {
                return std::nullopt;
            }
            return std::make_pair(normalize_file(body.substr(0, colon)), static_cast<int>(*number));
        }

        // `<path>(<line>): ERROR: ...` / `... FATAL ERROR: ...` (or `<path>:<line>: ...`).
        [[nodiscard]] bool is_doctest_error_line(std::string_view line)
        {
            if (line.empty() || line.front() == ' ' || line.front() == '\t')
            {
                return false;
            }
            for (const std::string_view marker : {std::string_view(": ERROR:"), std::string_view(": FATAL ERROR:")})
            {
                const auto pos = line.find(marker);
                if (pos == std::string_view::npos || pos == 0)
                {
                    continue;
                }
                const std::string_view head = line.substr(0, pos);
                if (head.back() == ')')
                {
                    const auto open = head.rfind('(');
                    if (open != std::string_view::npos && all_digits(head.substr(open + 1, head.size() - open - 2)))
                    {
                        return true;
                    }
                }
                const auto colon = head.rfind(':');
                if (colon != std::string_view::npos && all_digits(head.substr(colon + 1)))
                {
                    return true;
                }
            }
            return false;
        }

        // `[n/total] <name>` at column 0.
        struct Progress
        {
            unsigned long long n = 0;
            unsigned long long total = 0;
            std::string_view name;
        };

        [[nodiscard]] std::optional<Progress> parse_progress(std::string_view line)
        {
            if (line.size() < 5 || line[0] != '[')
            {
                return std::nullopt;
            }
            const auto slash = line.find('/');
            const auto close = line.find(']');
            if (slash == std::string_view::npos || close == std::string_view::npos || slash > close || close + 1 >= line.size() ||
                line[close + 1] != ' ')
            {
                return std::nullopt;
            }
            const auto n = to_int(line.substr(1, slash - 1));
            const auto total = to_int(line.substr(slash + 1, close - slash - 1));
            if (!n || !total)
            {
                return std::nullopt;
            }
            return Progress{static_cast<unsigned long long>(*n), static_cast<unsigned long long>(*total), line.substr(close + 2)};
        }

        // `<digits>.<digits> s: <name>`.
        [[nodiscard]] std::optional<std::pair<double, std::string_view>> parse_duration_line(std::string_view line)
        {
            const auto marker = line.find(" s: ");
            if (marker == std::string_view::npos || marker == 0)
            {
                return std::nullopt;
            }
            const std::string_view number = line.substr(0, marker);
            const auto dot = number.find('.');
            if (dot == std::string_view::npos || !all_digits(number.substr(0, dot)) || !all_digits(number.substr(dot + 1)))
            {
                return std::nullopt;
            }
            return std::make_pair(std::strtod(std::string(number).c_str(), nullptr), line.substr(marker + 4));
        }

        // How much of an open case's name a split duration line must still
        // carry to be taken as that case's (see on_doctest_line).
        constexpr std::size_t kSplitDurationPrefixMin = 24;

        [[nodiscard]] bool is_separator(std::string_view line)
        {
            return line.size() >= 20 && line.find_first_not_of('=') == std::string_view::npos;
        }

        [[nodiscard]] std::int64_t seconds_to_micros(double seconds)
        {
            if (!(seconds >= 0.0))
            {
                return 0;
            }
            return static_cast<std::int64_t>(std::min(seconds * 1e6 + 0.5, 9.0e15));
        }

        constexpr std::string_view kCheck = "\xE2\x9C\x94";  // U+2714
        constexpr std::string_view kCross = "\xE2\x9C\x96";  // U+2716
        constexpr std::string_view kDash = "\xEF\xB9\xA3";   // U+FE63 (node's skip/todo glyph)
        constexpr std::string_view kInfo = "\xE2\x84\xB9";   // U+2139

        struct WebCaseLine
        {
            std::string_view name;
            TestCaseOutcome outcome = TestCaseOutcome::Pass;
            std::optional<std::int64_t> micros;
        };

        // `<glyph> <name> (<ms>ms)[ # SKIP|# TODO ...]` at column 0.
        [[nodiscard]] std::optional<WebCaseLine> parse_web_case_line(std::string_view line)
        {
            WebCaseLine out;
            if (line.starts_with(kCheck))
            {
                out.outcome = TestCaseOutcome::Pass;
                line.remove_prefix(kCheck.size());
            }
            else if (line.starts_with(kCross))
            {
                out.outcome = TestCaseOutcome::Fail;
                line.remove_prefix(kCross.size());
            }
            else if (line.starts_with(kDash))
            {
                out.outcome = TestCaseOutcome::Skip;
                line.remove_prefix(kDash.size());
            }
            else
            {
                return std::nullopt;
            }
            if (line.empty() || line.front() != ' ')
            {
                return std::nullopt;
            }
            line.remove_prefix(1);
            if (const auto directive = line.rfind(") # "); directive != std::string_view::npos)
            {
                const std::string_view what = line.substr(directive + 4);
                if (what.starts_with("SKIP") || what.starts_with("TODO"))
                {
                    out.outcome = TestCaseOutcome::Skip;
                }
                line = line.substr(0, directive + 1);
            }
            if (line.ends_with("ms)"))
            {
                const auto open = line.rfind(" (");
                if (open != std::string_view::npos)
                {
                    const std::string number(line.substr(open + 2, line.size() - open - 5));
                    char* end = nullptr;
                    const double ms = std::strtod(number.c_str(), &end);
                    if (!number.empty() && end == number.c_str() + number.size() && ms >= 0.0)
                    {
                        out.micros = static_cast<std::int64_t>(std::min(ms * 1000.0 + 0.5, 9.0e15));
                        line = line.substr(0, open);
                    }
                }
            }
            if (line.empty())
            {
                return std::nullopt;
            }
            out.name = line;
            return out;
        }

        // `test at <file>:<line>:<col>` (node's failing-tests tail).
        [[nodiscard]] std::optional<std::pair<std::string, int>> parse_web_location(std::string_view line)
        {
            constexpr std::string_view kPrefix = "test at ";
            if (!line.starts_with(kPrefix))
            {
                return std::nullopt;
            }
            std::string_view rest = line.substr(kPrefix.size());
            const auto col_colon = rest.rfind(':');
            if (col_colon == std::string_view::npos || !all_digits(rest.substr(col_colon + 1)))
            {
                return std::nullopt;
            }
            rest = rest.substr(0, col_colon);
            const auto line_colon = rest.rfind(':');
            if (line_colon == std::string_view::npos)
            {
                return std::nullopt;
            }
            const auto number = to_int(rest.substr(line_colon + 1));
            if (!number || *number <= 0 || *number > std::numeric_limits<int>::max())
            {
                return std::nullopt;
            }
            std::string file(rest.substr(0, line_colon));
            if (file.starts_with("file:///"))
            {
                file.erase(0, 8);
            }
            return std::make_pair(normalize_file(file), static_cast<int>(*number));
        }

        // `Kaarne: GATE-SLICES phase <i>/<n> "<name>" ...` (not a SKIPPED line); only that prefix opens it (DaemonBanner.hpp).
        [[nodiscard]] std::optional<std::pair<int, std::string>> parse_slices_banner(std::string_view line)
        {
            constexpr std::string_view kHead = "GATE-SLICES phase ";
            const auto body = daemon_banner_body(line);
            if (!body || !body->starts_with(kHead))
            {
                return std::nullopt;
            }
            std::string_view rest = body->substr(kHead.size());
            const auto slash = rest.find('/');
            const auto space = rest.find(' ');
            if (slash == std::string_view::npos || space == std::string_view::npos || slash > space)
            {
                return std::nullopt;
            }
            const auto index = to_int(rest.substr(0, slash));
            if (!index || !all_digits(rest.substr(slash + 1, space - slash - 1)))
            {
                return std::nullopt;
            }
            rest = rest.substr(space + 1);
            if (rest.empty() || rest.front() != '"')
            {
                return std::nullopt;
            }
            const auto close = rest.find('"', 1);
            if (close == std::string_view::npos || close == 1)
            {
                return std::nullopt;
            }
            const std::string_view after = rest.substr(close + 1);
            if (after.starts_with(" SKIPPED"))
            {
                return std::nullopt;
            }
            return std::make_pair(static_cast<int>(std::min<long long>(*index, 1000000)), std::string(rest.substr(1, close - 1)));
        }

        // One doctest process's output: the top-level stream, or one shard.
        struct DoctestStream
        {
            bool prelude_seen = false;
            unsigned long long plan_total = 0;
            unsigned long long top_n = 0;
            std::vector<std::string> announced;                       // top-level cases, in order
            std::unordered_map<std::string, int> announced_count;     // name -> announcements
            std::unordered_map<std::string, int> finished_count;      // name -> results recorded
            int unfinished = 0;                                       // announced - finished (plan mode)
            bool expect_location = false;
            std::optional<std::pair<std::string, int>> pending_location;
            struct Header
            {
                std::string file;
                std::optional<int> line;
                int errors = 0;
            };
            std::unordered_map<std::string, Header> headers; // name -> its open header block(s)
            std::string current;                             // the header block error lines belong to
            std::optional<std::size_t> last_row;             // the row a post-duration line may amend
            bool any_rows = false;
            // The process's own final `[doctest] test cases: <top_n> | ...` line
            // (a shard's defused `test cases (shard K/N):` one counts too).
            bool summary_seen = false;

            [[nodiscard]] bool plan_mode() const { return plan_total > 0; }
            // Every case the plan promised has started, and each one finished
            // (or the process printed its own final summary over all of them).
            [[nodiscard]] bool closed() const { return !plan_mode() || (top_n >= plan_total && (unfinished == 0 || summary_seen)); }
        };

        enum class SegmentKind
        {
            None,
            Doctest,
            Web,
        };
    } // namespace

    struct TestCaseLogParser::State
    {
        std::string default_phase;
        std::size_t max_rows = kTestCaseRowsMaxPerJob;
        TestCaseLogParse out;
        std::string partial;

        SegmentKind kind = SegmentKind::None;
        std::string phase;
        int slices_index = 0;      // the last GATE-SLICES banner's index
        bool any_segment = false;  // a banner or a doctest prelude has opened a segment
        // Doctest segment state: stream key 0 = unprefixed, K = shard K.
        std::map<int, DoctestStream> streams;
        // Web segment state.
        bool web_totals_seen = false;
        std::optional<std::pair<std::string, int>> web_pending_location;
        std::size_t segment_first_row = 0;

        void add_row(TestCaseResult row, DoctestStream* stream)
        {
            if (out.rows.size() >= max_rows)
            {
                out.truncated = true;
                if (stream != nullptr)
                {
                    stream->last_row.reset();
                }
                return;
            }
            out.rows.push_back(std::move(row));
            if (stream != nullptr)
            {
                stream->last_row = out.rows.size() - 1;
                stream->any_rows = true;
            }
        }

        [[nodiscard]] bool segment_closed() const
        {
            if (kind == SegmentKind::Web)
            {
                return web_totals_seen;
            }
            if (kind != SegmentKind::Doctest)
            {
                return true;
            }
            const bool sharded = std::any_of(streams.begin(), streams.end(), [](const auto& entry) { return entry.first != 0; });
            for (const auto& [key, stream] : streams)
            {
                if (sharded && key == 0)
                {
                    continue; // the merged counter: never a case source
                }
                if (!stream.closed())
                {
                    return false;
                }
            }
            return true;
        }

        void close_segment()
        {
            if (kind == SegmentKind::Doctest)
            {
                const bool sharded = std::any_of(streams.begin(), streams.end(), [](const auto& entry) { return entry.first != 0; });
                for (auto& [key, stream] : streams)
                {
                    if ((sharded && key == 0) || !stream.plan_mode())
                    {
                        continue;
                    }
                    // Every announced-but-unfinished case, in announcement order.
                    std::unordered_map<std::string, int> remaining = stream.finished_count;
                    for (const auto& name : stream.announced)
                    {
                        if (auto it = remaining.find(name); it != remaining.end() && it->second > 0)
                        {
                            --it->second;
                            continue;
                        }
                        TestCaseResult row;
                        row.phase = phase;
                        row.name = clean_text(name, kTestCaseNameBytesMax);
                        row.outcome = TestCaseOutcome::Incomplete;
                        if (const auto it = stream.headers.find(name); it != stream.headers.end())
                        {
                            row.file = it->second.file;
                            row.line = it->second.line;
                        }
                        if (!row.name.empty())
                        {
                            add_row(std::move(row), nullptr);
                        }
                    }
                }
            }
            streams.clear();
            web_totals_seen = false;
            web_pending_location.reset();
            kind = SegmentKind::None;
        }

        void open_segment(SegmentKind new_kind, std::string new_phase)
        {
            close_segment();
            kind = new_kind;
            phase = std::move(new_phase);
            any_segment = true;
            segment_first_row = out.rows.size();
        }

        void on_web_line(std::string_view line)
        {
            if (!web_totals_seen)
            {
                if (line.starts_with(kInfo) && line.find("duration_ms") != std::string_view::npos)
                {
                    web_totals_seen = true;
                    return;
                }
                if (const auto parsed = parse_web_case_line(line))
                {
                    TestCaseResult row;
                    row.phase = phase;
                    row.name = clean_text(parsed->name, kTestCaseNameBytesMax);
                    row.outcome = parsed->outcome;
                    row.micros = parsed->micros;
                    if (!row.name.empty())
                    {
                        add_row(std::move(row), nullptr);
                    }
                }
                return;
            }
            // The failing-tests tail: locations for the failed rows, no new rows.
            if (const auto location = parse_web_location(line))
            {
                web_pending_location = location;
                return;
            }
            if (web_pending_location)
            {
                if (const auto parsed = parse_web_case_line(line); parsed && parsed->outcome == TestCaseOutcome::Fail)
                {
                    const std::string name = clean_text(parsed->name, kTestCaseNameBytesMax);
                    for (std::size_t i = segment_first_row; i < out.rows.size(); ++i)
                    {
                        auto& row = out.rows[i];
                        if (row.outcome == TestCaseOutcome::Fail && row.file.empty() && row.name == name)
                        {
                            row.file = web_pending_location->first;
                            row.line = web_pending_location->second;
                            break;
                        }
                    }
                    web_pending_location.reset();
                }
            }
        }

        void on_doctest_line(std::string_view line)
        {
            int key = 0;
            if (line.size() > 4 && line[0] == '[' && line[1] == 's')
            {
                const auto close = line.find("] ");
                if (close != std::string_view::npos && close > 2)
                {
                    if (const auto shard = to_int(line.substr(2, close - 2)); shard && *shard > 0 && *shard < 1000)
                    {
                        key = static_cast<int>(*shard);
                        line.remove_prefix(close + 2);
                    }
                }
            }
            DoctestStream& stream = streams[key];

            if (line.starts_with("[doctest] doctest version is") || line.starts_with("[doctest] run with"))
            {
                stream.prelude_seen = true;
                return;
            }
            if (line.starts_with("[doctest] test cases"))
            {
                const auto colon = line.find(':');
                if (colon != std::string_view::npos && stream.plan_mode())
                {
                    std::string_view rest = line.substr(colon + 1);
                    const auto first = rest.find_first_not_of(' ');
                    rest = first == std::string_view::npos ? std::string_view{} : rest.substr(first);
                    const auto end = rest.find_first_not_of("0123456789");
                    if (const auto count = to_int(rest.substr(0, end));
                        count && static_cast<unsigned long long>(*count) == stream.top_n && stream.top_n >= stream.plan_total)
                    {
                        stream.summary_seen = true;
                    }
                }
                return;
            }
            if (const auto progress = parse_progress(line))
            {
                stream.last_row.reset();
                if (!stream.prelude_seen || progress->total == 0)
                {
                    return; // ninja's own [n/total] lines in an `all` job, before the suite
                }
                bool counts = false;
                if (stream.plan_total == 0)
                {
                    stream.plan_total = progress->total;
                    counts = true;
                }
                else if (progress->total == stream.plan_total && progress->n > stream.top_n)
                {
                    counts = true;
                }
                if (counts)
                {
                    stream.top_n = progress->n;
                    std::string name(progress->name);
                    ++stream.announced_count[name];
                    ++stream.unfinished;
                    stream.announced.push_back(std::move(name));
                }
                return;
            }
            if (is_separator(line))
            {
                stream.expect_location = true;
                stream.pending_location.reset();
                stream.last_row.reset();
                return;
            }
            if (stream.expect_location)
            {
                stream.expect_location = false;
                if (auto location = parse_location_line(line))
                {
                    stream.pending_location = std::move(location);
                    return;
                }
            }
            if (line.starts_with("TEST CASE:"))
            {
                std::string name = trim(line.substr(10));
                if (name.empty())
                {
                    return;
                }
                auto& header = stream.headers[name];
                if (stream.pending_location)
                {
                    header.file = stream.pending_location->first;
                    header.line = stream.pending_location->second;
                }
                stream.current = std::move(name);
                stream.last_row.reset();
                return;
            }
            if (is_doctest_error_line(line))
            {
                if (!stream.current.empty())
                {
                    ++stream.headers[stream.current].errors;
                }
                return;
            }
            if (const auto duration = parse_duration_line(line))
            {
                std::string name(duration->second);
                // A child process's stderr written into the middle of this
                // buffered stdout line splits it ("...failed_boun<other
                // output>"; seen in a real job log): when the line shares a
                // long prefix with the open header's name but is not it, it
                // is that case's duration line.
                if (!stream.current.empty() && name != stream.current)
                {
                    const auto mismatch = std::mismatch(name.begin(), name.end(), stream.current.begin(), stream.current.end());
                    const auto common = static_cast<std::size_t>(mismatch.first - name.begin());
                    if (common >= kSplitDurationPrefixMin && common < stream.current.size())
                    {
                        name = stream.current;
                    }
                }
                stream.current.clear();
                if (stream.plan_mode())
                {
                    const auto announced = stream.announced_count.find(name);
                    const int finished = stream.finished_count[name];
                    if (announced == stream.announced_count.end() || finished >= announced->second)
                    {
                        stream.headers.erase(name);
                        stream.last_row.reset();
                        return; // a nested child's case, or a repeat
                    }
                }
                ++stream.finished_count[name];
                if (stream.unfinished > 0 && stream.plan_mode())
                {
                    --stream.unfinished;
                }
                TestCaseResult row;
                row.phase = phase;
                row.name = clean_text(name, kTestCaseNameBytesMax);
                row.micros = seconds_to_micros(duration->first);
                if (const auto it = stream.headers.find(name); it != stream.headers.end())
                {
                    row.file = it->second.file;
                    row.line = it->second.line;
                    row.outcome = it->second.errors > 0 ? TestCaseOutcome::Fail : TestCaseOutcome::Pass;
                    stream.headers.erase(it);
                }
                if (row.name.empty())
                {
                    return;
                }
                add_row(std::move(row), &stream);
                return;
            }
            // doctest's own post-duration verdict lines (test_case_end).
            if (stream.last_row && *stream.last_row < out.rows.size())
            {
                auto& row = out.rows[*stream.last_row];
                if (line.starts_with("Test case exceeded time limit") || line.starts_with("Should have failed but didn't") ||
                    line.starts_with("Didn't fail exactly"))
                {
                    row.outcome = TestCaseOutcome::Fail;
                }
                else if (line.find("so marking it as not failed") != std::string_view::npos)
                {
                    row.outcome = TestCaseOutcome::Pass;
                }
            }
        }

        void on_line(std::string& raw)
        {
            if (!raw.empty() && raw.back() == '\r')
            {
                raw.pop_back();
            }
            if (raw.size() > kTestCaseLogLineBytesMax)
            {
                raw.resize(kTestCaseLogLineBytesMax);
            }
            const std::string_view line(raw);

            // The daemon's step banners (column 0), either prefix (DaemonBanner.hpp).
            if (const auto body = daemon_banner_body(line))
            {
                if (body->starts_with("GATE-WEB phase \"web\"") && body->find("\" FAILED (") == std::string_view::npos)
                {
                    if (!any_segment)
                    {
                        open_segment(SegmentKind::Web, "web");
                    }
                    return;
                }
                if (body->starts_with("webtest"))
                {
                    if (!any_segment)
                    {
                        const auto first_colon = body->find(": ");
                        const bool browser = body->substr(0, first_colon).find(" scope=browser") != std::string_view::npos;
                        open_segment(SegmentKind::Web, browser ? "browser" : "web");
                    }
                    return;
                }
                if (const auto banner = parse_slices_banner(line))
                {
                    if (banner->first > slices_index && segment_closed())
                    {
                        slices_index = banner->first;
                        open_segment(SegmentKind::Doctest, banner->second);
                    }
                    return;
                }
            }

            if (kind == SegmentKind::Web)
            {
                // An unphased test/all job: the suite follows the web phase with
                // no banner of its own -- its doctest prelude opens it.
                if (web_totals_seen && line.starts_with("[doctest] doctest version is"))
                {
                    open_segment(SegmentKind::Doctest, default_phase);
                    on_doctest_line(line);
                    return;
                }
                on_web_line(line);
                return;
            }
            if (kind == SegmentKind::None)
            {
                open_segment(SegmentKind::Doctest, default_phase);
            }
            on_doctest_line(line);
        }
    };

    TestCaseLogParser::TestCaseLogParser(std::string default_phase, std::size_t max_rows) : state_(std::make_unique<State>())
    {
        state_->default_phase = default_phase.empty() ? std::string("suite") : std::move(default_phase);
        state_->max_rows = max_rows;
    }

    TestCaseLogParser::~TestCaseLogParser() = default;

    void TestCaseLogParser::feed(std::string_view chunk)
    {
        std::size_t start = 0;
        for (std::size_t nl = chunk.find('\n'); nl != std::string_view::npos; nl = chunk.find('\n', start))
        {
            if (state_->partial.size() < kTestCaseLogLineBytesMax * 2)
            {
                state_->partial.append(chunk.substr(start, std::min(nl - start, kTestCaseLogLineBytesMax * 2 - state_->partial.size())));
            }
            state_->on_line(state_->partial);
            state_->partial.clear();
            start = nl + 1;
        }
        if (start < chunk.size() && state_->partial.size() < kTestCaseLogLineBytesMax * 2)
        {
            state_->partial.append(chunk.substr(start, std::min(chunk.size() - start, kTestCaseLogLineBytesMax * 2 - state_->partial.size())));
        }
    }

    TestCaseLogParse TestCaseLogParser::finish()
    {
        if (!state_->partial.empty())
        {
            state_->on_line(state_->partial);
            state_->partial.clear();
        }
        state_->close_segment();
        TestCaseLogParse out = std::move(state_->out);
        state_->out = TestCaseLogParse{};
        return out;
    }

    TestCaseLogParse parse_test_case_log_text(std::string_view text, std::string default_phase, std::size_t max_rows)
    {
        TestCaseLogParser parser(std::move(default_phase), max_rows);
        parser.feed(text);
        return parser.finish();
    }

    std::expected<TestCaseLogParse, Error> parse_test_case_log_file(const std::filesystem::path& path, std::string default_phase, std::size_t max_rows)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open())
        {
            return std::unexpected(Error{.code = 0, .message = "cannot open the job log"});
        }
        TestCaseLogParser parser(std::move(default_phase), max_rows);
        std::string buffer(1 << 16, '\0');
        while (in)
        {
            in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto got = in.gcount();
            if (got <= 0)
            {
                break;
            }
            parser.feed(std::string_view(buffer.data(), static_cast<std::size_t>(got)));
        }
        return parser.finish();
    }

    // ---- retention knob --------------------------------------------------

    std::string test_history_retention_days_env_var_name()
    {
        return "KAARNE_TEST_HISTORY_RETENTION_DAYS";
    }

    std::string test_history_retention_days_config_key()
    {
        return "test_history_retention_days";
    }

    TestHistoryRetentionResolution resolve_test_history_retention_days()
    {
        if (auto raw = getenv_string(test_history_retention_days_env_var_name().c_str()); raw && !raw->empty())
        {
            if (const auto value = to_int(*raw); value && *value <= kMaxTestHistoryRetentionDays)
            {
                return TestHistoryRetentionResolution{.days = static_cast<int>(*value), .source = Orchestrator::RootSource::Env};
            }
        }
        std::ifstream in(Orchestrator::roots_config_path(), std::ios::binary);
        if (in.is_open())
        {
            try
            {
                const nlohmann::json config = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
                if (config.is_object())
                {
                    const auto it = config.find(test_history_retention_days_config_key());
                    if (it != config.end() && it->is_number_integer())
                    {
                        const auto value = it->get<std::int64_t>();
                        if (value >= 0 && value <= kMaxTestHistoryRetentionDays)
                        {
                            return TestHistoryRetentionResolution{.days = static_cast<int>(value), .source = Orchestrator::RootSource::Config};
                        }
                    }
                }
            }
            catch (const std::exception&)
            {
            }
        }
        return TestHistoryRetentionResolution{};
    }

    // ---- the ingest ------------------------------------------------------

    namespace
    {
        [[nodiscard]] bool is_test_class_action(std::string_view action)
        {
            return action == "test" || action == "all" || action == "webtest";
        }

        [[nodiscard]] TestCaseIngestReport ingest_one(Storage::WriteQueue& write_queue, const Storage::BuildJobRow& job, const std::string& scope)
        {
            TestCaseIngestReport report{.job_id = job.job_id};
            Storage::TestCaseIngestDraft draft{
                .job_id = job.job_id,
                .attempt_of = job.attempt_of,
                .repo_id = job.repo_id,
                .head_sha = job.head_sha,
                .action = job.action,
                .scope = scope,
                .verdict = job.verdict,
            };
            TestCaseLogParse parsed;
            if (!job.log_path.empty())
            {
                const auto path = kaarne::path_from_utf8(job.log_path);
                std::error_code size_ec;
                const auto size = std::filesystem::file_size(path, size_ec);
                draft.log_bytes = size_ec ? 0 : size;
                auto result = parse_test_case_log_file(path, job.attempt_of.empty() ? "suite" : "rerun");
                if (result)
                {
                    parsed = std::move(*result);
                }
                // An unreadable (pruned) log: an ingest with no rows, said so by log_bytes 0.
            }
            draft.truncated = parsed.truncated;
            auto recorded = write_queue
                                .submit([&draft, &parsed](Storage::Database& db) {
                                    return Storage::record_test_case_results(db, draft, parsed.rows);
                                })
                                .get();
            if (!recorded)
            {
                report.error = recorded.error().message;
                return report;
            }
            report.ingested = true;
            report.rows = parsed.rows.size();
            report.truncated = parsed.truncated;
            return report;
        }

        std::atomic<bool> g_purge_running{false};
        std::atomic<std::int64_t> g_last_purge_ms{std::numeric_limits<std::int64_t>::min()};
    } // namespace

    std::vector<TestCaseIngestReport> ingest_build_job_test_cases(
        Storage::WriteQueue& write_queue, const std::string& job_id, const std::string& scope) noexcept
    {
        std::vector<TestCaseIngestReport> reports;
        try
        {
            if (resolve_test_history_retention_days().days <= 0)
            {
                return reports; // the ledger is off
            }
            auto row = write_queue.submit([&job_id](Storage::Database& db) { return Storage::get_build_job(db, job_id); }).get();
            if (!row || !row->has_value() || !is_test_class_action((*row)->action))
            {
                if (!row)
                {
                    std::cerr << "Kaarne: build job " << job_id << " test-case ingest skipped: " << row.error().message << std::endl;
                }
                return reports;
            }
            reports.push_back(ingest_one(write_queue, **row, scope));
            if ((*row)->attempt_of.empty())
            {
                auto children = write_queue.submit([&job_id](Storage::Database& db) { return Storage::list_build_job_attempt_ids(db, job_id); }).get();
                if (children)
                {
                    for (const auto& child_id : *children)
                    {
                        auto child = write_queue.submit([&child_id](Storage::Database& db) { return Storage::get_build_job(db, child_id); }).get();
                        if (child && child->has_value())
                        {
                            reports.push_back(ingest_one(write_queue, **child, scope));
                        }
                    }
                }
            }
            for (const auto& report : reports)
            {
                if (!report.error.empty())
                {
                    std::cerr << "Kaarne: build job " << report.job_id << " test-case ingest failed (the job itself is unaffected): " << report.error
                              << std::endl;
                }
                else if (report.truncated)
                {
                    std::cerr << "Kaarne: build job " << report.job_id << " test-case ingest kept the first " << report.rows
                              << " cases only (per-job cap)" << std::endl;
                }
            }
        }
        catch (const std::exception& e)
        {
            std::cerr << "Kaarne: build job " << job_id << " test-case ingest threw (the job itself is unaffected): " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Kaarne: build job " << job_id << " test-case ingest threw (the job itself is unaffected)" << std::endl;
        }
        return reports;
    }

    std::expected<int, Error> purge_test_case_history_pass(Storage::WriteQueue& write_queue, int days, int max_jobs)
    {
        int deleted = 0;
        for (int i = 0; i < std::max(0, max_jobs); ++i)
        {
            auto step = write_queue.submit([days](Storage::Database& db) { return Storage::purge_test_case_history(db, days, 1); }).get();
            if (!step)
            {
                return std::unexpected(step.error());
            }
            if (*step == 0)
            {
                break;
            }
            deleted += *step;
        }
        return deleted;
    }

    int maybe_purge_test_case_history(Storage::WriteQueue& write_queue) noexcept
    {
        try
        {
            const int days = resolve_test_history_retention_days().days;
            if (days <= 0)
            {
                return 0;
            }
            const auto now_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            const auto last = g_last_purge_ms.load();
            if (last != std::numeric_limits<std::int64_t>::min() &&
                now_ms - last < std::chrono::duration_cast<std::chrono::milliseconds>(kTestHistoryPurgeInterval).count())
            {
                return 0;
            }
            bool expected = false;
            if (!g_purge_running.compare_exchange_strong(expected, true))
            {
                return 0; // another job thread is purging right now
            }
            struct Release
            {
                ~Release() { g_purge_running.store(false); }
            } release;
            g_last_purge_ms.store(now_ms);
            auto deleted = purge_test_case_history_pass(write_queue, days);
            if (!deleted)
            {
                std::cerr << "Kaarne: test-case history retention purge failed: " << deleted.error().message << std::endl;
                return 0;
            }
            return *deleted;
        }
        catch (...)
        {
            std::cerr << "Kaarne: test-case history retention purge threw" << std::endl;
            return 0;
        }
    }
} // namespace kaarne::Build
