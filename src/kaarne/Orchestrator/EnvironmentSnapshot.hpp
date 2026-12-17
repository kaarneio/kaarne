// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// See this header's
// own .cpp for the full hazard this module exists to close (a torn/
// mangled PATH inherited by a spawned agent child). Windows-only: this
// whole hazard is a Win32 CreateProcessW/GetEnvironmentStringsW/
// SetEnvironmentVariableW concern, and every one of this module's three
// former call sites (GitDiscovery.cpp, ProcessSupervisor.cpp, Terminal.cpp)
// is already `#ifdef _WIN32`-only for the exact same reason.
#ifdef _WIN32

#include <string>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator::EnvironmentSnapshot
{
    // Runs the process's one-time environment setup exactly once, no
    // matter how many threads or translation units call this concurrently
    // (std::call_once, not a manual "call me first" ordering contract):
    // SetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", L"1")
    // (keeps a hostile/unexpected working directory
    // from shadowing a bare command name like "git" ahead of PATH in
    // CreateProcessW's own search order), followed immediately by ONE
    // GetEnvironmentStringsW() snapshot, stored for build_process_environment_
    // block() below to read from forever after.
    //
    // Doing the set-then-snapshot pair exactly once, instead of on every
    // spawn, is the actual fix: GitDiscovery.cpp,
    // Terminal.cpp, and ProcessSupervisor.cpp's own AgentProcess::spawn
    // each used to call SetEnvironmentVariableW immediately before their own
    // spawn, and spawn() separately called GetEnvironmentStringsW right
    // after — two threads doing this concurrently (a launch's spawn racing
    // an unrelated git subprocess from a completely different dispatch,
    // once dispatch_mutex_ was released around both) could interleave a
    // SetEnvironmentVariableW-forced reallocation with a
    // GetEnvironmentStringsW read of the SAME block, baking a torn/
    // mangled PATH into whatever CreateProcessW call read it next —
    // inherited unchanged by that child's entire descendant tree. With
    // the variable set once and the snapshot taken once, there is no
    // second live GetEnvironmentStringsW call left anywhere in this
    // codebase to race against.
    //
    // main.cpp calls this explicitly, as close to process start as
    // possible ("before any thread exists" — the documented design
    // intent), but nothing else in this module depends on that ordering
    // for correctness: GitDiscovery.cpp, Terminal.cpp, and
    // ProcessSupervisor.cpp all call this themselves right where they
    // would otherwise call SetEnvironmentVariableW directly, so a test binary or
    // admin subcommand that never runs main.cpp's own run_kaarne() still
    // gets exactly the same one-time guarantee before it ever touches a
    // real environment block.
    void ensure_initialized();

    // A private COPY of the one process-wide startup snapshot's own raw
    // "name=value" entries — never a second live GetEnvironmentStringsW
    // call, and never the live shared vector itself (a caller mutates its
    // own copy freely: scrubbing entries, applying overrides, whatever its
    // own use case needs, exactly as ProcessSupervisor.cpp's
    // environment_block_without_serving_config already did with the block
    // GetEnvironmentStringsW used to hand it — only WHERE those entries
    // come from changed). Protected by a process-wide mutex alongside the
    // snapshot itself, even though nothing in this codebase refreshes the
    // snapshot today. Calls ensure_initialized() itself, so a caller never
    // needs to sequence the two calls manually. Empty only on the
    // failure to have captured a snapshot at
    // all.
    [[nodiscard]] std::vector<std::wstring> snapshot_entries();
} // namespace kaarne::Orchestrator::EnvironmentSnapshot

#endif
