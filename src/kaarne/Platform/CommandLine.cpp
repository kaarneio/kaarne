// SPDX-License-Identifier: AGPL-3.0-or-later
// Platform::Process, portable part: Windows command-line rendering and the POSIX argv
// for a CommandSpec. Pure string functions, compiled on every OS (tests/command_spec_test.cpp runs the
// Windows golden cases on Linux too). See Process.hpp and COMMANDSPEC.md.

#include "kaarne/Platform/Process.hpp"

#include <algorithm>

namespace kaarne::Platform
{
    namespace
    {
        [[nodiscard]] WindowsQuoting style_of(const CommandArg& arg, const CommandSpec& spec)
        {
            return arg.windows_quoting.value_or(spec.windows_quoting);
        }

        // CommandLineToArgvW-exact quoting (MS "Everyone quotes command line arguments the wrong way").
        [[nodiscard]] std::string quote_argv_exact(std::string_view arg)
        {
            if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string_view::npos)
            {
                return std::string(arg);
            }
            std::string quoted = "\"";
            std::size_t i = 0;
            while (true)
            {
                std::size_t backslashes = 0;
                while (i < arg.size() && arg[i] == '\\')
                {
                    ++backslashes;
                    ++i;
                }
                if (i == arg.size())
                {
                    // Doubled: they precede the closing quote.
                    quoted.append(backslashes * 2, '\\');
                    break;
                }
                if (arg[i] == '"')
                {
                    quoted.append(backslashes * 2 + 1, '\\');
                    quoted += '"';
                }
                else
                {
                    quoted.append(backslashes, '\\');
                    quoted += arg[i];
                }
                ++i;
            }
            quoted += '"';
            return quoted;
        }

        [[nodiscard]] std::string quote_escape_quotes(std::string_view arg)
        {
            if (!arg.empty() && arg.find_first_of(" \t\"") == std::string_view::npos)
            {
                return std::string(arg);
            }
            std::string quoted = "\"";
            for (const char c : arg)
            {
                if (c == '"')
                {
                    quoted += '\\';
                }
                quoted += c;
            }
            quoted += '"';
            return quoted;
        }

        [[nodiscard]] std::string quote_wrap_if_needed(std::string_view arg)
        {
            if (arg.find_first_of(" \t\"") == std::string_view::npos)
            {
                return std::string(arg);
            }
            return "\"" + std::string(arg) + "\"";
        }

        // program + args (or one and_then step) as space-separated rendered tokens.
        void append_invocation(std::string& out, const CommandArg& program, const std::vector<CommandArg>& args, std::size_t first_arg,
            const CommandSpec& spec)
        {
            out += quote_windows_arg(program.value, style_of(program, spec));
            for (std::size_t i = first_arg; i < args.size(); ++i)
            {
                out += ' ';
                out += quote_windows_arg(args[i].value, style_of(args[i], spec));
            }
        }

        [[nodiscard]] bool is_sh_safe(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '@' || c == '%' ||
                   c == '+' || c == '=' || c == ':' || c == ',' || c == '.' || c == '/' || c == '-';
        }

        [[nodiscard]] std::string sh_words(const CommandArg& program, const std::vector<CommandArg>& args, std::size_t first_arg)
        {
            std::string out = quote_posix_sh_word(program.value);
            for (std::size_t i = first_arg; i < args.size(); ++i)
            {
                out += ' ';
                out += quote_posix_sh_word(args[i].value);
            }
            return out;
        }
    } // namespace

    std::string quote_windows_arg(std::string_view arg, WindowsQuoting style)
    {
        switch (style)
        {
        case WindowsQuoting::argv:
            return quote_argv_exact(arg);
        case WindowsQuoting::escape_quotes:
            return quote_escape_quotes(arg);
        case WindowsQuoting::wrap_if_needed:
            return quote_wrap_if_needed(arg);
        case WindowsQuoting::always_wrap:
            return "\"" + std::string(arg) + "\"";
        case WindowsQuoting::verbatim:
            break;
        }
        return std::string(arg);
    }

    std::string render_windows_command_line(const CommandSpec& spec)
    {
        std::string line;
        append_invocation(line, spec.program, spec.args, 0, spec);
        if (spec.host == CommandHost::script)
        {
            for (const auto& step : spec.and_then)
            {
                if (step.empty())
                {
                    continue;
                }
                line += " && ";
                append_invocation(line, step.front(), step, 1, spec);
            }
        }
        switch (spec.host)
        {
        case CommandHost::script:
            return "cmd.exe /c \"" + line + "\"";
        case CommandHost::windows_cmd_shim:
            return "cmd.exe /d /s /c \"" + line + "\"";
        case CommandHost::direct:
        case CommandHost::command_line:
            break;
        }
        return line;
    }

    std::vector<std::string> split_windows_command_line(std::string_view line)
    {
        std::vector<std::string> argv;
        std::size_t i = 0;
        const auto skip_blanks = [&] {
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
            {
                ++i;
            }
        };
        skip_blanks();
        if (i == line.size())
        {
            return argv;
        }
        // argv[0]: a quoted program runs to the next quote (no escapes), else to the first blank.
        std::string program;
        if (line[i] == '"')
        {
            ++i;
            while (i < line.size() && line[i] != '"')
            {
                program += line[i++];
            }
            if (i < line.size())
            {
                ++i;
            }
        }
        while (i < line.size() && line[i] != ' ' && line[i] != '\t')
        {
            program += line[i++];
        }
        argv.push_back(std::move(program));
        while (true)
        {
            skip_blanks();
            if (i == line.size())
            {
                break;
            }
            std::string arg;
            bool quoted = false;
            while (i < line.size() && (quoted || (line[i] != ' ' && line[i] != '\t')))
            {
                std::size_t backslashes = 0;
                while (i < line.size() && line[i] == '\\')
                {
                    ++backslashes;
                    ++i;
                }
                if (i < line.size() && line[i] == '"')
                {
                    arg.append(backslashes / 2, '\\');
                    if (backslashes % 2 == 1)
                    {
                        arg += '"';
                    }
                    else if (quoted && i + 1 < line.size() && line[i + 1] == '"')
                    {
                        arg += '"'; // "" inside quotes: one literal quote, still quoted (UCRT)
                        ++i;
                    }
                    else
                    {
                        quoted = !quoted;
                    }
                    ++i;
                }
                else
                {
                    arg.append(backslashes, '\\');
                    if (i < line.size() && (quoted || (line[i] != ' ' && line[i] != '\t')))
                    {
                        arg += line[i++];
                    }
                }
            }
            argv.push_back(std::move(arg));
        }
        return argv;
    }

    std::string quote_posix_sh_word(std::string_view word)
    {
        if (!word.empty())
        {
            bool safe = true;
            for (const char c : word)
            {
                if (!is_sh_safe(c))
                {
                    safe = false;
                    break;
                }
            }
            if (safe)
            {
                return std::string(word);
            }
        }
        std::string quoted = "'";
        for (const char c : word)
        {
            if (c == '\'')
            {
                quoted += "'\\''";
            }
            else
            {
                quoted += c;
            }
        }
        quoted += '\'';
        return quoted;
    }

    std::vector<std::string> posix_argv(const CommandSpec& spec)
    {
        std::vector<std::string> argv;
        switch (spec.host)
        {
        case CommandHost::direct:
        case CommandHost::windows_cmd_shim:
            break;
        case CommandHost::script:
        {
            const bool chained = std::any_of(spec.and_then.begin(), spec.and_then.end(), [](const auto& step) { return !step.empty(); });
            if (!chained)
            {
                argv.emplace_back("/bin/sh");
                break;
            }
            std::string script = "/bin/sh " + sh_words(spec.program, spec.args, 0);
            for (const auto& step : spec.and_then)
            {
                if (!step.empty())
                {
                    script += " && /bin/sh " + sh_words(step.front(), step, 1);
                }
            }
            return {"/bin/sh", "-c", std::move(script)};
        }
        case CommandHost::command_line:
        {
            std::string script = spec.program.value;
            for (const auto& arg : spec.args)
            {
                script += ' ';
                script += quote_posix_sh_word(arg.value);
            }
            return {"/bin/sh", "-c", std::move(script)};
        }
        }
        argv.push_back(spec.program.value);
        for (const auto& arg : spec.args)
        {
            argv.push_back(arg.value);
        }
        return argv;
    }
} // namespace kaarne::Platform
