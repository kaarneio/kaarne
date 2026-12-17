// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The free-space FLOOR on the volume of the build root and of the database.
//
// Below the floor (free bytes < floor on either volume) the daemon
//   (1) switches the reclaim tick to pressure: the census refresher asks the reap thread for a reclaim
//       tick at once, which lists the budget's eviction order and removes only what a switched-on kind
//       allows (with every switch off it removes nothing and only lists);
//   (2) refuses NEW build/test jobs (`build` configure|build|test|all) and worktree launches, naming the
//       free bytes and the floor (free_space_floor_refusal);
//   (3) notifies the user once per breach (a daemon Inbox thread from the reclaim tick);
//   (4) never blocks the database, its WAL, the backup path, a running job, a cancel or a wait: nothing
//       on those paths calls this module.
//
// The probe is a SEAM: every caller reads current_free_space_probe(), which is the real
// std::filesystem::space unless a ScopedFreeSpaceProbe is installed. The test binary installs an
// "unlimited" default at start-up (tests/free_space_floor_test.cpp), so no other case of the suite depends
// on how full the real disk is.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Orchestrator
{
    // Free bytes available to this process on the volume holding `path` (std::filesystem::space's
    // `available`); nullopt when it cannot be read.
    using FreeSpaceProbe = std::function<std::optional<std::uint64_t>(const std::filesystem::path& path)>;

    [[nodiscard]] std::optional<std::uint64_t> real_free_space_probe(const std::filesystem::path& path);

    // The probe in force: the innermost ScopedFreeSpaceProbe, else the process default
    // (set_default_free_space_probe), else real_free_space_probe. Thread-safe.
    [[nodiscard]] FreeSpaceProbe current_free_space_probe();

    // Replaces the process default (an empty probe restores the real one). The test binary calls this once.
    void set_default_free_space_probe(FreeSpaceProbe probe);

    // A test seam: installs `probe` for its lifetime (nests; restores the previous one).
    class ScopedFreeSpaceProbe
    {
    public:
        explicit ScopedFreeSpaceProbe(FreeSpaceProbe probe);
        ~ScopedFreeSpaceProbe();
        ScopedFreeSpaceProbe(const ScopedFreeSpaceProbe&) = delete;
        ScopedFreeSpaceProbe& operator=(const ScopedFreeSpaceProbe&) = delete;

    private:
        FreeSpaceProbe previous_;
        bool had_previous_ = false;
    };

    struct FreeSpaceVolume
    {
        std::string what;            // "build root" | "database"
        std::filesystem::path path;  // the folder probed
        std::optional<std::uint64_t> available; // nullopt = the probe failed
        bool below = false;          // available < floor
    };

    struct FreeSpaceFloorStatus
    {
        std::uint64_t floor_bytes = 0; // 0 = the floor is off
        std::vector<FreeSpaceVolume> volumes;
        bool below = false;            // some volume is below the floor
        bool unknown = false;          // some volume could not be probed (never refuses on its own)
        // The smallest free bytes among the volumes below the floor (or among all known volumes when none is),
        // nullopt when nothing is known.
        std::optional<std::uint64_t> lowest_available;
        // floor - lowest_available when below, else 0 -- how many bytes reclaiming must free.
        std::uint64_t deficit_bytes = 0;
    };

    // The volumes of the floor: the build root, and the folder holding `database_path` (skipped for "",
    // ":memory:" and a non-file target such as a Postgres URL). Two paths on one volume are both listed.
    [[nodiscard]] std::vector<FreeSpaceVolume> free_space_floor_volumes(
        const std::filesystem::path& build_root, const std::string& database_path);

    // Pure over the probe: probes every volume and compares with `floor_bytes`. AT the floor is not below
    // (available >= floor passes). floor_bytes == 0 = never below.
    [[nodiscard]] FreeSpaceFloorStatus evaluate_free_space_floor(
        std::vector<FreeSpaceVolume> volumes, std::uint64_t floor_bytes, const FreeSpaceProbe& probe);

    // The daemon's own reading: build_root(), `database_path`, resolve_free_space_floor_bytes() and
    // current_free_space_probe().
    [[nodiscard]] FreeSpaceFloorStatus read_free_space_floor(const std::string& database_path);

    // "12.34 GiB (13249974108 bytes)"
    [[nodiscard]] std::string format_free_space_bytes(std::uint64_t bytes);

    // The refusal text for `what` ("build action=\"test\"", "orchestrator(action=\"launch\") with worktree:true",
    // ...) when `status.below`; names every volume below the floor with its free bytes, the floor, and what
    // still works. nullopt when the status is not below.
    [[nodiscard]] std::optional<std::string> free_space_floor_refusal(std::string_view what, const FreeSpaceFloorStatus& status);

    // read_free_space_floor + free_space_floor_refusal: the check every NEW build/test job and worktree
    // launch makes before anything is created.
    [[nodiscard]] std::optional<std::string> refuse_new_work_below_free_space_floor(
        std::string_view what, const std::string& database_path);

    // One line for the log: "free-space-floor: below|above|unknown floor=... build root=<path> free=... ...".
    [[nodiscard]] std::string format_free_space_floor_line(const FreeSpaceFloorStatus& status);

    // Breach / recovery tracking across ticks. Pure: no clock of its own, no IO.
    class FreeSpaceFloorMonitor
    {
    public:
        enum class Transition
        {
            None,      // same side as the last reading (or an unknown reading)
            Breached,  // was above (or never read), now below
            Recovered, // was below, now above
        };

        // An unknown reading (no volume known) keeps the previous state.
        Transition observe(const FreeSpaceFloorStatus& status, std::chrono::system_clock::time_point now);

        [[nodiscard]] bool below() const noexcept { return below_; }
        // When the current breach started (nullopt when above).
        [[nodiscard]] std::optional<std::chrono::system_clock::time_point> breach_since() const noexcept { return breach_since_; }
        [[nodiscard]] std::uint64_t breaches() const noexcept { return breaches_; }

    private:
        bool below_ = false;
        std::optional<std::chrono::system_clock::time_point> breach_since_;
        std::uint64_t breaches_ = 0;
    };

    [[nodiscard]] std::string_view free_space_floor_transition_name(FreeSpaceFloorMonitor::Transition transition) noexcept;

    // The user's notice for a breach: once-key (one Inbox thread per breach episode) and its text.
    // The key names the breach by its start and its ordinal in this daemon's life, so two breaches in one second
    // are still two notices.
    [[nodiscard]] std::string free_space_floor_notice_key(std::chrono::system_clock::time_point breach_since, std::uint64_t breach_ordinal);
    [[nodiscard]] std::string free_space_floor_notice_text(const FreeSpaceFloorStatus& status, std::string_view reclaim_summary);
} // namespace kaarne::Orchestrator
