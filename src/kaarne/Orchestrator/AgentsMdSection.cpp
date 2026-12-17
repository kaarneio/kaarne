// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/ClaudeMdSection.hpp"

#include <string>
#include <string_view>

namespace kaarne
{
    std::string agentsmd_section_text()
    {
        return R"KAARNE_AGENTS(<kaarne>
<!-- kaarne-agents-section-version: 1 -->
# Working with Kaarne

Kaarne is this project's MCP server for code search, memory, and work tracking.
Use its connected tools during development so they are exercised in real work.

At the start of a session, call `session(action="digest")`; add
`cwd=<your working directory>` so Kaarne can tell you when it is not registered with Kaarne.
Use the workspace, repository, and session identities it returns. Repository
keys are `workspace/repo`, not filesystem paths. If Kaarne is unavailable,
say so and continue with local files; do not claim to have used its tools.

Use `search(scope="symbols")` for code, `search(scope="files")` for indexed
documentation, `search(scope="memories", kinds=["decision", "lesson",
"preference"])` for prior decisions, and `search(scope="work")` or
`work(action="list")` for active plans. Read source before editing. Recall
relevant context with `session(action="recall", prompt=...)` when focus changes.

Use `work` for progress and `remember` for durable decisions or lessons.
After edits, mark affected indexed files with `index(action="dirty")` when
available. Before a handoff or compaction, call `session(action="touch")`
with your own known session identity. Do not invent a session ID.

Use Kaarne's `git` tool for supported operations. Run agent builds and the
commit gate through Kaarne's `build` tool; require a green verdict before a
commit. Preserve user changes, credentials, and shared services. Never
read or modify Kaarne's live database directly. Follow the project's own
instructions for worktree and process safety.
</kaarne>
)KAARNE_AGENTS";
    }

    std::string claude_foreign_section_text()
    {
        // four Claude-specific lines (the
        // 4th offers, never runs, onboarding of an unregistered directory; it
        // answers the [ONBOARD] notice), then the client-neutral
        // AGENTS.md section verbatim (the one managed <kaarne> span). The
        // preface sits outside that span so the span stays byte-identical to
        // what Codex and AGENTS.md files get.
        return expand_mcp_tool_prefix(R"KAARNE_PREFACE(Kaarne's tools in this session are named {{mcp_tool_prefix}}<tool> (for example {{mcp_tool_prefix}}search, {{mcp_tool_prefix}}session, {{mcp_tool_prefix}}work); the tool names below refer to them.
If they are deferred (listed by name only), load them first with ToolSearch(query="select:{{mcp_tool_prefix}}search,{{mcp_tool_prefix}}session,{{mcp_tool_prefix}}work").
No Kaarne hooks are installed in this directory, so nothing runs automatically: call {{mcp_tool_prefix}}session(action="digest") yourself at the start.
If digest shows [ONBOARD], this directory is not registered with Kaarne; the owner decides, so follow these steps in order: (1) run the dry run index(action="directory", path, repo, dryRun=true), which changes nothing; (2) report filesFound, deepestLevel, walkBudget and every nestedRepos entry with its kind, fileCount and url; (3) read the owner the four nested modes from modeHelp and the exclude options from excludeHelp; (4) ask which workspace the project belongs to (one workspace per project; a nested library that already has its own registered checkout, same git remote url, is offered as `link`) and the repo key; (5) only after an explicit yes run index(action="directory", path, repo) with the owner's choices as the `nested`, `exclude` and `excludeExtensions` arguments, which the first index writes to .kaarne/index.json; (6) poll index(action="status", taskId), confirm with search(scope="symbols", repo). Never run the real call in the same turn as the explanation. Never run the real call unasked.

)KAARNE_PREFACE") + agentsmd_section_text();
    }

    namespace
    {
        struct MarkerCount
        {
            std::size_t opens = 0;
            std::size_t closes = 0;
            std::size_t first_open = std::string::npos;
            std::size_t first_close = std::string::npos;
        };

        [[nodiscard]] MarkerCount count_markers(std::string_view text, std::string_view open, std::string_view close)
        {
            MarkerCount count;
            for (auto at = text.find(open); at != std::string_view::npos; at = text.find(open, at + open.size()))
            {
                count.first_open = count.opens == 0 ? at : count.first_open;
                ++count.opens;
            }
            for (auto at = text.find(close); at != std::string_view::npos; at = text.find(close, at + close.size()))
            {
                count.first_close = count.closes == 0 ? at : count.first_close;
                ++count.closes;
            }
            return count;
        }

        // Exactly one well-ordered pair of this spelling, or none at all.
        [[nodiscard]] bool one_pair_or_none(const MarkerCount& count)
        {
            return (count.opens == 0 && count.closes == 0) ||
                (count.opens == 1 && count.closes == 1 && count.first_close > count.first_open);
        }
    } // namespace

    // AGENTS.md follows the CLAUDE.md rule through the same scanner (SectionScan::plan_sections,
    // Kind::agents_md), stricter as before: the writer emits <kaarne>...</kaarne>; the file's ONE section is
    // replaced in place when it is a versioned <kaarne> one. Two or more sections, or one it may not replace, are
    // refused and nothing is written. Prose, inline code, quoted, indented or fenced look-alikes are not sections:
    // with no section the block is prepended, every user byte kept. A marker pair in
    // any other spelling is user text, and a template must carry the <kaarne> pair.
    std::expected<ClaudeMdSectionResult, std::string> apply_agentsmd_section(
        const std::string& existing, bool file_exists, const std::string& section_text)
    {
        namespace SM = SectionMarker;
        const auto text_new = count_markers(section_text, SM::kOpen, SM::kClose);
        const bool text_ok = text_new.opens == 1 && one_pair_or_none(text_new) && text_new.first_open == 0;
        if (!text_ok)
            return std::unexpected("AGENTS.md section template needs exactly one <kaarne> marker pair");

        if (!file_exists) return ClaudeMdSectionResult{ClaudeMdSectionAction::Created, section_text};

        const auto plan = SectionScan::plan_sections(existing, SectionScan::Kind::agents_md);
        if (plan.action == SectionScan::Action::refuse)
            return std::unexpected(plan.refusal);
        if (plan.action == SectionScan::Action::prepend)
            return ClaudeMdSectionResult{ClaudeMdSectionAction::Prepended, section_text + "\n" + existing};

        // As before: the section's own trailing "\n" goes when a line break already follows the replaced closer.
        const std::size_t close_end = plan.sections[*plan.chosen].end;
        std::string replacement = section_text;
        if (close_end < existing.size() &&
            (existing[close_end] == '\n' ||
             (existing[close_end] == '\r' && close_end + 1 < existing.size() && existing[close_end + 1] == '\n')) &&
            replacement.ends_with('\n'))
            replacement.pop_back();
        return ClaudeMdSectionResult{ClaudeMdSectionAction::Replaced, apply_section_plan(existing, plan, replacement)};
    }
} // namespace kaarne
