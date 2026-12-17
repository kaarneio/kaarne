// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Nobody knew which process was eating the machine (Windows named a pid minutes after the first
// popup), and the Implementer resumed after its crash was told only "the previous Implementer crashed" and started the
// same killer test again. Two pieces, both here, both free of Server / Storage / Windows types so a doctest drives
// them with fakes (tests/commit_watchdog_test.cpp):
//
//   CommitWatchdog  -- ticked by the hang watchdog's own sampling thread (Server::run_hang_watchdog, every 5 s). When the
//                      machine's commit charge is over 90 % of the commit limit it writes ONE line per minute (the first
//                      one at the first tick over the line) naming the three largest processes by commit: pid, image,
//                      command line (bounded, system-prompt redacted by the source), start time and the owning session or
//                      build job when the process census knows one. It reads two injected sources and writes one injected
//                      sink; it takes no lock the daemon's real work holds (dispatch_mutex_ least of all).
//   CommitWatchLog  -- the last few lines it wrote, with the processes they name, so a resume can quote the line that
//                      named a process of the session within the last 5 minutes (resume_cause_text below).
//   resume_cause_text -- the paragraph a resumed or relaunched session is given when its predecessor ended abnormally.
//
// Coverage: Windows only for the commit numbers (Platform::system_commit / top_process_commits answer nullopt / empty on
// POSIX, where Linux overcommit makes Committed_AS advisory); on POSIX the watchdog therefore never fires.

#include "kaarne/Platform/SystemInfo.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    // Over this share of the commit limit the watchdog speaks (task body: "passes 90 %").
    inline constexpr std::uint64_t kCommitWatchPercent = 90;
    inline constexpr std::chrono::seconds kCommitWatchLineInterval{60};
    inline constexpr std::size_t kCommitWatchTopProcesses = 3;
    // How long a watchdog line stays quotable by a resume.
    inline constexpr std::chrono::minutes kCommitWatchResumeWindow{5};

    // Strictly over: exactly 90.0 % is not "past" it. Integer arithmetic, no float rounding at the edge.
    [[nodiscard]] inline bool commit_over_threshold(const Platform::CommitCharge& charge)
    {
        return charge.limit_bytes != 0 && charge.committed_bytes > charge.limit_bytes / 100 * kCommitWatchPercent
            + (charge.limit_bytes % 100) * kCommitWatchPercent / 100;
    }

    struct CommitWatchProcess
    {
        long long pid = 0;
        std::string image;
        std::string command_line; // already bounded and system-prompt-redacted by whoever filled it
        std::string started_at;   // ISO-8601 UTC, empty when unknown
        std::uint64_t commit_bytes = 0;
        std::string owner_kind;   // "session" | "buildJob" | empty (not known)
        std::string owner_id;
    };

    struct CommitWatchEvent
    {
        std::chrono::system_clock::time_point at{};
        std::string line;
        std::vector<CommitWatchProcess> processes;
    };

    [[nodiscard]] inline std::string commit_gib_text(std::uint64_t bytes)
    {
        const std::uint64_t tenths = bytes * 10 / (1024ULL * 1024ULL * 1024ULL);
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "GiB";
    }

    // One line, no newline. `commit-watch machine commit 92% (committed=.. limit=.. free=..) top3: #1 pid=.. image=".."
    // commit=.. started=.. owner=session:abcd1234 cmd=".." | #2 ...`.
    [[nodiscard]] inline std::string format_commit_watch_line(
        const Platform::CommitCharge& charge, const std::vector<CommitWatchProcess>& processes)
    {
        const std::uint64_t percent = charge.limit_bytes == 0 ? 0 : charge.committed_bytes * 100 / charge.limit_bytes;
        std::string line = "commit-watch machine commit " + std::to_string(percent) + "% committed=" + commit_gib_text(charge.committed_bytes)
            + " limit=" + commit_gib_text(charge.limit_bytes) + " free=" + commit_gib_text(charge.free_bytes()) + " top" + std::to_string(processes.size()) + ":";
        std::size_t rank = 0;
        for (const auto& process : processes)
        {
            line += (rank == 0 ? " #" : " | #") + std::to_string(++rank) + " pid=" + std::to_string(process.pid) + " image=\"" + process.image
                + "\" commit=" + commit_gib_text(process.commit_bytes) + " started=" + (process.started_at.empty() ? "?" : process.started_at)
                + " owner=" + (process.owner_kind.empty() ? std::string("unknown") : process.owner_kind + ":" + process.owner_id) + " cmd=\""
                + process.command_line + "\"";
        }
        return line;
    }

    // The recent lines, newest last, capped. Its mutex is only ever held for a copy.
    class CommitWatchLog
    {
    public:
        static constexpr std::size_t kCapacity = 16;

        [[nodiscard]] static CommitWatchLog& process_wide()
        {
            static CommitWatchLog instance;
            return instance;
        }

        void record(CommitWatchEvent event)
        {
            const std::lock_guard lock(mutex_);
            events_.push_back(std::move(event));
            while (events_.size() > kCapacity)
            {
                events_.pop_front();
            }
        }

        // The newest line within `window` before `now` that names a process owned by `session_id`.
        [[nodiscard]] std::optional<std::string> recent_line_for_session(
            std::string_view session_id, std::chrono::system_clock::time_point now,
            std::chrono::seconds window = std::chrono::duration_cast<std::chrono::seconds>(kCommitWatchResumeWindow)) const
        {
            if (session_id.empty())
            {
                return std::nullopt;
            }
            const std::lock_guard lock(mutex_);
            for (auto it = events_.rbegin(); it != events_.rend(); ++it)
            {
                if (now - it->at > window)
                {
                    break; // older ones are older still
                }
                const bool names = std::any_of(it->processes.begin(), it->processes.end(), [&](const CommitWatchProcess& process) {
                    return process.owner_kind == "session" && process.owner_id == session_id;
                });
                if (names)
                {
                    return it->line;
                }
            }
            return std::nullopt;
        }

        void clear_for_test()
        {
            const std::lock_guard lock(mutex_);
            events_.clear();
        }

    private:
        mutable std::mutex mutex_;
        std::deque<CommitWatchEvent> events_;
    };

    class CommitWatchdog
    {
    public:
        struct Sources
        {
            std::function<std::optional<Platform::CommitCharge>()> charge;
            // The `count` largest processes by commit, owner filled where the census knows it. Called only over the line.
            std::function<std::vector<CommitWatchProcess>(std::size_t count)> top_processes;
            std::function<void(const std::string& line)> sink;
        };

        CommitWatchdog(Sources sources, CommitWatchLog& log) : sources_(std::move(sources)), log_(log) {}

        // One sampling pass. Returns the line written, nullopt when the machine is under the line, a source is missing or
        // the last line is less than a minute old. `wall` stamps the line for later quoting (a resume's 5-minute window).
        std::optional<std::string> tick(std::chrono::steady_clock::time_point now, std::chrono::system_clock::time_point wall)
        {
            if (!sources_.charge)
            {
                return std::nullopt;
            }
            const auto charge = sources_.charge();
            if (!charge || !commit_over_threshold(*charge))
            {
                return std::nullopt;
            }
            if (last_logged_ && now - *last_logged_ < kCommitWatchLineInterval)
            {
                return std::nullopt;
            }
            last_logged_ = now; // before the (slower) process read: a failing read never retries every tick
            std::vector<CommitWatchProcess> processes;
            if (sources_.top_processes)
            {
                processes = sources_.top_processes(kCommitWatchTopProcesses);
            }
            std::string line = format_commit_watch_line(*charge, processes);
            if (sources_.sink)
            {
                sources_.sink(line);
            }
            log_.record(CommitWatchEvent{.at = wall, .line = line, .processes = std::move(processes)});
            return line;
        }

    private:
        Sources sources_;
        CommitWatchLog& log_;
        std::optional<std::chrono::steady_clock::time_point> last_logged_;
    };

    // ---- The resume carries its cause ------------------------------------------------------------------------------------

    // A predecessor "ended abnormally" when its process left on its own with a code other than 0 (a crash, an abort, an
    // out-of-memory death): status "exited" with an exit code. A "killed" row is a deliberate stop (the stop and kill
    // routes write it), and a row with no exit code at all (a daemon restart's reconcile) says nothing about a crash:
    // neither is claimed as one, so a stop-then-resume carries no alarm.
    [[nodiscard]] inline bool ended_abnormally(std::string_view status, std::optional<int> exit_code)
    {
        return status == "exited" && exit_code.has_value() && *exit_code != 0;
    }

    struct ResumeCauseInputs
    {
        std::optional<int> exit_code;
        std::string last_tool_name;        // empty = no tool call recorded
        std::string last_tool_input;       // already a bounded preview
        bool last_tool_in_flight = false;  // it never reported back: the process ended inside it
        std::optional<std::string> watchdog_line;
    };

    [[nodiscard]] inline std::string exit_code_text(int code)
    {
        static constexpr char kHex[] = "0123456789ABCDEF";
        const auto bits = static_cast<std::uint32_t>(code);
        std::string hex = "0x";
        for (int shift = 28; shift >= 0; shift -= 4)
        {
            hex += kHex[(bits >> shift) & 0xF];
        }
        return std::to_string(code) + " (" + hex + ")";
    }

    // The text the daemon queues to a resumed or relaunched session. Says what happened and tells it to find the cause
    // before repeating the command that was running.
    [[nodiscard]] inline std::string resume_cause_text(const ResumeCauseInputs& in)
    {
        std::string text = "[Kaarne] Your previous process ended abnormally: ";
        text += in.exit_code ? "exit code " + exit_code_text(*in.exit_code) : std::string("no exit code recorded");
        text += ".\n";
        if (!in.last_tool_name.empty())
        {
            text += std::string(in.last_tool_in_flight ? "Tool call in flight when it ended: " : "Last tool call: ") + in.last_tool_name;
            if (!in.last_tool_input.empty())
            {
                text += " " + in.last_tool_input;
            }
            text += "\n";
        }
        if (in.watchdog_line)
        {
            text += "The daemon's commit watchdog named a process of this session within the last 5 minutes:\n" + *in.watchdog_line + "\n";
        }
        text += "Find the cause from the logs (server.log, the lock-trace log, the job logs) before starting the same command again.";
        return text;
    }
} // namespace kaarne::Mcp
