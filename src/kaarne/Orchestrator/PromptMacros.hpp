// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The pure macro engine behind `{{name}}` placeholders in briefs, role
// text, launch prompts and the CLAUDE.md template. Same discipline as LaunchBriefs: no Storage and no Mcp
// dependency (a unit test greps this file and PromptMacros.cpp for those includes), no filesystem, no clock, no
// environment. Callers hand in values; the engine never looks anything up.
//
// GRAMMAR   `{{` ws? NAME ( `?` | `|` FALLBACK | `|native` )? ws? `}}`
//             NAME     = [a-z][a-z0-9_]*(\.[a-z0-9_]+)*
//             ws       = spaces and tabs (never a newline); only around NAME, never before `?` or `|`
//             FALLBACK = any run without `}}` (verbatim, may not contain `{{`)
//             `\{{`    = escape: renders a literal `{{`
//           A `{{` that does not start a well-formed macro is a MALFORMED-MACRO error, never silently literal.
//           A lone `}}` is ordinary text.
// SINGLE PASS  The text is scanned once; a substituted value or fallback is never scanned again, so a value
//           that spells `{{repo_root}}` stays literal.
// IDENTITY  Text without `{{` comes back byte-identical (CRLF, BOM and UTF-8 multibyte included).
// PATHS     Values of path macros render forward-slash by default; `{{name|native}}` renders the platform
//           separator (backslash on Windows, slash elsewhere).
// FAIL CLOSED  An unknown name, a known-but-unavailable plain `{{x}}`, and a macro used in a channel it is not
//           valid in are errors. `{{x?}}` renders empty and `{{x|d}}` renders `d` when `x` is unavailable.
// NOTHING SECRET  The table below holds only values that are safe to show in a process command line. The daemon
//           token, endpoint secrets and any other secret value have no macro, ever (a test pins the table).

#include <array>
#include <cstddef>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kaarne/Platform/PlatformName.hpp"

namespace kaarne::Orchestrator::PromptMacros
{
    // Which text a macro is for. Install = known with no session (CLAUDE.md emitter,
    // `kaarne doctor`); Spawn = launch-handler locals; Origin = needs an origin task/plan/question; Prompt =
    // prompt-channel only (free text, or known only after the spawn). A macro may carry several bits.
    enum class Scope : unsigned
    {
        none = 0,
        install = 1,
        spawn = 2,
        origin = 4,
        prompt = 8,
    };

    [[nodiscard]] constexpr Scope operator|(Scope a, Scope b)
    {
        return static_cast<Scope>(static_cast<unsigned>(a) | static_cast<unsigned>(b));
    }
    [[nodiscard]] constexpr bool intersects(Scope a, Scope b)
    {
        return (static_cast<unsigned>(a) & static_cast<unsigned>(b)) != 0;
    }

    // Where the expanded text lands: the system/developer text (role text, endpoint prompt, launchContext,
    // CLAUDE.md) or the first user message (the launch prompt, a brief carried in it).
    enum class Channel
    {
        system,
        prompt,
    };

    // Which channels a macro is valid in (a bit set; Prompt-scope macros are prompt-only).
    enum class Channels : unsigned
    {
        system = 1,
        prompt = 2,
        both = 3,
    };

    [[nodiscard]] constexpr bool allows(Channels set, Channel ch)
    {
        return (static_cast<unsigned>(set) & (ch == Channel::system ? 1U : 2U)) != 0;
    }

    struct MacroDef
    {
        std::string_view name;
        Scope scope;
        Channels channels;
        std::string_view description;
        bool is_path; // value is a filesystem path: forward-slash by default, `|native` is meaningful
    };

    // The vocabulary, as data: the picker, the lint and the engine read this one array.
    inline constexpr Scope kIS = Scope::install | Scope::spawn;

    inline constexpr std::array kMacroTable = {
        MacroDef{"workspace", kIS, Channels::both, "Workspace slug", false},
        MacroDef{"workspace_name", kIS, Channels::both, "Workspace display name", false},
        MacroDef{"repo", kIS, Channels::both, "Repo key (primary directory name)", false},
        MacroDef{"repo_root", kIS, Channels::both, "Canonical primary checkout root (the merge target)", true},
        MacroDef{"working_dir", Scope::spawn, Channels::both, "The session's working directory", true},
        MacroDef{"worktree", Scope::spawn, Channels::both, "The session's worktree path; unavailable without a worktree (use {{worktree?}})", true},
        MacroDef{"branch", Scope::spawn, Channels::both, "The worktree branch; unavailable without a worktree", false},
        MacroDef{"base_commit", Scope::spawn, Channels::both, "The commit the worktree branched from; unavailable without a worktree", false},
        MacroDef{"build_dir", Scope::spawn, Channels::both, "The session's build directory", true},
        MacroDef{"roots.build", kIS, Channels::both, "Build root (env > config > default)", true},
        MacroDef{"roots.cache", kIS, Channels::both, "Cache root (env > config > default)", true},
        MacroDef{"roots.worktrees", kIS, Channels::both, "Worktrees root (env > config > default)", true},
        MacroDef{"kaarne_home", kIS, Channels::both, "Kaarne home directory", true},
        MacroDef{"install_dir", kIS, Channels::both, "Directory of the running Kaarne binary", true},
        MacroDef{"os", kIS, Channels::both, "Operating system family: windows, linux or macos", false},
        MacroDef{"daemon_url", kIS, Channels::both, "The daemon URL handed to the session (URL only)", false},
        MacroDef{"mcp_tool_prefix", kIS, Channels::both, "The prefix of Kaarne's tool names in this client, mcp__<key>__ (write the macro, then the tool: search, work, ...)", false},
        MacroDef{"evidence_dir", Scope::spawn, Channels::both, "Evidence directory: <roots.build>/evidence/<task_id> (or session-<id> without a task)", true},
        MacroDef{"role", Scope::spawn, Channels::both, "The session's role", false},
        MacroDef{"policy_key", Scope::spawn, Channels::both, "The role policy key", false},
        MacroDef{"variant", Scope::spawn, Channels::both, "The role variant", false},
        MacroDef{"harness", Scope::spawn, Channels::both, "The harness: claude or codex", false},
        MacroDef{"model", Scope::spawn, Channels::both, "The model name", false},
        MacroDef{"instruction_mode", Scope::spawn, Channels::both, "How instructions are delivered to the harness", false},
        MacroDef{"date", Scope::spawn, Channels::both, "UTC date at spawn (YYYY-MM-DD)", false},
        MacroDef{"origin_kind", Scope::origin, Channels::both, "Kind of the origin work item (task, plan, question)", false},
        MacroDef{"origin_id", Scope::origin, Channels::both, "Id of the origin work item", false},
        MacroDef{"task_id", Scope::origin, Channels::both, "Origin task id", false},
        MacroDef{"plan_id", Scope::origin, Channels::both, "Origin plan id", false},
        MacroDef{"goal_id", Scope::origin, Channels::both, "Origin goal id", false},
        MacroDef{"stage_id", Scope::origin, Channels::both, "Origin stage id", false},
        MacroDef{"parent_session", Scope::spawn, Channels::both, "The launching session's id; empty at the root", false},
        MacroDef{"parent_role", Scope::spawn, Channels::both, "The launching session's role; empty at the root", false},
        MacroDef{"depth", Scope::spawn, Channels::both, "Depth in the launch tree; empty at the root", false},
        MacroDef{"task_title", Scope::prompt, Channels::prompt, "Origin task title, one line (free text: prompt channel only)", false},
        MacroDef{"plan_title", Scope::prompt, Channels::prompt, "Origin plan title, one line (free text: prompt channel only)", false},
        MacroDef{"goal_title", Scope::prompt, Channels::prompt, "Origin goal title, one line (free text: prompt channel only)", false},
        MacroDef{"stage_title", Scope::prompt, Channels::prompt, "Origin stage title, one line (free text: prompt channel only)", false},
        MacroDef{"session_id", Scope::prompt, Channels::prompt, "This session's id (minted after the system text is built: prompt channel only)", false},
    };

    [[nodiscard]] std::span<const MacroDef> macro_table();

    // nullptr when `name` is not in the table.
    [[nodiscard]] const MacroDef* find_macro(std::string_view name);

    // Every known name, sorted -- the list refusals carry.
    [[nodiscard]] std::vector<std::string> known_macro_names();

    // A value map: an absent key means "unavailable" (a plain `{{x}}` refuses); a present key, even with an
    // empty value, is available. Path values may use either separator -- the engine renders them itself.
    struct MacroContext
    {
        std::map<std::string, std::string> values;
    };

    struct ExpandOptions
    {
        // What `{{path|native}}` renders as the separator. Defaults to the host; tests set it either way.
        // The host answer comes from the Platform seam, so this header carries no OS conditional.
        bool native_windows = std::string_view(kaarne::Platform::platform_name()) == "windows";
    };

    struct Expansion
    {
        // The expanded text. On error (ok() == false) it is best-effort only: failed macros stay literal.
        std::string text;
        std::vector<std::string> used;        // known names referenced, first-use order, no repeats
        std::vector<std::string> unavailable; // known, plain form, no value in the context
        std::vector<std::string> unknown;     // not in the table
        std::vector<std::string> malformed;   // a `{{` that starts no well-formed macro ("line N: snippet")
        std::vector<std::string> misplaced;   // known, but not valid in the requested channel
        std::string error;                    // empty when ok(); otherwise the full refusal text

        [[nodiscard]] bool ok() const { return error.empty(); }
    };

    [[nodiscard]] Expansion expand_prompt_macros(std::string_view raw, const MacroContext& ctx, Channel ch,
                                                 const ExpandOptions& options = {});

    enum class LintSeverity
    {
        error,
        warning,
    };

    enum class LintCode
    {
        malformed_macro,         // `{{` without a well-formed macro
        unknown_macro,           // name not in the table (message lists the known names)
        channel_not_allowed,     // e.g. a prompt-only macro in the system channel
        scope_not_allowed,       // e.g. a spawn-scope macro in install-scope text
        native_on_non_path,      // `|native` on a macro that is not a path
        negative_run_sentence,   // WARNING: a "never run <executable>" sentence
    };

    struct LintIssue
    {
        LintSeverity severity = LintSeverity::error;
        LintCode code = LintCode::malformed_macro;
        std::size_t offset = 0; // byte offset into the raw text
        std::size_t line = 1;   // 1-based
        std::string macro;      // the macro name, when the issue is about one
        std::string message;    // human text, including the remedy
    };

    // Validates `raw` without any values: shape, names, scope and channel -- and the "never run <executable>" warning. `allowed`
    // is the union of scopes the text may use (e.g. install only for the CLAUDE.md template, install|spawn|origin
    // for briefs and role text, plus prompt for the launch prompt). The origin scope is accepted by name alone:
    // whether an origin exists is a spawn-time matter.
    [[nodiscard]] std::vector<LintIssue> lint_prompt_macros(std::string_view raw, Scope allowed, Channel ch);

    [[nodiscard]] bool has_errors(const std::vector<LintIssue>& issues);

    // Free text -> one plain line, for prompt-scope values: entities decoded, tags stripped, whitespace (and
    // control characters) collapsed to single spaces, trimmed, capped at `cap` characters (never splitting a
    // UTF-8 sequence). The result is a value; the engine never scans it again.
    inline constexpr std::size_t kOneLineCap = 200;
    [[nodiscard]] std::string one_line(std::string_view value, std::size_t cap = kOneLineCap);
} // namespace kaarne::Orchestrator::PromptMacros
