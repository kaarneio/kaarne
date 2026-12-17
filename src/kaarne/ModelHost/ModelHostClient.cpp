// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Brand.hpp"
#include "kaarne/ModelHost/ModelHostClient.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Mcp/BuildInfo.hpp" // client headers + protocol numbers (header-only use)
#include "kaarne/ModelHost/Pull.hpp"
#include "kaarne/ModelHost/Runtime.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp"
#include "kaarne/Platform/Paths.hpp"
#include "kaarne/Platform/SystemInfo.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Providers/LocalSecretStore.hpp"
#include "kaarne/Utf8Path.hpp"

// Same MSVC /W4 C4127 workaround as every other httplib.h consumer in this
// codebase (KaarneIndexRemote.cpp, Embedding/HttpProvider.cpp).
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <sstream>
#include <system_error>
#include <utility>

// See ModelHostClient.hpp.
namespace kaarne::ModelHost
{
    namespace
    {
        using nlohmann::json;
        using nlohmann::ordered_json;

        [[nodiscard]] std::optional<std::string> read_text(const std::filesystem::path& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return std::nullopt;
            }
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        [[nodiscard]] bool valid_env_name(std::string_view name)
        {
            if (name.empty() || name.size() > 128 || std::isdigit(static_cast<unsigned char>(name.front())))
            {
                return false;
            }
            return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
        }

        // A runner token is 64 hex characters; accept any printable,
        // space-free text up to 512 bytes so a future format still works.
        [[nodiscard]] bool plausible_token(std::string_view token)
        {
            return !token.empty() && token.size() <= 512
                && std::all_of(token.begin(), token.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; });
        }

        // {"error":{"code":"..."}} -> "code", else "".
        [[nodiscard]] std::string error_code_of(const std::string& body)
        {
            const json doc = json::parse(body, nullptr, false);
            if (doc.is_object())
            {
                const auto error = doc.find("error");
                if (error != doc.end() && error->is_object())
                {
                    const auto code = error->find("code");
                    if (code != error->end() && code->is_string())
                    {
                        return code->get<std::string>();
                    }
                }
            }
            return {};
        }

        [[nodiscard]] std::string http_answer_text(int status, const std::string& body)
        {
            const std::string code = error_code_of(body);
            return "HTTP " + std::to_string(status) + (code.empty() ? std::string{} : " " + code);
        }

        // The fields a model_apply `desired` may carry, by JSON type.
        enum class FieldType
        {
            string,
            integer,
        };
        [[nodiscard]] std::optional<FieldType> desired_field_type(const std::string& key)
        {
            if (key == "name" || key == "kind" || key == "binary" || key == "model" || key == "modelSource" || key == "bind" || key == "apiKeyRef")
            {
                return FieldType::string;
            }
            if (key == "contextTokens" || key == "parallel" || key == "port")
            {
                return FieldType::integer;
            }
            return std::nullopt;
        }

        // payload.server: a non-empty string. Empty = not usable.
        [[nodiscard]] std::string server_of(const json& payload)
        {
            if (!payload.is_object())
            {
                return {};
            }
            const auto it = payload.find("server");
            return it != payload.end() && it->is_string() ? it->get<std::string>() : std::string{};
        }

        // S-3: the first non-empty line of a CLI's error text, without its
        // "kaarne model-host <verb>: " prefix (a refusal reason, one line).
        [[nodiscard]] std::string first_line_reason(const std::string& text, std::string_view prefix)
        {
            std::istringstream in(text);
            std::string line;
            while (std::getline(in, line))
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                {
                    line.pop_back();
                }
                if (line.empty())
                {
                    continue;
                }
                if (line.starts_with(prefix))
                {
                    line.erase(0, prefix.size());
                }
                return line;
            }
            return "refused (no reason given)";
        }

        // S-3: every key of `payload` must be in `allowed`; the first that
        // is not is named.
        [[nodiscard]] std::optional<std::string> unknown_payload_key(const json& payload, std::initializer_list<std::string_view> allowed)
        {
            for (const auto& [key, value] : payload.items())
            {
                if (std::find(allowed.begin(), allowed.end(), key) == allowed.end())
                {
                    return "payload." + key + " is not a field of this command";
                }
            }
            return std::nullopt;
        }

        // The raw servers[] entry named `name` in a parsed model-host.json, or nullptr.
        [[nodiscard]] ordered_json* entry_named(ordered_json& doc, const std::string& name)
        {
            if (!doc.is_object())
            {
                return nullptr;
            }
            const auto servers = doc.find("servers");
            if (servers == doc.end() || !servers->is_array())
            {
                return nullptr;
            }
            for (auto& item : *servers)
            {
                if (item.is_object())
                {
                    const auto it = item.find("name");
                    if (it != item.end() && it->is_string() && it->get<std::string>() == name)
                    {
                        return &item;
                    }
                }
            }
            return nullptr;
        }
    } // namespace

    struct ModelHostClient::Command
    {
        long long id = 0;
        std::string kind;
        json payload;
    };

    std::expected<std::string, std::string> normalize_server_url(std::string_view url)
    {
        std::string text(url);
        while (!text.empty() && text.back() == '/')
        {
            text.pop_back();
        }
        const auto scheme_end = text.find("://");
        if (scheme_end == std::string::npos)
        {
            return std::unexpected("\"" + text + "\" is not a URL (expected http://host:port)");
        }
        const std::string scheme = text.substr(0, scheme_end);
        if (scheme != "http" && scheme != "https")
        {
            return std::unexpected("\"" + text + "\": the scheme must be http or https");
        }
        const std::string authority = text.substr(scheme_end + 3);
        if (authority.empty())
        {
            return std::unexpected("\"" + text + "\" names no host");
        }
        if (authority.find_first_of("@") != std::string::npos)
        {
            return std::unexpected(std::string("the server URL must not carry user information (a token goes through --token-env, never a URL)"));
        }
        if (authority.find_first_of("/?#") != std::string::npos)
        {
            return std::unexpected("\"" + text + "\": give the server's base URL only (scheme://host:port), no path, query or fragment");
        }
        httplib::Client probe(text);
        if (!probe.is_valid())
        {
            return std::unexpected("\"" + text + "\" cannot be used by this build"
                + (scheme == "https" ? std::string(" (no TLS support compiled in; use http:// on a trusted network)") : std::string(" (bad port?)")));
        }
        return text;
    }

    std::string machine_fingerprint(std::string_view host_name)
    {
        std::size_t begin = 0;
        std::size_t end = host_name.size();
        while (begin < end && std::isspace(static_cast<unsigned char>(host_name[begin])))
        {
            ++begin;
        }
        while (end > begin && std::isspace(static_cast<unsigned char>(host_name[end - 1])))
        {
            --end;
        }
        if (begin == end)
        {
            return {};
        }
        std::string name(host_name.substr(begin, end - begin));
        std::transform(name.begin(), name.end(), name.begin(), [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return u < 0x80 ? static_cast<char>(std::tolower(u)) : c;
        });
        return "mf1-" + sha256_hex("kaarne-machine-v1:" + name).substr(0, 32);
    }

    std::string this_machine_fingerprint()
    {
        return machine_fingerprint(Platform::host_name());
    }

    std::expected<void, std::string> save_registration(const std::filesystem::path& home, std::string_view server_url, std::string_view token)
    {
        const auto url = normalize_server_url(server_url);
        if (!url)
        {
            return std::unexpected(url.error());
        }
        if (!plausible_token(token))
        {
            return std::unexpected(std::string("the token is empty, too long or holds spaces/control characters"));
        }
        if (const auto ec = Platform::ensure_private_dir(home); ec)
        {
            return std::unexpected("could not create " + utf8_string(home) + ": " + ec.message());
        }
        // The secret store first: a client file without a token would be a
        // registration that cannot work.
        const auto secrets_path = home / kSecretsFileName;
        Platform::create_private_file_if_missing(secrets_path); // owner-only before the store's own write
        std::error_code size_ec;
        if (std::filesystem::exists(secrets_path, size_ec) && std::filesystem::file_size(secrets_path, size_ec) == 0 && !size_ec)
        {
            // An empty file is not a JSON object: give the store one to read.
            if (const auto written = Platform::write_secret_file(secrets_path, "{}"); !written)
            {
                return std::unexpected("could not write " + utf8_string(secrets_path) + ": " + written.error().message);
            }
        }
        const Providers::LocalSecretStore store{.path = secrets_path};
        if (const auto stored = store.set_token(kRunnerTokenKey, token); !stored)
        {
            return std::unexpected("could not store the token: " + stored.error().message);
        }
        const json client{{"server", *url}};
        if (!write_text_atomically(home / kClientFileName, client.dump(2) + "\n"))
        {
            return std::unexpected("could not write " + utf8_string(home / kClientFileName));
        }
        return {};
    }

    std::expected<std::optional<ClientRegistration>, std::string> load_registration(const std::filesystem::path& home)
    {
        const auto client_path = home / kClientFileName;
        const auto text = read_text(client_path);
        if (!text)
        {
            return std::optional<ClientRegistration>{};
        }
        const json doc = json::parse(*text, nullptr, false);
        const auto server = doc.is_object() ? doc.find("server") : doc.end();
        if (!doc.is_object() || server == doc.end() || !server->is_string())
        {
            return std::unexpected(utf8_string(client_path) + " is not {\"server\": \"<url>\"}; run `" + Brand::brand_command("model-host register` again"));
        }
        const auto url = normalize_server_url(server->get<std::string>());
        if (!url)
        {
            return std::unexpected(utf8_string(client_path) + ": " + url.error());
        }
        const Providers::LocalSecretStore store{.path = home / kSecretsFileName};
        const auto token = store.token(kRunnerTokenKey);
        if (!token)
        {
            return std::unexpected("the token store is unreadable: " + token.error().message);
        }
        if (!*token || !plausible_token(**token))
        {
            return std::unexpected("no runner token on file in " + utf8_string(home / kSecretsFileName)
                + "; run `" + Brand::brand_command("model-host register --server <url> --token-env <NAME>` again"));
        }
        return std::optional<ClientRegistration>(ClientRegistration{.server_url = *url, .token = **token});
    }

    int run_register_in(const std::filesystem::path& home, const std::vector<std::string>& args, const EnvLookup& env, std::ostream& out,
        std::ostream& err)
    {
        const std::string kUsage = "usage: " + Brand::brand_command("model-host register --server <url> --token-env <NAME>");
        std::optional<std::string> server;
        std::optional<std::string> token_env;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const std::string& arg = args[i];
            if (arg == "--server" && i + 1 < args.size())
            {
                server = args[++i];
            }
            else if (arg == "--token-env" && i + 1 < args.size())
            {
                token_env = args[++i];
            }
            else if (arg == "--token" || arg.starts_with("--token="))
            {
                // Never echo what follows: it would be the secret itself.
                err << Brand::brand_command("model-host register: --token is refused -- a token on the command line is visible to every process on "
                       "this machine. Put it in an environment variable and pass its NAME: --token-env <NAME>\n")
                    << kUsage << "\n";
                return 2;
            }
            else
            {
                err << Brand::brand_command("model-host register: unexpected argument \"") << arg << "\"\n" << kUsage << "\n";
                return 2;
            }
        }
        if (!server || !token_env)
        {
            err << Brand::brand_command("model-host register: --server and --token-env are both required\n") << kUsage << "\n";
            return 2;
        }
        if (!valid_env_name(*token_env))
        {
            err << Brand::brand_command("model-host register: --token-env takes the NAME of an environment variable (A-Z a-z 0-9 _), not a token\n")
                << kUsage << "\n";
            return 2;
        }
        const auto token = env(*token_env); // read once
        if (!token || token->empty())
        {
            // The name is not echoed: a token pasted where the NAME belongs
            // would otherwise land on the console.
            err << Brand::brand_command("model-host register: the variable named by --token-env is not set (or is empty). Pass the NAME of the "
                   "environment variable that holds the token, never the token itself.\n");
            return 2;
        }
        if (const auto saved = save_registration(home, *server, *token); !saved)
        {
            err << Brand::brand_command("model-host register: ") << saved.error() << "\n";
            return 1;
        }
        const auto url = normalize_server_url(*server);
        out << Brand::brand_command("model-host register: this model host will poll ") << (url ? *url : *server) << " (" << utf8_string(home / kClientFileName)
            << "); the token from " << *token_env << " is stored in " << utf8_string(home / kSecretsFileName)
            << " (created owner-only on POSIX; your profile's permissions on Windows). A running model host picks this up when it is started again (`" + Brand::brand_command("model-host stop`, then `run`).")
            << std::endl;
        return 0;
    }

    std::chrono::milliseconds backoff_delay(int consecutive_failures, std::chrono::milliseconds initial, std::chrono::milliseconds max)
    {
        if (consecutive_failures <= 1)
        {
            return std::min(initial, max);
        }
        auto delay = initial;
        for (int i = 1; i < consecutive_failures && delay < max; ++i)
        {
            delay *= 2;
        }
        return std::min(delay, max);
    }

    ModelHostClient::ModelHostClient(ClientOptions options, ModelHostProcess& host)
        : options_(std::move(options)), host_(host),
          fingerprint_(options_.machine_fingerprint.empty() ? this_machine_fingerprint() : options_.machine_fingerprint)
    {
        status_.server = options_.server_url;
        status_.state = "polling";
        if (const auto text = read_text(options_.applied_path))
        {
            const json doc = json::parse(*text, nullptr, false);
            const auto ids = doc.is_object() ? doc.find("applied") : doc.end();
            if (doc.is_object() && ids != doc.end() && ids->is_array())
            {
                for (const auto& id : *ids)
                {
                    if (id.is_number_integer())
                    {
                        applied_.insert(id.get<long long>());
                    }
                }
            }
            else
            {
                log("model-host client: " + utf8_string(options_.applied_path) + " is unreadable; starting with no handled command ids");
            }
        }
        publish();
    }

    void ModelHostClient::log(const std::string& line) const
    {
        if (options_.log)
        {
            options_.log(line);
        }
    }

    ControlStatus ModelHostClient::control_status() const
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return status_;
    }

    int ModelHostClient::commands_applied() const
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return commands_applied_;
    }

    void ModelHostClient::publish()
    {
        ControlStatus copy;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            copy = status_;
        }
        host_.set_control_status(std::move(copy)); // the host's leaf lock, after ours is released
    }

    ModelHostClient::Response ModelHostClient::request(bool post, std::string_view path, const std::string& body) const
    {
        // No lock of any kind is held here (see LOCKS in the header).
        Response response;
        httplib::Client client(options_.server_url);
        if (!client.is_valid())
        {
            response.error = "the server URL cannot be used";
            return response;
        }
        const auto seconds_and_micros = [](std::chrono::milliseconds ms) {
            const auto sec = std::chrono::duration_cast<std::chrono::seconds>(ms);
            return std::pair<time_t, time_t>(static_cast<time_t>(sec.count()),
                static_cast<time_t>(std::chrono::duration_cast<std::chrono::microseconds>(ms - sec).count()));
        };
        const auto [connect_s, connect_us] = seconds_and_micros(options_.connect_timeout);
        const auto [read_s, read_us] = seconds_and_micros(options_.read_timeout);
        client.set_connection_timeout(connect_s, connect_us);
        client.set_read_timeout(read_s, read_us);
        client.set_write_timeout(read_s, read_us);
        // Own-client handshake: build + runner protocol
        // number; the daemon only advises on a mismatch (a 4xx gains a sentence).
        const httplib::Headers headers{{"Authorization", "Bearer " + options_.token},
            {kaarne::kClientBuildHeaderNew, kaarne::client_build_label()},
            {kaarne::kClientProtocolHeaderNew, std::to_string(kaarne::kRunnerProtocol)}};
        const std::string target(path);
        const auto result = post ? client.Post(target, headers, body, "application/json") : client.Get(target, headers);
        if (!result)
        {
            response.error = httplib::to_string(result.error());
            return response;
        }
        response.status = result->status;
        response.body = result->body;
        return response;
    }

    PollStep ModelHostClient::failure(std::string why)
    {
        ++consecutive_failures_;
        const auto delay = backoff_delay(consecutive_failures_, options_.backoff_initial, options_.backoff_max);
        log("model-host client: " + why + "; the model servers keep running; next poll in " + std::to_string(delay.count()) + " ms (failure "
            + std::to_string(consecutive_failures_) + ")");
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            status_.state = "unreachable";
            status_.last_error = std::move(why);
        }
        publish();
        return PollStep{.keep_polling = true, .next_delay = delay};
    }

    PollStep ModelHostClient::unauthorised(std::string_view where)
    {
        unauthorised_ = true;
        const std::string why = "the Kaarne server answered 401 to " + std::string(where)
            + ": the runner token is unknown or revoked; polling stopped (register again, then restart the model host)";
        log("model-host client: " + why);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            status_.state = "unauthorised";
            status_.last_error = why;
        }
        publish();
        return PollStep{.keep_polling = false, .next_delay = std::chrono::milliseconds(0)};
    }

    PollStep ModelHostClient::poll_once()
    {
        if (unauthorised_)
        {
            return PollStep{.keep_polling = false, .next_delay = std::chrono::milliseconds(0)};
        }
        // S-3: the fingerprint is hex (no escaping needed) and not a secret.
        const std::string poll_path = fingerprint_.empty() ? std::string(kCommandsPath)
                                                           : std::string(kCommandsPath) + "?machineFingerprint=" + fingerprint_;
        const Response polled = request(false, poll_path, {});
        if (polled.status == 0)
        {
            return failure("the Kaarne server is unreachable (" + polled.error + ")");
        }
        if (polled.status == 401)
        {
            return unauthorised("the command poll");
        }
        if (polled.status != 200)
        {
            return failure("the command poll answered " + http_answer_text(polled.status, polled.body));
        }
        const json commands = json::parse(polled.body, nullptr, false);
        if (!commands.is_array())
        {
            return failure(std::string("the command poll answered 200 with something that is not a JSON array"));
        }
        if (consecutive_failures_ > 0)
        {
            log("model-host client: the Kaarne server answers again after " + std::to_string(consecutive_failures_) + " failed poll(s)");
        }
        consecutive_failures_ = 0;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            status_.state = "polling";
        }

        for (const auto& item : commands)
        {
            const auto id = item.is_object() ? item.find("commandId") : item.end();
            if (!item.is_object() || id == item.end() || !id->is_number_integer() || id->get<long long>() <= 0)
            {
                log("model-host client: skipped a command without a usable commandId (it cannot be de-duplicated)");
                continue;
            }
            Command command;
            command.id = id->get<long long>();
            if (const auto kind = item.find("kind"); kind != item.end() && kind->is_string())
            {
                command.kind = kind->get<std::string>();
            }
            if (const auto payload = item.find("payload"); payload != item.end())
            {
                command.payload = *payload;
            }
            handle_command(command);
        }
        publish();

        report_status();
        if (unauthorised_)
        {
            return PollStep{.keep_polling = false, .next_delay = std::chrono::milliseconds(0)};
        }
        return PollStep{.keep_polling = true, .next_delay = options_.poll_interval};
    }

    void ModelHostClient::handle_command(const Command& command)
    {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            status_.last_command_id = command.id;
        }
        if (applied_.contains(command.id))
        {
            log("model-host client: command " + std::to_string(command.id) + " was handled before; skipped (delivered twice)");
            return;
        }
        std::string server;
        std::optional<std::string> refused;
        bool counted = true;
        if (command.kind == "model_apply")
        {
            refused = apply_model(command, server);
        }
        else if (command.kind == "model_stop")
        {
            refused = stop_model(command, server);
        }
        else if (command.kind == "model_pull")
        {
            refused = park_model(command);
        }
        else if (command.kind == "model_serve")
        {
            refused = serve_model(command, server);
        }
        else if (command.kind == "store_set")
        {
            refused = set_store(command);
        }
        else
        {
            counted = false;
            log("model-host client: command " + std::to_string(command.id) + " of kind \"" + command.kind
                + "\" is not a model-host command; skipped");
        }
        if (refused)
        {
            refuse(command, server, *refused);
        }
        if (counted)
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            ++commands_applied_;
        }
        remember(command.id);
    }

    std::optional<std::string> ModelHostClient::apply_model(const Command& command, std::string& server)
    {
        const json& payload = command.payload;
        if (!payload.is_object())
        {
            return std::string("the payload is not an object");
        }
        server = server_of(payload);
        if (server.empty())
        {
            return std::string("payload.server must be a non-empty string");
        }
        if (const auto endpoint = payload.find("endpointId"); endpoint != payload.end() && !endpoint->is_string() && !endpoint->is_null())
        {
            return std::string("payload.endpointId must be a string");
        }
        const auto desired = payload.find("desired");
        if (desired == payload.end() || !desired->is_object())
        {
            return std::string("payload.desired must be an object");
        }
        for (const auto& [key, value] : desired->items())
        {
            const auto type = desired_field_type(key);
            if (!type)
            {
                return "desired." + key + " is not a model-host.json field";
            }
            if (*type == FieldType::string && !value.is_string())
            {
                return "desired." + key + " must be a string";
            }
            if (*type == FieldType::integer && !value.is_number_integer())
            {
                return "desired." + key + " must be an integer";
            }
            if (key == "bind" && !is_loopback_bind(value.get<std::string>()))
            {
                // Offering a model server on the network is written in the file on this device, by its owner.
                return "desired.bind \"" + value.get<std::string>()
                    + "\" is not a loopback address; a LAN bind is set in model-host.json on this device, not by a remote command";
            }
        }
        if (const auto name = desired->find("name"); name != desired->end() && name->get<std::string>() != server)
        {
            return "desired.name \"" + name->get<std::string>() + "\" differs from payload.server \"" + server + "\"";
        }

        const auto text = read_text(options_.config_path);
        if (!text)
        {
            return "there is no " + utf8_string(options_.config_path) + " to apply it to";
        }
        ordered_json doc = ordered_json::parse(*text, nullptr, false);
        if (doc.is_discarded())
        {
            return utf8_string(options_.config_path) + " is not valid JSON; nothing applied";
        }
        ordered_json* entry = entry_named(doc, server);
        if (entry == nullptr)
        {
            return "no server named \"" + server + "\" in " + utf8_string(options_.config_path) + "; model_apply never creates one";
        }
        for (const auto& [key, value] : desired->items())
        {
            if (key != "name")
            {
                (*entry)[key] = ordered_json::parse(value.dump());
            }
        }
        const std::string merged = doc.dump(2) + "\n";
        if (const auto valid = parse_host_config(merged); !valid)
        {
            return "the merged file would be invalid (" + valid.error() + "); model-host.json unchanged";
        }
        if (merged != *text && !write_text_atomically(options_.config_path, merged))
        {
            return "could not write " + utf8_string(options_.config_path);
        }
        // A server held by model_stop runs again; a changed entry is
        // restarted by the host's own reload of the file.
        host_.post_control(ControlRequest{.action = ControlAction::release, .server = server, .text = {}});
        std::string summary;
        for (const auto& [key, value] : desired->items())
        {
            if (key != "name")
            {
                summary += " " + key + "=" + value.dump();
            }
        }
        log("model-host client: command " + std::to_string(command.id) + " model_apply \"" + server + "\":" + summary + " -> "
            + utf8_string(options_.config_path) + (merged == *text ? " (already so)" : " rewritten"));
        return std::nullopt;
    }

    std::optional<std::string> ModelHostClient::stop_model(const Command& command, std::string& server)
    {
        server = server_of(command.payload);
        if (server.empty())
        {
            return std::string("payload.server must be a non-empty string");
        }
        const auto text = read_text(options_.config_path);
        ordered_json doc = text ? ordered_json::parse(*text, nullptr, false) : ordered_json();
        if (entry_named(doc, server) == nullptr)
        {
            return "no server named \"" + server + "\" in " + utf8_string(options_.config_path);
        }
        host_.post_control(ControlRequest{.action = ControlAction::hold,
            .server = server,
            .text = "stopped by the Kaarne server (command " + std::to_string(command.id)
                + ", model_stop); held stopped until a model_apply for it or a model-host restart"});
        log("model-host client: command " + std::to_string(command.id) + " model_stop \"" + server + "\": held stopped (not persisted)");
        return std::nullopt;
    }

    std::filesystem::path ModelHostClient::home() const
    {
        return options_.home.empty() ? options_.applied_path.parent_path() : options_.home;
    }

    // S-3: a Kaarne server's download request is PARKED, never run: the yes
    // is typed on this device. S-2's park_pending_download
    // re-checks the link grammar and refuses a direct URL (Q-M-2).
    std::optional<std::string> ModelHostClient::park_model(const Command& command)
    {
        const json& payload = command.payload;
        if (!payload.is_object())
        {
            return std::string("the payload is not an object");
        }
        if (auto unknown = unknown_payload_key(payload, {"link", "requestedBy"}))
        {
            return unknown;
        }
        const auto link = payload.find("link");
        if (link == payload.end() || !link->is_string() || link->get<std::string>().empty())
        {
            return std::string("payload.link must be a non-empty string");
        }
        std::string requested_by = "the Kaarne server";
        if (const auto by = payload.find("requestedBy"); by != payload.end())
        {
            if (!by->is_string() || by->get<std::string>().empty())
            {
                return std::string("payload.requestedBy must be a non-empty string");
            }
            requested_by = by->get<std::string>();
        }
        const std::string now = options_.now_text ? options_.now_text() : Platform::utc_iso8601_now();
        const auto parked = park_pending_download(home(), link->get<std::string>(), requested_by, now);
        if (!parked)
        {
            return parked.error();
        }
        log("model-host client: command " + std::to_string(command.id) + " model_pull \"" + parked->link + "\": parked as " + parked->id
            + " -- nothing downloaded; a yes typed on this device starts it (" + Brand::brand_command("model-host pull --confirm ") + parked->id + ")");
        return std::nullopt;
    }

    // S-3: "Serve with..." -- S-2's serve path, called as is (run_serve_cli);
    // `parallel`, which that verb has no flag for, is then set on the entry
    // it added, behind the same parse_host_config check.
    std::optional<std::string> ModelHostClient::serve_model(const Command& command, std::string& server)
    {
        const json& payload = command.payload;
        if (!payload.is_object())
        {
            return std::string("the payload is not an object");
        }
        if (auto unknown = unknown_payload_key(payload, {"name", "kind", "port", "contextTokens", "parallel", "runtime"}))
        {
            return unknown;
        }
        const auto name = payload.find("name");
        if (name == payload.end() || !name->is_string() || name->get<std::string>().empty())
        {
            return std::string("payload.name must be a non-empty string (the store model)");
        }
        const auto kind = payload.find("kind");
        const std::string kind_text = kind != payload.end() && kind->is_string() ? kind->get<std::string>() : std::string{};
        if (kind_text != "ollama" && kind_text != "llama_server")
        {
            return std::string("payload.kind must be \"ollama\" or \"llama_server\"");
        }
        const auto integer = [&payload](const char* key) -> std::optional<long long> {
            const auto it = payload.find(key);
            return it != payload.end() && it->is_number_integer() ? std::optional<long long>(it->get<long long>()) : std::nullopt;
        };
        const auto port = integer("port");
        if (!port || *port < 1 || *port > 65535)
        {
            return std::string("payload.port must be an integer 1..65535");
        }
        const auto context = integer("contextTokens");
        if (!context || *context < 1 || *context > (1LL << 24))
        {
            return std::string("payload.contextTokens must be an integer 1..16777216");
        }
        std::optional<long long> parallel;
        if (payload.contains("parallel"))
        {
            parallel = integer("parallel");
            if (!parallel || *parallel < 1 || *parallel > 256)
            {
                return std::string("payload.parallel must be an integer 1..256");
            }
        }
        const auto runtime = payload.find("runtime");
        if (runtime != payload.end())
        {
            if (!runtime->is_object())
            {
                return std::string("payload.runtime must be an object");
            }
            if (const auto parsed = parse_runtime(*runtime, kind_text == "ollama" ? ServerKind::ollama : ServerKind::llama_server); !parsed)
            {
                return "payload.runtime: " + parsed.error();
            }
        }
        const std::filesystem::path serve_file = home() / kConfigFileName;
        if (serve_file.lexically_normal() != options_.config_path.lexically_normal())
        {
            return "model_serve writes " + utf8_string(serve_file) + ", but this model host runs " + utf8_string(options_.config_path)
                + "; add the entry there by hand";
        }

        std::set<std::string> before;
        if (const auto text = read_text(options_.config_path))
        {
            const json doc = json::parse(*text, nullptr, false);
            if (doc.is_object() && doc.contains("servers") && doc["servers"].is_array())
            {
                for (const auto& entry : doc["servers"])
                {
                    if (entry.is_object() && entry.contains("name") && entry["name"].is_string())
                    {
                        before.insert(entry["name"].get<std::string>());
                    }
                }
            }
        }
        std::vector<std::string> args{name->get<std::string>(), "--kind", kind_text, "--port", std::to_string(*port), "--context-tokens",
            std::to_string(*context)};
        if (runtime != payload.end())
        {
            args.push_back("--runtime");
            args.push_back(runtime->dump());
        }
        StoreCliEnv env;
        env.home = home();
        env.env_model_store = options_.env ? options_.env("KAARNE_MODEL_STORE") : brand_env("MODEL_STORE");
        std::ostringstream out;
        std::ostringstream err;
        if (run_serve_cli(args, env, out, err) != 0)
        {
            return first_line_reason(err.str(), Brand::brand_command("model-host serve: "));
        }

        const auto text = read_text(options_.config_path);
        ordered_json doc = text ? ordered_json::parse(*text, nullptr, false) : ordered_json();
        if (doc.is_object() && doc.contains("servers") && doc["servers"].is_array())
        {
            for (auto& entry : doc["servers"])
            {
                if (entry.is_object() && entry.contains("name") && entry["name"].is_string() && !before.contains(entry["name"].get<std::string>()))
                {
                    server = entry["name"].get<std::string>();
                    if (parallel)
                    {
                        entry["parallel"] = *parallel;
                    }
                    break;
                }
            }
        }
        if (parallel && !server.empty())
        {
            const std::string merged = doc.dump(2) + "\n";
            if (const auto valid = parse_host_config(merged); !valid)
            {
                return "server \"" + server + "\" was added, but parallel " + std::to_string(*parallel) + " would make the file invalid ("
                    + valid.error() + "); it runs with the default";
            }
            if (!write_text_atomically(options_.config_path, merged))
            {
                return "server \"" + server + "\" was added, but " + utf8_string(options_.config_path) + " could not be rewritten with parallel "
                    + std::to_string(*parallel);
            }
        }
        log("model-host client: command " + std::to_string(command.id) + " model_serve \"" + name->get<std::string>() + "\" -> server \""
            + server + "\" (" + kind_text + ", port " + std::to_string(*port) + ", " + std::to_string(*context) + " tokens"
            + (parallel ? ", parallel " + std::to_string(*parallel) : std::string{}) + ") in " + utf8_string(options_.config_path)
            + "; nothing downloaded");
        return std::nullopt;
    }

    // S-3: modelStore in model-host.json. A live Ollama cannot be re-pointed
    // (OLLAMA_MODELS is read when it starts), so any Ollama server the host
    // reports starting/loading/ready/backoff refuses the change.
    std::optional<std::string> ModelHostClient::set_store(const Command& command)
    {
        const json& payload = command.payload;
        if (!payload.is_object())
        {
            return std::string("the payload is not an object");
        }
        if (auto unknown = unknown_payload_key(payload, {"path"}))
        {
            return unknown;
        }
        const auto path = payload.find("path");
        if (path == payload.end() || !path->is_string() || path->get<std::string>().empty())
        {
            return std::string("payload.path must be a non-empty string (an absolute path)");
        }
        const HostReport report = host_.report(); // a copy under the host's leaf lock; no I/O there
        for (const auto& running : report.servers)
        {
            if (running.entry.desired.kind != ServerKind::ollama || running.status.foreign)
            {
                continue;
            }
            const auto state = running.status.state;
            if (state == SupervisorState::starting || state == SupervisorState::loading || state == SupervisorState::ready
                || state == SupervisorState::backoff)
            {
                return "the Ollama server \"" + running.entry.name + "\" is " + std::string(supervisor_state_name(state))
                    + "; a running Ollama cannot be re-pointed to another store -- stop it first (model_stop), then send store_set again";
            }
        }
        const auto text = read_text(options_.config_path);
        ordered_json doc = text ? ordered_json::parse(*text, nullptr, false) : ordered_json{{"servers", ordered_json::array()}};
        if (!doc.is_object())
        {
            return utf8_string(options_.config_path) + " is not a JSON object; nothing changed";
        }
        doc["modelStore"] = path->get<std::string>();
        const std::string merged = doc.dump(2) + "\n";
        if (const auto valid = parse_host_config(merged); !valid)
        {
            return "the new file would be invalid (" + valid.error() + "); model-host.json unchanged";
        }
        const bool unchanged = text && merged == *text;
        if (!unchanged && !write_text_atomically(options_.config_path, merged))
        {
            return "could not write " + utf8_string(options_.config_path);
        }
        log("model-host client: command " + std::to_string(command.id) + " store_set: modelStore = \"" + path->get<std::string>() + "\" in "
            + utf8_string(options_.config_path) + (unchanged ? " (already so)" : " rewritten"));
        return std::nullopt;
    }

    void ModelHostClient::refuse(const Command& command, const std::string& server, const std::string& why)
    {
        const std::string text = "command " + std::to_string(command.id) + " (" + command.kind + ") refused: " + why;
        log("model-host client: " + text);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            status_.last_error = text;
        }
        if (!server.empty())
        {
            host_.post_control(ControlRequest{.action = ControlAction::note_error, .server = server, .text = text});
        }
    }

    void ModelHostClient::remember(long long id)
    {
        applied_.insert(id);
        while (applied_.size() > kAppliedIdsKept)
        {
            applied_.erase(applied_.begin()); // ids grow: the oldest goes
        }
        const json doc{{"applied", json(std::vector<long long>(applied_.begin(), applied_.end()))}};
        if (!write_text_atomically(options_.applied_path, doc.dump() + "\n"))
        {
            log("model-host client: could not write " + utf8_string(options_.applied_path) + "; a restart may not know command "
                + std::to_string(id) + " was handled");
        }
    }

    void ModelHostClient::report_status()
    {
        const auto text = read_text(options_.status_path);
        if (!text)
        {
            return; // the host has not written one yet
        }
        const auto now = Orchestrator::Clock::now();
        const bool changed = !last_posted_ || *last_posted_ != *text;
        const bool due = !last_post_at_ || now - *last_post_at_ >= options_.report_every;
        if (!changed && !due)
        {
            return;
        }
        if (text->size() > kMaxStatusReportBytes)
        {
            const std::string why = "the status file is " + std::to_string(text->size()) + " bytes, over the server's 256 KiB; not reported";
            log("model-host client: " + why);
            std::lock_guard<std::mutex> lock(state_mutex_);
            status_.last_error = why;
            return;
        }
        const Response posted = request(true, kStatusReportPath, *text);
        if (posted.status == 401)
        {
            (void)unauthorised("the status report");
            return;
        }
        if (posted.status == 0)
        {
            log("model-host client: the status report did not reach the server (" + posted.error + "); retried next round");
            return;
        }
        // Accepted, or refused for its content (400/403/413): either way the
        // same document is not sent again before report_every.
        last_posted_ = *text;
        last_post_at_ = now;
        if (posted.status != 200)
        {
            const std::string why = "the status report was refused: " + http_answer_text(posted.status, posted.body);
            log("model-host client: " + why);
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                status_.last_error = why;
            }
            publish();
        }
    }

    void ModelHostClient::run(std::stop_token stop)
    {
        std::mutex mutex;
        std::condition_variable_any wake;
        log("model-host client: polling " + options_.server_url + std::string(kCommandsPath));
        while (!stop.stop_requested())
        {
            const PollStep step = poll_once();
            if (!step.keep_polling)
            {
                return;
            }
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, stop, step.next_delay, [] { return false; });
        }
    }
} // namespace kaarne::ModelHost
