// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/ModelHost/Detect.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/ModelHost/ModelHostProcess.hpp"
#include "kaarne/Orchestrator/ProcessSupervisor.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/PlatformName.hpp"
#include "kaarne/Platform/Process.hpp"
#include "kaarne/Providers/LlamaServerClient.hpp"
#include "kaarne/Providers/OllamaClient.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <future>
#include <sstream>
#include <string_view>
#include <system_error>

namespace kaarne::ModelHost
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr std::size_t kVersionTextBound = 200;

        [[nodiscard]] bool windows_like()
        {
            return std::string_view(Platform::platform_name()) == "windows";
        }

        [[nodiscard]] std::string exe_name(const std::string& base_name)
        {
            return windows_like() ? base_name + ".exe" : base_name;
        }

        [[nodiscard]] bool is_executable_file(const fs::path& path)
        {
            std::error_code ec;
            const auto status = fs::status(path, ec);
            if (ec || !fs::is_regular_file(status))
            {
                return false;
            }
            if (windows_like())
            {
                return true; // NTFS has no execute bit; the suffix is the rule
            }
            constexpr auto any_exec = fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
            return (status.permissions() & any_exec) != fs::perms::none;
        }

        [[nodiscard]] std::vector<fs::path> concat(std::vector<fs::path> first, const std::vector<fs::path>& second)
        {
            first.insert(first.end(), second.begin(), second.end());
            return first;
        }

        // The line carrying the version when there is one, else the first non-empty line; bounded.
        [[nodiscard]] std::string version_line(const std::string& text, const std::string& version)
        {
            std::istringstream lines(text);
            std::string line;
            std::string first_non_empty;
            std::string chosen;
            while (std::getline(lines, line))
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                {
                    line.pop_back();
                }
                if (line.empty())
                {
                    continue;
                }
                if (first_non_empty.empty())
                {
                    first_non_empty = line;
                }
                if (!version.empty() && line.find(version) != std::string::npos)
                {
                    chosen = line;
                    break;
                }
            }
            if (chosen.empty())
            {
                chosen = first_non_empty;
            }
            if (chosen.size() > kVersionTextBound)
            {
                chosen.resize(kVersionTextBound);
            }
            return chosen;
        }

        [[nodiscard]] BinaryReport inspect_binary(
            const std::string& base_name, const std::vector<fs::path>& dirs, const DetectOptions& options)
        {
            BinaryReport report;
            const auto found = find_binary(dirs, base_name);
            if (!found)
            {
                return report;
            }
            report.found = true;
            report.path = kaarne::utf8_string(*found);

            Platform::CommandSpec command;
            command.program = Platform::CommandArg(report.path);
            for (const auto& arg : options.version_args)
            {
                command.args.emplace_back(arg);
            }
            auto process = Orchestrator::AgentProcess::spawn(command, "model-host-detect");
            if (!process)
            {
                report.error = "could not start: " + process.error().message;
                return report;
            }
            const auto bound_ms = static_cast<int>(std::max<std::chrono::milliseconds::rep>(1, options.version_timeout.count()));
            const std::optional<int> exit_code = (*process)->wait(bound_ms);
            if (!exit_code)
            {
                (*process)->kill();
                report.timed_out = true;
                report.error = "--version did not exit within " + std::to_string(bound_ms) + " ms; killed";
                return report;
            }
            const std::string output = (*process)->read_output();
            report.version = extract_version(output);
            report.version_text = version_line(output, report.version);
            if (*exit_code != 0)
            {
                report.error = "--version exited " + std::to_string(*exit_code);
            }
            return report;
        }

        void probe_ollama(const std::string& url, ServerReport& report)
        {
            report.url = url;
            // allow_remote: the URL is the user's own (flag or option) and every call below is a GET that carries no
            // content, so a non-loopback host is a deliberate ask, not a leak.
            auto client = Providers::OllamaClient::create({.base_url = url, .token = {}, .allow_remote = true});
            if (!client)
            {
                report.error = client.error().message;
                return;
            }
            const auto version = client->version();
            if (!version)
            {
                report.error = version.error().message;
                return;
            }
            report.running = true;
            report.state = "ok";
            report.version = *version;
            if (auto models = client->list_models())
            {
                report.models = std::move(*models);
            }
            if (auto loaded = client->ps())
            {
                for (const auto& model : *loaded)
                {
                    report.loaded.push_back({.name = model.name, .context_tokens = model.context_length});
                    if (model.context_length && (!report.context_tokens || *model.context_length > *report.context_tokens))
                    {
                        report.context_tokens = model.context_length;
                    }
                }
            }
        }

        void probe_llama_server(const std::string& url, ServerReport& report)
        {
            report.url = url;
            auto client = Providers::LlamaServerClient::create({.base_url = url, .token = {}, .allow_remote = true});
            if (!client)
            {
                report.error = client.error().message;
                return;
            }
            const auto health = client->health();
            if (!health)
            {
                report.error = health.error().message;
                return;
            }
            report.running = true;
            report.state = *health == Providers::LlamaServerClient::HealthState::Ok ? "ok" : "loading";
            if (auto props = client->props())
            {
                report.version = props->build_info;
                report.context_tokens = props->n_ctx_per_slot;
                report.slots = props->total_slots;
            }
            if (auto models = client->list_models())
            {
                report.models = std::move(*models);
            }
        }

        [[nodiscard]] nlohmann::json text_or_null(const std::string& text)
        {
            return text.empty() ? nlohmann::json(nullptr) : nlohmann::json(text);
        }

        [[nodiscard]] nlohmann::json binary_json(const BinaryReport& binary)
        {
            return {{"found", binary.found},
                {"path", text_or_null(binary.path)},
                {"version", text_or_null(binary.version)},
                {"version_text", text_or_null(binary.version_text)},
                {"timed_out", binary.timed_out},
                {"error", text_or_null(binary.error)}};
        }

        [[nodiscard]] nlohmann::json server_json(const ServerReport& server)
        {
            nlohmann::json loaded = nlohmann::json::array();
            for (const auto& model : server.loaded)
            {
                loaded.push_back({{"name", model.name},
                    {"context_tokens", model.context_tokens ? nlohmann::json(*model.context_tokens) : nlohmann::json(nullptr)}});
            }
            return {{"url", server.url},
                {"running", server.running},
                {"state", text_or_null(server.state)},
                {"version", text_or_null(server.version)},
                {"models", server.models},
                {"loaded", std::move(loaded)},
                {"context_tokens", server.context_tokens ? nlohmann::json(*server.context_tokens) : nlohmann::json(nullptr)},
                {"slots", server.slots ? nlohmann::json(*server.slots) : nlohmann::json(nullptr)},
                {"error", text_or_null(server.error)}};
        }

        [[nodiscard]] nlohmann::json kind_json(const ServerKindReport& kind)
        {
            return {{"binary", binary_json(kind.binary)}, {"server", server_json(kind.server)}};
        }

        void append_kind_text(std::ostringstream& text, const ServerKindReport& kind)
        {
            text << kind.kind << ":\n";
            const auto& binary = kind.binary;
            if (!binary.found)
            {
                text << "  binary: not found\n";
            }
            else if (binary.timed_out)
            {
                text << "  binary: " << binary.path << " (version check timed out)\n";
            }
            else
            {
                text << "  binary: " << binary.path << " (version " << (binary.version.empty() ? "unknown" : binary.version) << ")\n";
            }
            const auto& server = kind.server;
            if (!server.running)
            {
                text << "  server: not answering at " << server.url << "\n";
                return;
            }
            text << "  server: running at " << server.url << " (version " << (server.version.empty() ? "unknown" : server.version)
                 << ", " << server.state << ")\n";
            text << "  models: " << server.models.size() << "\n";
            for (const auto& model : server.models)
            {
                text << "    - " << model << "\n";
            }
            if (server.context_tokens)
            {
                text << "  context: " << *server.context_tokens << " tokens";
                if (server.slots)
                {
                    text << " per slot, " << *server.slots << " slot(s)";
                }
                text << "\n";
            }
            else
            {
                text << "  context: unknown\n";
            }
        }

        [[nodiscard]] std::string human_bytes(std::int64_t bytes)
        {
            static constexpr const char* kUnits[] = {"B", "KiB", "MiB", "GiB", "TiB"};
            double value = static_cast<double>(bytes);
            std::size_t unit = 0;
            while (value >= 1024.0 && unit + 1 < std::size(kUnits))
            {
                value /= 1024.0;
                ++unit;
            }
            std::ostringstream out;
            out.setf(std::ios::fixed);
            out.precision(unit == 0 ? 0 : 1);
            out << value << " " << kUnits[unit];
            return out.str();
        }

        void append_store_text(std::ostringstream& text, const StoreIndex& store)
        {
            if (!store.error.empty())
            {
                text << "store: " << store.path << " (" << store.error << ")\n";
                return;
            }
            text << "store: " << store.path << " - " << store.models.size() << " model(s), " << human_bytes(store.used_bytes) << " used, "
                 << (store.free_bytes < 0 ? std::string("free space unknown") : human_bytes(store.free_bytes) + " free") << "\n";
            for (const auto& model : store.models)
            {
                text << "    - " << model.name << " [" << to_string(model.state) << "] " << human_bytes(model.size_bytes);
                if (model.quant)
                {
                    text << " " << *model.quant;
                }
                if (model.max_context)
                {
                    text << " ctx " << *model.max_context;
                }
                text << "\n";
            }
        }

        [[nodiscard]] bool parse_ms(const std::string& text, std::chrono::milliseconds& out)
        {
            long long value = 0;
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (ec != std::errc{} || end != text.data() + text.size() || value < 1 || value > 600000)
            {
                return false;
            }
            out = std::chrono::milliseconds(value);
            return true;
        }
    } // namespace

    std::optional<fs::path> find_binary(const std::vector<fs::path>& dirs, const std::string& base_name)
    {
        const std::string file_name = exe_name(base_name);
        for (const auto& dir : dirs)
        {
            if (dir.empty())
            {
                continue;
            }
            const fs::path candidate = dir / file_name;
            if (is_executable_file(candidate))
            {
                return candidate;
            }
        }
        return std::nullopt;
    }

    std::string extract_version(const std::string& text)
    {
        const auto is_digit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
        // 1) the first dotted number: digits ('.' digits)+
        for (std::size_t i = 0; i < text.size(); ++i)
        {
            if (!is_digit(text[i]) || (i > 0 && (is_digit(text[i - 1]) || text[i - 1] == '.')))
            {
                continue;
            }
            std::size_t end = i;
            int groups = 1;
            while (end < text.size() && is_digit(text[end]))
            {
                ++end;
            }
            while (end + 1 < text.size() && text[end] == '.' && is_digit(text[end + 1]))
            {
                ++groups;
                ++end;
                while (end < text.size() && is_digit(text[end]))
                {
                    ++end;
                }
            }
            if (groups >= 2)
            {
                return text.substr(i, end - i);
            }
        }
        // 2) the word after "version" (llama-server prints "version: 6123 (abcdef0)")
        std::string lowered = text;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const std::size_t at = lowered.find("version");
        if (at == std::string::npos)
        {
            return {};
        }
        std::size_t pos = at + std::strlen("version");
        while (pos < text.size() && (text[pos] == ':' || text[pos] == ' ' || text[pos] == '\t' || text[pos] == '='))
        {
            ++pos;
        }
        std::size_t end = pos;
        while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) != 0 || text[end] == '-' || text[end] == '_'))
        {
            ++end;
        }
        return text.substr(pos, end - pos);
    }

    DetectOptions environment_options()
    {
        const StoreEnvLookup process_env = [](const std::string& name) { return kaarne::getenv_string(name.c_str()); };
        return environment_options(process_env, Orchestrator::kaarne_home_dir(), Orchestrator::roots_config_path());
    }

    DetectOptions environment_options(const StoreEnvLookup& env_lookup, const fs::path& home, const fs::path& config_json)
    {
        DetectOptions options;
        const auto env = [&env_lookup](const char* name) { return env_lookup(name).value_or(std::string()); };

        if (const auto path = env_lookup("PATH"))
        {
            std::string_view rest = *path;
            const char separator = Platform::path_list_separator();
            while (!rest.empty())
            {
                const std::size_t cut = rest.find(separator);
                const std::string_view part = rest.substr(0, cut);
                if (!part.empty())
                {
                    options.path_dirs.emplace_back(std::string(part));
                }
                if (cut == std::string_view::npos)
                {
                    break;
                }
                rest.remove_prefix(cut + 1);
            }
        }

        // The ONE place the platform decides where installers put things.
        const auto add = [](std::vector<fs::path>& list, const std::string& root, const char* tail) {
            if (!root.empty())
            {
                list.push_back(fs::path(root) / tail);
            }
        };
        if (windows_like())
        {
            const std::string local = env("LOCALAPPDATA");
            const std::string program_files = env("ProgramFiles");
            const std::string system_root = env("SystemRoot");
            add(options.ollama_default_dirs, local, "Programs/Ollama");
            add(options.ollama_default_dirs, program_files, "Ollama");
            add(options.llama_server_default_dirs, local, "Microsoft/WinGet/Links");
            add(options.llama_server_default_dirs, program_files, "llama.cpp");
            add(options.llama_server_default_dirs, local, "Programs/llama.cpp");
            add(options.wsl_default_dirs, system_root, "System32");
        }
        else
        {
            const std::string home = env("HOME");
            for (const char* dir : {"/usr/local/bin", "/usr/bin", "/opt/ollama/bin"})
            {
                options.ollama_default_dirs.emplace_back(dir);
            }
            for (const char* dir : {"/usr/local/bin", "/usr/bin", "/opt/llama.cpp/bin"})
            {
                options.llama_server_default_dirs.emplace_back(dir);
            }
            add(options.ollama_default_dirs, home, ".local/bin");
            add(options.llama_server_default_dirs, home, ".local/bin");
            add(options.llama_server_default_dirs, home, "llama.cpp/build/bin");
        }

        // The model store (Store.hpp): model-host.json `modelStore` > env > config.json `model_store`. Read-only.
        options.model_store = resolve_model_store_for(home / std::string(kConfigFileName), config_json, env_lookup);
        return options;
    }

    DetectReport detect(const DetectOptions& options)
    {
        DetectReport report;
        report.ollama.kind = "ollama";
        report.llama_server.kind = "llama-server";

        report.ollama.binary = inspect_binary(options.ollama_name, concat(options.path_dirs, options.ollama_default_dirs), options);
        report.llama_server.binary =
            inspect_binary(options.llama_server_name, concat(options.path_dirs, options.llama_server_default_dirs), options);
        // The two servers are independent: probe them side by side, so a machine where nothing listens (a refused
        // loopback connect can take seconds on some OSes) costs one wait, not two.
        auto llama_probe = std::async(std::launch::async, [&] { probe_llama_server(options.llama_server_url, report.llama_server.server); });
        probe_ollama(options.ollama_url, report.ollama.server);
        llama_probe.get();

        // wsl.exe is only LOOKED UP. It is never run, so nothing here can enter a distro.
        if (const auto wsl = find_binary(concat(options.path_dirs, options.wsl_default_dirs), options.wsl_name))
        {
            report.wsl.present = true;
            report.wsl.path = kaarne::utf8_string(*wsl);
        }
        if (options.model_store)
        {
            report.store = index_store(*options.model_store);
        }
        return report;
    }

    nlohmann::json to_json(const DetectReport& report)
    {
        return {{"schema", 1},
            {"ollama", kind_json(report.ollama)},
            {"llama_server", kind_json(report.llama_server)},
            {"wsl", {{"present", report.wsl.present}, {"path", text_or_null(report.wsl.path)}}},
            {"store", report.store ? to_json(*report.store) : nlohmann::json(nullptr)}};
    }

    std::string to_text(const DetectReport& report)
    {
        std::ostringstream text;
        append_kind_text(text, report.ollama);
        append_kind_text(text, report.llama_server);
        if (report.store)
        {
            append_store_text(text, *report.store);
        }
        else
        {
            text << "store: not configured (set KAARNE_MODEL_STORE)\n";
        }
        text << "wsl: " << (report.wsl.present ? "wsl.exe present at " + report.wsl.path + " (never entered)" : std::string("not found"))
             << "\n";
        return text.str();
    }

    int run_detect(const std::vector<std::string>& args, std::ostream& out, std::ostream& err, const DetectOptions& base)
    {
        DetectOptions options = base;
        bool json = false;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            const auto value = [&](std::string& target) {
                if (i + 1 >= args.size())
                {
                    err << Brand::brand_command("model-host detect: ") << arg << " needs a value\n";
                    return false;
                }
                target = args[++i];
                return true;
            };
            if (arg == "--json")
            {
                json = true;
            }
            else if (arg == "--ollama-url")
            {
                if (!value(options.ollama_url))
                    return 2;
            }
            else if (arg == "--llama-server-url")
            {
                if (!value(options.llama_server_url))
                    return 2;
            }
            else if (arg == "--version-timeout-ms")
            {
                std::string text;
                if (!value(text))
                    return 2;
                if (!parse_ms(text, options.version_timeout))
                {
                    err << Brand::brand_command("model-host detect: --version-timeout-ms expects 1..600000, got \"") << text << "\"\n";
                    return 2;
                }
            }
            else
            {
                err << Brand::brand_command("model-host detect: unknown argument \"") << arg << "\"\n"
                    << "usage: " + Brand::brand_command("model-host detect [--json] [--ollama-url URL] [--llama-server-url URL] [--version-timeout-ms N]\n");
                return 2;
            }
        }
        const DetectReport report = detect(options);
        if (json)
        {
            out << to_json(report).dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
        }
        else
        {
            out << to_text(report);
        }
        return 0;
    }

    int run_detect(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
    {
        return run_detect(args, out, err, environment_options());
    }
} // namespace kaarne::ModelHost
