// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ClaudeMdSection.hpp"

#include <charconv>
#include <string_view>

#include "kaarne/Brand.hpp"
#include "kaarne/Orchestrator/PromptMacros.hpp"

namespace kaarne
{
    namespace
    {
        // Pulls the integer out of a "kaarne-section-version: N" line inside
        // [open_pos, close_end) — deliberately tolerant of exact
        // spacing/line-ending, since this reads a human-editable file, not a
        // wire format the binary itself always wrote.
        // `key`: the CLAUDE.md key by default, the agents-section key for an AGENTS.md.
        [[nodiscard]] std::optional<int> extract_version(
            const std::string& content, std::size_t open_pos, std::size_t close_end, std::string_view key = SectionMarker::kVersionKey)
        {
            const auto prefix_pos = find_version_key(content, open_pos, close_end, key);
            if (prefix_pos == std::string::npos)
            {
                return std::nullopt;
            }
            std::size_t digits_start = prefix_pos + key.size();
            while (digits_start < close_end && content[digits_start] == ' ')
            {
                ++digits_start;
            }
            std::size_t digits_end = digits_start;
            while (digits_end < close_end && content[digits_end] >= '0' && content[digits_end] <= '9')
            {
                ++digits_end;
            }
            if (digits_end == digits_start)
            {
                return std::nullopt;
            }
            int value = 0;
            const auto result = std::from_chars(content.data() + digits_start, content.data() + digits_end, value);
            if (result.ec != std::errc{})
            {
                return std::nullopt;
            }
            return value;
        }

        // True when `text` is CRLF-dominant: strictly more "\r\n" pairs than
        // bare "\n". A tie, no line breaks at all, or an empty string => false
        // (LF). The emitted span follows the file's own
        // dominant ending so a CRLF CLAUDE.md does not end up mixed.
        [[nodiscard]] bool is_crlf_dominant(std::string_view text)
        {
            std::size_t crlf = 0;
            std::size_t bare_lf = 0;
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                if (text[i] != '\n')
                {
                    continue;
                }
                if (i > 0 && text[i - 1] == '\r')
                {
                    ++crlf;
                }
                else
                {
                    ++bare_lf;
                }
            }
            return crlf > bare_lf;
        }

        // Rewrites every line break in `text` ("\n" or "\r\n") as `crlf` ?
        // "\r\n" : "\n". Normalises first, so text that already carries CR is
        // never double-converted to "\r\r\n".
        [[nodiscard]] std::string with_line_endings(std::string_view text, bool crlf)
        {
            std::string out;
            out.reserve(text.size() + (crlf ? text.size() / 16 : 0));
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                const char c = text[i];
                if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
                {
                    continue; // the '\n' on the next iteration carries the break
                }
                if (c == '\n' && crlf)
                {
                    out += '\r';
                }
                out += c;
            }
            return out;
        }
    } // namespace

    namespace
    {
        // One reading of a file, for CLAUDE.md or AGENTS.md -- the same plan apply follows.
        [[nodiscard]] ClaudeMdDetection detect_section(const std::string& content, bool file_exists, SectionScan::Kind kind)
        {
            ClaudeMdDetection detection;
            detection.file_exists = file_exists;
            if (!file_exists)
            {
                return detection;
            }
            const auto plan = SectionScan::plan_sections(content, kind);
            if (plan.action == SectionScan::Action::refuse)
            {
                detection.refusal = plan.refusal;
                detection.refusal_line = plan.refusal_line;
            }
            detection.section_count = static_cast<int>(plan.sections.size());
            for (const auto& section : plan.sections)
            {
                detection.sections.push_back({section.first_line, section.last_line, section.versioned});
            }
            for (std::size_t i = 0; i < plan.sections.size(); ++i)
            {
                if (i == plan.chosen)
                {
                    continue;
                }
                const auto& extra = plan.sections[i];
                if (detection.extra_sections++ == 0)
                {
                    detection.extra_first_line = extra.first_line;
                    detection.extra_last_line = extra.last_line;
                }
            }
            if (!plan.chosen)
            {
                // No section a writer replaces in place: it prepends one (or refuses, `refusal` above).
                return detection;
            }
            const auto& chosen = plan.sections[*plan.chosen];
            const bool claude = kind == SectionScan::Kind::claude_md;
            detection.block_present = true;
            detection.existing_version =
                extract_version(content, chosen.begin, chosen.end, claude ? SectionMarker::kVersionKey : SectionMarker::kAgentsVersionKey);
            detection.section_first_line = chosen.first_line;
            detection.section_last_line = chosen.last_line;
            return detection;
        }
    } // namespace

    ClaudeMdDetection detect_claudemd_section(const std::string& content, bool file_exists)
    {
        return detect_section(content, file_exists, SectionScan::Kind::claude_md);
    }

    ClaudeMdDetection detect_agentsmd_section(const std::string& content, bool file_exists)
    {
        return detect_section(content, file_exists, SectionScan::Kind::agents_md);
    }

    std::expected<ClaudeMdSectionResult, std::string> apply_claudemd_section(
        const std::string& existing, bool file_exists, const std::string& section_text)
    {
        if (!file_exists)
        {
            return ClaudeMdSectionResult{ClaudeMdSectionAction::Created, section_text};
        }

        // The emitted text uses the existing file's
        // dominant line ending (CRLF only if strictly more CRLF than bare LF).
        // Created (above) stays as given — there is no file to follow.
        const bool crlf = is_crlf_dominant(existing);

        // SectionScan::plan_sections decides
        // -- never prose, inline code or an example, never a byte outside a
        // versioned <kaarne> section.
        const auto plan = SectionScan::plan_sections(existing, SectionScan::Kind::claude_md);
        if (plan.action == SectionScan::Action::refuse)
        {
            return std::unexpected(plan.refusal + " — refusing to guess at the intended span; fix or remove the stray marker by hand first");
        }
        if (plan.action == SectionScan::Action::prepend)
        {
            // Absent (or a first section it may not replace): prepend block +
            // one blank line, rest byte-untouched ("prepend block + blank
            // line; nothing else touched").
            // Block and blank line both use the file's ending.
            return ClaudeMdSectionResult{
                ClaudeMdSectionAction::Prepended, with_line_endings(section_text, crlf) + (crlf ? "\r\n" : "\n") + existing};
        }

        // Everything before the section and everything from its closing marker
        // onward is `existing`'s own substring, untouched — this IS the
        // byte-preservation guarantee, not something layered on top of it.
        //
        // The span ends AT the closing marker, so the section's own trailing
        // line break must not be added here: whatever follows the closing
        // marker in `existing` (a newline, CRLF, or nothing at EOF) is
        // already that line break. Adding it again would grow the file by one
        // LF per run and break idempotence. (Created/Prepended keep the full
        // text — there is no old suffix to collide with.)
        //
        // Convert first, then strip, so a trailing "\r\n" goes as a unit and
        // a CRLF span never keeps a dangling CR before the old suffix.
        std::string replacement = with_line_endings(section_text, crlf);
        if (replacement.ends_with("\r\n"))
        {
            replacement.resize(replacement.size() - 2);
        }
        else if (replacement.ends_with('\n'))
        {
            replacement.pop_back();
        }
        return ClaudeMdSectionResult{ClaudeMdSectionAction::Replaced, apply_section_plan(existing, plan, replacement)};
    }

    std::expected<std::string, std::string> render_claudemd_template(const std::string& raw_template, const InstallContext& ctx)
    {
        namespace PM = Orchestrator::PromptMacros;

        // Install scope only: the file is read from disk by the harness, so a spawn/origin/prompt macro could
        // never be filled at emit time.
        const auto issues = PM::lint_prompt_macros(raw_template, PM::Scope::install, PM::Channel::system);
        if (PM::has_errors(issues))
        {
            std::string refusal = "the CLAUDE.md <kaarne> section template is not valid install-scope text:";
            for (const auto& issue : issues)
            {
                if (issue.severity == PM::LintSeverity::error)
                {
                    refusal += "\n  line " + std::to_string(issue.line) + ": " + issue.message;
                }
            }
            return std::unexpected(std::move(refusal));
        }

        PM::MacroContext values;
        const auto put = [&values](const char* name, const std::optional<std::string>& value) {
            if (value)
            {
                values.values[name] = *value;
            }
        };
        put("workspace", ctx.workspace);
        put("workspace_name", ctx.workspace_name);
        put("repo", ctx.repo);
        put("repo_root", ctx.repo_root);
        put("kaarne_home", ctx.kaarne_home);
        put("install_dir", ctx.install_dir);
        put("os", ctx.os);
        put("daemon_url", ctx.daemon_url);
        values.values["mcp_tool_prefix"] = mcp_tool_prefix(); // the seam decides this one, never the install context

        auto expanded = PM::expand_prompt_macros(raw_template, values, PM::Channel::system);
        if (!expanded.ok())
        {
            return std::unexpected("cannot render the CLAUDE.md <kaarne> section: " + expanded.error);
        }
        return std::move(expanded.text);
    }

    std::expected<std::string, std::string> render_claudemd_section(const InstallContext& ctx)
    {
        return render_claudemd_template(claudemd_section_text(), ctx);
    }
} // namespace kaarne
