// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform::Time -- one small time helper: a monotonic millisecond clock, the
// thread-safe UTC broken-down-time call, and the ISO-8601 stamps built on them. Replaces the
// `#ifdef _WIN32 gmtime_s / #else gmtime_r` pairs and GetTickCount64 uses scattered over src/.

#include <chrono>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>

namespace kaarne::Platform
{
    // Milliseconds on the steady clock. Only differences are meaningful; never goes backwards.
    [[nodiscard]] inline std::uint64_t monotonic_ms()
    {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    // Thread-safe gmtime: fills `out` and returns true, or returns false (the caller's own fallback
    // applies) when `t` cannot be converted. Backend: gmtime_s / gmtime_r.
    bool utc_tm(std::time_t t, std::tm& out);

    // Machine-wide cumulative CPU time: `total` is every logical CPU's
    // busy + idle time since boot, `idle` the idle part, both in the same arbitrary tick unit -- only DELTAS
    // between two samples mean anything: busy % = 100 * (1 - d_idle / d_total). nullopt when the OS cannot say.
    // Backend: GetSystemTimes (kernel time includes idle) / the first line of /proc/stat.
    struct CpuTimes
    {
        std::uint64_t idle = 0;
        std::uint64_t total = 0;
    };
    [[nodiscard]] std::optional<CpuTimes> machine_cpu_times();

    // "YYYY-MM-DDTHH:MM:SSZ" for `t`; "unknown-time" when the conversion fails.
    [[nodiscard]] std::string utc_iso8601(std::time_t t);
    [[nodiscard]] std::string utc_iso8601(std::chrono::system_clock::time_point t);
    [[nodiscard]] std::string utc_iso8601_now();
} // namespace kaarne::Platform
