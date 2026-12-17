// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

// `kaarne model-host <detect|run|status|stop>`, the CLI entry of the model
// host role. This file only routes; each verb lives in its own file
// (Detect.cpp, Host.cpp).
namespace kaarne::ModelHost
{
    // The bare word after `kaarne`.
    inline constexpr std::string_view kCommandWord = "model-host";

    enum class Verb
    {
        Detect,
        Run,
        Status,
        Stop,
        Register, // --server <url> --token-env <NAME>
        Pull,     // <link> | --confirm <id> | --deny <id> (a yes typed on this device)
        Serve,    // Add a server entry for a store model
        Rm,       // Mark for deletion | --cancel | --list
        Key,      // Show the key of a generateKey llama-server once (--rotate: make a new one)
    };

    [[nodiscard]] std::optional<Verb> parse_verb(std::string_view word);
    [[nodiscard]] std::string_view verb_name(Verb verb);

    // The `kaarne model-host` usage text.
    [[nodiscard]] const std::string& usage();

    // `args` is everything after "model-host". Returns the process exit code:
    // no verb -> usage on `err`, 2; help/--help/-h -> usage on `out`, 0;
    // unknown verb -> message + usage on `err`, 2; otherwise the verb's own
    // entry's result. Touches no storage, starts nothing.
    [[nodiscard]] int run(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);
} // namespace kaarne::ModelHost
