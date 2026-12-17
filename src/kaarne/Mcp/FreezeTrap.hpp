// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The freeze trap: a watchdog thread in the http daemon that
// owns NO Kaarne lock. It reads only the atomics in kaarne/FreezeSignals.hpp
// and writes <dir of server.log>/freeze.log through its own pre-opened
// handle (never the shared logger). When the daemon looks stuck it writes
// the trigger, every signal, the last 256 log lines, a stack of every
// thread and, once per episode, a minidump.
//
// Capture-only by design: the trap
// records and leaves the process alive, always.
//
// The detector is a pure class (Sample in, Decision out, the clock inside
// Sample), so tests/freeze_trap_test.cpp needs no thread and no sleep.

#include "kaarne/FreezeSignals.hpp"
#include "kaarne/Platform/FreezeDump.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

namespace kaarne::Mcp::FreezeTrap
{
    inline constexpr long long kSampleIntervalMs = 1000;
    inline constexpr long long kDispatchHeldThresholdMs = 20000; // dispatch_mutex held by one holder
    inline constexpr long long kHeartbeatStaleMs = 90000;        // heartbeat tick older than this...
    inline constexpr long long kHeartbeatSlackMs = 30000;        // ...or than interval + this, whichever is larger
    inline constexpr long long kWriterStalledMs = 60000;         // one write-queue job running
    inline constexpr long long kLogPendingMs = 30000;            // one server.log line still inside its write
    inline constexpr long long kRepeatIntervalMs = 60000;
    inline constexpr int kMaxTextDumpsPerEpisode = 5;
    inline constexpr int kMaxMinidumpsPerProcess = 3;

    enum Trigger : unsigned
    {
        kTriggerNone = 0,
        kTriggerDispatchHeld = 1U << 0,
        kTriggerHeartbeatStale = 1U << 1,
        kTriggerWriterStalled = 1U << 2,
        kTriggerLogPending = 1U << 3,
    };

    // One sample of the liveness signals, in milliseconds on ONE clock
    // (steady). now_ms is the injected clock.
    struct Sample
    {
        long long now_ms = 0;
        bool dispatch_held = false;
        long long dispatch_since_ms = 0;
        bool heartbeat_seen = false;
        long long heartbeat_last_ms = 0;
        long long heartbeat_interval_ms = 0;
        bool writer_busy = false;
        long long writer_since_ms = 0;
        bool log_pending = false;
        long long log_pending_since_ms = 0;
    };

    [[nodiscard]] long long heartbeat_limit_ms(long long interval_ms) noexcept;
    [[nodiscard]] unsigned evaluate_triggers(const Sample& sample) noexcept;

    struct Decision
    {
        unsigned triggers = kTriggerNone;
        bool dump = false;       // write a text dump now
        bool minidump = false;   // ...and a .dmp with it
        int dump_number = 0;     // 1..kMaxTextDumpsPerEpisode
        bool cleared = false;    // the episode just ended
        long long episode_start_ms = 0;
        long long episode_ms = 0;
        int episode_dumps = 0;
    };

    // Episode = a run of consecutive stuck samples. First stuck sample:
    // dump 1 (+ .dmp while under the per-process cap). Then one dump every
    // kRepeatIntervalMs while still stuck, at most kMaxTextDumpsPerEpisode.
    // The first clear sample ends the episode (cleared=true) and resets.
    class Detector
    {
    public:
        Decision step(const Sample& sample) noexcept;
        [[nodiscard]] bool stuck() const noexcept
        {
            return stuck_;
        }
        [[nodiscard]] int minidumps_requested() const noexcept
        {
            return minidumps_;
        }

    private:
        bool stuck_ = false;
        long long episode_start_ms_ = 0;
        long long last_dump_ms_ = 0;
        int dumps_ = 0;
        int minidumps_ = 0;
    };

    // Where the live trap reads its signals: the process-global block in
    // production, a local block in a test.
    struct Sources
    {
        const FreezeSignals::Block* block = nullptr;

        [[nodiscard]] static Sources process() noexcept;
    };

    struct Options
    {
        std::filesystem::path dir; // freeze.log and freeze-*.dmp go here
        bool capture_stacks = true;
        // OFF by default. MiniDumpWriteDump on the own process (P3) suspends
        // every other thread and has no bound: if a suspended thread holds a
        // lock the dumper needs, the process never runs again.
        // start_process_trap() sets this from minidump_opted_in()
        // (KAARNE_FREEZE_TRAP_MINIDUMP=1).
        bool write_minidumps = false;
        bool symbolize = true;
        std::filesystem::path symbol_dir; // empty = the running executable's directory
        // Test seam: replaces Platform::write_process_minidump for P3 (nullptr =
        // the real writer). Only reached when write_minidumps is true.
        bool (*minidump_writer)(const std::filesystem::path& path, std::uint64_t& bytes) noexcept = nullptr;
    };

    class Trap
    {
    public:
        Trap(Sources sources, Options options);
        ~Trap();
        Trap(const Trap&) = delete;
        Trap& operator=(const Trap&) = delete;

        // Startup: opens freeze.log (rotating a >32 MB one to freeze.log.old),
        // pre-allocates every buffer, initialises DbgHelp, writes the
        // "armed" line. False if freeze.log cannot be opened.
        bool open();

        // One sample. now_ms < 0 = the real steady clock. The thread calls
        // this once a second; a test calls it directly.
        void tick(long long now_ms = -1) noexcept;

        void start_thread();
        void stop() noexcept;

        [[nodiscard]] const std::filesystem::path& log_path() const noexcept
        {
            return log_path_;
        }
        [[nodiscard]] int dumps_written() const noexcept
        {
            return dumps_written_.load();
        }

    private:
        struct Text;

        [[nodiscard]] Sample sample(long long now_ms) const noexcept;
        void write_dump(const Decision& decision, long long now_ms) noexcept;
        void write_cleared(const Decision& decision) noexcept;
        void write_signals(Text& out, long long now_ms) noexcept;
        void write_ring(Text& out, long long now_ms) noexcept;
        void write_role(Text& out, std::uint32_t tid) noexcept;

        Sources sources_;
        Options options_;
        std::filesystem::path log_path_;
        std::filesystem::path dump_paths_[kMaxMinidumpsPerProcess];
        std::string dump_path_text_[kMaxMinidumpsPerProcess]; // UTF-8, built at open() so a dump never converts

        Platform::RawAppendFile file_;
        Platform::ThreadStackCapture stacks_;
        Platform::Symbolizer symbols_;
        std::unique_ptr<Text> text_;
        Detector detector_;
        int minidumps_written_ = 0;
        std::atomic<int> dumps_written_{0};
        std::jthread thread_;
        // Snapshots taken at the start of a dump, read by write_role().
        FreezeSignals::HolderSlot::Snapshot dispatch_snap_{};
        FreezeSignals::HolderSlot::Snapshot writer_snap_{};
        std::uint32_t pending_log_tids_[16] = {};
        std::size_t pending_log_tid_count_ = 0;
    };

    // KAARNE_FREEZE_TRAP=0 disables the trap (kill switch).
    [[nodiscard]] bool disabled_by_env();
    // KAARNE_FREEZE_TRAP_SELFTEST=1: the daemon holds its own dispatch_mutex
    // for kSelftestHoldMs on purpose (Server.cpp freeze_trap_selftest_hold).
    [[nodiscard]] bool selftest_requested();
    // KAARNE_FREEZE_TRAP_MINIDUMP=1: opt back in to the in-process .dmp, both
    // the trap's P3 freeze-*.dmp and the hang watchdog's hang-*.dmp
    // (Server.cpp). Off by default: MiniDumpWriteDump on the own process can
    // hang the whole daemon.
    [[nodiscard]] bool minidump_opted_in();
    inline constexpr long long kSelftestHoldMs = 25000;
    inline constexpr long long kSelftestDelayMs = 3000;

    // One trap per process: the first Server that claims it owns the
    // process-wide slots; any later Server in the same process gets none.
    [[nodiscard]] bool claim_process_trap() noexcept;
    void release_process_trap() noexcept;

    // The production trap: Sources::process(), dir = the directory of the
    // shared server.log (fallback: the cwd's .kaarne). nullptr when it cannot open.
    [[nodiscard]] std::unique_ptr<Trap> start_process_trap();
} // namespace kaarne::Mcp::FreezeTrap
