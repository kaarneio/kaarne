// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/MacroContext.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace kaarne::Orchestrator
{
    namespace
    {
        namespace PM = PromptMacros;

        [[nodiscard]] std::string path_value(const std::filesystem::path& p)
        {
            std::string out = utf8_string(p);
            std::replace(out.begin(), out.end(), '\\', '/');
            return out;
        }

        [[nodiscard]] bool contains(const std::vector<std::string>& list, std::string_view name)
        {
            return std::find(list.begin(), list.end(), name) != list.end();
        }

        struct OriginRows
        {
            std::string task_title;
            std::string plan_id;
            std::string plan_title;
            std::string goal_id;
            std::string stage_id;
        };

        // The plan's goal/stage/title, read once.
        void read_plan(Storage::Database& db, const std::string& plan_id, OriginRows& rows, std::string& plan_goal,
                       std::string& plan_stage)
        {
            if (plan_id.empty())
            {
                return;
            }
            auto plan = Storage::get_plan(db, plan_id);
            if (plan && plan->has_value())
            {
                rows.plan_title = (*plan)->plan.title;
                plan_goal = (*plan)->plan.goal_id;
                plan_stage = (*plan)->plan.stage_id;
            }
        }
    } // namespace

    PromptMacros::MacroContext build_macro_context(
        const LaunchLocals& locals, Storage::Database& db, const std::vector<std::string>* referenced)
    {
        PM::MacroContext ctx;
        auto& v = ctx.values;
        const auto wanted = [referenced](std::initializer_list<std::string_view> names) {
            if (referenced == nullptr)
            {
                return true;
            }
            for (const auto name : names)
            {
                if (contains(*referenced, name))
                {
                    return true;
                }
            }
            return false;
        };

        if (locals.workspace_id)
        {
            if (auto ws = Storage::find_workspace_summary(db, *locals.workspace_id); ws && ws->has_value())
            {
                v["workspace"] = (*ws)->slug;
                v["workspace_name"] = (*ws)->label.empty() ? (*ws)->slug : (*ws)->label;
            }
        }
        if (!locals.repo_root.empty())
        {
            v["repo_root"] = path_value(locals.repo_root);
            v["repo"] = utf8_string(locals.repo_root.filename());
        }
        if (!locals.working_dir.empty())
        {
            v["working_dir"] = path_value(path_from_utf8(locals.working_dir));
        }
        if (locals.worktree_pending)
        {
            v["worktree"] = "<worktree>";
            v["branch"] = "<branch>";
            v["base_commit"] = "<base_commit>";
            v["build_dir"] = "<build_dir>";
        }
        else
        {
            if (locals.worktree_path)
            {
                v["worktree"] = path_value(*locals.worktree_path);
                if (!locals.branch.empty())
                {
                    v["branch"] = locals.branch;
                }
                if (!locals.base_commit.empty())
                {
                    v["base_commit"] = locals.base_commit;
                }
            }
            const std::filesystem::path build_anchor =
                locals.worktree_path ? *locals.worktree_path : path_from_utf8(locals.working_dir);
            if (!build_anchor.empty() && wanted({"build_dir"}))
            {
                v["build_dir"] = path_value(worktree_build_dir(build_anchor));
            }
        }
        const auto build = build_root();
        v["roots.build"] = path_value(build);
        v["roots.cache"] = path_value(cache_root());
        v["roots.worktrees"] = path_value(central_worktrees_root());
        v["kaarne_home"] = path_value(kaarne_home_dir());
        v["install_dir"] = path_value(Platform::self_exe().parent_path());
        v["os"] = Platform::platform_name();
        v["mcp_tool_prefix"] = mcp_tool_prefix();
        if (!locals.daemon_url.empty())
        {
            v["daemon_url"] = locals.daemon_url;
        }
        if (locals.role)
        {
            v["role"] = *locals.role;
        }
        if (locals.policy_key)
        {
            v["policy_key"] = *locals.policy_key;
        }
        if (locals.variant)
        {
            v["variant"] = *locals.variant;
        }
        v["harness"] = locals.harness;
        v["model"] = locals.model;
        v["instruction_mode"] = locals.instruction_mode;
        v["date"] = locals.date.empty() ? Platform::utc_iso8601_now().substr(0, 10) : locals.date;
        v["parent_session"] = locals.parent_session_id;
        v["parent_role"] = locals.parent_session_id.empty() ? std::string() : locals.parent_role;
        v["depth"] = locals.depth > 0 ? std::to_string(locals.depth) : std::string();
        if (!locals.session_id.empty())
        {
            v["session_id"] = locals.session_id;
        }

        // The origin: the ids the caller named, then ONE lookup chain for what they inherit.
        std::string task_id;
        if (!locals.origin_kind.empty() && !locals.origin_id.empty())
        {
            v["origin_kind"] = locals.origin_kind;
            v["origin_id"] = locals.origin_id;
            if (locals.origin_kind == "task")
            {
                task_id = locals.origin_id;
                v["task_id"] = task_id;
            }
            const bool lookups = wanted({"plan_id", "goal_id", "stage_id", "task_title", "plan_title", "goal_title", "stage_title"});
            if (lookups)
            {
                OriginRows rows;
                std::string plan_goal;
                std::string plan_stage;
                std::string own_goal;
                std::string own_stage;
                if (locals.origin_kind == "task")
                {
                    if (auto task = Storage::get_task(db, task_id); task && task->has_value())
                    {
                        rows.task_title = (*task)->title;
                        rows.plan_id = (*task)->plan_id;
                        own_goal = (*task)->goal_id;
                        own_stage = (*task)->stage_id;
                    }
                }
                else if (locals.origin_kind == "plan")
                {
                    rows.plan_id = locals.origin_id;
                }
                else if (locals.origin_kind == "question")
                {
                    if (auto question = Storage::get_question(db, locals.origin_id); question && question->has_value())
                    {
                        rows.plan_id = (*question)->plan_id;
                    }
                }
                if (wanted({"goal_id", "stage_id", "plan_title", "goal_title", "stage_title"}))
                {
                    read_plan(db, rows.plan_id, rows, plan_goal, plan_stage);
                }
                // A task's own goal/stage override wins; empty inherits the plan's live (a stage only
                // inherits while the task stays in the plan's goal).
                rows.goal_id = !own_goal.empty() ? own_goal : plan_goal;
                rows.stage_id = !own_stage.empty() ? own_stage
                    : (own_goal.empty() || own_goal == plan_goal) ? plan_stage : std::string();

                if (!rows.plan_id.empty())
                {
                    v["plan_id"] = rows.plan_id;
                }
                if (!rows.goal_id.empty())
                {
                    v["goal_id"] = rows.goal_id;
                }
                if (!rows.stage_id.empty())
                {
                    v["stage_id"] = rows.stage_id;
                }
                if (!rows.task_title.empty())
                {
                    v["task_title"] = PM::one_line(rows.task_title);
                }
                if (!rows.plan_title.empty())
                {
                    v["plan_title"] = PM::one_line(rows.plan_title);
                }
                if (!rows.goal_id.empty() && locals.workspace_id && wanted({"goal_title"}))
                {
                    if (auto goals = Storage::list_goals(db, *locals.workspace_id); goals)
                    {
                        for (const auto& goal : *goals)
                        {
                            if (goal.goal_id == rows.goal_id && !goal.title.empty())
                            {
                                v["goal_title"] = PM::one_line(goal.title);
                            }
                        }
                    }
                }
                if (!rows.stage_id.empty() && wanted({"stage_title"}))
                {
                    if (auto stage = Storage::get_goal_stage(db, rows.stage_id); stage && stage->has_value() && !(*stage)->title.empty())
                    {
                        v["stage_title"] = PM::one_line((*stage)->title);
                    }
                }
            }
        }

        // evidence_dir: the task's evidence directory; without a task, the session's -- known only once the
        // session id is (so the system channel has none then).
        if (!task_id.empty())
        {
            v["evidence_dir"] = path_value(build / "evidence" / path_from_utf8(task_id));
        }
        else if (!locals.session_id.empty())
        {
            v["evidence_dir"] = path_value(build / "evidence" / path_from_utf8("session-" + locals.session_id));
        }
        return ctx;
    }

    ExpandedLaunchText expand_launch_text(const LaunchTextParts& raw, const PromptMacros::MacroContext& ctx, LaunchTextScope scope)
    {
        ExpandedLaunchText out;
        out.parts = raw;
        const auto one = [&](std::string& text, std::string_view label, PM::Channel channel) {
            if (text.find("{{") == std::string::npos)
            {
                return; // identity: not one byte changes
            }
            auto expansion = PM::expand_prompt_macros(text, ctx, channel);
            if (!expansion.ok())
            {
                if (!out.error.empty())
                {
                    out.error += "; ";
                }
                out.error += std::string(label) + ": " + expansion.error;
                return;
            }
            for (const auto& name : expansion.used)
            {
                if (!ctx.values.contains(name))
                {
                    out.fell_back.push_back(name + " (" + std::string(label) + ")");
                }
            }
            text = std::move(expansion.text);
        };
        if (scope != LaunchTextScope::prompt)
        {
            one(out.parts.endpoint_prompt, "endpoint prompt", PM::Channel::system);
            one(out.parts.role_text, "role text", PM::Channel::system);
            one(out.parts.launch_context, "launchContext", PM::Channel::system);
        }
        if (scope != LaunchTextScope::system)
        {
            one(out.parts.prompt, "prompt", PM::Channel::prompt);
            one(out.parts.brief, raw.brief_ref.empty() ? std::string("brief") : "brief " + raw.brief_ref, PM::Channel::prompt);
        }
        return out;
    }

    bool launch_text_has_macros(const LaunchTextParts& raw)
    {
        for (const std::string* text : {&raw.endpoint_prompt, &raw.role_text, &raw.launch_context, &raw.prompt, &raw.brief})
        {
            if (text->find("{{") != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    std::string lint_launch_text(const LaunchTextParts& raw, LaunchLocals provisional, Storage::Database& db)
    {
        if (!launch_text_has_macros(raw))
        {
            return {};
        }
        const auto referenced = referenced_macro_names(raw);
        provisional.session_id.clear();
        const auto system = expand_launch_text(raw, build_macro_context(provisional, db, &referenced), LaunchTextScope::system);
        provisional.session_id = "<session_id>";
        const auto prompt = expand_launch_text(raw, build_macro_context(provisional, db, &referenced), LaunchTextScope::prompt);
        if (system.ok() || prompt.ok())
        {
            return system.error + prompt.error;
        }
        return system.error + "; " + prompt.error;
    }

    std::string launch_text_refusal(std::string_view site, std::string_view error)
    {
        return std::string(site) + ": prompt macros: " + std::string(error) + " -- nothing was launched";
    }

    std::string launch_text_warning(const std::vector<std::string>& fell_back)
    {
        if (fell_back.empty())
        {
            return {};
        }
        std::string line = "prompt macros: unavailable here, rendered by their optional form ({{x?}} / {{x|fallback}}): ";
        for (std::size_t i = 0; i < fell_back.size(); ++i)
        {
            line += (i == 0 ? "" : ", ") + fell_back[i];
        }
        return line;
    }

    std::vector<std::string> referenced_macro_names(const LaunchTextParts& raw)
    {
        std::vector<std::string> names;
        const PM::MacroContext empty;
        for (const std::string* text : {&raw.endpoint_prompt, &raw.role_text, &raw.launch_context, &raw.prompt, &raw.brief})
        {
            if (text->find("{{") == std::string::npos)
            {
                continue;
            }
            // Channel only decides `misplaced`; `used` lists every known name either way.
            for (const auto& name : PM::expand_prompt_macros(*text, empty, PM::Channel::prompt).used)
            {
                if (!contains(names, name))
                {
                    names.push_back(name);
                }
            }
        }
        return names;
    }

    std::string escape_prompt_macros(std::string_view text)
    {
        std::string out;
        out.reserve(text.size());
        std::size_t pos = 0;
        while (pos < text.size())
        {
            const std::size_t at = text.find("{{", pos);
            if (at == std::string_view::npos)
            {
                out.append(text.substr(pos));
                break;
            }
            out.append(text.substr(pos, at - pos));
            out += "\\{{";
            pos = at + 2;
        }
        return out;
    }
} // namespace kaarne::Orchestrator
