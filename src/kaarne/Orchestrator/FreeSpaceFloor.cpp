// SPDX-License-Identifier: AGPL-3.0-or-later
// See FreeSpaceFloor.hpp.

#include "kaarne/Orchestrator/FreeSpaceFloor.hpp"

#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"
#include "kaarne/Utf8Path.hpp"

#include <cstdio>
#include <mutex>
#include <system_error>
#include <utility>

namespace kaarne::Orchestrator
{
    namespace
    {
        struct ProbeSlot
        {
            std::mutex mutex;
            FreeSpaceProbe default_probe; // empty = the real one
            std::vector<FreeSpaceProbe> scoped; // innermost last
        };

        ProbeSlot& probe_slot()
        {
            static ProbeSlot slot;
            return slot;
        }

        [[nodiscard]] bool is_file_database(const std::string& database_path)
        {
            if (database_path.empty() || database_path == ":memory:" || database_path.starts_with("file::memory:"))
            {
                return false;
            }
            return database_path.find("://") == std::string::npos && !database_path.starts_with("postgres");
        }
    } // namespace

    std::optional<std::uint64_t> real_free_space_probe(const std::filesystem::path& path)
    {
        // A folder that does not exist yet (a build root before its first build) is on the volume of its
        // nearest existing ancestor.
        std::filesystem::path probe_at = path;
        for (int depth = 0; depth < 64 && !probe_at.empty(); ++depth)
        {
            std::error_code exists_ec;
            if (std::filesystem::exists(probe_at, exists_ec) && !exists_ec)
            {
                break;
            }
            const std::filesystem::path parent = probe_at.parent_path();
            if (parent == probe_at)
            {
                break;
            }
            probe_at = parent;
        }
        std::error_code ec;
        const std::filesystem::space_info info = std::filesystem::space(probe_at, ec);
        if (ec || info.available == static_cast<std::uintmax_t>(-1))
        {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(info.available);
    }

    FreeSpaceProbe current_free_space_probe()
    {
        ProbeSlot& slot = probe_slot();
        const std::lock_guard<std::mutex> lock(slot.mutex);
        if (!slot.scoped.empty() && slot.scoped.back())
        {
            return slot.scoped.back();
        }
        if (slot.default_probe)
        {
            return slot.default_probe;
        }
        return &real_free_space_probe;
    }

    void set_default_free_space_probe(FreeSpaceProbe probe)
    {
        ProbeSlot& slot = probe_slot();
        const std::lock_guard<std::mutex> lock(slot.mutex);
        slot.default_probe = std::move(probe);
    }

    ScopedFreeSpaceProbe::ScopedFreeSpaceProbe(FreeSpaceProbe probe)
    {
        ProbeSlot& slot = probe_slot();
        const std::lock_guard<std::mutex> lock(slot.mutex);
        slot.scoped.push_back(std::move(probe));
    }

    ScopedFreeSpaceProbe::~ScopedFreeSpaceProbe()
    {
        ProbeSlot& slot = probe_slot();
        const std::lock_guard<std::mutex> lock(slot.mutex);
        if (!slot.scoped.empty())
        {
            slot.scoped.pop_back();
        }
    }

    std::vector<FreeSpaceVolume> free_space_floor_volumes(const std::filesystem::path& build_root, const std::string& database_path)
    {
        std::vector<FreeSpaceVolume> volumes;
        if (!build_root.empty())
        {
            volumes.push_back(FreeSpaceVolume{.what = "build root", .path = build_root});
        }
        if (is_file_database(database_path))
        {
            std::filesystem::path db_dir = path_from_utf8(database_path).parent_path();
            if (db_dir.empty())
            {
                std::error_code cwd_ec;
                db_dir = std::filesystem::current_path(cwd_ec);
            }
            if (!db_dir.empty())
            {
                volumes.push_back(FreeSpaceVolume{.what = "database", .path = db_dir});
            }
        }
        return volumes;
    }

    FreeSpaceFloorStatus evaluate_free_space_floor(std::vector<FreeSpaceVolume> volumes, std::uint64_t floor_bytes, const FreeSpaceProbe& probe)
    {
        FreeSpaceFloorStatus status;
        status.floor_bytes = floor_bytes;
        std::optional<std::uint64_t> lowest_known;
        std::optional<std::uint64_t> lowest_below;
        for (FreeSpaceVolume& volume : volumes)
        {
            volume.available = probe ? probe(volume.path) : std::nullopt;
            if (!volume.available)
            {
                status.unknown = true;
                continue;
            }
            if (!lowest_known || *volume.available < *lowest_known)
            {
                lowest_known = volume.available;
            }
            volume.below = floor_bytes > 0 && *volume.available < floor_bytes;
            if (volume.below)
            {
                status.below = true;
                if (!lowest_below || *volume.available < *lowest_below)
                {
                    lowest_below = volume.available;
                }
            }
        }
        status.volumes = std::move(volumes);
        status.lowest_available = status.below ? lowest_below : lowest_known;
        status.deficit_bytes = status.below ? floor_bytes - *lowest_below : 0;
        return status;
    }

    FreeSpaceFloorStatus read_free_space_floor(const std::string& database_path)
    {
        return evaluate_free_space_floor(
            free_space_floor_volumes(build_root(), database_path), resolve_free_space_floor_bytes().bytes, current_free_space_probe());
    }

    std::string format_free_space_bytes(std::uint64_t bytes)
    {
        char gib[64];
        std::snprintf(gib, sizeof(gib), "%.2f", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
        return std::string(gib) + " GiB (" + std::to_string(bytes) + " bytes)";
    }

    std::optional<std::string> free_space_floor_refusal(std::string_view what, const FreeSpaceFloorStatus& status)
    {
        if (!status.below)
        {
            return std::nullopt;
        }
        std::string volumes;
        for (const FreeSpaceVolume& volume : status.volumes)
        {
            if (!volume.below || !volume.available)
            {
                continue;
            }
            volumes += (volumes.empty() ? "" : "; ") + std::string("the volume of the ") + volume.what + " (" + utf8_string(volume.path) +
                ") has " + format_free_space_bytes(*volume.available) + " free";
        }
        return std::string(what) + " refused: below the free-space floor -- " + volumes + ", the floor is " +
            format_free_space_bytes(status.floor_bytes) + " (free_space_floor_bytes). New build/test jobs and worktree launches are " +
            "refused until free space is back at or above the floor; the reclaim tick runs now and removes only what a switched-on " +
            "reclaim kind allows (census.json `reclaim`). Not affected: the database, its WAL, backups, running jobs, cancel, status " +
            "and wait.";
    }

    std::optional<std::string> refuse_new_work_below_free_space_floor(std::string_view what, const std::string& database_path)
    {
        if (resolve_free_space_floor_bytes().bytes == 0)
        {
            return std::nullopt; // the floor is off: no probe at all
        }
        return free_space_floor_refusal(what, read_free_space_floor(database_path));
    }

    std::string format_free_space_floor_line(const FreeSpaceFloorStatus& status)
    {
        std::string line = std::string("free-space-floor: ") + (status.below ? "below" : (status.unknown ? "unknown" : "above")) +
            " floor=" + std::to_string(status.floor_bytes);
        for (const FreeSpaceVolume& volume : status.volumes)
        {
            line += " " + volume.what + "=" + utf8_string(volume.path) + " free=" +
                (volume.available ? std::to_string(*volume.available) : std::string("unknown")) + (volume.below ? "(below)" : "");
        }
        if (status.below)
        {
            line += " deficit=" + std::to_string(status.deficit_bytes);
        }
        return line;
    }

    FreeSpaceFloorMonitor::Transition FreeSpaceFloorMonitor::observe(const FreeSpaceFloorStatus& status, std::chrono::system_clock::time_point now)
    {
        bool any_known = false;
        for (const FreeSpaceVolume& volume : status.volumes)
        {
            any_known = any_known || volume.available.has_value();
        }
        if (!any_known)
        {
            return Transition::None; // nothing could be read: keep the previous state
        }
        if (status.below && !below_)
        {
            below_ = true;
            breach_since_ = now;
            ++breaches_;
            return Transition::Breached;
        }
        if (!status.below && below_)
        {
            below_ = false;
            breach_since_.reset();
            return Transition::Recovered;
        }
        return Transition::None;
    }

    std::string_view free_space_floor_transition_name(FreeSpaceFloorMonitor::Transition transition) noexcept
    {
        switch (transition)
        {
        case FreeSpaceFloorMonitor::Transition::None: return "none";
        case FreeSpaceFloorMonitor::Transition::Breached: return "breached";
        case FreeSpaceFloorMonitor::Transition::Recovered: return "recovered";
        }
        return "none";
    }

    std::string free_space_floor_notice_key(std::chrono::system_clock::time_point breach_since, std::uint64_t breach_ordinal)
    {
        return "free-space-floor:" + format_system_time_utc(breach_since) + "#" + std::to_string(breach_ordinal);
    }

    std::string free_space_floor_notice_text(const FreeSpaceFloorStatus& status, std::string_view reclaim_summary)
    {
        std::string volumes;
        for (const FreeSpaceVolume& volume : status.volumes)
        {
            volumes += "\n- " + volume.what + " (" + utf8_string(volume.path) + "): " +
                (volume.available ? format_free_space_bytes(*volume.available) : std::string("could not be read")) + " free" +
                (volume.below ? " -- BELOW the floor" : "");
        }
        return "Free space is below the floor of " + format_free_space_bytes(status.floor_bytes) + "." + volumes +
            "\n\nUntil it is back at or above the floor, Kaarne refuses new build/test jobs and worktree launches (the database, its "
            "WAL, backups and running work are not affected). The reclaim tick ran at once: " +
            std::string(reclaim_summary) +
            "\nOnly kinds you switched on are removed (reclaim_<kind>_enabled in config.json); census.json `reclaim.budget` lists "
            "what would go, in eviction order.";
    }
} // namespace kaarne::Orchestrator
