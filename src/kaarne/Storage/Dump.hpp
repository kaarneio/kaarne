// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Storage
{
    // Which kind of process wrote a dump.
    // The daemon and every stdio kaarne.exe share ONE dump folder; the role is
    // in the file name so rotation can keep each class apart (a flood of stdio
    // dumps must never evict the daemon's own, the only dump of the real
    // holder on 11-20) and so a reader knows whose stacks they are looking at.
    enum class DumpRole
    {
        unknown, // no caller identity (a bare write_hang_minidump(dir)) -- treated as the legacy class
        daemon,
        stdio,
    };

    [[nodiscard]] std::string_view dump_role_name(DumpRole role) noexcept; // "daemon" | "stdio" | "unknown"

    // Who is writing the dump. The caller knows the role, the build id
    // (kaarne::build_info().commit, "+dirty" appended for a dirty tree) and, for
    // a stdio process, the agent session it belongs to; the pid and the module
    // identity are read by write_hang_minidump itself.
    struct DumpIdentity
    {
        DumpRole role = DumpRole::unknown;
        std::string build_id;           // "" -> "unknown"
        std::string parent_session_id;  // a stdio process's own agent session id; "" for the daemon
    };

    // "the next wedge is a stack, not a guess."
    struct MinidumpResult
    {
        std::filesystem::path path;
        std::uintmax_t size_bytes = 0;
        DumpRole role = DumpRole::unknown;
        std::uint32_t pid = 0;
        std::string build_id;
        std::string parent_session_id;
        // The running executable's CodeView identity: "<pdb file name> guid=<32 hex> age=<n>", i.e. exactly what a
        // debugger needs to pick the matching PDB out of a pile of rebuilt ones. "" when the image carries none
        // (or on a non-Windows build).
        std::string module_id;
    };

    // Number of dumps rotation keeps PER ROLE CLASS (daemon / stdio / legacy-or-unknown).
    inline constexpr int kHangDumpKeepPerRole = 10;

    // Best-effort minidump of THIS process to
    //   <dir>/hang-<utc>-<role>-p<pid>-b<build>.dmp
    // (MiniDumpWithThreadInfo | MiniDumpWithDataSegs -- named stacks for
    // every thread, deliberately NOT a full-memory dump: that is the
    // difference between a diagnostic of a few MB and
    // one that can run into the process's whole working set). The stamp comes
    // first so a plain name sort is still chronological, and the old
    // "hang-<utc>.dmp" shape stays one of the three rotation classes. Creates
    // `dir` if it doesn't already exist, then, per class (daemon, stdio, and
    // legacy/unknown names together), deletes the oldest "hang-*.dmp" files
    // beyond `keep_newest` -- touches no other file in `dir`, and a class
    // never loses a file because another class is busy.
    //
    // Windows-only (dbghelp) -- returns std::nullopt unconditionally on
    // any other platform. Also returns std::nullopt on any failure here
    // (dbghelp unavailable, `dir` uncreatable, CreateFile/
    // MiniDumpWriteDump failing, ...): never throws. This is a diagnostic,
    // best-effort write for the hang watchdog thread -- it must never be
    // the reason that thread itself dies or blocks the process it is
    // trying to help diagnose.
    [[nodiscard]] std::optional<MinidumpResult> write_hang_minidump(
        const std::filesystem::path& dir, const DumpIdentity& identity = {}, int keep_newest = kHangDumpKeepPerRole);

    // The identity part of a hang-dump log line, appended to the existing text:
    //   ` role=daemon pid=<pid> build=<build-id> parentSession=<id> module="kaarne.pdb guid=... age=1"`
    // (parentSession only when there is one, module only when the image has one).
    [[nodiscard]] std::string describe_dump_identity(const MinidumpResult& dump);

    // Pure helpers, exposed for the rotation test. File-name <-> class:
    [[nodiscard]] std::string hang_dump_file_name(
        std::string_view utc_stamp, DumpRole role, std::uint32_t pid, std::string_view build_id);
    [[nodiscard]] DumpRole hang_dump_file_role(std::string_view file_name); // unknown for the legacy / any other shape

    // Rotation itself, callable on a seeded directory (the case in tests/hang_watchdog_test.cpp does that).
    void rotate_hang_dumps(const std::filesystem::path& dir, int keep_newest);
} // namespace kaarne::Storage
