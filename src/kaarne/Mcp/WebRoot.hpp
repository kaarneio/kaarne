// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Where the dashboard's `web/` directory is.
//
// Order (first hit wins):
//   1. KAARNE_WEB_ROOT, when set and non-empty -- explicit, taken as given (even when it is not a
//      directory: an explicit setting never silently falls through to another place);
//   2. ./web (the working directory's own `web`) -- dev runs and scripts/dev/run-live-server.bat;
//   3. <directory of the running executable>/web -- an installed layout, started from any cwd;
//   4. none: found=false, path = "web" (the historic default, so nothing is mounted), and
//      log_line names all three places that were looked at.
//
// resolve_web_root() is pure apart from directory probes, so every case is unit-testable with temp
// directories and no server. resolve_web_root_now() feeds it the live environment, cwd and
// Platform::self_exe(); it is what run_http's static mount, web_version_json() and /api/status's
// `webRoot` field all call, so they cannot disagree.

#include <filesystem>
#include <optional>
#include <string>

namespace kaarne::Mcp
{
    struct WebRootResolution
    {
        enum class Source
        {
            env,     // KAARNE_WEB_ROOT
            cwd,     // ./web
            exe_dir, // <exe dir>/web
            none,
        };
        Source source = Source::none;
        std::string path;  // the directory to mount (or "web" when none was found)
        bool found = false; // path is an existing directory
        std::string log_line; // one server.log line describing the outcome (names all three places when none found)
    };

    [[nodiscard]] const char* web_root_source_name(WebRootResolution::Source source); // "env" | "cwd" | "exe_dir" | "none"

    // env_value: KAARNE_WEB_ROOT as read (nullopt / empty = unset). cwd_web: the ./web candidate
    // (absolute, i.e. current_path()/"web"). exe_path: Platform::self_exe() (empty = unknown).
    [[nodiscard]] WebRootResolution resolve_web_root(
        const std::optional<std::string>& env_value,
        const std::filesystem::path& cwd_web,
        const std::filesystem::path& exe_path);

    // Live inputs: getenv KAARNE_WEB_ROOT, current_path()/"web", Platform::self_exe().
    [[nodiscard]] WebRootResolution resolve_web_root_now();
} // namespace kaarne::Mcp
