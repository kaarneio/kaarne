// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Orchestrator/CodexModels.hpp"
#include "kaarne/Brand.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Orchestrator/Worktree.hpp"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>

#include <nlohmann/json.hpp>

namespace kaarne::Orchestrator
{
    using Json = nlohmann::json;

    namespace
    {
        [[nodiscard]] std::string lower(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        [[nodiscard]] std::string trim(std::string_view text)
        {
            std::size_t begin = 0;
            std::size_t end = text.size();
            while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
                ++begin;
            while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
                --end;
            return std::string(text.substr(begin, end - begin));
        }

        // Keeps polling `process` for stdout lines until `accept` returns
        // true for one parsed frame, the child's stdout closes, or the
        // deadline passes. `buffer` carries a partial trailing line over.
        template <typename Accept>
        [[nodiscard]] bool pump_until(AgentProcess& process, std::string& buffer, Clock::TimePoint deadline, Accept accept)
        {
            while (true)
            {
                buffer += process.read_output();
                std::size_t newline;
                while ((newline = buffer.find('\n')) != std::string::npos)
                {
                    const auto line = trim(std::string_view(buffer).substr(0, newline));
                    buffer.erase(0, newline + 1);
                    if (line.empty())
                        continue;
                    const auto frame = Json::parse(line, nullptr, false);
                    if (frame.is_object() && accept(frame))
                        return true;
                }
                if (process.output_closed() && process.read_output().empty())
                    return false;
                if (Clock::now() >= deadline)
                    return false;
                Clock::sleep(std::chrono::milliseconds(5));
            }
        }

        [[nodiscard]] std::string frame_error_text(const Json& frame)
        {
            const auto& error = frame.at("error");
            if (error.is_object() && error.contains("message") && error.at("message").is_string())
                return error.at("message").get<std::string>();
            return error.dump();
        }
    } // namespace

    std::expected<CodexModelPage, std::string> parse_codex_model_list_page(std::string_view result_json)
    {
        const auto result = Json::parse(result_json, nullptr, false);
        if (!result.is_object())
            return std::unexpected("model/list result is not an object");
        const auto data = result.find("data");
        if (data == result.end() || !data->is_array())
            return std::unexpected("model/list result has no data array");
        CodexModelPage page;
        for (const auto& entry : *data)
        {
            if (!entry.is_object())
                continue;
            CodexModelInfo info;
            // `model` is the API model id; `id` is the catalogue id (equal in practice).
            if (entry.contains("model") && entry.at("model").is_string())
                info.slug = entry.at("model").get<std::string>();
            if (info.slug.empty() && entry.contains("id") && entry.at("id").is_string())
                info.slug = entry.at("id").get<std::string>();
            if (info.slug.empty())
                continue;
            if (entry.contains("displayName") && entry.at("displayName").is_string())
                info.display_name = entry.at("displayName").get<std::string>();
            info.is_default = entry.value("isDefault", false);
            info.hidden = entry.value("hidden", false);
            // supportedReasoningEfforts: [{reasoningEffort, description}] (strings tolerated).
            if (const auto efforts = entry.find("supportedReasoningEfforts"); efforts != entry.end() && efforts->is_array())
            {
                for (const auto& option : *efforts)
                {
                    const Json* value = option.is_string() ? &option : nullptr;
                    if (option.is_object())
                    {
                        if (const auto level = option.find("reasoningEffort"); level != option.end() && level->is_string())
                            value = &*level;
                    }
                    if (value == nullptr)
                        continue;
                    auto level = value->get<std::string>();
                    if (!level.empty() && std::find(info.supported_efforts.begin(), info.supported_efforts.end(), level) == info.supported_efforts.end())
                        info.supported_efforts.push_back(std::move(level));
                }
            }
            if (const auto fallback = entry.find("defaultReasoningEffort"); fallback != entry.end() && fallback->is_string())
                info.default_effort = fallback->get<std::string>();
            page.models.push_back(std::move(info));
        }
        if (result.contains("nextCursor") && result.at("nextCursor").is_string())
            page.next_cursor = result.at("nextCursor").get<std::string>();
        return page;
    }

    namespace
    {
        std::mutex g_model_cache_mutex;
        std::vector<CodexModelInfo> g_model_cache; // guarded by g_model_cache_mutex
        bool g_model_cache_loaded = false;         // guarded by g_model_cache_mutex: memory was filled/cleared/loaded once
        std::mutex g_model_cache_io_mutex;         // leaf lock: serialises the cache FILE writes only

        void clear_fetch_misses();

        void persist_model_cache(const std::vector<CodexModelInfo>& models)
        {
            const std::lock_guard<std::mutex> io(g_model_cache_io_mutex);
            const auto path = codex_model_cache_file();
            if (path.empty())
                return;
            Json data = Json::array();
            for (const auto& model : models)
            {
                Json efforts = Json::array();
                for (const auto& level : model.supported_efforts)
                    efforts.push_back({{"reasoningEffort", level}});
                data.push_back({{"id", model.slug}, {"model", model.slug}, {"displayName", model.display_name},
                    {"isDefault", model.is_default}, {"hidden", model.hidden}, {"supportedReasoningEfforts", std::move(efforts)},
                    {"defaultReasoningEffort", model.default_effort}});
            }
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            auto tmp = path;
            tmp += ".tmp";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (!out)
                    return;
                out << Json{{"version", 1}, {"data", std::move(data)}}.dump();
                if (!out.good())
                    return;
            }
            std::filesystem::rename(tmp, path, ec);
            if (ec)
                std::filesystem::remove(tmp, ec);
        }

        // Caller holds g_model_cache_mutex. First read of a process whose memory
        // was never populated: take the persisted catalogue (a corrupt or absent
        // file is simply no cache).
        void load_model_cache_locked()
        {
            if (g_model_cache_loaded)
                return;
            g_model_cache_loaded = true;
            if (!g_model_cache.empty())
                return;
            const auto path = codex_model_cache_file();
            if (path.empty())
                return;
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return;
            std::ostringstream text;
            text << in.rdbuf();
            if (auto page = parse_codex_model_list_page(text.str()))
                g_model_cache = std::move(page->models);
        }
    } // namespace

    std::filesystem::path codex_model_cache_file()
    {
        const auto home = kaarne_home_dir();
        return home.empty() ? std::filesystem::path{} : home / "codex-models-cache.json";
    }

    void codex_model_cache_store(const std::vector<CodexModelInfo>& models)
    {
        {
            const std::lock_guard<std::mutex> lock(g_model_cache_mutex);
            g_model_cache = models;
            g_model_cache_loaded = true;
        }
        persist_model_cache(models);
    }

    void codex_model_cache_clear()
    {
        {
            const std::lock_guard<std::mutex> lock(g_model_cache_mutex);
            g_model_cache.clear();
            g_model_cache_loaded = true;
        }
        clear_fetch_misses();
    }

    void codex_model_cache_forget_memory_for_tests()
    {
        {
            const std::lock_guard<std::mutex> lock(g_model_cache_mutex);
            g_model_cache.clear();
            g_model_cache_loaded = false;
        }
        clear_fetch_misses();
    }

    std::vector<CodexModelInfo> codex_model_cache_snapshot()
    {
        const std::lock_guard<std::mutex> lock(g_model_cache_mutex);
        load_model_cache_locked();
        return g_model_cache;
    }

    std::optional<CodexModelInfo> codex_model_cache_find(std::string_view model)
    {
        const auto wanted = trim(model);
        if (wanted.empty())
            return std::nullopt;
        const std::lock_guard<std::mutex> lock(g_model_cache_mutex);
        load_model_cache_locked();
        // resolve_codex_model's precedence, without its refusal text.
        const auto resolved = resolve_codex_model(wanted, g_model_cache);
        if (!resolved)
            return std::nullopt;
        for (const auto& entry : g_model_cache)
        {
            if (entry.slug == *resolved)
                return entry;
        }
        return std::nullopt;
    }

    std::optional<std::vector<std::string>> codex_advertised_efforts(std::string_view model)
    {
        const auto entry = codex_model_cache_find(model);
        if (!entry || entry->supported_efforts.empty())
            return std::nullopt;
        return entry->supported_efforts;
    }

    namespace
    {
        // ---- on-demand fetch: one in-flight per key, misses remembered ----------
        struct Flight
        {
            std::mutex mutex;
            std::condition_variable done_cv;
            bool done = false;
        };
        std::mutex g_fetch_mutex; // guards the two maps only; NEVER held across the probe
        std::map<std::string, std::shared_ptr<Flight>> g_flights;
        std::map<std::string, Clock::TimePoint> g_fetch_misses;
        constexpr auto kFetchMissTtl = std::chrono::seconds(60);
        const std::string kWholeCatalogueKey = "\x01" "catalogue";

        void clear_fetch_misses()
        {
            const std::lock_guard<std::mutex> lock(g_fetch_mutex);
            g_fetch_misses.clear();
        }

        void note_fetch_miss(const std::string& key)
        {
            const std::lock_guard<std::mutex> lock(g_fetch_mutex);
            g_fetch_misses[key] = Clock::now();
        }

        // Runs (or joins) the one fetch for `key`. Returns after the cache could
        // have been filled; the caller re-reads it. A key that missed in the last
        // minute is not fetched again.
        void fetch_single_flight(const std::string& key, const std::string& command_line, const std::filesystem::path& cwd,
            std::string_view client_version, std::chrono::milliseconds timeout)
        {
            std::shared_ptr<Flight> flight;
            bool leader = false;
            {
                const std::lock_guard<std::mutex> lock(g_fetch_mutex);
                if (const auto miss = g_fetch_misses.find(key); miss != g_fetch_misses.end() && Clock::now() < miss->second + kFetchMissTtl)
                    return;
                if (const auto running = g_flights.find(key); running != g_flights.end())
                    flight = running->second;
                else
                {
                    flight = std::make_shared<Flight>();
                    g_flights.emplace(key, flight);
                    leader = true;
                }
            }
            if (!leader)
            {
                std::unique_lock<std::mutex> wait(flight->mutex);
                flight->done_cv.wait_for(wait, timeout, [&] { return flight->done; });
                return;
            }
            // Always release the flight, even if the probe throws.
            struct Release
            {
                const std::string& key;
                std::shared_ptr<Flight>& flight;
                ~Release()
                {
                    {
                        const std::lock_guard<std::mutex> lock(g_fetch_mutex);
                        g_flights.erase(key);
                    }
                    {
                        const std::lock_guard<std::mutex> lock(flight->mutex);
                        flight->done = true;
                    }
                    flight->done_cv.notify_all();
                }
            } release{key, flight};
            if (!probe_codex_models(command_line, cwd, client_version, timeout)) // stores + persists on success
                note_fetch_miss(key);
        }
    } // namespace

    std::optional<std::vector<std::string>> codex_advertised_efforts_fetching(std::string_view model,
        const std::string& command_line, const std::filesystem::path& cwd, std::string_view client_version,
        std::chrono::milliseconds timeout)
    {
        const auto wanted = trim(model);
        if (wanted.empty())
            return std::nullopt;
        // An entry that advertises nothing is a known answer (the fixed fallback), not a cold cache.
        if (const auto known = codex_model_cache_find(wanted))
            return known->supported_efforts.empty() ? std::nullopt : std::optional(known->supported_efforts);
        const auto key = lower(wanted);
        fetch_single_flight(key, command_line, cwd, client_version, timeout);
        auto efforts = codex_advertised_efforts(wanted);
        if (!efforts)
            note_fetch_miss(key); // still unknown after a fetch: do not spawn a child per validation
        return efforts;
    }

    void codex_model_cache_ensure_loaded(const std::string& command_line, const std::filesystem::path& cwd,
        std::string_view client_version, std::chrono::milliseconds timeout)
    {
        if (!codex_model_cache_snapshot().empty())
            return;
        fetch_single_flight(kWholeCatalogueKey, command_line, cwd, client_version, timeout);
    }

    std::string codex_model_not_supported_message(std::string_view requested)
    {
        return "The '" + std::string(requested) + "' model is not supported when using Codex with a ChatGPT account.";
    }

    std::expected<std::string, std::string> resolve_codex_model(std::string_view requested, const std::vector<CodexModelInfo>& models)
    {
        const auto wanted = trim(requested);
        const auto wanted_lower = lower(wanted);
        const CodexModelInfo* by_slug_ci = nullptr;
        const CodexModelInfo* by_display_exact = nullptr;
        const CodexModelInfo* by_display_ci = nullptr;
        for (const auto& model : models)
        {
            if (model.slug == wanted)
                return model.slug;
            if (!by_slug_ci && lower(model.slug) == wanted_lower)
                by_slug_ci = &model;
            if (!by_display_exact && !model.display_name.empty() && model.display_name == wanted)
                by_display_exact = &model;
            if (!by_display_ci && !model.display_name.empty() && lower(model.display_name) == wanted_lower)
                by_display_ci = &model;
        }
        for (const auto* hit : {by_slug_ci, by_display_exact, by_display_ci})
        {
            if (hit)
                return hit->slug;
        }
        std::string message = codex_model_not_supported_message(wanted);
        if (!models.empty())
        {
            message += " Available models:";
            for (const auto& model : models)
                message += ' ' + model.slug;
            message += '.';
        }
        return std::unexpected(std::move(message));
    }

    bool codex_model_looks_like_label(std::string_view model)
    {
        return std::any_of(model.begin(), model.end(), [](unsigned char c) { return std::isupper(c) || std::isspace(c); });
    }

    std::optional<std::string> codex_config_top_level_string(std::string_view toml_text, std::string_view key)
    {
        std::istringstream lines{std::string(toml_text)};
        std::string raw;
        while (std::getline(lines, raw))
        {
            const auto line = trim(raw);
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[')
                return std::nullopt; // top-level keys end at the first table header
            const auto eq = line.find('=');
            if (eq == std::string::npos || trim(std::string_view(line).substr(0, eq)) != key)
                continue;
            const auto value = trim(std::string_view(line).substr(eq + 1));
            if (value.size() < 2 || (value.front() != '"' && value.front() != '\''))
                return std::nullopt;
            const auto close = value.find(value.front(), 1);
            if (close == std::string::npos || close == 1)
                return std::nullopt;
            return value.substr(1, close - 1);
        }
        return std::nullopt;
    }

    std::optional<std::string> codex_config_default_model(std::string_view toml_text)
    {
        return codex_config_top_level_string(toml_text, "model");
    }

    std::filesystem::path codex_home_dir()
    {
        if (const auto home = getenv_string("CODEX_HOME"); home && !home->empty())
            return std::filesystem::path(*home);
        for (const char* name : {"USERPROFILE", "HOME"})
        {
            if (const auto base = getenv_string(name); base && !base->empty())
                return std::filesystem::path(*base) / ".codex";
        }
        return {};
    }

    std::optional<std::string> read_codex_config_default_model()
    {
        const auto dir = codex_home_dir();
        if (dir.empty())
            return std::nullopt;
        std::ifstream in(dir / "config.toml", std::ios::binary);
        if (!in)
            return std::nullopt;
        std::ostringstream text;
        text << in.rdbuf();
        return codex_config_default_model(text.str());
    }

    std::expected<std::vector<CodexModelInfo>, std::string> probe_codex_models(const std::string& command_line,
        const std::filesystem::path& cwd, std::string_view client_version, std::chrono::milliseconds timeout)
    {
        // The configured line as a CommandSpec
        // (rendered verbatim on Windows), no env changes, stderr apart so
        // stdout stays the byte-exact protocol stream.
        Platform::CommandSpec probe = Platform::CommandSpec::from_command_line(command_line);
        probe.cwd = cwd;
        probe.separate_stderr = true;
        auto spawned = AgentProcess::spawn(probe);
        if (!spawned)
            return std::unexpected("could not start the Codex app-server: " + spawned.error().message);
        std::unique_ptr<AgentProcess> process = std::move(*spawned);

        // The probe owns this child and nothing else does: always reap it.
        struct Reap
        {
            AgentProcess& process;
            ~Reap()
            {
                process.kill();
            }
        } reap{*process};

        const auto deadline = Clock::now() + timeout;
        std::string buffer;
        const auto send = [&](const Json& frame) -> std::expected<void, std::string> {
            if (auto written = process->write_input(frame.dump() + "\n", deadline); !written)
                return std::unexpected("could not write to the Codex app-server: " + written.error().message);
            return {};
        };
        // Waits for the response carrying `id`; an error response is its text.
        const auto await = [&](const std::string& id) -> std::expected<Json, std::string> {
            std::optional<Json> response;
            const bool got = pump_until(*process, buffer, deadline, [&](const Json& frame) {
                if (frame.contains("method") || !frame.contains("id") || frame.at("id") != id)
                    return false; // a notification or another request's reply
                response = frame;
                return true;
            });
            if (!got || !response)
                return std::unexpected("the Codex app-server did not answer in time");
            if (response->contains("error"))
                return std::unexpected(frame_error_text(*response));
            if (!response->contains("result"))
                return std::unexpected("the Codex app-server reply carried no result");
            return response->at("result");
        };

        if (auto ok = send(Json{{"id", "kaarne-models-1"}, {"method", "initialize"},
                {"params", {{"clientInfo", {{"name", "kaarne"}, {"title", "Kaarne"}, {"version", std::string(client_version)}}}}}});
            !ok)
            return std::unexpected(ok.error());
        if (auto init = await("kaarne-models-1"); !init)
            return std::unexpected(init.error());
        if (auto ok = send(Json{{"method", "initialized"}}); !ok)
            return std::unexpected(ok.error());

        std::vector<CodexModelInfo> models;
        std::string cursor;
        for (int page_number = 0; page_number < 20; ++page_number)
        {
            const std::string id = "kaarne-models-" + std::to_string(page_number + 2);
            Json params{{"limit", 100}, {"includeHidden", true}};
            if (!cursor.empty())
                params["cursor"] = cursor;
            if (auto ok = send(Json{{"id", id}, {"method", "model/list"}, {"params", std::move(params)}}); !ok)
                return std::unexpected(ok.error());
            auto result = await(id);
            if (!result)
                return std::unexpected(result.error());
            auto page = parse_codex_model_list_page(result->dump());
            if (!page)
                return std::unexpected(page.error());
            for (auto& model : page->models)
                models.push_back(std::move(model));
            cursor = std::move(page->next_cursor);
            if (cursor.empty())
                break;
        }
        codex_model_cache_store(models);
        return models;
    }

    bool looks_like_claude_model(std::string_view model)
    {
        std::string lowered;
        for (const char c : trim(model))
            lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (lowered.starts_with("claude"))
            return true;
        // The Claude aliases, with an optional context suffix: `opus`, `sonnet[1m]`, `haiku`.
        const auto bracket = lowered.find('[');
        const std::string_view head = std::string_view(lowered).substr(0, bracket);
        return head == "opus" || head == "sonnet" || head == "haiku" || head == "opusplan" || head == "fable";
    }

    std::expected<std::string, std::string> resolve_codex_launch_model(std::string_view requested,
        const std::string& command_line, const std::filesystem::path& cwd, std::string_view client_version,
        bool refuse_unverified, std::string* unverified_note)
    {
        const auto wanted = trim(requested);
        if (wanted.empty())
            return read_codex_config_default_model().value_or(std::string{});
        auto models = probe_codex_models(command_line, cwd, client_version);
        if (!models || models->empty())
        {
            const std::string why = !models ? models.error() : std::string("the Codex model list was empty");
            const bool claude_shaped = looks_like_claude_model(wanted);
            // A Claude model name is never a Codex slug: with no catalogue to prove otherwise it is a profile's
            // Claude model leaking into a Codex launch, so it is refused whoever launches.
            if (refuse_unverified || claude_shaped)
            {
                return std::unexpected("The Codex model list could not be fetched (" + why + "), so the model '" +
                    std::string(wanted) + "' cannot be verified" +
                    (claude_shaped ? " and looks like a Claude model, which Codex cannot run" : "") +
                    ". Refusing the launch rather than passing an unchecked model through; retry once the Codex "
                    "app-server answers, or launch with a Codex model slug.");
            }
            // Fail-open for a non-gate launch: the provider's own refusal stays the backstop, but it is surfaced.
            if (unverified_note != nullptr)
                *unverified_note = "the Codex model list could not be fetched (" + why + "); the model '" +
                    std::string(wanted) + "' was passed to Codex unverified";
            return std::string(wanted);
        }
        return resolve_codex_model(wanted, *models);
    }

    bool codex_approval_policy_valid(std::string_view value)
    {
        // codex-cli 0.160.0 AskForApproval string enum (SCH/v2/ThreadStartParams.json).
        // `on-failure` is NOT in it; `granular` is a table, never a string.
        return value == "untrusted" || value == "on-request" || value == "never";
    }

    bool codex_config_approval_policy_is_table(std::string_view toml_text)
    {
        constexpr std::string_view key = "approval_policy";
        std::istringstream lines{std::string(toml_text)};
        std::string raw;
        bool top_level = true;
        while (std::getline(lines, raw))
        {
            const auto line = trim(raw);
            if (line.empty() || line.front() == '#')
                continue;
            if (line.front() == '[')
            {
                top_level = false;
                // `[approval_policy]`, `[approval_policy.granular]`, `[ "approval_policy" . x ]`
                std::string_view inner = line;
                while (!inner.empty() && (inner.front() == '[' || inner.front() == ' ' || inner.front() == '\t' || inner.front() == '"' || inner.front() == '\''))
                    inner.remove_prefix(1);
                if (inner.substr(0, key.size()) == key)
                {
                    const auto rest = inner.substr(key.size());
                    if (rest.empty() || rest.front() == '.' || rest.front() == ']' || rest.front() == ' ' || rest.front() == '"' || rest.front() == '\'' || rest.front() == '\t')
                        return true;
                }
                continue;
            }
            if (!top_level)
                continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const auto name = trim(std::string_view(line).substr(0, eq));
            const auto value = trim(std::string_view(line).substr(eq + 1));
            if (name == key && !value.empty() && value.front() == '{')
                return true; // inline table: approval_policy = { granular = { ... } }
            if (name.size() > key.size() && name.substr(0, key.size()) == key && name[key.size()] == '.')
                return true; // dotted key: approval_policy.granular = { ... }
        }
        return false;
    }

    bool codex_sandbox_mode_valid(std::string_view value)
    {
        return value == "read-only" || value == "workspace-write" || value == "danger-full-access";
    }

    CodexLaunchPolicy resolve_codex_launch_policy(std::string_view project_toml, std::string_view user_toml)
    {
        CodexLaunchPolicy policy;
        const auto decide = [&](std::string_view key, bool (*valid)(std::string_view), std::string& value, std::string& source) {
            for (const auto& [layer, text] : {std::pair<const char*, std::string_view>{"project", project_toml},
                                              std::pair<const char*, std::string_view>{"user", user_toml}})
            {
                if (key == "approval_policy" && codex_config_approval_policy_is_table(text))
                {
                    // `granular` (a table) is valid in codex-cli 0.160.0, but the policy is
                    // carried as a plain string end to end (thread/start params, the proxy
                    // wire, the agent_session TEXT column); a table would need a harness /
                    // route / schema change. Refused by name, never silently dropped.
                    policy.warnings.push_back("Codex approval_policy in the " + std::string(layer) +
                                              " config.toml is a table (granular), which Kaarne does not support yet; using the safe default \"" +
                                              value + "\".");
                    return;
                }
                const auto configured = codex_config_top_level_string(text, key);
                if (!configured)
                    continue;
                if (key == "approval_policy" && *configured == "on-failure")
                {
                    policy.warnings.push_back("Codex approval_policy \"on-failure\" in the " + std::string(layer) +
                                              " config.toml is not accepted by codex-cli 0.160.0 (accepted: untrusted, on-request, never); using the safe default \"" +
                                              value + "\".");
                    return;
                }
                if (!valid(*configured))
                {
                    // Never pass an unknown string through, never widen: the
                    // safe default stays and the launch says why.
                    policy.warnings.push_back("Codex " + std::string(key) + " \"" + *configured + "\" in the " + layer +
                                              " config.toml is not a recognised value; using the safe default \"" + value + "\".");
                    return;
                }
                value = *configured;
                source = layer;
                return;
            }
        };
        decide("approval_policy", &codex_approval_policy_valid, policy.approval_policy, policy.approval_source);
        decide("sandbox_mode", &codex_sandbox_mode_valid, policy.sandbox, policy.sandbox_source);
        return policy;
    }

    namespace
    {
        [[nodiscard]] std::string read_text_file(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return {};
            std::ostringstream text;
            text << in.rdbuf();
            return text.str();
        }

        // The one walk-up: visits <dir>/.codex/config.toml for `cwd` and each
        // ancestor (nearest first), stopping after the repo root (a `.git`
        // entry) -- the project layer codex itself reads. `visit(path)` returns
        // true to stop. Bounded; unreadable = absent.
        template <typename Visit>
        void walk_project_codex_configs(const std::filesystem::path& cwd, Visit visit)
        {
            std::error_code ec;
            auto dir = cwd;
            for (int depth = 0; depth < 32 && !dir.empty(); ++depth)
            {
                const auto candidate = dir / ".codex" / "config.toml";
                if (std::filesystem::is_regular_file(candidate, ec) && visit(candidate))
                    return;
                if (std::filesystem::exists(dir / ".git", ec))
                    return;
                const auto parent = dir.parent_path();
                if (parent == dir)
                    return;
                dir = parent;
            }
        }

        // The nearest project config's text (empty = none).
        [[nodiscard]] std::string read_project_codex_config(const std::filesystem::path& cwd)
        {
            std::string text;
            walk_project_codex_configs(cwd, [&](const std::filesystem::path& candidate) {
                text = read_text_file(candidate);
                return true;
            });
            return text;
        }

        // `a . "b" . 'c'` -> {a, b, c}; nullopt when a quote is unterminated.
        [[nodiscard]] std::optional<std::vector<std::string>> split_toml_dotted_key(std::string_view key)
        {
            std::vector<std::string> parts;
            std::string current;
            char quote = 0;
            bool quoted = false;
            for (const char c : key)
            {
                if (quote != 0)
                {
                    if (c == quote)
                        quote = 0;
                    else
                        current.push_back(c);
                }
                else if (c == '"' || c == '\'')
                {
                    quote = c;
                    quoted = true;
                }
                else if (c == '.')
                {
                    parts.push_back(quoted ? current : trim(current));
                    current.clear();
                    quoted = false;
                }
                else if (!std::isspace(static_cast<unsigned char>(c)))
                    current.push_back(c);
            }
            if (quote != 0)
                return std::nullopt;
            parts.push_back(quoted ? current : trim(current));
            return parts;
        }
    } // namespace

    bool codex_config_declares_kaarne_mcp(std::string_view toml_text)
    {
        std::istringstream lines{std::string(toml_text)};
        std::string raw;
        while (std::getline(lines, raw))
        {
            const auto line = trim(raw);
            // A table header only: `[` first (not `[[`, an array of tables), `]` closes it, and
            // only whitespace or a comment may follow. A comment line, a key/value line and a
            // substring inside a value never start with `[`.
            if (line.size() < 3 || line.front() != '[' || line[1] == '[')
                continue;
            const auto close = line.find(']');
            if (close == std::string::npos)
                continue;
            const auto rest = trim(std::string_view(line).substr(close + 1));
            if (!rest.empty() && rest.front() != '#')
                continue;
            const auto parts = split_toml_dotted_key(std::string_view(line).substr(1, close - 1));
            if (parts && parts->size() == 2 && (*parts)[0] == "mcp_servers" && is_mcp_config_key((*parts)[1]))
                return true;
        }
        return false;
    }

    CodexKaarneMcpConfig find_codex_kaarne_mcp_config(const std::filesystem::path& dir)
    {
        CodexKaarneMcpConfig result;
        walk_project_codex_configs(dir, [&](const std::filesystem::path& candidate) {
            if (!codex_config_declares_kaarne_mcp(read_text_file(candidate)))
                return false; // this layer lacks it; a config nearer the repo root may still declare it
            result.found = true;
            result.path = candidate;
            return true;
        });
        return result;
    }

    CodexLaunchPolicy read_codex_launch_policy(const std::filesystem::path& cwd)
    {
        std::string user_text;
        if (const auto home = codex_home_dir(); !home.empty())
            user_text = read_text_file(home / "config.toml");
        return resolve_codex_launch_policy(read_project_codex_config(cwd), user_text);
    }

    CodexLaunchPolicy resolve_resume_launch_policy(const CodexLaunchPolicy& fs,
        const std::optional<std::string>& row_approval_policy, const std::optional<std::string>& row_sandbox)
    {
        CodexLaunchPolicy policy = fs;
        if (policy.approval_source == "default" && row_approval_policy && codex_approval_policy_valid(*row_approval_policy))
        {
            policy.approval_policy = *row_approval_policy;
            policy.approval_source = "row";
        }
        if (policy.sandbox_source == "default" && row_sandbox && codex_sandbox_mode_valid(*row_sandbox))
        {
            policy.sandbox = *row_sandbox;
            policy.sandbox_source = "row";
        }
        return policy;
    }

    std::optional<std::string> codex_cli_version_from_user_agent(std::string_view user_agent)
    {
        const auto text = trim(user_agent);
        const auto slash = text.find('/');
        if (slash == std::string::npos || slash == 0)
            return std::nullopt;
        // The leading product token must be one word ("kaarne/0.173.0 (...)").
        if (text.find_first_of(" 	") < slash)
            return std::nullopt;
        std::size_t end = slash + 1;
        while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end])))
            ++end;
        const auto version = text.substr(slash + 1, end - slash - 1);
        if (version.empty() || !std::isdigit(static_cast<unsigned char>(version.front())))
            return std::nullopt;
        return version;
    }

    std::optional<std::string> codex_launch_directory_warning(const std::filesystem::path& working_dir)
    {
        if (!working_dir.empty() &&
            (resolves_under(central_worktrees_root(), working_dir) || resolves_under(central_quick_chat_root(), working_dir)))
            return std::nullopt;
        if (!working_dir.empty())
        {
            if (const auto configured = find_codex_kaarne_mcp_config(working_dir); configured.found)
                return "Codex is launching in \"" + working_dir.generic_string() +
                       "\", which is not a Kaarne-provisioned worktree or quick-chat directory, but Codex will read \"" +
                       configured.path.generic_string() +
                       "\", which declares [mcp_servers." + std::string(Brand::kMcpConfigKey) + "]. That config is not Kaarne-provisioned: its approvals, sandbox and "
                       "daemon sidecar are whatever that file says, and the provisioned AGENTS.md is not available there.";
        }
        return "Codex is launching in \"" + working_dir.generic_string() +
               "\", which is not a Kaarne-provisioned worktree or quick-chat directory: the session will not get the Kaarne MCP "
               "server or the provisioned AGENTS.md there. Launch with a worktree (useWorktree) or leave the directory empty "
               "for the quick-chat default.";
    }
} // namespace kaarne::Orchestrator
