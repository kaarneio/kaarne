// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::SystemInfo -- the facts about THIS machine the model host reports:
// RAM total / available, the logical CPU count, the host name, and the parsing of
// nvidia-smi's CSV for the GPU. Read-only; nothing is started, written or elevated.
//
//   system_memory()       Windows: GlobalMemoryStatusEx (physical memory). POSIX: /proc/meminfo MemTotal / MemAvailable.
//                         nullopt when the OS refuses or the file is unreadable -- never an error, never a guess.
//   host_name()           the machine's own name; empty when unknown.
//   cpu_threads()         std::thread::hardware_concurrency(), never less than 1 (portable, SystemInfo.cpp).
//   system_commit()       the machine's commit charge. Windows: GetPerformanceInfo
//                         (CommitTotal / CommitLimit, the numbers behind the "Out of Virtual Memory" popup). POSIX: NOT
//                         covered -- nullopt (Linux overcommit makes Committed_AS / CommitLimit advisory, not a limit a
//                         process hits at 90 %).
//   top_process_commits() the N largest processes by private commit (Windows: PrivateUsage of every process the daemon
//                         may open; a protected process is skipped). POSIX: empty (not covered).
//   parse_meminfo()       the pure /proc/meminfo parser (kept portable so it is unit-tested on every OS).
//   parse_nvidia_smi_csv() the pure strict parser of `nvidia-smi --query-gpu=name,memory.total,memory.used
//                         --format=csv,noheader`. Running the binary is NOT here: Platform sits below the process
//                         spawner (Orchestrator::AgentProcess), so ModelHost/DeviceSampler.cpp finds nvidia-smi on the
//                         PATH (Detect's find_binary), runs it under a hard timeout and hands the text to this parser.
//
// No OS type crosses this header (Platform/README.md). A machine without a GPU, without nvidia-smi, or with a driver
// that prints anything unexpected has gpu == nullopt: that is a normal answer, not a failure.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Platform
{
    struct MemoryInfo
    {
        std::uint64_t total_bytes = 0;
        std::uint64_t available_bytes = 0;
    };

    // The machine's commit charge, bytes. committed / limit is what Windows raises the low-virtual-memory popup on.
    struct CommitCharge
    {
        std::uint64_t limit_bytes = 0;
        std::uint64_t committed_bytes = 0;

        [[nodiscard]] std::uint64_t free_bytes() const { return limit_bytes > committed_bytes ? limit_bytes - committed_bytes : 0; }
    };

    struct ProcessCommit
    {
        long long pid = 0;
        std::uint64_t commit_bytes = 0;
    };

    struct GpuInfo
    {
        std::string name;
        std::uint64_t vram_total_bytes = 0;
        std::uint64_t vram_used_bytes = 0;

        [[nodiscard]] std::uint64_t vram_free_bytes() const { return vram_total_bytes > vram_used_bytes ? vram_total_bytes - vram_used_bytes : 0; }
    };

    // The argv (after the program) the GPU query runs with.
    inline constexpr const char* kNvidiaSmiQueryArg = "--query-gpu=name,memory.total,memory.used";
    inline constexpr const char* kNvidiaSmiFormatArg = "--format=csv,noheader";

    [[nodiscard]] std::optional<MemoryInfo> system_memory();
    [[nodiscard]] std::optional<CommitCharge> system_commit();
    // At most `count` entries, largest commit first; ties by pid.
    [[nodiscard]] std::vector<ProcessCommit> top_process_commits(std::size_t count);
    [[nodiscard]] std::string host_name();
    [[nodiscard]] unsigned cpu_threads();

    // "MemTotal:  131072 kB" / "MemAvailable: 98304 kB" (kB = KiB). nullopt when MemTotal is missing or zero;
    // MemAvailable falls back to MemFree + Buffers + Cached when the kernel is too old to print it.
    [[nodiscard]] std::optional<MemoryInfo> parse_meminfo(std::string_view text);

    // One line per GPU: `<name>, <total> MiB, <used> MiB`. STRICT: every non-empty line must parse (a name, two
    // unsigned integers each followed by " MiB", used <= total), else nullopt for the whole text; no GPU line at all is
    // nullopt too. Blank lines and CR are ignored. Values are returned in bytes.
    [[nodiscard]] std::optional<std::vector<GpuInfo>> parse_nvidia_smi_csv(std::string_view text);
} // namespace kaarne::Platform
