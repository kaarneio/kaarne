// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/Cli/Dispatcher.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <numeric>
#include <ostream>
#include <string_view>

namespace kaarne::Cli
{
    namespace
    {
        [[nodiscard]] bool is_help_word(std::string_view token)
        {
            return token == "--help" || token == "-h" || token == "help";
        }

        [[nodiscard]] bool is_value_option(const CommandSpec& spec, std::string_view token)
        {
            return std::find(spec.value_options.begin(), spec.value_options.end(), token) != spec.value_options.end();
        }

        // True when `flag` appears in `args` as a flag of its own, not as the
        // value of one of the command's value options.
        [[nodiscard]] bool has_flag(const CommandSpec& spec, const std::vector<std::string>& args, std::string_view flag)
        {
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                if (is_value_option(spec, args[i]))
                {
                    ++i; // skip its value
                    continue;
                }
                if (args[i] == flag)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] std::vector<std::string_view> split_lines(std::string_view text)
        {
            std::vector<std::string_view> lines;
            while (!text.empty())
            {
                const auto newline = text.find('\n');
                lines.push_back(text.substr(0, newline));
                if (newline == std::string_view::npos)
                {
                    break;
                }
                text.remove_prefix(newline + 1);
            }
            return lines;
        }

        // The usage line layout the hand-written text used: two-space indent,
        // the summary in column 33, a synopsis too long for that puts its
        // summary on the next line.
        constexpr std::size_t kSummaryColumn = 33;

        void append_row(std::string& text, std::string_view synopsis, std::string_view summary, bool exempt)
        {
            const auto synopsis_lines = split_lines(synopsis);
            const auto summary_lines = split_lines(summary);
            std::size_t next_summary = 0;
            for (std::size_t i = 0; i < synopsis_lines.size(); ++i)
            {
                std::string line = (i == 0 ? "  " : "      ") + std::string(synopsis_lines[i]);
                if (i == 0 && exempt)
                {
                    line += " (*)";
                }
                if (synopsis_lines.size() == 1 && line.size() + 1 < kSummaryColumn && next_summary < summary_lines.size())
                {
                    line.append(kSummaryColumn - line.size(), ' ');
                    line += summary_lines[next_summary++];
                }
                text += line + "\n";
            }
            for (; next_summary < summary_lines.size(); ++next_summary)
            {
                text += std::string(kSummaryColumn, ' ') + std::string(summary_lines[next_summary]) + "\n";
            }
        }

        void append_group(std::string& text, UsageGroup group)
        {
            for (const auto& row : kCommandTable)
            {
                if (row.group == group)
                {
                    append_row(text, row.synopsis, row.summary, row.gate == AdminGate::exempt);
                }
            }
        }

        [[nodiscard]] std::string join_names(const std::vector<std::string_view>& names)
        {
            if (names.empty())
            {
                return "none";
            }
            std::string joined;
            for (const auto name : names)
            {
                if (!joined.empty())
                {
                    joined += ", ";
                }
                joined += name;
            }
            return joined;
        }
    } // namespace

    const CommandSpec* find_command(std::string_view token)
    {
        for (const auto& row : kCommandTable)
        {
            if (row.name == token || std::find(row.aliases.begin(), row.aliases.end(), token) != row.aliases.end())
            {
                return &row;
            }
        }
        return nullptr;
    }

    Partition partition_command_line(const std::vector<std::string>& args)
    {
        Partition result;
        if (!args.empty() && is_help_word(args.front()))
        {
            result.help = true;
            return result;
        }

        Segment* current = nullptr;
        int positionals = 0;
        bool expect_value = false;
        for (const auto& token : args)
        {
            if (expect_value)
            {
                current->args.push_back(token);
                expect_value = false;
                continue;
            }
            if (current != nullptr && current->spec->owns_rest_of_line)
            {
                current->args.push_back(token); // model-host's verbs own their flags
                continue;
            }
            if (const CommandSpec* spec = find_command(token))
            {
                const bool dash = token.starts_with('-');
                const bool budget_spent = current != nullptr && current->spec->max_positionals != kUnboundedPositionals
                    && positionals >= current->spec->max_positionals;
                if (current == nullptr || dash || budget_spent)
                {
                    result.segments.push_back(Segment{spec, token, {}});
                    current = &result.segments.back();
                    positionals = 0;
                    continue;
                }
                // A bare command word inside the current command's positional
                // budget: that command's argument (falls through).
            }
            if (current == nullptr)
            {
                result.error = std::string(token.starts_with('-') ? "unrecognized flag" : "unrecognized command") + " \"" + token + "\"";
                result.segments.clear();
                return result;
            }
            current->args.push_back(token);
            if (is_value_option(*current->spec, token))
            {
                expect_value = true;
            }
            else if (!token.starts_with('-'))
            {
                ++positionals;
            }
        }
        return result;
    }

    std::string usage_text()
    {
        std::string text =
            "usage: " + Brand::brand_command("[--help] [--version] [<command> [<args>...]]...\n"
            "\n"
            "With no command, ") + Brand::brand_command("starts the daemon (MCP server), reading its\n"
            "configuration from the KAARNE_* environment.\n"
            "\n"
            "Several commands may be given in one invocation, in any order: they run\n"
            "one by one in a fixed internal order (principals first, daemon start\n"
            "last), and the first one that fails stops the rest. Every command needs\n"
            "an admin principal to exist, except those marked (*); create the first\n"
            "one with `") + Brand::brand_command("--add-principal <slug> --admin`.\n"
            "\n");
        append_row(text, "--help, -h, help", "show this text (first argument only)", false);
        append_group(text, UsageGroup::general);
        text += "\nCommands:\n";
        append_group(text, UsageGroup::command);
        text +=
            "\n"
            "Any other bare word is refused (usage on stderr, exit 2); it never starts\n"
            "the daemon.\n"
            "\n"
            "Daemon control (Windows; the http daemon -- KAARNE_HTTP_PORT or --port):\n";
        append_group(text, UsageGroup::daemon_control);
        text += "\nOffline admin flags (no daemon started; see AdminCli.cpp for exact usage):\n";
        append_group(text, UsageGroup::admin_flag);
        text +=
            "\n"
            "Each admin flag above prints its own usage on stderr when given bad\n"
            "arguments; run it with no further arguments to see that message.\n";
        return text;
    }

    int dispatch(const std::vector<std::string>& args, std::span<CLIHandler* const> handlers, const AdminPrincipalProbe& probe,
        std::ostream& out, std::ostream& err)
    {
        const Partition partition = partition_command_line(args);
        if (partition.help)
        {
            out << usage_text();
            return 0;
        }
        if (!partition.error.empty() || partition.segments.empty())
        {
            err << std::string(Brand::kProductName) + ": " << (partition.error.empty() ? std::string("no command") : partition.error) << "\n" << usage_text();
            return kExitUsage;
        }

        // Pair every segment with its handler before anything runs.
        std::vector<CLIHandler*> segment_handlers;
        segment_handlers.reserve(partition.segments.size());
        for (const auto& segment : partition.segments)
        {
            const auto found = std::find_if(
                handlers.begin(), handlers.end(), [&](const CLIHandler* handler) { return handler->name() == segment.spec->name; });
            if (found == handlers.end())
            {
                err << std::string(Brand::kProductName) + ": internal error: no handler for " << segment.spec->name << std::endl;
                return 1;
            }
            segment_handlers.push_back(*found);
        }

        std::vector<std::size_t> order(partition.segments.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return partition.segments[a].spec->priority < partition.segments[b].spec->priority;
        });

        for (std::size_t position = 0; position < order.size(); ++position)
        {
            const Segment& segment = partition.segments[order[position]];
            const CommandSpec& spec = *segment.spec;

            int rc = 0;
            const bool needs_admin =
                spec.gate == AdminGate::required || (spec.gate == AdminGate::bootstrap && !has_flag(spec, segment.args, "--admin"));
            bool refused = false;
            if (needs_admin)
            {
                const AdminPrincipalStatus status = probe ? probe() : AdminPrincipalStatus{};
                if (status.state == AdminPrincipalStatus::State::absent)
                {
                    err << Brand::brand_command(std::string(spec.name) + ": refused -- no admin principal exists (database: ") << status.detail
                        << "); create the first one with `" + Brand::brand_command("--add-principal <slug> --admin`") << std::endl;
                    rc = kExitAdminRequired;
                    refused = true;
                }
                else if (status.state == AdminPrincipalStatus::State::unknown)
                {
                    err << Brand::brand_command(std::string(spec.name) + ": refused -- could not check for an admin principal: ") << status.detail << std::endl;
                    rc = 1;
                    refused = true;
                }
            }
            if (!refused)
            {
                rc = segment_handlers[order[position]]->run(segment.args);
            }

            if (rc != 0)
            {
                if (order.size() > 1)
                {
                    std::vector<std::string_view> completed;
                    std::vector<std::string_view> not_run;
                    for (std::size_t i = 0; i < order.size(); ++i)
                    {
                        if (i < position)
                        {
                            completed.push_back(partition.segments[order[i]].spec->name);
                        }
                        else if (i > position)
                        {
                            not_run.push_back(partition.segments[order[i]].spec->name);
                        }
                    }
                    out.flush();
                    err << std::string(Brand::kProductName) + ": stopped at " << spec.name << " (exit " << rc << ") -- completed: " << join_names(completed)
                        << "; not run: " << join_names(not_run) << std::endl;
                }
                return rc;
            }
        }
        return 0;
    }

    int run_command_line(const std::vector<std::string>& args, const DaemonHooks& hooks)
    {
        const auto owned = make_default_handlers(hooks);
        std::vector<CLIHandler*> handlers;
        handlers.reserve(owned.size());
        for (const auto& handler : owned)
        {
            handlers.push_back(handler.get());
        }
        return dispatch(args, handlers, &probe_admin_principal, std::cout, std::cerr);
    }
} // namespace kaarne::Cli
