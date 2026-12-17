// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/ModelHost/MarksFolder.hpp"
#include "kaarne/ModelHost/Store.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp"

// REMOVAL = MARK FOR DELETION.
//
// `kaarne model-host rm <name>` deletes nothing: it writes a mark beside the model's Kaarne card,
//
//     <store>/kaarne/<name>__<tag>.delete-mark.json   {"schema": 1, "name": <ref>, "markedAt": <UTC>, "markedBy": <text>}
//
// (the marks folder: MarksFolder.hpp -- <store>/kaarne only; the older folder under <store>, where an older binary wrote them, is not
// read, and a pass never touches it)
// (a file of its own, so the card parser is untouched; reversible with `rm --cancel`, so no typed yes). The model
// host -- the one process on the device that holds the store -- runs a DeletionReaper step from its tick: a mark at
// least kReapAfterHours old is cleared by
//   1. re-checking model-host.json at that moment: a server entry that names the model now DROPS the mark (logged) and
//      deletes nothing; a model-host.json that does not parse deletes nothing (the mark stays, logged);
//   2. deleting the manifest, then only the blobs no OTHER manifest references (every manifest in the store is read; one
//      that cannot be read proves nothing, so nothing is deleted), then the card, then the mark.
// Any failure leaves the mark (and logs), so the next step tries again. Every path deleted is checked to resolve inside
// the store first; a mark whose name does not map to its own file name is refused. Nothing outside <store> is touched.
//
// Clock seams: the age of a mark is judged against a system_clock time passed in (wall-clock text in the mark); the
// step's own pacing uses Orchestrator::Clock (steady, FakeClock in tests).
namespace kaarne::ModelHost
{
    inline constexpr int kReapAfterHours = 24;
    inline constexpr std::string_view kDeleteMarkSuffix = ".delete-mark.json";

    // "2026-10-26T12:00:00Z" <-> time_point (seconds; UTC). nullopt = not that exact shape.
    [[nodiscard]] std::optional<std::chrono::system_clock::time_point> parse_utc_text(std::string_view text);
    [[nodiscard]] std::string format_utc_text(std::chrono::system_clock::time_point at);

    // The store ref a pull lands under: `qwen3` -> `qwen3:latest`, `hf.co/u/r` -> `hf.co/u/r:latest`, a ref with a tag
    // unchanged.
    [[nodiscard]] std::string expected_store_ref(std::string_view pull_ref);

    // The Kaarne card's file stem for a store ref, the S-1 lookup rule (Store.hpp): `qwen3:8b` -> `qwen3__8b`,
    // `user/m:t` -> `m__t`, `hf.co/u/Repo:Q4_K_M` -> `Repo__Q4_K_M`. nullopt = no tag, or a character outside
    // A-Z a-z 0-9 . _ - (a stem that could leave the marks folder is never produced).
    [[nodiscard]] std::optional<std::string> card_stem_for_ref(std::string_view ref);

    struct DeleteMark
    {
        std::string name;      // the model's store ref
        std::string marked_at; // UTC text
        std::string marked_by;
        std::string file;      // the mark's file name (inside `dir`)
        std::filesystem::path dir; // the marks folder it was read from (<store>/kaarne); set by list_delete_marks
    };

    // Strict: schema 1, the three string fields, nothing else.
    [[nodiscard]] std::expected<DeleteMark, std::string> parse_delete_mark(std::string_view json_text);
    [[nodiscard]] std::string delete_mark_json(const DeleteMark& mark);

    struct MarkProblem
    {
        std::string file;
        std::string error;
    };
    struct MarkList
    {
        std::vector<DeleteMark> marks; // sorted by file
        std::vector<MarkProblem> problems;
    };
    // Every *.delete-mark.json in the marks folder <store>/kaarne. Never writes. A mark that is only in the old folder
    // the older folder under <store> is not listed (MarksFolder.hpp, THE OLD FOLDER).
    [[nodiscard]] MarkList list_delete_marks(const std::filesystem::path& store, const MarksRaceHook& race = {});

    // Removing a listed mark, from the folder it was listed in. The outcome is MarksFolder.hpp's MarkRemoval (removed / gone / failed); the removal is remove_marks_file.
    // `inside_store` = the reaper's containment check (path_inside_store) on every path it removes; rm --cancel removes
    // the mark where it is.
    [[nodiscard]] MarkRemoval remove_mark(const std::filesystem::path& store, const DeleteMark& mark, bool inside_store, std::string& error);

    // [{name, markedAt, deleteAt, markedBy}] for the status file (deleteAt = markedAt + 24 h; null when markedAt
    // does not parse). One row per model name: the first mark listed wins.
    [[nodiscard]] nlohmann::json marked_for_deletion_json(const MarkList& marks);

    // Does this server entry name this store model? The safe side: the ref (with or without ":latest"), `store:<ref>`,
    // the blob path (ASCII case-insensitive) or the blob's sha256 name anywhere in `model`.
    [[nodiscard]] bool entry_names_model(const ServerEntry& entry, const StoreModel& model);
    // The names of the entries that name it.
    [[nodiscard]] std::vector<std::string> servers_naming(const HostConfig& config, const StoreModel& model);

    // The digests one manifest names (config + every layer), as blob file names `sha256-<hex>`.
    [[nodiscard]] std::expected<std::vector<std::string>, std::string> manifest_blobs(const std::filesystem::path& manifest);

    // True when `path` resolves (weakly_canonical) to a place inside `store` (not the store itself).
    [[nodiscard]] bool path_inside_store(const std::filesystem::path& store, const std::filesystem::path& path);

    struct ReapResult
    {
        std::vector<std::string> deleted;   // refs whose bytes were removed
        std::vector<std::string> dropped;   // refs whose mark was dropped because a server entry names them now
        std::vector<std::string> log;       // one line per action or failure
    };

    // One pass over the store's marks. `config_text`: model-host.json's content (nullopt = no file: nothing names any
    // model). Marks younger than kReapAfterHours at `now` are left alone.
    // Each due mark is RE-READ right before the first thing is deleted (it must still be there, naming the same model
    // with the same markedAt); a mark that is gone or changed
    // deletes nothing. "removed" / "dropped" are reported only when a mark file was removed; a mark another process
    // removed meanwhile is reported as already gone.
    [[nodiscard]] ReapResult reap_store(const std::filesystem::path& store, const std::optional<std::string>& config_text,
        std::chrono::system_clock::time_point now, const MarksRaceHook& race = {});

    struct DeletionReaperOptions
    {
        std::function<std::optional<std::filesystem::path>()> store; // the store in force (resolve_model_store)
        std::filesystem::path config_path;                            // model-host.json
        std::function<std::chrono::system_clock::time_point()> now;   // empty = system_clock::now
        std::chrono::milliseconds interval{60000};                    // at most one pass per interval (Clock seam)
        std::function<void(const std::string&)> log;                  // empty = silent
    };

    // The tick-paced wrapper the host's TickHook calls.
    class DeletionReaper
    {
    public:
        explicit DeletionReaper(DeletionReaperOptions options);
        // A pass when the interval has passed since the last one (the first call always passes). Returns the pass's
        // result, nullopt when it was not due or no store is configured.
        std::optional<ReapResult> tick();

    private:
        DeletionReaperOptions options_;
        std::optional<Orchestrator::Clock::TimePoint> last_;
    };
} // namespace kaarne::ModelHost
