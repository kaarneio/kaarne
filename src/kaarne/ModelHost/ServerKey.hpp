// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The key of a
// llama-server the model host offers on the LAN (ruled: directly
// on the LAN, key required).
//
// A model-host.json llama_server entry with `"generateKey": true` has the host
// make the key: 32 random bytes from the OS generator, kept in this machine's
// secret store (<KAARNE_HOME>/model-host-secrets.local.json, the same
// owner-only file as the runner token, under "serverKey.<name>") and handed to
// the child as the LLAMA_API_KEY environment variable (never argv). The value is shown to the person ONCE, by
// `kaarne model-host key <name>` on this device's console (stdout of that verb
// only: never a log, never the status file); the person enters it as the
// credential of the endpoint on the Kaarne server. `key <name> --rotate` makes a
// new one (the running server keeps the old one until the host starts it again).
//
// No OS types here; the key never reaches a log line or an error message.

#include "kaarne/ModelHost/ModelHostClient.hpp"

#include <expected>
#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::ModelHost
{
    inline constexpr std::string_view kServerKeyPrefix = "serverKey.";
    inline constexpr std::string_view kServerKeyShownPrefix = "serverKeyShown.";

    // The key of server `server` under `home`, made and stored when none is on
    // file yet. The error text never holds a key.
    [[nodiscard]] std::expected<std::string, std::string> ensure_server_key(const std::filesystem::path& home, const std::string& server);

    // `kaarne model-host key <name> [--rotate] [--config <path>]` for an explicit home (the secret store is always
    // <home>; --config only names the model-host.json to read, as for `model-host run`). Shows the
    // key once (stdout `out`), then refuses until --rotate. Exit 0 shown, 1
    // refused (already shown / store unusable), 2 usage, 3 no such entry with
    // "generateKey": true in model-host.json.
    [[nodiscard]] int run_key_in(const std::filesystem::path& home, const std::vector<std::string>& args, std::ostream& out, std::ostream& err);
} // namespace kaarne::ModelHost
