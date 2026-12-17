// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Environment -- the environment a spawned child inherits, as a MECHANISM (Chief
// directive: no ProcessSupervisor change; the backup allow-list POLICY stays data in Storage/PeriodicBackup).
//
//   * The startup snapshot. Children are built from ONE snapshot of this process's environment, never from a live
//     read: a live enumeration racing a concurrent setenv/SetEnvironmentVariableW can hand back a torn block
//     (e.g. a mangled PATH inherited by an agent child). Windows: the
//     win32 backend OWNS that snapshot (set NoDefaultCurrentDirectoryInExePath once, then one
//     GetEnvironmentStringsW, both under one std::call_once); Orchestrator::EnvironmentSnapshot -- the source
//     AgentProcess::spawn builds every child block from -- forwards to it, so a name list read here is the exact list
//     the spawner works from. POSIX: the same snapshot Platform::inherited_environment() (posix/ChildProcess.cpp)
//     takes on first use and AgentProcess::spawn's child_environment() reads.
//   * Name semantics. Windows env names compare case-insensitively (ASCII fold -- what _wcsnicmp does in the C
//     locale, the comparison AgentProcess::spawn applies to overrides and removals); POSIX names compare exactly.
//   * Child allow-list construction. Given the inherited NAMES and a policy (a governed prefix plus the names under
//     it that stay), the list of names to hand a spawn as `env_removals`. Everything outside the prefix stays.
//
// VALUES: startup_environment() carries them for in-process use only. Nothing in this module logs, formats or
// returns a value through any other path; a caller must not log one either (secrets live in this environment).
//
// Backends: win32/Environment.cpp, posix/Environment.cpp. Portable parts: Environment.cpp.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Platform
{
    // How this OS compares environment variable names.
    enum class EnvNameCase
    {
        insensitive, // Windows: PATH, Path and path are one variable (ASCII fold)
        exact,       // POSIX: they are three
    };

    struct EnvEntry
    {
        std::string name;  // UTF-8
        std::string value; // UTF-8; in-process use only -- never log it
    };

    // ---- backend (win32/Environment.cpp, posix/Environment.cpp) ----

    // This build's name comparison: insensitive on Windows, exact on POSIX.
    [[nodiscard]] EnvNameCase native_env_name_case();

    // Takes the one startup snapshot if nobody has yet (idempotent, thread-safe; Windows: sets
    // NoDefaultCurrentDirectoryInExePath first, so the snapshot carries it).
    void ensure_startup_environment();

    // A copy of the startup snapshot, in snapshot order, each entry split at its first '=' after index 0 (Windows'
    // hidden per-drive entries "=C:=C:\..." keep their leading '='). Entries with no '=' are dropped. Empty only if
    // the snapshot could not be taken at all.
    [[nodiscard]] std::vector<EnvEntry> startup_environment();

    // ---- portable (Environment.cpp) ----

    // The NAMES of startup_environment(), same order; values are discarded here.
    [[nodiscard]] std::vector<std::string> startup_environment_names();

    // One raw "NAME=VALUE" entry split as startup_environment() does; nullopt when there is no '=' after index 0.
    [[nodiscard]] std::optional<EnvEntry> parse_env_entry(std::string_view raw);

    [[nodiscard]] bool env_names_equal(std::string_view a, std::string_view b, EnvNameCase name_case);
    [[nodiscard]] bool env_name_starts_with(std::string_view name, std::string_view prefix, EnvNameCase name_case);

    // A child's inherited-environment allow-list over one governed namespace: a name that starts with
    // `governed_prefix` is removed unless it equals one of `allowed_names`; a name outside the prefix is always kept.
    // The policy (which prefix, which names) is the caller's data, never decided here.
    struct ChildEnvAllowList
    {
        std::string governed_prefix;
        std::vector<std::string> allowed_names;
        std::string also_governed_prefix; // optional: a second namespace under the same policy
    };

    // The names to pass a spawn as `env_removals`: every name in `inherited_names` the allow-list does not admit, in
    // input order, each once (under `name_case`). An empty governed_prefix removes nothing.
    [[nodiscard]] std::vector<std::string> child_env_removals(
        const std::vector<std::string>& inherited_names, const ChildEnvAllowList& allow_list, EnvNameCase name_case);
} // namespace kaarne::Platform
