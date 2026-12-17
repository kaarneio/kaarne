// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <istream>
#include <optional>
#include <ostream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/ModelHost/MarksFolder.hpp"
#include "kaarne/ModelHost/StoreLink.hpp"

// `kaarne model-host pull <link>` downloads a model into the device's one store THROUGH THE DEVICE'S OWN MANAGED OLLAMA
// (Kaarne has no TLS; Ollama's /api/pull speaks it and writes Ollama's layout into OLLAMA_MODELS = modelStore):
//
//   1. the link is parsed (StoreLink); a direct .gguf URL is refused; `--yes` is refused ("a
//      yes typed on that device"); a stdin that is not a terminal is refused ("a yes must be typed on this device").
//   2. the managed Ollama: a model-host.json entry of kind ollama whose status reads `ready`; none -> refused with the
//      remedy. Its modelStore is where the bytes land.
//   3. RESOLVE = POST /api/pull {model, stream:true}, read lines until the first one carrying `total`, then CANCEL the
//      request (Ollama keeps its `-partial` file and resumes from it later). That line gives the size.
//   4. the resolve card: link, name, size, store, free bytes, fit verdict (the fit estimate over the weights, or
//      "unknown"); the disk check: free < total x 1.05 -> refused, naming both numbers.
//   5. THE GATE: one line read from the terminal; only the literal `yes` continues. Anything else downloads nothing.
//   6. the disk check again, then POST /api/pull again (Ollama resumes); every progress line goes to the downloads file
//      (<KAARNE_HOME>/model-host-downloads.json, which the model host merges into its status as downloads[]); a transport
//      error reconnects at most PullLimits::max_reconnects times with backoff; the process stop token cancels.
//   7. on Ollama's `success`: the manifest is found in the store, EVERY blob it names is hashed (streaming sha256) and
//      compared with its digest -- a mismatch renames that blob to `<blob>.bad`, writes no card, and the downloads file
//      records the error; then the GGUF header of the model layer is read and the Kaarne card <name>__<tag>.json
//      written to the marks folder (MarksFolder.hpp: <store>/kaarne; an older folder under <store> is neither read nor moved)
//      -- it round-trips the store index's parse_card.
//
// A request from a Kaarne server (the model_pull host command) is PARKED, not downloaded: park_pending_download writes
// {id, link, requestedBy, requestedAt} to <KAARNE_HOME>/model-host-pending.json (the link must pass the link grammar, so
// it carries no user-info and no query: no token can ride in it; nothing else is stored). The model host lists it in its
// status as pendingDownloads[]; `kaarne model-host pull --confirm <id>` on the device runs the same gate for it (a typed
// yes takes it off the list; anything else leaves it parked); `--deny <id>` drops it.
//
// `kaarne model-host serve <name> --kind ollama|llama-server --port P --context-tokens N [--runtime JSON] [--as S]`
// adds a server entry to model-host.json for a READY model of the store index (ollama: the store ref; llama-server: the
// model blob's path) -- the whole new file must pass parse_host_config before it is written. Nothing is downloaded.
//
// `kaarne model-host rm <name>` / `rm --cancel <name>` / `rm --list`: the deletion MARK (DeletionReaper.hpp).
//
// Nothing here reads or prints a token.
namespace kaarne::ModelHost
{
    inline constexpr std::string_view kPendingFileName = "model-host-pending.json";
    inline constexpr std::string_view kDownloadsFileName = "model-host-downloads.json";

    // ---- pending downloads (a Kaarne server's request, waiting for a yes on the device) --------------------------------

    struct PendingDownload
    {
        std::string id;           // "pd_<16 hex>"
        std::string link;         // as requested (it passed parse_store_link)
        std::string requested_by; // free text, <= 128 bytes, no control characters
        std::string requested_at; // UTC text
    };

    // Parks a request. Refused: a link the grammar refuses, a direct URL, a bad requestedBy.
    [[nodiscard]] std::expected<PendingDownload, std::string> park_pending_download(const std::filesystem::path& home, std::string_view link,
        std::string_view requested_by, std::string_view requested_at);
    // An absent file is an empty list.
    [[nodiscard]] std::expected<std::vector<PendingDownload>, std::string> read_pending_downloads(const std::filesystem::path& home);
    // Removes and returns the entry with that id (nullopt: none had it).
    [[nodiscard]] std::expected<std::optional<PendingDownload>, std::string> take_pending_download(const std::filesystem::path& home, std::string_view id);
    // The status file's pendingDownloads[] entry: {id, link, name, sizeBytes: null, requestedBy, requestedAt}.
    [[nodiscard]] nlohmann::json to_status_json(const PendingDownload& pending);

    // ---- the downloads file (progress of the pulls run on this device) -------------------------------------------------

    struct DownloadRecord
    {
        std::string link;
        std::string name;
        std::string pull_ref;
        std::string state;  // resolving | waiting_yes | downloading | verifying | done | failed | declined | cancelled | refused
        std::string status; // Ollama's last status text
        std::optional<std::uint64_t> completed;
        std::optional<std::uint64_t> total;
        std::string digest;
        std::string error;
        std::string pending_id; // the parked request it answers, if any
        std::string started_at;
        std::string updated_at;
        long long pid = 0;               // the `kaarne model-host pull` process
        unsigned long long start_token = 0;
    };
    [[nodiscard]] nlohmann::json to_json(const DownloadRecord& record);
    // Replaces the record with the same link (newest 20 kept). false = not written.
    bool upsert_download_record(const std::filesystem::path& home, const DownloadRecord& record);
    [[nodiscard]] std::vector<DownloadRecord> read_download_records(const std::filesystem::path& home);
    // The status file's downloads[]: an in-flight state whose process is gone reads "interrupted".
    [[nodiscard]] nlohmann::json downloads_status_json(const std::vector<DownloadRecord>& records);

    // ---- the /api/pull stream ------------------------------------------------------------------------------------------

    struct PullProgress
    {
        std::string status;
        std::string digest;
        std::optional<std::uint64_t> total;
        std::optional<std::uint64_t> completed;
    };

    // One NDJSON line. An {"error": ...} line is returned as the error.
    [[nodiscard]] std::expected<PullProgress, std::string> parse_pull_line(std::string_view line);

    struct PullLimits
    {
        std::chrono::milliseconds connect_timeout{5000};
        std::chrono::milliseconds resolve_read_timeout{60000}; // the resolve waits at most this long for a line
        std::chrono::milliseconds read_timeout{600000};        // Ollama can verify a large blob for minutes between lines
        int max_reconnects = 3;                                // transport errors tolerated during one download
        std::chrono::milliseconds backoff_initial{2000};       // doubled per reconnect
        std::size_t max_line_bytes = 64 * 1024;
    };

    class PullSession
    {
    public:
        using SleepFn = std::function<void(std::chrono::milliseconds)>;

        // `sleep` empty = Orchestrator::Clock::sleep.
        PullSession(std::string base_url, std::string pull_ref, PullLimits limits = {}, SleepFn sleep = {});

        // Step 3: the first line with `total`, then the request is cancelled.
        [[nodiscard]] std::expected<PullProgress, std::string> resolve(std::stop_token stop);

        // Step 6: until Ollama says `success`. `on_progress` sees every line.
        [[nodiscard]] std::expected<void, std::string> download(std::stop_token stop, const std::function<void(const PullProgress&)>& on_progress);

        [[nodiscard]] int requests_made() const { return requests_; }

    private:
        enum class Outcome
        {
            stopped_by_handler, // the handler asked to stop (resolve's pause)
            success,
            ollama_error,
            transport_error,
            cancelled,
        };
        struct RequestResult
        {
            Outcome outcome = Outcome::transport_error;
            std::string error;
        };
        [[nodiscard]] RequestResult request(std::stop_token stop, std::chrono::milliseconds read_timeout,
            const std::function<bool(const PullProgress&)>& on_line);

        std::string base_url_;
        std::string pull_ref_;
        PullLimits limits_;
        SleepFn sleep_;
        int requests_ = 0;
    };

    // ---- after success: verify + card ------------------------------------------------------------------------------------

    struct FinishedPull
    {
        std::string ref;        // the store ref (`qwen3:8b`)
        std::string blob;       // the model layer's blob name
        std::uint64_t size_bytes = 0;
        std::filesystem::path card_path;
        std::string header_note; // set when the GGUF header could not be read (the card then has no quant/maxContext)
    };

    // Step 7. `added_by` is the card's addedBy text.
    [[nodiscard]] std::expected<FinishedPull, std::string> finish_pull(const std::filesystem::path& store, const ParsedLink& link,
        std::string_view added_by, std::string_view added_at, std::stop_token stop = {});

    // Streaming sha256 (hex) of a file. nullopt = unreadable (or stopped).
    [[nodiscard]] std::optional<std::string> sha256_file(const std::filesystem::path& path, std::stop_token stop = {});

    // ---- the CLI verbs ---------------------------------------------------------------------------------------------------

    struct PullCliEnv
    {
        std::filesystem::path home;                // KAARNE_HOME
        std::istream* in = nullptr;                // where the typed yes comes from
        bool in_is_terminal = false;               // Platform::stdin_is_terminal() in production
        std::stop_token stop;                      // Ctrl+C / SIGTERM
        PullLimits limits;
        PullSession::SleepFn sleep;                  // empty = Clock::sleep
        // Free bytes of the store's volume; empty = std::filesystem::space(...).available; nullopt = unknown (refused).
        std::function<std::optional<std::uint64_t>(const std::filesystem::path&)> free_bytes;
        // The fit verdict line for a download of `size_bytes`; empty = the fit estimate over the weights.
        std::function<std::string(std::uint64_t size_bytes, const HostConfig& config)> fit_verdict;
        std::string device_name;                   // the card's "yes typed on <device>"; empty = the host name
        std::function<std::string()> now_text;     // UTC text; empty = now
        std::chrono::milliseconds progress_write_interval{1000}; // downloads-file throttle (Clock seam)
    };

    // `kaarne model-host pull <link> | --confirm <id> | --deny <id>`. Exit: 0 downloaded / denied, 1 refused or failed,
    // 2 usage (incl. --yes, a refused link, a stdin that is not a terminal), 3 nothing to confirm/deny.
    [[nodiscard]] int run_pull_cli(const std::vector<std::string>& args, PullCliEnv& env, std::ostream& out, std::ostream& err);

    struct StoreCliEnv
    {
        std::filesystem::path home;
        std::optional<std::string> env_model_store; // KAARNE_MODEL_STORE
        std::function<std::chrono::system_clock::time_point()> now; // empty = system_clock::now
        std::string device_name;                    // empty = the host name
        // Test seam for the marks folder (MarksFolder.hpp): the named race points `rm` passes through (empty = none).
        MarksRaceHook marks_race;
    };

    // `kaarne model-host serve ...`. Exit 0 added, 1 refused, 2 usage.
    [[nodiscard]] int run_serve_cli(const std::vector<std::string>& args, const StoreCliEnv& env, std::ostream& out, std::ostream& err);
    // `kaarne model-host rm <name> | --cancel <name> | --list`. Exit 0 done, 1 refused, 2 usage, 3 no such mark.
    [[nodiscard]] int run_rm_cli(const std::vector<std::string>& args, const StoreCliEnv& env, std::ostream& out, std::ostream& err);

    // Production entries (Host.cpp): this process's KAARNE_HOME, stdin, environment and stop token.
    [[nodiscard]] int run_pull(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);
    [[nodiscard]] int run_serve(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);
    [[nodiscard]] int run_rm(const std::vector<std::string>& args, std::ostream& out, std::ostream& err);

    // The host's status extras + reaper, wired by Host.cpp (one object, owner thread only): refresh() at most every
    // `interval` rebuilds {pendingDownloads, downloads, markedForDeletion} from the files; text() returns the cache.
    class StoreActivity
    {
    public:
        struct Options
        {
            std::filesystem::path home;
            std::function<std::optional<std::filesystem::path>()> store;
            std::chrono::milliseconds interval{2000};
        };
        explicit StoreActivity(Options options);
        void refresh();
        [[nodiscard]] const std::string& text() const { return text_; }

    private:
        Options options_;
        std::optional<std::chrono::steady_clock::time_point> last_;
        std::string text_;
    };
} // namespace kaarne::ModelHost
