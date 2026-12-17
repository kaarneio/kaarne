// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/ModelHost/Pull.hpp"

#include "kaarne/Brand.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/ModelHost/DeletionReaper.hpp"
#include "kaarne/ModelHost/Fit.hpp"
#include "kaarne/ModelHost/Gguf.hpp"
#include "kaarne/ModelHost/MarksFolder.hpp"
#include "kaarne/ModelHost/Store.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/SystemInfo.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Utf8Path.hpp"

// Same MSVC /W4 C4127 workaround as every other httplib.h consumer in this codebase (OllamaAdmin.cpp, ModelHostClient.cpp).
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iterator>
#include <random>
#include <set>
#include <sstream>
#include <system_error>

// See Pull.hpp.
namespace kaarne::ModelHost
{
    namespace
    {
        namespace fs = std::filesystem;

        // A command a person is told to type is the brand command name (Brand::brand_command, Brand.hpp).
        using Brand::brand_command;
        using Json = nlohmann::json;

        constexpr std::size_t kMaxDownloadRecords = 20;
        constexpr std::size_t kMaxRequestedByBytes = 128;
        constexpr std::uintmax_t kStateFileCap = 1u << 20;
        constexpr int kDiskMarginPercent = 5;

        [[nodiscard]] std::optional<std::string> read_file(const fs::path& path, std::uintmax_t cap = kStateFileCap)
        {
            std::error_code ec;
            const auto size = fs::file_size(path, ec);
            if (ec || size > cap)
            {
                return std::nullopt;
            }
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        [[nodiscard]] std::string trim(std::string_view text)
        {
            const auto first = text.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos)
            {
                return {};
            }
            const auto last = text.find_last_not_of(" \t\r\n");
            return std::string(text.substr(first, last - first + 1));
        }

        // A string field, or "" when absent or not a string (nlohmann's value() throws on a wrong type).
        [[nodiscard]] std::string string_at(const Json& object, const char* key)
        {
            if (!object.is_object())
            {
                return {};
            }
            const auto it = object.find(key);
            return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
        }

        [[nodiscard]] bool has_control_char(std::string_view text)
        {
            return std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
        }

        // A mkdir lock beside a state file: the model host's control client (S-3) parks while a CLI takes, and two pulls
        // may update the downloads file. Bounded (Clock seam); a lock left by a dead process is broken after 30 s.
        class DirLock
        {
        public:
            explicit DirLock(fs::path dir) : dir_(std::move(dir))
            {
                for (int attempt = 0; attempt < 200; ++attempt)
                {
                    std::error_code ec;
                    if (fs::create_directory(dir_, ec))
                    {
                        held_ = true;
                        return;
                    }
                    const auto written = fs::last_write_time(dir_, ec);
                    if (!ec && fs::file_time_type::clock::now() - written > std::chrono::seconds{30})
                    {
                        fs::remove(dir_, ec); // stale: its holder is gone
                        continue;
                    }
                    Orchestrator::Clock::sleep(std::chrono::milliseconds{25});
                }
            }
            ~DirLock()
            {
                if (held_)
                {
                    std::error_code ec;
                    fs::remove(dir_, ec);
                }
            }
            DirLock(const DirLock&) = delete;
            DirLock& operator=(const DirLock&) = delete;
            [[nodiscard]] bool held() const { return held_; }

        private:
            fs::path dir_;
            bool held_ = false;
        };

        [[nodiscard]] fs::path lock_dir_for(const fs::path& file)
        {
            return fs::path(file).concat(".lock");
        }

        [[nodiscard]] std::string random_hex(std::size_t chars)
        {
            static constexpr char kHex[] = "0123456789abcdef";
            std::random_device device;
            std::string out;
            while (out.size() < chars)
            {
                const unsigned value = device();
                for (int shift = 0; shift < 32 && out.size() < chars; shift += 4)
                {
                    out.push_back(kHex[(value >> shift) & 0xF]);
                }
            }
            return out;
        }

        [[nodiscard]] Json optional_json(const std::optional<std::uint64_t>& value)
        {
            return value ? Json(*value) : Json(nullptr);
        }

        // ---- the pending file ----------------------------------------------------------------------------------------

        [[nodiscard]] std::expected<std::vector<PendingDownload>, std::string> parse_pending(const std::string& text, const fs::path& path)
        {
            const Json doc = Json::parse(text, nullptr, false);
            const auto list = doc.is_object() ? doc.find("pending") : doc.end();
            if (!doc.is_object() || list == doc.end() || !list->is_array())
            {
                return std::unexpected(utf8_string(path) + " is not {\"pending\": [...]}");
            }
            std::vector<PendingDownload> out;
            for (const auto& item : *list)
            {
                if (!item.is_object())
                {
                    continue;
                }
                PendingDownload pending;
                pending.id = string_at(item, "id");
                pending.link = string_at(item, "link");
                pending.requested_by = string_at(item, "requestedBy");
                pending.requested_at = string_at(item, "requestedAt");
                if (!pending.id.empty() && !pending.link.empty())
                {
                    out.push_back(std::move(pending));
                }
            }
            return out;
        }

        // Exactly these four keys: the file never holds anything else (no token can ride in a link the grammar took).
        [[nodiscard]] bool write_pending(const fs::path& path, const std::vector<PendingDownload>& list)
        {
            Json items = Json::array();
            for (const auto& pending : list)
            {
                items.push_back(Json{{"id", pending.id}, {"link", pending.link}, {"requestedBy", pending.requested_by}, {"requestedAt", pending.requested_at}});
            }
            return write_text_atomically(path, Json{{"pending", std::move(items)}}.dump(2) + "\n");
        }

        // ---- the downloads file --------------------------------------------------------------------------------------

        [[nodiscard]] DownloadRecord record_from_json(const Json& item)
        {
            DownloadRecord record;
            record.link = string_at(item, "link");
            record.name = string_at(item, "name");
            record.pull_ref = string_at(item, "pullRef");
            record.state = string_at(item, "state");
            record.status = string_at(item, "status");
            if (const auto it = item.find("completed"); it != item.end() && it->is_number_unsigned())
            {
                record.completed = it->get<std::uint64_t>();
            }
            if (const auto it = item.find("total"); it != item.end() && it->is_number_unsigned())
            {
                record.total = it->get<std::uint64_t>();
            }
            record.digest = string_at(item, "digest");
            record.error = string_at(item, "error");
            record.pending_id = string_at(item, "pendingId");
            record.started_at = string_at(item, "startedAt");
            record.updated_at = string_at(item, "updatedAt");
            if (const auto it = item.find("pid"); it != item.end() && it->is_number_integer())
            {
                record.pid = it->get<long long>();
            }
            if (const auto it = item.find("startToken"); it != item.end() && it->is_number_unsigned())
            {
                record.start_token = it->get<unsigned long long>();
            }
            return record;
        }

        [[nodiscard]] bool in_flight(std::string_view state)
        {
            return state == "resolving" || state == "waiting_yes" || state == "downloading" || state == "verifying";
        }

        // ---- the CLI helpers -----------------------------------------------------------------------------------------

        struct ManagedOllama
        {
            std::string server;   // the entry's name
            std::string base_url; // http://127.0.0.1:<port>
            fs::path store;       // where its OLLAMA_MODELS points
            HostConfig config;
        };

        // The host's own ollama entry, ready, with a store. Every refusal names the remedy.
        [[nodiscard]] std::expected<ManagedOllama, std::string> find_managed_ollama(const fs::path& home)
        {
            const fs::path config_path = home / kConfigFileName;
            const auto text = read_file(config_path);
            if (!text)
            {
                return std::unexpected("no " + utf8_string(config_path)
                    + ": the pull goes through the model host's own Ollama -- add one with `" + brand_command("setup --role model-host --model-kind ollama") + "`, "
                      "then `" + brand_command("model-host run --detach") + "`");
            }
            auto config = parse_host_config(*text);
            if (!config)
            {
                return std::unexpected(utf8_string(config_path) + " does not parse (" + config.error() + "); fix it first");
            }
            std::vector<const ServerEntry*> ollamas;
            for (const auto& entry : config->servers)
            {
                if (entry.desired.kind == ServerKind::ollama)
                {
                    ollamas.push_back(&entry);
                }
            }
            if (ollamas.empty())
            {
                return std::unexpected("model-host.json has no ollama server entry: the pull goes through the model host's own Ollama -- add one "
                                       "with `" + brand_command("setup --role model-host --model-kind ollama") + "`, then `" + brand_command("model-host run --detach") + "`");
            }
            const fs::path status_path = home / kStatusFileName;
            const auto status_text = read_file(status_path, 1u << 22);
            const Json status = status_text ? Json::parse(*status_text, nullptr, false) : Json();
            const bool host_running = status.is_object() && string_at(status, "state") == "running";
            std::string states;
            for (const ServerEntry* entry : ollamas)
            {
                std::string state = "unknown";
                if (host_running && status.contains("servers") && status["servers"].is_array())
                {
                    for (const auto& server : status["servers"])
                    {
                        if (server.is_object() && string_at(server, "name") == entry->name)
                        {
                            state = (string_at(server, "state").empty() ? std::string("unknown") : string_at(server, "state"));
                        }
                    }
                }
                if (state == "ready")
                {
                    const std::string store = entry->desired.model_store.empty() ? config->model_store : entry->desired.model_store;
                    if (store.empty())
                    {
                        return std::unexpected("the Ollama entry \"" + entry->name
                            + "\" has no model store: set \"modelStore\" in model-host.json (the pull lands there, OLLAMA_MODELS) and let the "
                              "model host restart it");
                    }
                    return ManagedOllama{entry->name, "http://" + probe_host_for_bind(entry->desired.bind) + ":" + std::to_string(entry->desired.port),
                        path_from_utf8(store), std::move(*config)};
                }
                states += (states.empty() ? "" : ", ") + entry->name + " " + state;
            }
            return std::unexpected("no Ollama entry is ready (" + states + (host_running ? "" : "; the model host is not running")
                + "): start the model host with `" + brand_command("model-host run --detach") + "` and wait for `" + brand_command("model-host status") + "` to show it ready");
        }

        [[nodiscard]] std::uint64_t needed_bytes(std::uint64_t total)
        {
            return total + (total * kDiskMarginPercent + 99) / 100;
        }

        [[nodiscard]] std::string default_fit_verdict(std::uint64_t size_bytes, const HostConfig& config, const fs::path& home)
        {
            if (!config.ram_budget_gb)
            {
                return "unknown (no device.ramBudgetGb in model-host.json)";
            }
            std::uint64_t vram = 0;
            if (const auto text = read_file(home / kStatusFileName, 1u << 22))
            {
                const Json status = Json::parse(*text, nullptr, false);
                const Json* gpus = status.is_object() && status.contains("device") && status["device"].is_object() && status["device"].contains("gpu")
                    ? &status["device"]["gpu"]
                    : nullptr;
                if (gpus && gpus->is_array())
                {
                    for (const auto& gpu : *gpus)
                    {
                        if (gpu.is_object() && gpu.contains("vramTotalBytes") && gpu["vramTotalBytes"].is_number_unsigned())
                        {
                            vram += gpu["vramTotalBytes"].get<std::uint64_t>();
                        }
                    }
                }
            }
            constexpr std::int64_t kAssumedContext = 8192;
            const std::uint64_t budget = static_cast<std::uint64_t>(*config.ram_budget_gb) * kBytesPerGb;
            const FitResult fit = estimate(size_bytes, kAssumedLayerCount, kAssumedContext, 1, KvCacheType::f16, vram, budget);
            const std::string basis = " (weights " + format_gb(size_bytes) + " + KV at " + std::to_string(kAssumedContext) + " tokens, VRAM "
                + format_gb(vram) + " + RAM budget " + std::to_string(*config.ram_budget_gb) + " GB; an estimate)";
            return (fit.fits.value_or(false) ? "fits" : "over by " + format_gb(fit.over_by)) + basis;
        }

        [[nodiscard]] std::string origin_kind_text(LinkKind kind)
        {
            return kind == LinkKind::ollama_library ? "ollama-library" : kind == LinkKind::url ? "url" : "hf-repo";
        }

        [[nodiscard]] bool is_yes_flag(std::string_view arg)
        {
            return arg == "--yes" || arg == "-y" || arg.starts_with("--yes=");
        }

        // The model a CLI word names: the store ref, the ref with ":latest" added, or the card's name.
        [[nodiscard]] const StoreModel* find_store_model(const StoreIndex& index, std::string_view word)
        {
            const std::string with_tag = expected_store_ref(word);
            for (const auto& model : index.models)
            {
                if (model.ref == word || model.ref == with_tag)
                {
                    return &model;
                }
            }
            for (const auto& model : index.models)
            {
                if (model.name == word)
                {
                    return &model;
                }
            }
            return nullptr;
        }

        [[nodiscard]] std::optional<fs::path> resolve_store_for(const StoreCliEnv& env)
        {
            return resolve_model_store(StoreSources{env.env_model_store, env.home / kConfigFileName, env.home / "config.json"});
        }

        [[nodiscard]] std::string device_or_host(const std::string& device_name)
        {
            if (!device_name.empty())
            {
                return device_name;
            }
            const std::string host = Platform::host_name();
            return host.empty() ? std::string("this device") : host;
        }
    } // namespace

    // ---- pending downloads -----------------------------------------------------------------------------------------------

    std::expected<PendingDownload, std::string> park_pending_download(const fs::path& home, std::string_view link, std::string_view requested_by,
        std::string_view requested_at)
    {
        const auto parsed = parse_store_link(link);
        if (!parsed)
        {
            return std::unexpected("refused link: " + parsed.error());
        }
        if (parsed->direct_url)
        {
            return std::unexpected(std::string("a direct .gguf URL cannot be downloaded in v1 (Ollama is the only downloader)"));
        }
        if (requested_by.empty() || requested_by.size() > kMaxRequestedByBytes || has_control_char(requested_by))
        {
            return std::unexpected("requestedBy must be 1.." + std::to_string(kMaxRequestedByBytes) + " bytes with no control characters");
        }
        const fs::path path = home / kPendingFileName;
        DirLock lock(lock_dir_for(path));
        if (!lock.held())
        {
            return std::unexpected("cannot lock " + utf8_string(path));
        }
        std::vector<PendingDownload> list;
        if (const auto text = read_file(path))
        {
            auto existing = parse_pending(*text, path);
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            list = std::move(*existing);
        }
        PendingDownload pending{"pd_" + random_hex(16), std::string(link), std::string(requested_by), std::string(requested_at)};
        list.push_back(pending);
        if (!write_pending(path, list))
        {
            return std::unexpected("cannot write " + utf8_string(path));
        }
        return pending;
    }

    std::expected<std::vector<PendingDownload>, std::string> read_pending_downloads(const fs::path& home)
    {
        const fs::path path = home / kPendingFileName;
        std::error_code ec;
        if (!fs::exists(path, ec))
        {
            return std::vector<PendingDownload>{};
        }
        const auto text = read_file(path);
        if (!text)
        {
            return std::unexpected("cannot read " + utf8_string(path));
        }
        return parse_pending(*text, path);
    }

    std::expected<std::optional<PendingDownload>, std::string> take_pending_download(const fs::path& home, std::string_view id)
    {
        const fs::path path = home / kPendingFileName;
        DirLock lock(lock_dir_for(path));
        if (!lock.held())
        {
            return std::unexpected("cannot lock " + utf8_string(path));
        }
        auto list = read_pending_downloads(home);
        if (!list)
        {
            return std::unexpected(list.error());
        }
        const auto it = std::find_if(list->begin(), list->end(), [&](const PendingDownload& p) { return p.id == id; });
        if (it == list->end())
        {
            return std::optional<PendingDownload>{};
        }
        PendingDownload taken = *it;
        list->erase(it);
        if (!write_pending(path, *list))
        {
            return std::unexpected("cannot write " + utf8_string(path));
        }
        return std::optional<PendingDownload>{std::move(taken)};
    }

    Json to_status_json(const PendingDownload& pending)
    {
        const auto parsed = parse_store_link(pending.link);
        return Json{{"id", pending.id}, {"link", pending.link}, {"name", parsed ? Json(parsed->name) : Json(nullptr)}, {"sizeBytes", nullptr},
            {"requestedBy", pending.requested_by}, {"requestedAt", pending.requested_at}};
    }

    // ---- the downloads file ----------------------------------------------------------------------------------------------

    Json to_json(const DownloadRecord& record)
    {
        return Json{{"link", record.link}, {"name", record.name}, {"pullRef", record.pull_ref}, {"state", record.state}, {"status", record.status},
            {"completed", optional_json(record.completed)}, {"total", optional_json(record.total)}, {"digest", record.digest},
            {"error", record.error}, {"pendingId", record.pending_id}, {"startedAt", record.started_at}, {"updatedAt", record.updated_at},
            {"pid", record.pid}, {"startToken", record.start_token}};
    }

    std::vector<DownloadRecord> read_download_records(const fs::path& home)
    {
        std::vector<DownloadRecord> records;
        const auto text = read_file(home / kDownloadsFileName);
        if (!text)
        {
            return records;
        }
        const Json doc = Json::parse(*text, nullptr, false);
        if (doc.is_object() && doc.contains("downloads") && doc["downloads"].is_array())
        {
            for (const auto& item : doc["downloads"])
            {
                if (item.is_object())
                {
                    records.push_back(record_from_json(item));
                }
            }
        }
        return records;
    }

    bool upsert_download_record(const fs::path& home, const DownloadRecord& record)
    {
        const fs::path path = home / kDownloadsFileName;
        DirLock lock(lock_dir_for(path));
        if (!lock.held())
        {
            return false;
        }
        std::vector<DownloadRecord> records = read_download_records(home);
        std::erase_if(records, [&](const DownloadRecord& r) { return r.link == record.link; });
        records.push_back(record);
        if (records.size() > kMaxDownloadRecords)
        {
            records.erase(records.begin(), records.begin() + static_cast<std::ptrdiff_t>(records.size() - kMaxDownloadRecords));
        }
        Json items = Json::array();
        for (const auto& r : records)
        {
            items.push_back(to_json(r));
        }
        return write_text_atomically(path, Json{{"downloads", std::move(items)}}.dump(2) + "\n");
    }

    Json downloads_status_json(const std::vector<DownloadRecord>& records)
    {
        Json out = Json::array();
        for (const auto& record : records)
        {
            Json item = to_json(record);
            item.erase("pid");
            item.erase("startToken");
            if (in_flight(record.state) && !Platform::is_same_process_alive(record.pid, record.start_token))
            {
                item["state"] = "interrupted";
            }
            out.push_back(std::move(item));
        }
        return out;
    }

    // ---- the /api/pull stream --------------------------------------------------------------------------------------------

    std::expected<PullProgress, std::string> parse_pull_line(std::string_view line)
    {
        const Json doc = Json::parse(line.begin(), line.end(), nullptr, false);
        if (doc.is_discarded() || !doc.is_object())
        {
            return std::unexpected("an unreadable progress line: " + std::string(line.substr(0, 120)));
        }
        if (const auto error = doc.find("error"); error != doc.end())
        {
            return std::unexpected("Ollama: " + (error->is_string() ? error->get<std::string>() : error->dump()));
        }
        PullProgress progress;
        progress.status = string_at(doc, "status");
        progress.digest = string_at(doc, "digest");
        if (const auto it = doc.find("total"); it != doc.end() && it->is_number_unsigned())
        {
            progress.total = it->get<std::uint64_t>();
        }
        if (const auto it = doc.find("completed"); it != doc.end() && it->is_number_unsigned())
        {
            progress.completed = it->get<std::uint64_t>();
        }
        return progress;
    }

    PullSession::PullSession(std::string base_url, std::string pull_ref, PullLimits limits, SleepFn sleep)
        : base_url_(std::move(base_url)), pull_ref_(std::move(pull_ref)), limits_(limits), sleep_(std::move(sleep))
    {
        if (!sleep_)
        {
            sleep_ = [](std::chrono::milliseconds duration) { Orchestrator::Clock::sleep(duration); };
        }
    }

    PullSession::RequestResult PullSession::request(std::stop_token stop, std::chrono::milliseconds read_timeout,
        const std::function<bool(const PullProgress&)>& on_line)
    {
        ++requests_;
        RequestResult result;
        try
        {
            httplib::Client client(base_url_);
            if (!client.is_valid())
            {
                result.error = "the Ollama URL " + base_url_ + " cannot be used";
                return result;
            }
            const auto split = [](std::chrono::milliseconds ms) {
                const auto sec = std::chrono::duration_cast<std::chrono::seconds>(ms);
                return std::pair<time_t, time_t>(static_cast<time_t>(sec.count()),
                    static_cast<time_t>(std::chrono::duration_cast<std::chrono::microseconds>(ms - sec).count()));
            };
            const auto [connect_s, connect_us] = split(limits_.connect_timeout);
            const auto [read_s, read_us] = split(read_timeout);
            client.set_connection_timeout(connect_s, connect_us);
            client.set_read_timeout(read_s, read_us);
            client.set_write_timeout(read_s, read_us);
            std::stop_callback on_stop(stop, [&client] { client.stop(); });

            std::string buffer;
            bool handler_stopped = false;
            bool success = false;
            std::string ollama_error;
            const auto take_line = [&](std::string_view raw) {
                const std::string line = trim(raw);
                if (line.empty())
                {
                    return true;
                }
                const auto progress = parse_pull_line(line);
                if (!progress)
                {
                    ollama_error = progress.error();
                    return false;
                }
                if (progress->status == "success")
                {
                    success = true;
                }
                if (!on_line(*progress))
                {
                    handler_stopped = true;
                    return false;
                }
                return true;
            };
            const auto receiver = [&](const char* data, std::size_t length) {
                if (stop.stop_requested())
                {
                    return false;
                }
                buffer.append(data, length);
                for (std::size_t end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n'))
                {
                    const std::string line = buffer.substr(0, end);
                    buffer.erase(0, end + 1);
                    if (!take_line(line))
                    {
                        return false;
                    }
                }
                if (buffer.size() > limits_.max_line_bytes)
                {
                    ollama_error = "a progress line longer than " + std::to_string(limits_.max_line_bytes) + " bytes";
                    return false;
                }
                return true;
            };
            const std::string body = Json{{"model", pull_ref_}, {"stream", true}}.dump();
            const auto response = client.Post("/api/pull", httplib::Headers{}, body, "application/json", receiver);
            if (!handler_stopped && ollama_error.empty() && !success && !buffer.empty() && !stop.stop_requested())
            {
                (void)take_line(buffer); // the last line had no newline
            }
            if (handler_stopped)
            {
                result.outcome = Outcome::stopped_by_handler;
            }
            else if (!ollama_error.empty())
            {
                result.outcome = Outcome::ollama_error;
                result.error = ollama_error;
            }
            else if (success)
            {
                result.outcome = Outcome::success;
            }
            else if (stop.stop_requested())
            {
                result.outcome = Outcome::cancelled;
                result.error = "cancelled";
            }
            else if (!response)
            {
                result.outcome = Outcome::transport_error;
                result.error = "POST " + base_url_ + "/api/pull: " + httplib::to_string(response.error());
            }
            else if (response->status != 200)
            {
                result.outcome = Outcome::ollama_error;
                result.error = "POST /api/pull: HTTP " + std::to_string(response->status);
            }
            else
            {
                result.outcome = Outcome::transport_error;
                result.error = "POST /api/pull: the stream ended before \"success\"";
            }
        }
        catch (const std::exception& e)
        {
            result.outcome = Outcome::transport_error;
            result.error = std::string("POST /api/pull: ") + e.what();
        }
        return result;
    }

    std::expected<PullProgress, std::string> PullSession::resolve(std::stop_token stop)
    {
        PullProgress first;
        const RequestResult result = request(stop, limits_.resolve_read_timeout, [&first](const PullProgress& progress) {
            if (progress.total)
            {
                first = progress;
                return false; // PAUSE: the request is dropped here; Ollama keeps its -partial file
            }
            return true;
        });
        switch (result.outcome)
        {
            case Outcome::stopped_by_handler:
                return first;
            case Outcome::success:
                return std::unexpected(std::string("Ollama finished the pull without reporting a size (the model is already in the store)"));
            default:
                return std::unexpected(result.error);
        }
    }

    std::expected<void, std::string> PullSession::download(std::stop_token stop, const std::function<void(const PullProgress&)>& on_progress)
    {
        auto backoff = limits_.backoff_initial;
        for (int reconnects = 0;; ++reconnects)
        {
            const RequestResult result = request(stop, limits_.read_timeout, [&on_progress](const PullProgress& progress) {
                on_progress(progress);
                return true;
            });
            switch (result.outcome)
            {
                case Outcome::success:
                    return {};
                case Outcome::transport_error:
                    break;
                default:
                    return std::unexpected(result.error);
            }
            if (reconnects >= limits_.max_reconnects)
            {
                return std::unexpected(result.error + " (after " + std::to_string(reconnects) + " reconnect" + (reconnects == 1 ? "" : "s") + ")");
            }
            sleep_(backoff);
            backoff *= 2;
            if (stop.stop_requested())
            {
                return std::unexpected(std::string("cancelled"));
            }
        }
    }

    // ---- verify + card ---------------------------------------------------------------------------------------------------

    std::optional<std::string> sha256_file(const fs::path& path, std::stop_token stop)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            return std::nullopt;
        }
        Sha256 hash;
        std::vector<char> chunk(1 << 20);
        while (in)
        {
            if (stop.stop_requested())
            {
                return std::nullopt;
            }
            in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const auto got = in.gcount();
            if (got > 0)
            {
                hash.update(chunk.data(), static_cast<std::size_t>(got));
            }
        }
        if (in.bad())
        {
            return std::nullopt;
        }
        return hash.hex_digest();
    }

    std::expected<FinishedPull, std::string> finish_pull(const fs::path& store, const ParsedLink& link, std::string_view added_by,
        std::string_view added_at, std::stop_token stop)
    {
        const std::string ref = expected_store_ref(link.pull_ref);
        const StoreIndex index = index_store(store);
        if (!index.error.empty())
        {
            return std::unexpected("the store cannot be read: " + index.error);
        }
        const auto model = std::find_if(index.models.begin(), index.models.end(), [&](const StoreModel& m) { return m.ref == ref; });
        if (model == index.models.end())
        {
            return std::unexpected("Ollama reported success but the store has no manifest for " + ref);
        }
        const auto stem = card_stem_for_ref(ref);
        if (!stem)
        {
            return std::unexpected("no Kaarne card file name can be made for " + ref);
        }
        auto blobs = manifest_blobs(store / "manifests" / path_from_utf8(model->manifest));
        if (!blobs)
        {
            return std::unexpected(blobs.error());
        }
        for (const auto& blob : *blobs)
        {
            const fs::path path = store / "blobs" / blob;
            const auto digest = sha256_file(path, stop);
            if (!digest)
            {
                return std::unexpected(stop.stop_requested() ? std::string("cancelled while verifying") : "cannot read " + utf8_string(path));
            }
            if ("sha256-" + *digest != blob)
            {
                fs::path bad = path;
                bad += ".bad";
                std::error_code ec;
                fs::rename(path, bad, ec);
                return std::unexpected("sha256 mismatch: " + blob + " hashes to " + *digest + "; kept as " + utf8_string(bad.filename())
                    + (ec ? " (rename failed: " + ec.message() + ")" : std::string{}) + "; no card written");
            }
        }
        FinishedPull finished;
        finished.ref = ref;
        finished.blob = model->blob;
        finished.size_bytes = static_cast<std::uint64_t>(std::max<std::int64_t>(0, model->size_bytes));
        Json card{{"schema", 1}, {"name", ref}, {"origin", {{"kind", origin_kind_text(link.kind)}, {"ref", link.pull_ref}}}, {"blob", model->blob},
            {"sizeBytes", model->size_bytes}, {"addedAt", std::string(added_at)}, {"addedBy", std::string(added_by)}, {"runtimes", model->serves_via}};
        std::optional<std::string> quant = link.quant;
        if (!model->blob_path.empty())
        {
            const auto header = read_gguf_header(path_from_utf8(model->blob_path));
            if (header)
            {
                if (header->quant)
                {
                    quant = header->quant;
                }
                if (header->context_length)
                {
                    card["maxContext"] = *header->context_length;
                }
                if (header->has_chat_template)
                {
                    card["toolTemplate"] = header->tool_template;
                }
            }
            else
            {
                finished.header_note = header.error();
            }
        }
        if (quant)
        {
            card["quant"] = *quant;
        }
        const std::string text = card.dump(2) + "\n";
        if (const auto check = parse_card(text); !check)
        {
            return std::unexpected("the card for " + ref + " would not parse (" + check.error() + "); not written");
        }
        const auto written = write_marks_file(store, *stem + ".json", text);
        if (!written)
        {
            return std::unexpected("cannot write the card " + utf8_string(marks_dir(store) / path_from_utf8(*stem + ".json")) + ": " + written.error());
        }
        finished.card_path = *written;
        return finished;
    }

    // ---- `kaarne model-host pull` -----------------------------------------------------------------------------------------

    int run_pull_cli(const std::vector<std::string>& args, PullCliEnv& env, std::ostream& out, std::ostream& err)
    {
        const std::string kUsage = "usage: " + brand_command("model-host pull <link> | --confirm <id> | --deny <id>");
        const auto now_text = [&env] { return env.now_text ? env.now_text() : Platform::utc_iso8601_now(); };
        for (const auto& arg : args)
        {
            if (is_yes_flag(arg))
            {
                err << Brand::brand_command("model-host pull: --yes is refused for pull -- a yes must be typed on this device\n");
                return 2;
            }
        }
        std::string link_text;
        std::optional<PendingDownload> confirming;
        if (args.size() == 2 && args[0] == "--deny")
        {
            const auto taken = take_pending_download(env.home, args[1]);
            if (!taken)
            {
                err << Brand::brand_command("model-host pull --deny: ") << taken.error() << "\n";
                return 1;
            }
            if (!*taken)
            {
                err << Brand::brand_command("model-host pull --deny: no pending download ") << args[1] << "\n";
                return 3;
            }
            out << Brand::brand_command("model-host pull: denied ") << (*taken)->id << " (" << (*taken)->link << "); nothing downloaded\n";
            return 0;
        }
        if (args.size() == 2 && args[0] == "--confirm")
        {
            const auto list = read_pending_downloads(env.home);
            if (!list)
            {
                err << Brand::brand_command("model-host pull --confirm: ") << list.error() << "\n";
                return 1;
            }
            const auto it = std::find_if(list->begin(), list->end(), [&](const PendingDownload& p) { return p.id == args[1]; });
            if (it == list->end())
            {
                err << Brand::brand_command("model-host pull --confirm: no pending download ") << args[1] << "\n";
                return 3;
            }
            confirming = *it;
            link_text = it->link;
        }
        else if (args.size() == 1 && !args[0].starts_with("-"))
        {
            link_text = args[0];
        }
        else
        {
            err << kUsage << "\n";
            return 2;
        }

        const auto link = parse_store_link(link_text);
        if (!link)
        {
            err << Brand::brand_command("model-host pull: refused link: ") << link.error() << "\n";
            return 2;
        }
        if (link->direct_url)
        {
            err << Brand::brand_command("model-host pull: a direct .gguf URL cannot be downloaded in v1 (the device's Ollama is the only "
                   "downloader); use an Ollama name or an hf.co/<user>/<repo>:<quant> reference\n");
            return 2;
        }
        if (!env.in || !env.in_is_terminal)
        {
            err << Brand::brand_command("model-host pull: a yes must be typed on this device -- stdin is not a terminal (not argv, not env, not a file); "
                   "nothing downloaded\n");
            return 2;
        }
        auto ollama = find_managed_ollama(env.home);
        if (!ollama)
        {
            err << Brand::brand_command("model-host pull: ") << ollama.error() << "\n";
            return 1;
        }

        DownloadRecord record;
        record.link = link_text;
        record.name = link->name;
        record.pull_ref = link->pull_ref;
        record.pending_id = confirming ? confirming->id : std::string{};
        record.started_at = now_text();
        record.pid = Platform::current_pid();
        record.start_token = Platform::current_start_token();
        const auto save = [&](std::string state) {
            record.state = std::move(state);
            record.updated_at = now_text();
            (void)upsert_download_record(env.home, record);
        };
        const auto fail = [&](std::string state, const std::string& error) {
            record.error = error;
            save(std::move(state));
            err << Brand::brand_command("model-host pull: ") << error << "\n";
            return 1;
        };

        save("resolving");
        PullSession session(ollama->base_url, link->pull_ref, env.limits, env.sleep);
        const auto first = session.resolve(env.stop);
        if (!first)
        {
            return fail("failed", "resolve: " + first.error());
        }
        const std::uint64_t total = *first->total;
        record.total = total;
        record.completed = first->completed;
        record.status = first->status;
        record.digest = first->digest;

        const auto free_bytes = [&]() -> std::optional<std::uint64_t> {
            if (env.free_bytes)
            {
                return env.free_bytes(ollama->store);
            }
            std::error_code ec;
            const auto space = fs::space(ollama->store, ec);
            return ec ? std::nullopt : std::optional<std::uint64_t>(space.available);
        };
        const auto disk_check = [&](const char* when) -> std::optional<std::string> {
            const auto free = free_bytes();
            if (!free)
            {
                return std::string("the free space of ") + utf8_string(ollama->store) + " cannot be read (" + when + "); nothing more downloaded";
            }
            if (*free < needed_bytes(total))
            {
                return "not enough disk space " + std::string(when) + ": " + std::to_string(*free) + " bytes free in " + utf8_string(ollama->store)
                    + ", " + std::to_string(needed_bytes(total)) + " needed (" + std::to_string(total) + " + " + std::to_string(kDiskMarginPercent)
                    + " %)";
            }
            return std::nullopt;
        };
        const auto free_now = free_bytes();
        const std::string fit = env.fit_verdict ? env.fit_verdict(total, ollama->config) : default_fit_verdict(total, ollama->config, env.home);
        out << "link:     " << link_text << "\n"
            << "name:     " << link->name << " (pull " << link->pull_ref << ")\n"
            << "size:     " << total << " bytes (" << format_gb(total) << ")\n"
            << "store:    " << utf8_string(ollama->store) << " (via Ollama entry \"" << ollama->server << "\")\n"
            << "free:     " << (free_now ? std::to_string(*free_now) + " bytes (" + format_gb(*free_now) + ")" : std::string("unknown")) << "\n"
            << "fit:      " << fit << "\n";
        if (const auto problem = disk_check("before the yes"))
        {
            return fail("refused", *problem);
        }

        save("waiting_yes");
        out << "Type yes to download " << format_gb(total) << " into " << utf8_string(ollama->store) << ": " << std::flush;
        std::string answer;
        if (!std::getline(*env.in, answer) || trim(answer) != "yes")
        {
            record.error = "no yes typed";
            save("declined");
            out << "\n" + Brand::brand_command("model-host pull: no yes -- nothing more downloaded") << (confirming ? " (" + confirming->id + " stays parked)" : std::string{})
                << "\n";
            return 1;
        }
        if (confirming)
        {
            (void)take_pending_download(env.home, confirming->id);
        }
        if (const auto problem = disk_check("after the yes"))
        {
            return fail("refused", *problem);
        }

        save("downloading");
        std::optional<Orchestrator::Clock::TimePoint> last_write;
        const auto progress_result = session.download(env.stop, [&](const PullProgress& progress) {
            record.status = progress.status;
            if (progress.total)
            {
                record.total = progress.total;
                record.digest = progress.digest;
            }
            if (progress.completed)
            {
                record.completed = progress.completed;
            }
            const auto now = Orchestrator::Clock::now();
            if (!last_write || now - *last_write >= env.progress_write_interval)
            {
                last_write = now;
                save("downloading");
                out << "  " << progress.status
                    << (progress.total && progress.completed ? " " + std::to_string(*progress.completed) + "/" + std::to_string(*progress.total) : std::string{})
                    << "\n";
            }
        });
        if (!progress_result)
        {
            return fail(env.stop.stop_requested() ? "cancelled" : "failed", "download: " + progress_result.error());
        }

        save("verifying");
        out << "  verifying sha256 of every blob the manifest names\n";
        const auto finished = finish_pull(ollama->store, *link, "yes typed on " + device_or_host(env.device_name), now_text(), env.stop);
        if (!finished)
        {
            return fail("failed", finished.error());
        }
        record.error = finished->header_note;
        save("done");
        out << Brand::brand_command("model-host pull: done -- ") << finished->ref << " (" << finished->size_bytes << " bytes), card "
            << utf8_string(finished->card_path) << "\n";
        return 0;
    }

    // ---- `kaarne model-host serve` ----------------------------------------------------------------------------------------

    int run_serve_cli(const std::vector<std::string>& args, const StoreCliEnv& env, std::ostream& out, std::ostream& err)
    {
        const std::string kUsage = "usage: " + brand_command("model-host serve <name> --kind ollama|llama-server --port P --context-tokens N [--runtime JSON] [--as S]");
        std::string model_word;
        std::string kind;
        std::string as;
        std::optional<long long> port;
        std::optional<long long> context;
        std::optional<Json> runtime;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            const bool has_value = i + 1 < args.size();
            const auto number = [&](std::optional<long long>& into) {
                try
                {
                    std::size_t used = 0;
                    into = std::stoll(args[++i], &used);
                    return used == args[i].size();
                }
                catch (...)
                {
                    return false;
                }
            };
            if (arg == "--kind" && has_value)
            {
                kind = args[++i];
            }
            else if (arg == "--as" && has_value)
            {
                as = args[++i];
            }
            else if (arg == "--port" && has_value)
            {
                if (!number(port))
                {
                    err << Brand::brand_command("model-host serve: --port takes a number\n") << kUsage << "\n";
                    return 2;
                }
            }
            else if (arg == "--context-tokens" && has_value)
            {
                if (!number(context))
                {
                    err << Brand::brand_command("model-host serve: --context-tokens takes a number\n") << kUsage << "\n";
                    return 2;
                }
            }
            else if (arg == "--runtime" && has_value)
            {
                runtime = Json::parse(args[++i], nullptr, false);
                if (runtime->is_discarded() || !runtime->is_object())
                {
                    err << Brand::brand_command("model-host serve: --runtime takes a JSON object\n") << kUsage << "\n";
                    return 2;
                }
            }
            else if (!arg.starts_with("-") && model_word.empty())
            {
                model_word = arg;
            }
            else
            {
                err << Brand::brand_command("model-host serve: unexpected argument \"") << arg << "\"\n" << kUsage << "\n";
                return 2;
            }
        }
        if (model_word.empty() || kind.empty() || !port || !context)
        {
            err << kUsage << "\n";
            return 2;
        }
        const bool ollama = kind == "ollama";
        if (!ollama && kind != "llama-server" && kind != "llama_server")
        {
            err << Brand::brand_command("model-host serve: --kind must be ollama or llama-server, not \"") << kind << "\"\n";
            return 2;
        }
        const auto store = resolve_store_for(env);
        if (!store)
        {
            err << Brand::brand_command("model-host serve: no model store is configured (modelStore in model-host.json, then KAARNE_MODEL_STORE, then model_store in "
                   "config.json)\n");
            return 1;
        }
        const StoreIndex index = index_store(*store);
        const StoreModel* model = index.error.empty() ? find_store_model(index, model_word) : nullptr;
        if (!model)
        {
            err << Brand::brand_command("model-host serve: ") << (index.error.empty() ? "no model \"" + model_word + "\" in " + utf8_string(*store) : index.error) << "\n";
            return 1;
        }
        if (model->state != ModelState::ready)
        {
            err << Brand::brand_command("model-host serve: ") << model->ref << " is " << to_string(model->state) << " (" << model->detail << "), not ready\n";
            return 1;
        }
        if (!ollama && std::find(model->serves_via.begin(), model->serves_via.end(), "llama_server") == model->serves_via.end())
        {
            err << Brand::brand_command("model-host serve: ") << model->ref << " is a split model: Ollama only in v1\n";
            return 1;
        }

        const fs::path config_path = env.home / kConfigFileName;
        Json doc = Json{{"servers", Json::array()}};
        std::error_code ec;
        if (fs::exists(config_path, ec))
        {
            const auto text = read_file(config_path);
            doc = text ? Json::parse(*text, nullptr, false) : Json();
            if (!doc.is_object() || !doc.contains("servers") || !doc["servers"].is_array())
            {
                err << Brand::brand_command("model-host serve: ") << utf8_string(config_path) << " is not a model-host file with a servers array; not changed\n";
                return 1;
            }
        }
        std::string name = as;
        if (name.empty())
        {
            name = card_stem_for_ref(model->ref).value_or(std::string("model")) + (ollama ? "-ollama" : "-llama");
            if (name.size() > 64)
            {
                name.resize(64);
            }
        }
        Json entry{{"name", name}, {"kind", ollama ? "ollama" : "llama_server"}, {"model", ollama ? model->ref : model->blob_path},
            {"contextTokens", *context}, {"port", *port}};
        if (runtime)
        {
            entry["runtime"] = *runtime;
        }
        doc["servers"].push_back(std::move(entry));
        if (ollama && !doc.contains("modelStore"))
        {
            doc["modelStore"] = utf8_string(*store); // the Ollama child must see the store the model is in
        }
        const std::string text = doc.dump(2) + "\n";
        if (const auto parsed = parse_host_config(text); !parsed)
        {
            err << Brand::brand_command("model-host serve: refused -- the new model-host.json would not be valid: ") << parsed.error() << "; not changed\n";
            return 1;
        }
        if (!write_text_atomically(config_path, text))
        {
            err << Brand::brand_command("model-host serve: cannot write ") << utf8_string(config_path) << "\n";
            return 1;
        }
        out << Brand::brand_command("model-host serve: added server \"") << name << "\" (" << (ollama ? "ollama" : "llama_server") << ", " << model->ref << ", port "
            << *port << ", " << *context << " tokens) to " << utf8_string(config_path) << "; a running model host starts it on its next tick\n";
        return 0;
    }

    // ---- `kaarne model-host rm` -------------------------------------------------------------------------------------------

    int run_rm_cli(const std::vector<std::string>& args, const StoreCliEnv& env, std::ostream& out, std::ostream& err)
    {
        const std::string kUsage = "usage: " + brand_command("model-host rm <name> | rm --cancel <name> | rm --list");
        const bool list_only = args.size() == 1 && args[0] == "--list";
        const bool cancel = args.size() == 2 && args[0] == "--cancel";
        const bool mark = args.size() == 1 && !args[0].starts_with("-");
        if (!list_only && !cancel && !mark)
        {
            err << kUsage << "\n";
            return 2;
        }
        const auto store = resolve_store_for(env);
        if (!store)
        {
            err << Brand::brand_command("model-host rm: no model store is configured (modelStore in model-host.json, then KAARNE_MODEL_STORE, then model_store in "
                   "config.json)\n");
            return 1;
        }
        // A mark or a cancel writes to the marks folder <store>/kaarne (MarksFolder.hpp). --list only reads.
        const MarkList marks = list_delete_marks(*store, env.marks_race);
        if (list_only)
        {
            if (marks.marks.empty())
            {
                out << Brand::brand_command("model-host rm: no model is marked for deletion in ") << utf8_string(*store) << "\n";
            }
            for (const auto& item : marked_for_deletion_json(marks))
            {
                out << item["name"].get<std::string>() << "  marked " << item["markedAt"].get<std::string>() << " by "
                    << item["markedBy"].get<std::string>() << "  deleted at " << (item["deleteAt"].is_string() ? item["deleteAt"].get<std::string>() : "?")
                    << " (by the model host)\n";
            }
            for (const auto& problem : marks.problems)
            {
                out << "unreadable mark " << problem.file << ": " << problem.error << "\n";
            }
            return 0;
        }
        if (cancel)
        {
            const std::string& word = args[1];
            const std::string with_tag = expected_store_ref(word);
            const auto it = std::find_if(marks.marks.begin(), marks.marks.end(), [&](const DeleteMark& m) { return m.name == word || m.name == with_tag; });
            if (it == marks.marks.end())
            {
                err << Brand::brand_command("model-host rm --cancel: ") << word << " is not marked for deletion\n";
                return 3;
            }
            // Every mark for that model in the marks folder. Success is said only after a fresh listing finds no mark
            // naming the model. BOUND: a mark present at
            // one listing is removed in that round, so a mark found at the next listing was written after
            // the previous one -- another writer marked the model again. Retrying cannot win against a writer: after
            // kCancelRounds listings that still find one, the cancel fails and says where the mark is.
            constexpr int kCancelRounds = 3;
            const std::string model_name = it->name;
            if (env.marks_race)
            {
                env.marks_race(kRaceCancelListed);
            }
            MarkList round = marks;
            for (int attempt = 1;; ++attempt)
            {
                std::vector<const DeleteMark*> left;
                for (const auto& each : round.marks)
                {
                    if (each.name == model_name)
                    {
                        left.push_back(&each);
                    }
                }
                if (left.empty())
                {
                    break; // a fresh listing finds no mark for it
                }
                if (attempt > kCancelRounds)
                {
                    err << Brand::brand_command("model-host rm --cancel: ") << model_name << " is STILL marked for deletion: "
                        << utf8_string(left.front()->dir / path_from_utf8(left.front()->file))
                        << " is there again after each removal (another process keeps marking it); run rm --cancel again\n";
                    return 1;
                }
                for (const DeleteMark* each : left)
                {
                    std::string error;
                    if (remove_mark(*store, *each, /*inside_store=*/false, error) == MarkRemoval::failed)
                    {
                        err << Brand::brand_command("model-host rm --cancel: cannot remove the mark: ") << error << "; " << model_name
                            << " is still marked for deletion\n";
                        return 1;
                    }
                }
                round = list_delete_marks(*store, env.marks_race);
            }
            out << Brand::brand_command("model-host rm: ") << model_name << " is no longer marked for deletion\n";
            return 0;
        }

        const StoreIndex index = index_store(*store);
        const StoreModel* model = index.error.empty() ? find_store_model(index, args[0]) : nullptr;
        if (!model)
        {
            err << Brand::brand_command("model-host rm: ") << (index.error.empty() ? "no model \"" + args[0] + "\" in " + utf8_string(*store) : index.error) << "\n";
            return 1;
        }
        HostConfig config;
        if (const auto text = read_file(env.home / kConfigFileName))
        {
            auto parsed = parse_host_config(*text);
            if (!parsed)
            {
                err << Brand::brand_command("model-host rm: model-host.json does not parse (") << parsed.error() << "); cannot prove " << model->ref
                    << " is unused -- refused\n";
                return 1;
            }
            config = std::move(*parsed);
        }
        if (const auto users = servers_naming(config, *model); !users.empty())
        {
            std::string list;
            for (const auto& user : users)
            {
                list += (list.empty() ? "" : ", ") + user;
            }
            err << Brand::brand_command("model-host rm: refused -- server entry ") << list << " names " << model->ref
                << "; remove it from model-host.json first\n";
            return 1;
        }
        const auto stem = card_stem_for_ref(model->ref);
        if (!stem)
        {
            err << Brand::brand_command("model-host rm: ") << model->ref << " has no card file name; refused\n";
            return 1;
        }
        const std::string mark_file = *stem + std::string(kDeleteMarkSuffix);
        if (const auto existing = std::find_if(marks.marks.begin(), marks.marks.end(), [&](const DeleteMark& m) { return m.name == model->ref; });
            existing != marks.marks.end())
        {
            out << Brand::brand_command("model-host rm: ") << model->ref << " is already marked (" << existing->marked_at << ")\n";
            return 0;
        }
        const auto now = env.now ? env.now() : std::chrono::system_clock::now();
        DeleteMark new_mark{model->ref, format_utc_text(now), "kaarne model-host rm on " + device_or_host(env.device_name), {}};
        if (const auto written = write_marks_file(*store, mark_file, delete_mark_json(new_mark)); !written)
        {
            err << Brand::brand_command("model-host rm: cannot write ") << utf8_string(marks_dir(*store) / path_from_utf8(mark_file)) << ": "
                << written.error() << "\n";
            return 1;
        }
        out << Brand::brand_command("model-host rm: ") << model->ref << " marked for deletion (nothing deleted now); the model host deletes it after "
            << format_utc_text(now + std::chrono::hours{kReapAfterHours}) << " unless a server entry names it then. Undo: " + brand_command("model-host rm --cancel") + " "
            << model->ref << "\n";
        return 0;
    }

    // ---- the host's status extras ----------------------------------------------------------------------------------------

    StoreActivity::StoreActivity(Options options) : options_(std::move(options))
    {
    }

    void StoreActivity::refresh()
    {
        const auto now = Orchestrator::Clock::now();
        if (last_ && now - *last_ < options_.interval)
        {
            return;
        }
        last_ = now;
        Json doc = Json::object();
        Json pending = Json::array();
        if (const auto list = read_pending_downloads(options_.home))
        {
            for (const auto& item : *list)
            {
                pending.push_back(to_status_json(item));
            }
        }
        doc["pendingDownloads"] = std::move(pending);
        doc["downloads"] = downloads_status_json(read_download_records(options_.home));
        const auto store = options_.store ? options_.store() : std::nullopt;
        doc["markedForDeletion"] = store ? marked_for_deletion_json(list_delete_marks(*store)) : Json::array();
        text_ = doc.dump();
    }
} // namespace kaarne::ModelHost
