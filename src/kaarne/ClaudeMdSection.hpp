// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The <kaarne>...
// </kaarne> CLAUDE.md section is BINARY-EMITTED — one template authored
// in-repo (ClaudeMdSection.cpp.in), configured at build time the same way
// Registry.cpp.in already generates the tool registry (CMakeLists.txt's
// own comment on that machinery is the precedent this follows) — so the
// installed section can never drift from a hand-pasted copy in a script or
// a tarball README. `kaarne claudemd` just prints claudemd_section_text().
//
// The section manager below (apply_claudemd_section) is the anti-CTXStream
// standard: a marker-delimited block at the
// absolute top of CLAUDE.md, byte-preserving everything outside its own
// span. It is a pure function of its inputs — no I/O — so the wizard can
// call it once to build a dry-run diff before asking for consent, and call
// it again (or just write the same result) once consent is given, and so
// it is directly testable without touching a real filesystem.

#include <algorithm>
#include <array>
#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne
{
    // The managed-section marker is <kaarne>...</kaarne> with a
    // "kaarne-section-version: N" line. That is the only spelling written AND read.
    // A marker pair or a version line in any other spelling is ordinary user text: never a section, never replaced,
    // never counted.
    namespace SectionMarker
    {
        inline constexpr std::string_view kOpen = "<kaarne>";
        inline constexpr std::string_view kClose = "</kaarne>";
        // The CLAUDE.md section version key and the AGENTS.md section version key.
        inline constexpr std::string_view kVersionKey = "kaarne-section-version:";
        inline constexpr std::string_view kAgentsVersionKey = "kaarne-agents-section-version:";
    } // namespace SectionMarker

    // One marker span: [begin, end) runs from the opening marker through the closing marker (both included).
    struct SectionSpan
    {
        std::size_t begin = 0;
        std::size_t end = std::string_view::npos; // npos when the opener has no matching close
        bool closed = false;
    };

    // The first "<kaarne>" at or after `from`, paired with the first "</kaarne>" after it. nullopt: no opening
    // marker at all; closed=false: an opener with no close after it.
    [[nodiscard]] inline std::optional<SectionSpan> find_section_span(std::string_view content, std::size_t from = 0)
    {
        const auto open = content.find(SectionMarker::kOpen, from);
        if (open == std::string_view::npos)
        {
            return std::nullopt;
        }
        SectionSpan span;
        span.begin = open;
        const auto close = content.find(SectionMarker::kClose, open + SectionMarker::kOpen.size());
        if (close != std::string_view::npos)
        {
            span.closed = true;
            span.end = close + SectionMarker::kClose.size();
        }
        return span;
    }

    // Position of `key` inside [begin, end) (the key must end inside it), or npos.
    [[nodiscard]] inline std::size_t find_version_key(std::string_view content, std::size_t begin, std::size_t end, std::string_view key)
    {
        const auto at = content.find(key, begin);
        return at != std::string_view::npos && at + key.size() <= end ? at : std::string_view::npos;
    }

    // WHICH bytes of a CLAUDE.md / AGENTS.md a writer may
    // replace. One scanner, used by apply, detect and doctor alike. A writer never removes or changes a byte outside a
    // writer-shaped (versioned) <kaarne> section. Where it cannot name the one managed section it destroys nothing: it
    // prepends a fresh section, or (AGENTS.md) it refuses. Only the <kaarne> spelling
    // is a section; text in any other spelling is user text and stays byte for byte.
    //
    // Lines end at "\r\n", "\n" or a lone "\r". A BOM at the start of a line is ignored when a line is read.
    // FENCES: a ``` / ~~~ fence (CommonMark: up to 3 spaces, 3+ of the character; closed by the same character, at
    // least as long, nothing but spaces after). Nothing whose opener or closer line lies in a CLOSED fence is a section.
    // A section in a fence that is never closed is counted (a reader of the raw file sees it) but never replaced.
    // SECTION (real-looking): a "<kaarne>" with nothing but spaces/tabs after it on its line and a line break; the
    // next "</kaarne>" after it, with at most 3 spaces before it on its line; no other opener that ends its line in
    // between. The opener has at most 3 spaces before it, and the closer nothing but spaces/tabs after it, unless the
    // section is VERSIONED (the line after the opener starts with "<!-- " and a version key, CLAUDE.md's or
    // AGENTS.md's): then text may stand before the opener and after the closer (a section the user wrote around).
    // Sections are read left to right and never overlap.
    // CHOOSABLE: a versioned section that does not lie in an unclosed fence.
    // DECISION
    //   CLAUDE.md     the FIRST section is replaced when it is choosable; otherwise nothing is replaced: prepend.
    //                 Every other section is kept byte for byte (detect reports it for a hand fix).
    //   AGENTS.md     shared by several clients, so stricter: two or more sections, or one that is not choosable:
    //                 refuse. No section: prepend.
    namespace SectionScan
    {
        inline constexpr std::string_view kBom = "\xEF\xBB\xBF";

        // Length of the line break at `pos` ("\r\n" = 2, "\n" or a lone "\r" = 1, else 0).
        [[nodiscard]] inline std::size_t line_break_len(std::string_view content, std::size_t pos)
        {
            if (pos >= content.size())
                return 0;
            if (content[pos] == '\n')
                return 1;
            if (content[pos] == '\r')
                return pos + 1 < content.size() && content[pos + 1] == '\n' ? 2 : 1;
            return 0;
        }

        struct Line
        {
            std::size_t begin = 0; // first byte
            std::size_t end = 0;   // one past the last byte before the line break
            std::size_t next = 0;  // first byte of the next line (end + the line break's length)
        };

        [[nodiscard]] inline std::vector<Line> split_lines(std::string_view content)
        {
            std::vector<Line> lines;
            std::size_t start = 0;
            while (start < content.size())
            {
                std::size_t i = start;
                while (i < content.size() && content[i] != '\n' && content[i] != '\r')
                    ++i;
                lines.push_back(Line{start, i, i + line_break_len(content, i)});
                start = lines.back().next;
            }
            return lines;
        }

        // [from, to) without a leading BOM.
        [[nodiscard]] inline std::string_view text_of(std::string_view content, std::size_t from, std::size_t to)
        {
            auto text = content.substr(from, to - from);
            if (text.starts_with(kBom))
                text.remove_prefix(kBom.size());
            return text;
        }

        [[nodiscard]] inline bool only_blanks(std::string_view text)
        {
            return text.find_first_not_of(" \t") == std::string_view::npos;
        }

        [[nodiscard]] inline bool small_indent(std::string_view text)
        {
            return text.size() <= 3 && text.find_first_not_of(' ') == std::string_view::npos;
        }

        // A fence delimiter: up to 3 spaces, then 3+ backticks or tildes. `after` = index past the run.
        [[nodiscard]] inline bool fence_run(std::string_view line, char& ch, std::size_t& len, std::size_t& after)
        {
            std::size_t i = 0;
            while (i < line.size() && i < 3 && line[i] == ' ')
                ++i;
            if (i >= line.size() || (line[i] != '`' && line[i] != '~'))
                return false;
            ch = line[i];
            len = 0;
            while (i < line.size() && line[i] == ch)
            {
                ++i;
                ++len;
            }
            after = i;
            return len >= 3;
        }

        enum class Fence : unsigned char
        {
            none,
            closed,  // inside a fence that is closed later (delimiter lines included)
            unclosed // inside a fence that runs to the end of the file
        };

        [[nodiscard]] inline std::vector<Fence> fence_states(std::string_view content, const std::vector<Line>& lines)
        {
            std::vector<Fence> state(lines.size(), Fence::none);
            bool open = false;
            char open_ch = 0;
            std::size_t open_len = 0;
            std::size_t open_line = 0;
            for (std::size_t i = 0; i < lines.size(); ++i)
            {
                const auto text = text_of(content, lines[i].begin, lines[i].end);
                char ch = 0;
                std::size_t len = 0;
                std::size_t after = 0;
                if (!fence_run(text, ch, len, after))
                    continue;
                if (!open)
                {
                    if (ch == '`' && text.substr(after).find('`') != std::string_view::npos)
                        continue; // a backtick info string may not hold a backtick: inline code, not a fence
                    open = true;
                    open_ch = ch;
                    open_len = len;
                    open_line = i;
                }
                else if (ch == open_ch && len >= open_len && only_blanks(text.substr(after)))
                {
                    for (std::size_t j = open_line; j <= i; ++j)
                        state[j] = Fence::closed;
                    open = false;
                }
            }
            if (open)
                for (std::size_t j = open_line; j < lines.size(); ++j)
                    state[j] = Fence::unclosed;
            return state;
        }

        struct Section
        {
            std::size_t begin = 0; // the opener's first byte
            std::size_t end = 0;   // one past the closer
            bool versioned = false;
            bool in_unclosed_fence = false;
            bool bare = false; // opener and closer alone on their lines, at column 0 (a BOM allowed), closer followed by a line break
            std::size_t first_line = 0; // 1-based
            std::size_t last_line = 0;
            [[nodiscard]] SectionSpan span() const
            {
                return SectionSpan{begin, end, true};
            }
        };

        enum class Kind
        {
            claude_md,
            agents_md
        };

        enum class Action
        {
            prepend,
            replace,
            refuse
        };

        struct Plan
        {
            std::vector<Section> sections;           // every real-looking section, file order
            std::optional<std::size_t> chosen;       // index into sections: replaced in place
            Action action = Action::prepend;
            std::string refusal; // action == refuse: why
            std::size_t refusal_line = 0;
        };

        [[nodiscard]] inline Plan plan_sections(std::string_view content, Kind kind)
        {
            namespace SM = SectionMarker;
            const std::string_view file = kind == Kind::claude_md ? "CLAUDE.md" : "AGENTS.md";
            Plan plan;
            const auto lines = split_lines(content);
            const auto fence = fence_states(content, lines);
            const auto line_index = [&lines](std::size_t pos) {
                const auto it = std::upper_bound(lines.begin(), lines.end(), pos, [](std::size_t p, const Line& l) { return p < l.begin; });
                return static_cast<std::size_t>(it - lines.begin()) - 1;
            };

            struct Marker
            {
                std::size_t pos;
                bool open;
                std::size_t size;
            };
            std::vector<Marker> markers;
            for (const auto& [text, open] : {std::pair{SM::kOpen, true}, std::pair{SM::kClose, false}})
                for (auto at = content.find(text); at != std::string_view::npos; at = content.find(text, at + text.size()))
                    markers.push_back(Marker{at, open, text.size()});
            std::sort(markers.begin(), markers.end(), [](const Marker& a, const Marker& b) { return a.pos < b.pos; });

            // An opener with nothing but spaces/tabs after it on its line, and a line break.
            const auto ends_line = [&](const Marker& m) {
                const auto& line = lines[line_index(m.pos)];
                return line.next > line.end && only_blanks(content.substr(m.pos + m.size, line.end - m.pos - m.size));
            };

            const auto section_at = [&](std::size_t i) -> std::optional<Section> {
                const Marker& m = markers[i];
                const std::size_t l = line_index(m.pos);
                if (fence[l] == Fence::closed || !ends_line(m))
                    return std::nullopt;
                const auto before = text_of(content, lines[l].begin, m.pos);
                bool versioned = false;
                if (l + 1 < lines.size())
                {
                    const auto second = text_of(content, lines[l + 1].begin, lines[l + 1].end);
                    // Either version key: a section written with the other file's text stays the writer's.
                    versioned = second.starts_with("<!-- ") &&
                        std::ranges::any_of(std::array{SM::kVersionKey, SM::kAgentsVersionKey},
                            [&second](std::string_view k) { return second.substr(5).starts_with(k); });
                }
                if (!versioned && !small_indent(before))
                    return std::nullopt;
                for (std::size_t j = i + 1; j < markers.size(); ++j)
                {
                    const Marker& c = markers[j];
                    if (c.open)
                    {
                        if (ends_line(c))
                            return std::nullopt; // another section opener inside: not one section
                        continue;
                    }
                    const std::size_t cl = line_index(c.pos);
                    if (fence[cl] == Fence::closed || !small_indent(text_of(content, lines[cl].begin, c.pos)))
                        return std::nullopt;
                    const auto after = content.substr(c.pos + c.size, lines[cl].end - c.pos - c.size);
                    if (!versioned && !only_blanks(after))
                        return std::nullopt;
                    Section s;
                    s.begin = m.pos;
                    s.end = c.pos + c.size;
                    s.versioned = versioned;
                    s.in_unclosed_fence = fence[l] == Fence::unclosed || fence[cl] == Fence::unclosed;
                    s.bare = before.empty() && m.pos + m.size == lines[l].end && c.pos == lines[cl].begin && after.empty() &&
                        lines[cl].next > lines[cl].end;
                    s.first_line = l + 1;
                    s.last_line = cl + 1;
                    return s;
                }
                return std::nullopt;
            };

            std::size_t resume = 0;
            for (std::size_t i = 0; i < markers.size(); ++i)
            {
                if (!markers[i].open || markers[i].pos < resume)
                    continue;
                if (auto s = section_at(i))
                {
                    plan.sections.push_back(*s);
                    resume = s->end;
                }
            }

            const auto choosable = [](const Section& s) { return s.versioned && !s.in_unclosed_fence; };
            const auto lines_of = [](const Section& s) { return std::to_string(s.first_line) + "-" + std::to_string(s.last_line); };
            const auto refuse = [&plan](std::string why, std::size_t line) {
                plan.action = Action::refuse;
                plan.refusal = std::move(why);
                plan.refusal_line = line;
            };
            if (kind == Kind::claude_md)
            {
                if (!plan.sections.empty() && choosable(plan.sections[0]))
                {
                    plan.chosen = 0;
                    plan.action = Action::replace;
                }
                else
                    plan.action = Action::prepend;
                return plan;
            }
            if (plan.sections.size() >= 2)
            {
                refuse(std::string(file) + " has " + std::to_string(plan.sections.size()) + " Kaarne sections (lines " + lines_of(plan.sections[0]) +
                        " and " + lines_of(plan.sections[1]) + "); refusing to rewrite it -- remove the one you do not want by hand",
                    plan.sections[1].first_line);
            }
            else if (plan.sections.size() == 1)
            {
                const Section& s = plan.sections[0];
                if (choosable(s))
                {
                    plan.chosen = 0;
                    plan.action = Action::replace;
                }
                else
                {
                    const std::string what = s.in_unclosed_fence ? "lies in a code fence that is never closed" : "has no kaarne-agents-section-version line";
                    refuse(std::string(file) + " lines " + lines_of(s) + " hold a <kaarne> section that " + what + "; refusing to rewrite it", s.first_line);
                }
            }
            else
                plan.action = Action::prepend;
            return plan;
        }
    } // namespace SectionScan

    // The current section template's version, bumped whenever
    // ClaudeMdSection.cpp.in's authored content changes meaningfully.
    // Embedded in the block's own version marker line
    // (see claudemd_section_text()) for future [VERSION_NOTICE]-style
    // staleness detection — CLAUDE.md's own Notices table already reserves
    // that tag; nothing consumes it yet, this just makes the fact
    // detectable.
    [[nodiscard]] int claudemd_section_version();

    // The full <kaarne>...</kaarne> block — opening marker through closing
    // marker, trailing newline, nothing else — generated at build time
    // from the authored template. This is the ONE place the section's text
    // exists; `kaarne claudemd` and the wizard's CLAUDE.md write both call
    // this rather than each carrying their own copy.
    [[nodiscard]] std::string claudemd_section_text();

    // The INSTALL-scope macro values the emitter fills the template's
    // `{{name}}` placeholders with. An unset field is an unavailable macro (a plain `{{x}}` then refuses);
    // nothing here is guessed or defaulted. Install scope only: no session, worktree or origin value exists
    // when CLAUDE.md is written.
    struct InstallContext
    {
        std::optional<std::string> workspace;      // {{workspace}}: the slug
        std::optional<std::string> workspace_name; // {{workspace_name}}
        std::optional<std::string> repo;           // {{repo}}
        std::optional<std::string> repo_root;      // {{repo_root}}
        std::optional<std::string> kaarne_home;     // {{kaarne_home}}
        std::optional<std::string> install_dir;    // {{install_dir}}
        std::optional<std::string> os;             // {{os}}: windows | linux | macos
        std::optional<std::string> daemon_url;     // {{daemon_url}}: the URL only, never a token
    };

    // claudemd_section_text() with its `{{name}}` placeholders expanded from `ctx` (PromptMacros, system
    // channel). Refuses -- naming the macro(s) with no value, or the lint finding -- when the raw template
    // uses a macro `ctx` cannot fill, or one that is not install-scope; never emits a half-expanded section.
    // The result is a full section text for apply_claudemd_section; the byte-preservation logic is unchanged.
    [[nodiscard]] std::expected<std::string, std::string> render_claudemd_section(const InstallContext& ctx);

    // Same, over an explicit raw template -- the seam the tests use; render_claudemd_section passes
    // claudemd_section_text().
    [[nodiscard]] std::expected<std::string, std::string> render_claudemd_template(
        const std::string& raw_template, const InstallContext& ctx);

    // Client-neutral guidance for a Codex AGENTS.md. Kept separate from the
    // Claude template because Codex does not run Claude's lifecycle hooks.
    [[nodiscard]] std::string agentsmd_section_text();

    // The section a Claude session
    // launched in a directory with no Kaarne configuration gets on its
    // --append-system-prompt -- a three-line Claude preface (the
    // mcp__<key>__<tool> names, ToolSearch for deferred tools, no hooks here so
    // call session(action="digest") yourself) followed by agentsmd_section_text()
    // verbatim (the one managed <kaarne> span). At most 4000 bytes.
    [[nodiscard]] std::string claude_foreign_section_text();

    // Parses `content` (the literal bytes of an existing CLAUDE.md, or an
    // empty string standing in for "file does not exist" — see
    // `file_exists` below, which disambiguates that from a genuinely empty
    // file) for the current marker span, without doing any I/O itself.
    struct ClaudeMdDetection
    {
        bool file_exists = false;
        bool block_present = false;
        // Only meaningful when block_present is true: the integer captured
        // from the block's own "kaarne-section-version: N" marker line, or
        // nullopt if the block is present but carries no recognizable
        // version line (e.g. hand-edited, or written by a pre-versioning
        // build).
        std::optional<int> existing_version;
        // SectionScan::plan_sections decides all of the below; apply uses the same plan.
        // block_present: a writer replaces a section in place (the chosen one). Only the <kaarne> spelling is a
        // section.
        // Every real-looking section in the file (SectionScan's definition): the chosen one and every other one (kept
        // byte for byte, reported). Prose, inline code, quoted, indented or fenced examples are never counted; a
        // section in a never-closed fence is.
        int section_count = 0;
        // Each of them, in file order: its first and last line (1-based) and whether it is versioned.
        struct SectionLines
        {
            std::size_t first_line = 0;
            std::size_t last_line = 0;
            bool versioned = false;
        };
        std::vector<SectionLines> sections;
        // The managed section's first and last line (1-based), when block_present.
        std::size_t section_first_line = 0;
        std::size_t section_last_line = 0;
        // Further sections a writer KEEPS (they may be the user's own text, or a section it does not replace in
        // place): a hand fix.
        int extra_sections = 0;
        std::size_t extra_first_line = 0; // the first of them
        std::size_t extra_last_line = 0;
        // A writer would refuse this file: its reason, and the line it names (0 = none).
        std::optional<std::string> refusal;
        std::size_t refusal_line = 0;
    };
    [[nodiscard]] ClaudeMdDetection detect_claudemd_section(const std::string& content, bool file_exists);

    // The same reading for an AGENTS.md (the agents-section version keys). Doctor's project_agents_md.
    [[nodiscard]] ClaudeMdDetection detect_agentsmd_section(const std::string& content, bool file_exists);

    enum class ClaudeMdSectionAction
    {
        Created,   // no file existed — content becomes just the block
        Prepended, // file existed, block absent — block + blank line prepended, rest untouched
        Replaced,  // file existed, block present — marker span replaced in place, rest untouched
    };

    struct ClaudeMdSectionResult
    {
        ClaudeMdSectionAction action;
        std::string new_content; // the full file content to write
    };

    // The section manager's actual write logic — pure, no I/O. `existing`
    // is the current file's exact bytes (ignored when `file_exists` is
    // false); `section_text` is normally claudemd_section_text()'s output,
    // taken as a parameter (rather than called internally) purely so tests
    // can exercise the byte-preservation guarantee against a small
    // synthetic block instead of the real, large one.
    //
    // Byte-preservation guarantee (the "anti-CTXStream
    // standard"): every byte of
    // `existing` outside the managed section reappears in `new_content`
    // completely unmodified. The section is the one SectionScan::plan_sections
    // chooses: the FIRST real-looking section, when it is a versioned <kaarne>
    // one. When it is not, nothing is replaced: the block is prepended (as
    // when there is no section). So no byte is ever removed, except inside a
    // versioned <kaarne> section. Every other section, look-alike or real, is
    // kept byte for byte; detect_claudemd_section reports it for a hand fix.
    // A marker pair in any other spelling is plain user text.
    //
    // Idempotence: in the Replaced case the section's own trailing line
    // break is NOT added (the span ends at the closing marker; the line
    // break that already follows it in `existing` is untouched), so applying
    // the same section to its own output is a fixed point — for LF, CRLF and
    // a closing marker at EOF alike. The Prepended output (section + "\n" +
    // existing) is likewise a fixed point of a further apply.
    //
    // Line endings: `section_text` is authored with LF.
    // In the Replaced and Prepended cases it is emitted with `existing`'s
    // dominant line ending — CRLF only when `existing` has strictly more
    // "\r\n" than bare "\n"; a tie, no line breaks, or an empty file => LF —
    // and the Prepended blank line uses the same ending, so a CRLF file does
    // not end up with a mixed-ending span. Created (no file) emits
    // `section_text` as given (LF). The ending is counted over all of
    // `existing`, span included.
    [[nodiscard]] std::expected<ClaudeMdSectionResult, std::string> apply_claudemd_section(
        const std::string& existing, bool file_exists, const std::string& section_text);

    // AGENTS.md uses the same scanner (SectionScan::plan_sections,
    // Kind::agents_md) but is stricter, being shared by several agent clients:
    // two or more real-looking sections, or one it may not replace, are
    // refused and nothing is written. No section: prepended. The section text
    // has one marker pair; bytes outside the replaced span are preserved.
    // The bytes a Replace plan writes: `existing` with the chosen section replaced by `replacement`. Shared by both
    // writers.
    [[nodiscard]] inline std::string apply_section_plan(const std::string& existing, const SectionScan::Plan& plan, const std::string& replacement)
    {
        const auto& chosen = plan.sections.at(plan.chosen.value());
        std::string new_content = existing.substr(0, chosen.begin);
        new_content += replacement;
        new_content.append(existing, chosen.end);
        return new_content;
    }

    [[nodiscard]] std::expected<ClaudeMdSectionResult, std::string> apply_agentsmd_section(
        const std::string& existing, bool file_exists, const std::string& section_text);
} // namespace kaarne
