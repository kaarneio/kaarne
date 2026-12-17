// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/ModelHost/ModelHostProcess.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/ModelHost/Fit.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/StopPolicy.hpp"
#include "kaarne/Platform/ProcessTable.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Providers/LlamaServerClient.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>

// See ModelHostProcess.hpp.
namespace kaarne::ModelHost
{
    namespace
    {
        using nlohmann::json;

        [[nodiscard]] std::string entry_label(std::size_t index, const std::string& name)
        {
            return "servers[" + std::to_string(index) + "]" + (name.empty() ? std::string{} : " (\"" + name + "\")");
        }

        [[nodiscard]] bool valid_server_name(const std::string& name)
        {
            if (name.empty() || name.size() > 64)
            {
                return false;
            }
            return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '_' || c == '-'; });
        }

        [[nodiscard]] bool valid_env_name(const std::string& name)
        {
            if (name.empty() || name.size() > 128 || std::isdigit(static_cast<unsigned char>(name.front())))
            {
                return false;
            }
            return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
        }

        // "C:\x", "C:/x", "\\server\share" or "/x": absolute on any platform the
        // file may be read on (the check is on the text, not the host OS).
        [[nodiscard]] bool absolute_path_text(const std::string& text)
        {
            if (text.empty() || text.find('\0') != std::string::npos)
            {
                return false;
            }
            if (text.front() == '/' || text.starts_with("\\\\"))
            {
                return true;
            }
            return text.size() >= 3 && std::isalpha(static_cast<unsigned char>(text[0])) && text[1] == ':' && (text[2] == '\\' || text[2] == '/');
        }

        [[nodiscard]] bool has_control_char(const std::string& text)
        {
            return std::any_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
        }

        // The part of "store:<name>[:tag]" after the prefix.
        [[nodiscard]] bool valid_store_model_name(const std::string& name)
        {
            if (name.empty() || name.size() > 200 || name.find("..") != std::string::npos)
            {
                return false;
            }
            return std::all_of(
                name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == ':' || c == '/'; });
        }

        [[nodiscard]] std::string lower(std::string text)
        {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        [[nodiscard]] std::string utc_now_text()
        {
            const std::time_t now = std::time(nullptr);
            std::tm utc{};
            char stamp[32] = "";
            if (Platform::utc_tm(now, utc))
            {
                std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
            }
            return stamp;
        }

        [[nodiscard]] std::optional<std::string> read_text(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

    } // namespace

    // Sibling .tmp, then rename over the target. A rename can be refused
    // for a moment while a reader holds the file open without delete
    // sharing; three short retries, then give up (the next change writes
    // again).
    bool write_text_atomically(const std::filesystem::path& path, const std::string& text)
    {
        std::error_code ec;
        if (path.has_parent_path())
        {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        auto tmp = path;
        tmp += "." + std::to_string(Platform::current_pid()) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return false;
            }
            out << text;
            if (!out)
            {
                return false;
            }
        }
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            std::filesystem::rename(tmp, path, ec);
            if (!ec)
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        std::filesystem::remove(tmp, ec);
        return false;
    }

    namespace
    {
        [[nodiscard]] bool is_ipv4_loopback(std::string_view text)
        {
            // a.b.c.d, each 0..255, a == 127
            int parts[4] = {0, 0, 0, 0};
            std::size_t pos = 0;
            for (int i = 0; i < 4; ++i)
            {
                const std::size_t end = i < 3 ? text.find('.', pos) : text.size();
                if (end == std::string_view::npos || end == pos || end - pos > 3)
                {
                    return false;
                }
                int value = 0;
                const auto result = std::from_chars(text.data() + pos, text.data() + end, value);
                if (result.ec != std::errc{} || result.ptr != text.data() + end || value > 255)
                {
                    return false;
                }
                parts[i] = value;
                pos = end + 1;
            }
            return parts[0] == 127;
        }

        [[nodiscard]] json optional_int(const std::optional<int>& value)
        {
            return value ? json(*value) : json(nullptr);
        }
    } // namespace

    bool is_loopback_bind(std::string_view bind)
    {
        if (bind == "localhost" || bind == "::1" || bind == "[::1]")
        {
            return true;
        }
        return is_ipv4_loopback(bind);
    }

    std::expected<HostConfig, std::string> parse_host_config(std::string_view json_text)
    {
        const json doc = json::parse(json_text, nullptr, false);
        if (doc.is_discarded())
        {
            return std::unexpected(std::string("not valid JSON"));
        }
        if (!doc.is_object())
        {
            return std::unexpected(std::string("the top level must be an object {\"servers\": [...]}"));
        }
        for (const auto& [key, value] : doc.items())
        {
            (void)value;
            if (key != "servers" && key != "device" && key != "modelStore")
            {
                return std::unexpected("unknown top-level field \"" + key + "\" (only \"servers\", \"device\", \"modelStore\")");
            }
        }
        HostConfig config;
        if (const auto device = doc.find("device"); device != doc.end())
        {
            if (!device->is_object())
            {
                return std::unexpected(std::string("\"device\" must be an object {\"ramBudgetGb\": n}"));
            }
            for (const auto& [key, value] : device->items())
            {
                (void)value;
                if (key != "ramBudgetGb")
                {
                    return std::unexpected("device: unknown field \"" + key + "\" (only \"ramBudgetGb\")");
                }
            }
            if (const auto budget = device->find("ramBudgetGb"); budget != device->end())
            {
                if (!budget->is_number_integer() || budget->get<long long>() < 1 || budget->get<long long>() > (1 << 20))
                {
                    return std::unexpected(std::string("device: \"ramBudgetGb\" must be an integer 1..1048576"));
                }
                config.ram_budget_gb = static_cast<int>(budget->get<long long>());
            }
        }
        if (const auto store = doc.find("modelStore"); store != doc.end())
        {
            if (!store->is_string() || !absolute_path_text(store->get<std::string>()) || has_control_char(store->get<std::string>()))
            {
                return std::unexpected(std::string("\"modelStore\" must be an absolute path (a string, no control characters)"));
            }
            config.model_store = store->get<std::string>();
        }
        const auto servers = doc.find("servers");
        if (servers == doc.end() || !servers->is_array())
        {
            return std::unexpected(std::string("\"servers\" must be an array"));
        }

        static const std::set<std::string> kFields{
            "name", "kind", "binary", "model", "modelSource", "contextTokens", "parallel", "bind", "port", "apiKeyRef", "runtime",
            "generateKey", "allowUnauthenticated"};
        std::set<std::string> names;
        std::set<std::pair<std::string, int>> endpoints;
        for (std::size_t i = 0; i < servers->size(); ++i)
        {
            const json& item = (*servers)[i];
            if (!item.is_object())
            {
                return std::unexpected(entry_label(i, "") + " must be an object");
            }
            ServerEntry entry;
            if (const auto name = item.find("name"); name != item.end() && name->is_string())
            {
                entry.name = name->get<std::string>();
            }
            const std::string label = entry_label(i, entry.name);
            if (!valid_server_name(entry.name))
            {
                return std::unexpected(label + ": \"name\" is required: 1-64 characters of A-Z a-z 0-9 . _ -");
            }
            for (const auto& [key, value] : item.items())
            {
                (void)value;
                if (!kFields.contains(key))
                {
                    return std::unexpected(label + ": unknown field \"" + key + "\"");
                }
            }
            const auto string_field = [&](const char* key, bool required, std::string& out) -> std::optional<std::string> {
                const auto it = item.find(key);
                if (it == item.end())
                {
                    if (required)
                    {
                        return label + ": \"" + key + "\" is required";
                    }
                    return std::nullopt;
                }
                if (!it->is_string())
                {
                    return label + ": \"" + key + "\" must be a string";
                }
                out = it->get<std::string>();
                return std::nullopt;
            };
            const auto int_field = [&](const char* key, bool required, int min, int max, int& out) -> std::optional<std::string> {
                const auto it = item.find(key);
                if (it == item.end())
                {
                    if (required)
                    {
                        return label + ": \"" + key + "\" is required";
                    }
                    return std::nullopt;
                }
                if (!it->is_number_integer() || it->get<long long>() < min || it->get<long long>() > max)
                {
                    return label + ": \"" + key + "\" must be an integer " + std::to_string(min) + ".." + std::to_string(max);
                }
                out = static_cast<int>(it->get<long long>());
                return std::nullopt;
            };

            std::string kind;
            if (auto error = string_field("kind", true, kind))
            {
                return std::unexpected(*error);
            }
            if (kind == "ollama")
            {
                entry.desired.kind = ServerKind::ollama;
            }
            else if (kind == "llama_server" || kind == "llama-server")
            {
                entry.desired.kind = ServerKind::llama_server;
            }
            else
            {
                return std::unexpected(label + ": \"kind\" must be \"ollama\" or \"llama_server\", not \"" + kind + "\"");
            }
            std::string source;
            std::optional<std::string> error;
            if ((error = string_field("binary", false, entry.desired.binary)) || (error = string_field("model", false, entry.desired.model))
                || (error = string_field("modelSource", false, source)) || (error = string_field("apiKeyRef", false, entry.api_key_ref)))
            {
                return std::unexpected(*error);
            }
            entry.desired.bind = "127.0.0.1";
            if ((error = string_field("bind", false, entry.desired.bind)))
            {
                return std::unexpected(*error);
            }
            if (source.empty() || source == "file")
            {
                entry.desired.model_source = ModelSource::file;
            }
            else if (source == "hf_repo")
            {
                entry.desired.model_source = ModelSource::hf_repo;
            }
            else
            {
                return std::unexpected(label + ": \"modelSource\" must be \"file\" or \"hf_repo\"");
            }
            entry.desired.parallel = 1;
            if ((error = int_field("contextTokens", true, 1, 1 << 24, entry.desired.context_tokens))
                || (error = int_field("parallel", false, 1, 256, entry.desired.parallel))
                || (error = int_field("port", true, 1, 65535, entry.desired.port)))
            {
                return std::unexpected(*error);
            }
            if (const auto runtime = item.find("runtime"); runtime != item.end())
            {
                auto parsed = parse_runtime(*runtime, entry.desired.kind);
                if (!parsed)
                {
                    return std::unexpected(label + ": runtime: " + parsed.error());
                }
                entry.desired.runtime = std::move(*parsed);
            }
            const bool store_model = entry.desired.kind == ServerKind::llama_server && entry.desired.model.starts_with(kStoreModelPrefix);
            if (store_model)
            {
                if (entry.desired.model_source != ModelSource::file)
                {
                    return std::unexpected(label + ": a \"store:\" model needs \"modelSource\": \"file\"");
                }
                if (!valid_store_model_name(entry.desired.model.substr(kStoreModelPrefix.size())))
                {
                    return std::unexpected(label + ": \"model\" \"" + entry.desired.model + "\" is not store:<name>[:tag] (letters, digits . _ - : /)");
                }
                if (config.model_store.empty())
                {
                    return std::unexpected(label + ": \"model\" names the model store but the file has no \"modelStore\"");
                }
            }
            if (store_model || entry.desired.kind == ServerKind::ollama)
            {
                entry.desired.model_store = config.model_store;
            }
            if (!entry.api_key_ref.empty() && !valid_env_name(entry.api_key_ref))
            {
                return std::unexpected(label + ": \"apiKeyRef\" is the NAME of an environment variable (A-Z a-z 0-9 _), not a key");
            }
            // The two opt-ins are booleans and each belongs to one kind.
            const auto bool_field = [&](const char* key, bool& out) -> std::optional<std::string> {
                const auto it = item.find(key);
                if (it == item.end())
                {
                    return std::nullopt;
                }
                if (!it->is_boolean())
                {
                    return label + ": \"" + key + "\" must be true or false";
                }
                out = it->get<bool>();
                return std::nullopt;
            };
            if ((error = bool_field("generateKey", entry.generate_key)) || (error = bool_field("allowUnauthenticated", entry.allow_unauthenticated)))
            {
                return std::unexpected(*error);
            }
            const bool llama = entry.desired.kind == ServerKind::llama_server;
            if (entry.generate_key && !llama)
            {
                return std::unexpected(label + ": \"generateKey\" is for llama_server (Ollama has no API key to set)");
            }
            if (entry.generate_key && !entry.api_key_ref.empty())
            {
                return std::unexpected(label + ": \"generateKey\" and \"apiKeyRef\" both name where the key comes from; use one");
            }
            if (entry.allow_unauthenticated && llama)
            {
                return std::unexpected(label + ": \"allowUnauthenticated\" is for ollama; llama_server has a key (\"generateKey\" or \"apiKeyRef\")");
            }
            if (!is_loopback_bind(entry.desired.bind))
            {
                if (llama && !entry_has_key(entry))
                {
                    return std::unexpected(label + ": bind \"" + entry.desired.bind
                        + "\" is not a loopback address and llama-server would listen on the network without a key -- refused. Set "
                          "\"generateKey\": true (the host makes a key, keeps it in this machine's secret store and shows it once with "
                          "`" + Brand::brand_command("model-host key ") + entry.name + "`) or \"apiKeyRef\" (the NAME of an environment variable that holds one), "
                          "or use 127.0.0.1.");
                }
                if (!llama && !entry.allow_unauthenticated)
                {
                    return std::unexpected(label + ": bind \"" + entry.desired.bind
                        + "\" is not a loopback address and Ollama has no login: anyone who can reach that port could use, pull and delete "
                          "this machine's models -- refused. Write \"allowUnauthenticated\": true in this file yourself to accept that, or "
                          "use 127.0.0.1.");
                }
            }
            // The recipe's own checks (model present, key allowed for this
            // kind, ...), with a stand-in key so a key reference is checked
            // the way the real start will use it.
            DesiredState probe = entry.desired;
            probe.api_key = entry_has_key(entry) ? std::string("x") : std::string{};
            if (store_model)
            {
                probe.model = "store-resolved.gguf"; // the real path comes from the store index when the server starts
            }
            if (const auto recipe = build_recipe(probe); !recipe)
            {
                return std::unexpected(label + ": " + recipe.error().message);
            }
            if (!names.insert(lower(entry.name)).second)
            {
                return std::unexpected(label + ": duplicate name");
            }
            if (!endpoints.insert({probe_host_for_bind(entry.desired.bind), entry.desired.port}).second)
            {
                return std::unexpected(label + ": port " + std::to_string(entry.desired.port) + " is already used by another server");
            }
            config.servers.push_back(std::move(entry));
        }
        return config;
    }

    bool same_entry(const ServerEntry& a, const ServerEntry& b)
    {
        const auto& x = a.desired;
        const auto& y = b.desired;
        return a.name == b.name && a.api_key_ref == b.api_key_ref && a.generate_key == b.generate_key
            && a.allow_unauthenticated == b.allow_unauthenticated && x.kind == y.kind && x.binary == y.binary && x.model == y.model
            && x.model_source == y.model_source && x.context_tokens == y.context_tokens && x.parallel == y.parallel && x.bind == y.bind
            && x.port == y.port && x.runtime == y.runtime && x.model_store == y.model_store;
    }

    namespace
    {
        // R-2: `next` differs from `current` in runtime knobs only, and
        // restart_required() says the running server takes them as they are.
        [[nodiscard]] bool runtime_only_without_restart(const ServerEntry& current, const ServerEntry& next)
        {
            ServerEntry same_runtime = next;
            same_runtime.desired.runtime = current.desired.runtime;
            return same_entry(current, same_runtime)
                && !restart_required(current.desired.kind, current.desired.runtime, next.desired.runtime);
        }
    } // namespace

    std::optional<int> default_context_probe(const ProbeTarget& target)
    {
        if (target.kind != ServerKind::llama_server)
        {
            return std::nullopt;
        }
        auto client = Providers::LlamaServerClient::create({.base_url = target.base_url, .token = target.api_key, .allow_remote = true});
        if (!client)
        {
            return std::nullopt;
        }
        const auto props = client->props();
        if (!props || props->n_ctx_per_slot <= 0)
        {
            return std::nullopt;
        }
        return props->n_ctx_per_slot;
    }

    std::string_view host_state_name(HostState state)
    {
        switch (state)
        {
        case HostState::running:
            return "running";
        case HostState::stopping:
            return "stopping";
        case HostState::stopped:
            return "stopped";
        }
        return "unknown";
    }

    std::string status_json(const HostReport& report, std::string_view updated_at)
    {
        json servers = json::array();
        for (const auto& server : report.servers)
        {
            const auto& s = server.status;
            json runtime = nullptr;
            if (!server.entry.desired.runtime.empty())
            {
                json applied = json::object();
                for (const auto& knob : applied_knobs(server.entry.desired.kind, server.entry.desired.runtime))
                {
                    // `effective` = the running server's own read-back (R-2's
                    // post-ready step: Ollama /api/show of the derived model,
                    // llama-server /props); null = not read / "as set".
                    json effective = nullptr;
                    if (const auto read = server.effective_runtime.find(knob.key); read != server.effective_runtime.end())
                    {
                        effective = json::parse(read->second, nullptr, false);
                        if (effective.is_discarded())
                        {
                            effective = nullptr;
                        }
                    }
                    applied[knob.key] = json{{"value", json::parse(knob.value)}, {"via", knob.via}, {"effective", std::move(effective)}};
                }
                runtime = json{{"configured", to_json(server.entry.desired.runtime)}, {"applied", std::move(applied)},
                    {"derivedModel", server.derived_model ? json(*server.derived_model) : json(nullptr)}};
            }
            json item{
                {"name", server.entry.name},
                {"kind", server_kind_name(server.entry.desired.kind)},
                {"state", supervisor_state_name(s.state)},
                {"reason", s.reason},
                {"pid", s.pid ? json(*s.pid) : json(nullptr)},
                {"startToken", s.pid ? json(s.start_token) : json(nullptr)},
                {"contextTokens", server.entry.desired.context_tokens},
                {"effectiveContextTokens", optional_int(server.effective_context)},
                {"parallel", server.entry.desired.parallel},
                {"bind", server.entry.desired.bind},
                {"port", server.entry.desired.port},
                {"restarts", server.restarts},
                {"configRestarts", server.config_restarts},
                {"spawns", s.spawns},
                {"consecutiveFailures", s.consecutive_failures},
                {"lastExitCode", optional_int(s.last_exit_code)},
                {"lastError", server.last_error.empty() ? json(nullptr) : json(server.last_error)},
                {"foreign", s.foreign},
                {"commandLine", s.command_line},
                {"healthUrl", s.health_base_url},
                {"apiKeyRef", server.entry.api_key_ref.empty() ? json(nullptr) : json(server.entry.api_key_ref)},
                // What is exposed and how it is protected. Never a key.
                {"lan", !is_loopback_bind(server.entry.desired.bind)},
                {"keyed", entry_has_key(server.entry)},
                {"keySource", server.entry.generate_key ? json("generated") : server.entry.api_key_ref.empty() ? json(nullptr) : json("env")},
                {"allowUnauthenticated", server.entry.allow_unauthenticated},
            };
            if (!runtime.is_null())
            {
                item["runtime"] = std::move(runtime);
            }
            if (!server.fit_json.empty())
            {
                // F-1: absent = today's bytes (no provider, or the model's size is unknown).
                const json fit = json::parse(server.fit_json, nullptr, false);
                if (fit.is_object())
                {
                    item["fit"] = fit;
                    item["budgetWarning"] = server.budget_warning.empty() ? json(nullptr) : json(server.budget_warning);
                }
            }
            servers.push_back(std::move(item));
        }
        json doc{
            {"state", host_state_name(report.state)},
            {"pid", report.pid},
            {"startToken", report.start_token},
            {"config", report.config_path},
            {"configError", report.config_error ? json(*report.config_error) : json(nullptr)},
            {"recovered", report.recovered},
            {"updatedAt", std::string(updated_at)},
            {"servers", std::move(servers)},
        };
        if (!report.model_store.empty())
        {
            doc["modelStore"] = report.model_store;
        }
        if (report.ram_budget_gb || !report.device_json.empty())
        {
            json device = json::object();
            if (!report.device_json.empty())
            {
                const json sampled = json::parse(report.device_json, nullptr, false);
                if (sampled.is_object())
                {
                    device = sampled;
                }
            }
            device["ramBudgetGb"] = report.ram_budget_gb ? json(*report.ram_budget_gb) : json(nullptr);
            doc["device"] = std::move(device);
        }
        if (report.control)
        {
            const auto& c = *report.control;
            doc["control"] = json{
                {"server", c.server},
                {"state", c.state},
                {"lastError", c.last_error.empty() ? json(nullptr) : json(c.last_error)},
                {"lastCommandId", c.last_command_id ? json(*c.last_command_id) : json(nullptr)},
            };
        }
        if (!report.extras_json.empty())
        {
            // S-2: pendingDownloads / downloads / markedForDeletion; a key the host wrote above wins.
            const json extras = json::parse(report.extras_json, nullptr, false);
            if (extras.is_object())
            {
                for (const auto& [key, value] : extras.items())
                {
                    if (!doc.contains(key))
                    {
                        doc[key] = value;
                    }
                }
            }
        }
        return doc.dump(2) + "\n";
    }

    // See the file comment of ModelHostProcess.hpp. The worker writes the result members, then `done` (release);
    // the owner reads `done` (acquire), then the results. `api_key` is owner-only (the redaction of the result).
    struct ModelHostProcess::BackgroundJob
    {
        int key = 0; // post_ready: the slot's generation at launch; model_facts: the spawn count asked for
        std::stop_source stop;
        std::atomic<bool> done{false};
        PostReadyResult post_ready;
        std::optional<ModelFacts> facts;
        std::optional<int> context; // R-2c: the context probe's reading (key = the spawn count it was asked for)
        std::string api_key;
    };

    // How many workers of this host run. Shared with every worker by shared_ptr: a worker left behind at shutdown
    // outlives the host safely. Never held across a hook, provider or supervisor call.
    struct ModelHostProcess::BackgroundSignal
    {
        std::mutex mutex;
        std::condition_variable cv;
        int running = 0;
    };

    ModelHostProcess::JobHandle ModelHostProcess::launch(std::function<void(BackgroundJob&)> work, int key)
    {
        auto job = std::make_shared<BackgroundJob>();
        job->key = key;
        auto signal = background_;
        {
            std::lock_guard<std::mutex> lock(signal->mutex);
            ++signal->running;
        }
        try
        {
            std::thread([job, signal, work = std::move(work)]() mutable {
                try
                {
                    work(*job);
                }
                catch (...)
                {
                    // `work` turns its own exceptions into a result; nothing escapes a worker.
                }
                work = nullptr; // the hook's copy goes before the host may learn the call ended
                job->done.store(true, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(signal->mutex);
                    --signal->running;
                }
                signal->cv.notify_all();
            }).detach();
        }
        catch (...)
        {
            std::lock_guard<std::mutex> lock(signal->mutex);
            --signal->running;
            return nullptr; // no thread: the caller reports it
        }
        return job;
    }

    bool ModelHostProcess::wait_background(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(background_->mutex);
        return background_->cv.wait_for(lock, timeout, [this] { return background_->running == 0; });
    }

    void ModelHostProcess::cancel_jobs(Slot& slot)
    {
        for (JobHandle* job : {&slot.post_ready_job, &slot.facts_job, &slot.probe_job})
        {
            if (*job)
            {
                (*job)->stop.request_stop();
                job->reset(); // detached: dropping the handle needs no join; its result is never read
            }
        }
    }

    void ModelHostProcess::invalidate_post_ready(Slot& slot)
    {
        ++slot.post_ready_generation;
        if (slot.post_ready_job)
        {
            // Kept until it returned (at most one in flight per server); its result is dropped by the generation.
            slot.post_ready_job->stop.request_stop();
        }
    }

    std::unique_ptr<ModelHostProcess> ModelHostProcess::create(HostOptions options)
    {
        return std::unique_ptr<ModelHostProcess>(new ModelHostProcess(std::move(options)));
    }

    ModelHostProcess::ModelHostProcess(HostOptions options)
        : options_(std::move(options)), context_probe_(options_.context_probe ? options_.context_probe : ContextProbe(&default_context_probe)),
          env_(options_.env ? options_.env : EnvLookup([](const std::string& name) { return getenv_string(name.c_str()); })),
          background_(std::make_shared<BackgroundSignal>())
    {
        std::lock_guard<std::mutex> lock(report_mutex_);
        report_.pid = Platform::current_pid();
        report_.start_token = Platform::current_start_token();
        report_.config_path = utf8_string(options_.config_path);
        report_.recovered = options_.recovered;
    }

    ModelHostProcess::~ModelHostProcess()
    {
        stop_all();
    }

    ModelHostProcess::Slot ModelHostProcess::make_slot(const ServerEntry& entry) const
    {
        Slot slot;
        slot.entry = entry;
        SupervisorOptions sup = options_.supervisor_template;
        sup.desired = entry.desired;
        if (!entry.api_key_ref.empty())
        {
            const auto key = env_(entry.api_key_ref);
            if (!key || key->empty())
            {
                slot.setup_error = "apiKeyRef " + entry.api_key_ref + " is not set in the model host's environment; not started";
                return slot;
            }
            sup.desired.api_key = *key;
            slot.api_key = *key;
        }
        else if (entry.generate_key)
        {
            if (!options_.generated_key)
            {
                slot.setup_error = "generateKey: no secret store to keep the key in; not started";
                return slot;
            }
            auto key = options_.generated_key(entry.name);
            if (!key || key->empty())
            {
                slot.setup_error = "generateKey: " + (key ? std::string("the stored key is empty") : key.error()) + "; not started";
                return slot;
            }
            sup.desired.api_key = *key;
            slot.api_key = std::move(*key);
        }
        if (entry.desired.kind == ServerKind::llama_server && entry.desired.model.starts_with(kStoreModelPrefix))
        {
            if (!options_.store_resolver)
            {
                slot.setup_error = "model " + entry.desired.model + ": store index not available yet; not started";
                return slot;
            }
            auto resolved = options_.store_resolver(entry.desired.model_store, entry.desired.model.substr(kStoreModelPrefix.size()));
            if (!resolved || resolved->empty())
            {
                slot.setup_error = "model " + entry.desired.model + ": " + (resolved ? std::string("not in the store") : resolved.error()) + "; not started";
                return slot;
            }
            sup.desired.model = *resolved;
            slot.resolved_model = *resolved;
        }
        if (!options_.log_dir.empty())
        {
            sup.log_path = options_.log_dir / (entry.name + ".log");
        }
        auto created = ModelServerSupervisor::create(std::move(sup));
        if (!created)
        {
            // Never echoes the key: build_recipe's errors do not carry it.
            slot.setup_error = created.error().message;
            return slot;
        }
        slot.supervisor = std::move(*created);
        slot.supervisor->start();
        return slot;
    }

    void ModelHostProcess::reload_config()
    {
        auto text = read_text(options_.config_path);
        if (!text)
        {
            if (!config_text_ || !config_text_->empty() || !config_error_)
            {
                config_error_ = "no config file at " + utf8_string(options_.config_path)
                    + (slots_.empty() ? std::string{} : " (it was removed; the servers keep their last settings)");
            }
            config_text_ = std::string{};
            return;
        }
        if (config_text_ && *config_text_ == *text)
        {
            return;
        }
        config_text_ = *text;
        auto config = parse_host_config(*text);
        if (!config)
        {
            // The previous state stays: nothing is stopped, started or changed.
            config_error_ = utf8_string(options_.config_path) + ": " + config.error()
                + (slots_.empty() ? std::string{} : "; the servers keep their last valid settings");
            return;
        }
        config_error_.reset();
        ram_budget_gb_ = config->ram_budget_gb;
        model_store_ = config->model_store;
        apply_config(*config);
    }

    void ModelHostProcess::apply_config(const HostConfig& config)
    {
        std::vector<Slot> next;
        next.reserve(config.servers.size());
        // Removed or changed servers stop FIRST (their ports may be what a
        // new entry asks for), unchanged ones are carried over untouched.
        std::vector<Slot> old = std::move(slots_);
        slots_.clear();
        std::vector<std::optional<Slot>> kept(config.servers.size());
        std::vector<std::optional<Slot>> replaced(config.servers.size());
        for (auto& slot : old)
        {
            const auto it = std::find_if(config.servers.begin(), config.servers.end(), [&](const ServerEntry& e) { return e.name == slot.entry.name; });
            const std::size_t index = static_cast<std::size_t>(std::distance(config.servers.begin(), it));
            if (it != config.servers.end() && same_entry(*it, slot.entry))
            {
                kept[index] = std::move(slot);
                continue;
            }
            if (it != config.servers.end() && slot.supervisor && runtime_only_without_restart(slot.entry, *it))
            {
                // R-2: only runtime knobs the running server takes without a
                // restart changed (Ollama sampling defaults of the derived
                // model). Same child; the post-ready step runs again for it.
                // The supervisor's own copy of the entry renders the same
                // command line and environment (restart_required said so).
                // A slot whose setup failed (no supervisor) is re-made as
                // before: the edit is the operator's retry.
                slot.entry = *it;
                invalidate_post_ready(slot); // a call for the old runtime is cancelled; its result no longer applies
                slot.post_ready_due = true;
                slot.post_ready_failures = 0;
                slot.post_ready_retry_at.reset();
                kept[index] = std::move(slot);
                continue;
            }
            cancel_jobs(slot); // R-2b: removed or replaced -- nothing in flight for it applies any more
            if (slot.supervisor)
            {
                slot.supervisor->stop();
            }
            if (it != config.servers.end())
            {
                replaced[index] = std::move(slot); // its counters carry over to the new server
            }
        }
        for (std::size_t i = 0; i < config.servers.size(); ++i)
        {
            if (kept[i])
            {
                next.push_back(std::move(*kept[i]));
                continue;
            }
            Slot slot = make_slot(config.servers[i]);
            if (replaced[i])
            {
                const Slot& previous = *replaced[i];
                slot.restarts_base = previous.restarts_base + (previous.supervisor ? previous.supervisor->status().restarts : 0) + 1;
                slot.config_restarts = previous.config_restarts + 1;
                slot.last_error = previous.last_error;
                if (previous.held)
                {
                    // A hold (model_stop) outlives a local edit of the entry;
                    // only a release (model_apply for it) or a restart ends it.
                    slot.held = true;
                    slot.hold_reason = previous.hold_reason;
                    if (slot.supervisor)
                    {
                        slot.supervisor->stop(); // started, nothing spawned yet: no child to kill
                    }
                }
            }
            next.push_back(std::move(slot));
        }
        replaced.clear(); // the replaced supervisors are destroyed here (already stopped)
        slots_ = std::move(next);
    }

    void ModelHostProcess::probe_contexts()
    {
        for (auto& slot : slots_)
        {
            if (!slot.supervisor)
            {
                continue;
            }
            const SupervisorStatus status = slot.supervisor->status();
            collect_probe(slot, status.spawns); // R-2c: a reading that returned since the last tick is applied now
            if (status.spawns != slot.probed_spawn)
            {
                // Another child than the one read (or none yet): what the old one said no longer holds.
                slot.effective_context.reset();
                slot.derived_model.reset();
                slot.effective_runtime.clear();
                invalidate_post_ready(slot);
                if (slot.probe_job)
                {
                    // R-2c: the old child's probe still runs (a stalled GET). At most one per server: this child's probe
                    // starts on the tick after that one returned; its reading is dropped (key != the spawn count).
                    slot.probe_job->stop.request_stop();
                }
                if (status.state != SupervisorState::ready || slot.probe_job)
                {
                    collect_post_ready(slot); // a returned call of the old child is dropped here
                    continue;
                }
                start_context_probe(slot, status);
                // A new child: the post-ready step is due for it, fresh.
                slot.post_ready_due = true;
                slot.post_ready_failures = 0;
                slot.post_ready_retry_at.reset();
            }
            // R-2b: a call that returned since the last tick is applied now; the next one starts on a worker.
            collect_post_ready(slot);
            if (slot.post_ready_due && !slot.post_ready_job && status.state == SupervisorState::ready && options_.post_ready
                && (!slot.post_ready_retry_at || Orchestrator::Clock::now() >= *slot.post_ready_retry_at))
            {
                start_post_ready(slot, status);
            }
        }
    }

    void ModelHostProcess::start_context_probe(Slot& slot, const SupervisorStatus& status)
    {
        const ProbeTarget target{.kind = slot.entry.desired.kind, .base_url = status.health_base_url, .api_key = slot.api_key};
        slot.probe_job = launch(
            [probe = context_probe_, target = std::move(target)](BackgroundJob& job) {
                try
                {
                    job.context = probe(target);
                }
                catch (...)
                {
                    job.context.reset();
                }
            },
            status.spawns);
        // (no worker thread: the context stays unread for this child)
        slot.probed_spawn = status.spawns;
    }

    void ModelHostProcess::collect_probe(Slot& slot, int spawns)
    {
        if (!slot.probe_job || !slot.probe_job->done.load(std::memory_order_acquire))
        {
            return;
        }
        const JobHandle job = std::move(slot.probe_job);
        slot.probe_job.reset();
        if (job->key == slot.probed_spawn && job->key == spawns)
        {
            slot.effective_context = job->context; // an older child's reading is dropped
        }
    }

    void ModelHostProcess::start_post_ready(Slot& slot, const SupervisorStatus& status)
    {
        std::string api_key = slot.api_key;
        slot.post_ready_job = launch(
            [hook = options_.post_ready, entry = slot.entry, base_url = status.health_base_url, api_key](BackgroundJob& job) {
                PostReadyResult result;
                try
                {
                    result = hook(PostReadyContext{.entry = entry, .base_url = base_url, .api_key = api_key, .stop = job.stop.get_token()});
                }
                catch (...)
                {
                    result = PostReadyResult{.derived_model = std::nullopt, .effective = {}, .error = "the post-ready step threw"};
                }
                job.post_ready = std::move(result);
            },
            slot.post_ready_generation);
        if (!slot.post_ready_job)
        {
            apply_post_ready(
                slot, PostReadyResult{.derived_model = std::nullopt, .effective = {}, .error = "no worker thread for the post-ready step"}, api_key);
            return;
        }
        slot.post_ready_job->api_key = std::move(api_key);
    }

    void ModelHostProcess::collect_post_ready(Slot& slot)
    {
        if (!slot.post_ready_job || !slot.post_ready_job->done.load(std::memory_order_acquire))
        {
            return;
        }
        const JobHandle job = std::move(slot.post_ready_job);
        slot.post_ready_job.reset();
        if (job->key == slot.post_ready_generation)
        {
            apply_post_ready(slot, std::move(job->post_ready), job->api_key);
        }
    }

    void ModelHostProcess::apply_post_ready(Slot& slot, PostReadyResult result, const std::string& api_key)
    {
        if (result.error.empty())
        {
            slot.derived_model = std::move(result.derived_model);
            slot.effective_runtime = std::move(result.effective);
            slot.post_ready_due = false;
            slot.post_ready_failures = 0;
            slot.post_ready_retry_at.reset();
            return;
        }
        // Failed: the server stays as it is (ready); the reason is lastError
        // (redacted again here: the hook must not carry the key, and this
        // makes sure). Bounded backoff on the Clock seam, then give up until
        // the next child or the next runtime change -- never once per tick.
        const auto& sup = options_.supervisor_template;
        ++slot.post_ready_failures;
        const int limit = std::max(1, sup.max_consecutive_failures);
        std::string why = redact_secret(result.error, api_key);
        if (slot.post_ready_failures >= limit)
        {
            slot.post_ready_due = false;
            slot.post_ready_retry_at.reset();
            why += " (post-ready step failed " + std::to_string(slot.post_ready_failures)
                + " times; not retried until the server restarts or its runtime changes)";
        }
        else
        {
            auto delay = sup.backoff_initial;
            for (int i = 1; i < slot.post_ready_failures && delay < sup.backoff_max; ++i)
            {
                delay *= 2;
            }
            delay = std::min(delay, sup.backoff_max);
            slot.post_ready_retry_at = Orchestrator::Clock::now() + delay;
            why += " (post-ready step retried in " + std::to_string(delay.count()) + " ms)";
        }
        slot.last_error = "post-ready: " + why;
    }

    void ModelHostProcess::refresh_model_facts()
    {
        if (!options_.model_facts)
        {
            return;
        }
        for (auto& slot : slots_)
        {
            if (!slot.supervisor)
            {
                continue;
            }
            if (slot.facts_job && slot.facts_job->done.load(std::memory_order_acquire))
            {
                if (slot.facts_job->key == slot.facts_spawn)
                {
                    slot.model_facts = std::move(slot.facts_job->facts);
                }
                slot.facts_job.reset();
            }
            const int spawns = slot.supervisor->status().spawns;
            if (slot.facts_spawn == spawns || slot.facts_job)
            {
                continue; // read for this child already, or the previous read still runs (at most one per server)
            }
            slot.facts_spawn = spawns;
            slot.model_facts.reset();
            slot.facts_job = launch(
                [provider = options_.model_facts,
                    query = ModelFactsQuery{.kind = slot.entry.desired.kind,
                        .model = slot.entry.desired.model,
                        .model_source = slot.entry.desired.model_source,
                        .resolved_path = slot.resolved_model,
                        .model_store = slot.entry.desired.model_store}](BackgroundJob& job) {
                    try
                    {
                        job.facts = provider(query);
                    }
                    catch (...)
                    {
                        job.facts.reset();
                    }
                },
                spawns);
        }
    }

    void ModelHostProcess::publish(HostState state)
    {
        HostReport report;
        {
            std::lock_guard<std::mutex> lock(report_mutex_);
            report.pid = report_.pid;
            report.start_token = report_.start_token;
            report.config_path = report_.config_path;
            report.recovered = report_.recovered;
        }
        report.state = state;
        report.ram_budget_gb = ram_budget_gb_;
        report.model_store = model_store_;
        if (options_.device_sampler)
        {
            try
            {
                report.device_json = options_.device_sampler();
            }
            catch (...)
            {
                report.device_json.clear();
            }
        }
        if (options_.status_extras)
        {
            try
            {
                report.extras_json = options_.status_extras();
            }
            catch (...)
            {
                report.extras_json.clear();
            }
        }
        // F-1: the VRAM the fit estimate may count = the device's total (see Fit.hpp: free VRAM shrinks by the very server
        // being judged once it loads).
        std::uint64_t vram_bytes = 0;
        if (!report.device_json.empty())
        {
            const json device = json::parse(report.device_json, nullptr, false);
            if (device.is_object() && device.contains("gpu") && device.at("gpu").is_array())
            {
                for (const auto& gpu : device.at("gpu"))
                {
                    if (gpu.is_object() && gpu.contains("vramTotalBytes") && gpu.at("vramTotalBytes").is_number_unsigned())
                    {
                        vram_bytes += gpu.at("vramTotalBytes").get<std::uint64_t>();
                    }
                }
            }
        }
        const std::optional<std::uint64_t> ram_budget_bytes =
            ram_budget_gb_ ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(*ram_budget_gb_) * kBytesPerGb) : std::nullopt;
        report.config_error = config_error_;
        {
            std::lock_guard<std::mutex> lock(control_mutex_);
            report.control = control_status_;
        }
        for (auto& slot : slots_)
        {
            HostServerReport server;
            server.entry = slot.entry;
            if (slot.supervisor)
            {
                server.status = slot.supervisor->status();
                if ((server.status.state == SupervisorState::backoff || server.status.state == SupervisorState::failed)
                    && server.status.reason != slot.last_failure_reason_seen)
                {
                    slot.last_failure_reason_seen = server.status.reason;
                    slot.last_error = server.status.reason;
                }
                server.restarts = slot.restarts_base + server.status.restarts;
                if (slot.held && server.status.state == SupervisorState::stopped)
                {
                    server.status.reason = slot.hold_reason;
                }
            }
            else
            {
                server.status.state = SupervisorState::failed;
                server.status.reason = slot.setup_error;
                slot.last_error = slot.setup_error;
                server.restarts = slot.restarts_base;
            }
            if (options_.model_facts && slot.supervisor)
            {
                // model_facts is read off the owner thread (refresh_model_facts); this only estimates.
                if (slot.model_facts)
                {
                    const auto& desired = slot.entry.desired;
                    const int layers = slot.model_facts->layer_count.value_or(kAssumedLayerCount);
                    const KvCacheType kv_type = desired.runtime.kv_cache_type.value_or(KvCacheType::f16);
                    const FitResult fit = estimate(slot.model_facts->weights_bytes, layers, desired.context_tokens, desired.parallel, kv_type,
                        vram_bytes, ram_budget_bytes);
                    server.fit_json = json{{"weightsBytes", slot.model_facts->weights_bytes},
                        {"layers", layers},
                        {"layersAssumed", !slot.model_facts->layer_count.has_value()},
                        {"kvCacheType", std::string(kv_cache_type_name(kv_type))},
                        {"contextTokens", desired.context_tokens},
                        {"parallel", desired.parallel},
                        {"kvBytes", fit.kv_bytes},
                        {"vramBytes", vram_bytes},
                        {"onGpuBytes", fit.on_gpu_bytes},
                        {"onRamBytes", fit.on_ram_bytes},
                        {"ramBudgetBytes", ram_budget_bytes ? json(*ram_budget_bytes) : json(nullptr)},
                        {"fits", fit.fits ? json(*fit.fits) : json(nullptr)},
                        {"overBy", fit.over_by},
                        {"kvBasis", "per-layer constant " + std::to_string(kKvBytesPerTokenPerLayerF16) + " B per token (f16), scaled by the cache type"}}
                                         .dump();
                    server.budget_warning = budget_warning(
                        fit, slot.model_facts->weights_bytes, desired.context_tokens, desired.parallel, kv_type, vram_bytes, ram_budget_bytes);
                }
            }
            server.effective_context = slot.effective_context;
            server.derived_model = slot.derived_model;
            server.effective_runtime = slot.effective_runtime;
            server.config_restarts = slot.config_restarts;
            server.last_error = slot.last_error;
            report.servers.push_back(std::move(server));
        }
        const std::string body = status_json(report, "");
        if (body != last_written_)
        {
            if (write_text_atomically(options_.status_path, status_json(report, utc_now_text())))
            {
                last_written_ = body;
            }
        }
        std::lock_guard<std::mutex> lock(report_mutex_);
        report_ = std::move(report);
    }

    void ModelHostProcess::tick()
    {
        if (stopped_)
        {
            return;
        }
        apply_control_requests();
        reload_config();
        for (auto& slot : slots_)
        {
            if (slot.supervisor && !slot.held)
            {
                slot.supervisor->tick();
            }
        }
        probe_contexts();
        refresh_model_facts();
        if (options_.on_tick)
        {
            try
            {
                options_.on_tick();
            }
            catch (...)
            {
                // S-2: housekeeping never stops the host; the hook logs its own failures.
            }
        }
        publish(HostState::running);
    }

    void ModelHostProcess::run(std::stop_token stop)
    {
        std::mutex mutex;
        std::condition_variable_any wake;
        while (!stop.stop_requested())
        {
            tick();
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, stop, options_.poll_interval, [] { return false; });
        }
        stop_all();
    }

    void ModelHostProcess::stop_all()
    {
        if (stopped_)
        {
            return;
        }
        stopped_ = true;
        // R-2b: every call in flight is cancelled before anything else (an Ollama about to be stopped answers nothing).
        for (auto& slot : slots_)
        {
            cancel_jobs(slot);
        }
        publish(HostState::stopping);
        // Servers first (each stop kills only its own child, identity-
        // checked, and waits for it), then the host says it is stopped.
        for (auto& slot : slots_)
        {
            if (slot.supervisor)
            {
                slot.supervisor->stop();
            }
        }
        // Bounded: a call that ignores its stop token is left behind (it owns what it touches; see the header).
        (void)wait_background(options_.supervisor_template.stop_wait);
        publish(HostState::stopped);
    }

    HostReport ModelHostProcess::report() const
    {
        std::lock_guard<std::mutex> lock(report_mutex_);
        return report_;
    }

    void ModelHostProcess::post_control(ControlRequest request)
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        control_queue_.push_back(std::move(request));
    }

    void ModelHostProcess::set_control_status(ControlStatus status)
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        control_status_ = std::move(status);
    }

    void ModelHostProcess::apply_control_requests()
    {
        std::vector<ControlRequest> requests;
        {
            std::lock_guard<std::mutex> lock(control_mutex_);
            requests.swap(control_queue_);
        }
        // control_mutex_ is released here: no supervisor call below runs under it.
        for (auto& request : requests)
        {
            const auto it = std::find_if(slots_.begin(), slots_.end(), [&](const Slot& s) { return s.entry.name == request.server; });
            if (it == slots_.end())
            {
                continue; // the client refuses unknown names itself; a server removed meanwhile has nothing to change
            }
            Slot& slot = *it;
            switch (request.action)
            {
            case ControlAction::hold:
                invalidate_post_ready(slot); // the child goes: a call for it no longer applies
                slot.held = true;
                slot.hold_reason = std::move(request.text);
                if (slot.supervisor)
                {
                    slot.supervisor->stop();
                }
                break;
            case ControlAction::release:
                if (slot.held)
                {
                    slot.held = false;
                    slot.hold_reason.clear();
                    if (slot.supervisor)
                    {
                        slot.supervisor->start();
                    }
                }
                break;
            case ControlAction::note_error:
                slot.last_error = std::move(request.text);
                break;
            }
        }
    }

    RecoveryResult recover_recorded_children(const std::filesystem::path& status_path, long long self_pid)
    {
        RecoveryResult result;
        const auto text = read_text(status_path);
        if (!text)
        {
            return result;
        }
        const json doc = json::parse(*text, nullptr, false);
        if (!doc.is_object())
        {
            result.lines.push_back("recovery: " + utf8_string(status_path) + " is unreadable; nothing recovered, nothing stopped");
            return result;
        }
        const auto host_pid = doc.find("pid");
        const auto host_token = doc.find("startToken");
        if (host_pid != doc.end() && host_pid->is_number_integer() && host_token != doc.end() && host_token->is_number_unsigned())
        {
            const long long pid = host_pid->get<long long>();
            if (pid != self_pid && Platform::is_same_process_alive(pid, host_token->get<unsigned long long>()))
            {
                result.lines.push_back("recovery: the model host that wrote " + utf8_string(status_path) + " (pid " + std::to_string(pid)
                    + ") is still running; its servers are its own -- nothing stopped");
                return result;
            }
        }
        const auto servers = doc.find("servers");
        if (servers == doc.end() || !servers->is_array())
        {
            return result;
        }
        std::optional<std::vector<Platform::ProcessInfo>> snapshot;
        for (const auto& server : *servers)
        {
            if (!server.is_object())
            {
                continue;
            }
            const auto pid_it = server.find("pid");
            const auto token_it = server.find("startToken");
            if (pid_it == server.end() || !pid_it->is_number_integer() || token_it == server.end() || !token_it->is_number_unsigned())
            {
                continue; // no child recorded for this server
            }
            const long long pid = pid_it->get<long long>();
            const unsigned long long token = token_it->get<unsigned long long>();
            const std::string name = server.contains("name") && server["name"].is_string() ? server["name"].get<std::string>() : std::string("?");
            const std::string who = "server \"" + name + "\" child pid " + std::to_string(pid);
            if (pid <= 0 || token == 0 || pid == self_pid)
            {
                ++result.skipped;
                result.lines.push_back("recovery: " + who + " has no usable identity; not touched");
                continue;
            }
            if (!Platform::is_same_process_alive(pid, token))
            {
                ++result.skipped;
                const bool reused = Platform::start_token(pid).has_value();
                result.lines.push_back("recovery: " + who
                    + (reused ? " now names another process (start token differs); not touched" : " is gone; nothing to stop"));
                continue;
            }
            // Its descendants are collected while the recorded child is
            // alive (the lineage rule needs its start token); the child is
            // stopped first (it cannot start a replacement afterwards), then
            // they are. Console hosts are walked through, never stopped, and
            // StopPolicy's floor (hard-blocked images, shared build servers)
            // is never crossed, whatever the lineage says.
            if (!snapshot)
            {
                snapshot = Platform::snapshot_processes(true);
            }
            const auto info_of = [&](long long p) -> const Platform::ProcessInfo* {
                const auto it = std::lower_bound(
                    snapshot->begin(), snapshot->end(), p, [](const Platform::ProcessInfo& i, long long v) { return i.pid < v; });
                return it != snapshot->end() && it->pid == p ? &*it : nullptr;
            };
            std::vector<Orchestrator::ProcessTreeEntry> tree;
            tree.reserve(snapshot->size());
            for (const auto& info : *snapshot)
            {
                tree.push_back({.pid = info.pid,
                    .parent_pid = info.parent_pid,
                    .is_console_host = Orchestrator::StopPolicy::is_console_host_image(Orchestrator::StopPolicy::image_basename(info.image))});
            }
            const auto token_of = [&](long long p) -> std::optional<unsigned long long> {
                if (const auto* info = info_of(p); info != nullptr && info->start_token != 0)
                {
                    return info->start_token;
                }
                return Platform::start_token(p);
            };
            const auto never_stopped = [&](long long p) {
                const auto* info = info_of(p);
                const std::string image = info != nullptr ? info->image : Platform::process_image_path(p);
                return Orchestrator::StopPolicy::is_hard_blocked_image(image) || Orchestrator::StopPolicy::is_shared_server_image(image);
            };
            const auto descendants = Orchestrator::walk_descendants_by_lineage(tree, pid, token, token_of);
            std::vector<std::pair<long long, unsigned long long>> victims;
            int refused = 0;
            for (const long long p : [&] {
                     std::vector<long long> order{pid};
                     order.insert(order.end(), descendants.begin(), descendants.end());
                     return order;
                 }())
            {
                if (p == self_pid)
                {
                    continue;
                }
                if (never_stopped(p))
                {
                    ++refused;
                    continue;
                }
                if (const auto t = p == pid ? std::optional<unsigned long long>(token) : token_of(p))
                {
                    victims.emplace_back(p, *t);
                }
            }
            int ended = 0;
            for (const auto& [victim, victim_token] : victims)
            {
                const auto outcome = Platform::signal_process(victim, victim_token, Platform::StopSignal::kill);
                if (outcome == Platform::SignalOutcome::delivered)
                {
                    (void)Platform::wait_process_gone(victim, victim_token, std::chrono::milliseconds(5000));
                    ++ended;
                }
            }
            ++result.stopped;
            result.lines.push_back("recovery: " + who + " was left running by a model host that ended without stopping it; stopped it"
                + (descendants.empty() ? std::string{} : " and " + std::to_string(descendants.size()) + " descendant(s)") + " ("
                + std::to_string(ended) + " process(es) ended"
                + (refused == 0 ? std::string{} : ", " + std::to_string(refused) + " left alone by the stop policy") + ")");
        }
        return result;
    }
} // namespace kaarne::ModelHost
