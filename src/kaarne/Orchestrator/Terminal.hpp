// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"

#include <expected>
#include <filesystem>
#include <string>

// The /terminal command: open a shell at the session's working directory.
// Admin-only + localhost-originated requests only — enforced by the API
// route, not here.
namespace kaarne::Orchestrator
{
    // Opens a NEW, fully independent terminal window at `working_dir` —
    // deliberately NOT an AgentProcess: no output capture, no write_input/
    // kill() lifecycle, no tracking anywhere. A terminal window belongs to
    // the desktop, not to kaarned's own process tree — AgentProcess's own
    // destructor TerminateProcess()es a still-running child if the caller
    // lets its unique_ptr go out of scope (the correct behavior for a
    // supervised agent session), which would kill the terminal the instant
    // this route handler returned if reused for this. This function's own
    // process/thread handles are closed immediately after a successful
    // spawn instead, the standard Windows pattern for "start it and let it
    // live its own life" — closing kaarned must not close the terminal, the
    // same way launching notepad.exe from a script doesn't tie notepad's
    // lifetime to the script's.
    //
    // Prefers Windows Terminal (`wt -d <working_dir>`) when it resolves on
    // PATH; a plain `cmd.exe` window (already cd'd into `working_dir` via
    // CreateProcessW's own lpCurrentDirectory) is the fallback when wt
    // isn't installed. Windows-only (this whole module is) — POSIX is a
    // real follow-up, not blocking (no POSIX kaarned deployment
    // exists yet).
    [[nodiscard]] std::expected<void, Error> open_terminal(const std::filesystem::path& working_dir);

    // Pure string construction, exposed ONLY so tests can pin the quoting
    // behavior (e.g. a working_dir containing a space) without spawning
    // anything real — every real CreateProcessW call in this module opens
    // a genuinely VISIBLE window (unlike AgentProcess::spawn's CREATE_NO_
    // WINDOW convention, there is no safe invisible stand-in for "did a
    // terminal window open"), so open_terminal() itself is deliberately
    // NOT exercised by the automated test suite — checked manually
    // only, same "safety constraint forbids it" honesty
    // build_claude_command_line's own header comment already states for
    // a different reason.
    [[nodiscard]] std::wstring build_wt_command(const std::wstring& working_dir_wide);
} // namespace kaarne::Orchestrator
