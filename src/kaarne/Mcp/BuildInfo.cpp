// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/BuildInfo.hpp"
#include "kaarne/Brand.hpp" // Brand::kProductName, the first word of version_line()
#include "kaarne/Platform/Time.hpp"

#include "kaarne/LogPath.hpp" // append_server_log_line (client-mismatch line)

#include "kaarne/Storage/LockTrace.hpp" // Storage::current_process_id
#include "kaarne/Storage/Schema.hpp" // Storage::kSchemaVersion
#include "kaarne/Version.hpp"

// The ONLY includer of the generated identity header (see BuildInfo.hpp).
#include "kaarne/BuildInfoGenerated.hpp"

#include <ctime>

namespace kaarne
{
    namespace
    {
        const std::chrono::system_clock::time_point kProcessStartedAt = std::chrono::system_clock::now();
    } // namespace

    const BuildInfo& build_info()
    {
        static const BuildInfo info{
            .version = kVersion,
            .commit = KAARNE_BUILD_COMMIT,
            .dirty = KAARNE_BUILD_DIRTY != 0,
            .build_time = KAARNE_BUILD_TIME,
        };
        return info;
    }

    std::chrono::system_clock::time_point process_started_at()
    {
        return kProcessStartedAt;
    }

    std::string to_iso_utc_seconds(std::chrono::system_clock::time_point time)
    {
        const std::time_t seconds = std::chrono::system_clock::to_time_t(time);
        std::tm parts{};
        Platform::utc_tm(seconds, parts);
        char buffer[32]{};
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &parts);
        return buffer;
    }

    std::string process_started_at_iso()
    {
        return to_iso_utc_seconds(kProcessStartedAt);
    }

    nlohmann::json local_identity_json()
    {
        const auto& info = build_info();
        return nlohmann::json{
            {"version", std::string(info.version)},
            {"commit", std::string(info.commit)},
            {"dirty", info.dirty},
            {"buildTime", std::string(info.build_time)},
            {"pid", Storage::current_process_id()},
            {"schemaVersion", Storage::kSchemaVersion},
            {"startedAt", process_started_at_iso()},
        };
    }

    std::string version_line()
    {
        const auto& info = build_info();
        // The first word is the product name. Every reader of this
        // line (install.sh/.ps1, scripts/verify-package.sh/.ps1) takes the version word, never the first one.
        return std::string(Brand::kProductName) + " " + std::string(info.version) + " (" + std::string(info.commit) + (info.dirty ? "+dirty" : "") +
            ", built " + std::string(info.build_time) + ")";
    }

    // ------------------------------------------------------------------
    // Own-client handshake -- see BuildInfo.hpp.
    namespace
    {
        // The label is a function-local static so its lifetime covers every
        // reader, whatever the initialisation order of other TUs.
        const std::string& own_client_build_label()
        {
            static const std::string label = [] {
                const auto& info = build_info();
                return std::string(info.version) + "+" + std::string(info.commit) + (info.dirty ? "+dirty" : "");
            }();
            return label;
        }

        // Fills detail::client_build_slot() at static initialisation, so a
        // client compiled into another library (RegistryProxyClient,
        // ModelHostClient) sends this binary's build.
        struct ClientBuildSlotFiller
        {
            ClientBuildSlotFiller() { detail::client_build_slot().store(&own_client_build_label(), std::memory_order_release); }
        };
        const ClientBuildSlotFiller kClientBuildSlotFiller;

        ClientMismatchLogThrottle& process_mismatch_throttle()
        {
            static ClientMismatchLogThrottle throttle;
            return throttle;
        }

        std::string_view channel_name(ClientChannel channel) noexcept
        {
            switch (channel)
            {
            case ClientChannel::Internal:
                return "internal";
            case ClientChannel::Runner:
                return "runner";
            case ClientChannel::Ingest:
                return "ingest";
            }
            return "internal";
        }
    } // namespace

    int daemon_protocol_for(ClientChannel channel) noexcept
    {
        return channel == ClientChannel::Internal ? kInternalProtocol : kRunnerProtocol;
    }

    int parse_client_protocol(std::string_view raw) noexcept
    {
        const auto first = raw.find_first_not_of(" \t");
        if (first == std::string_view::npos)
        {
            return 0;
        }
        raw = raw.substr(first, raw.find_last_not_of(" \t") + 1 - first);
        if (raw.size() > 7)
        {
            return 0;
        }
        int value = 0;
        for (const char c : raw)
        {
            if (c < '0' || c > '9')
            {
                return 0;
            }
            value = value * 10 + (c - '0');
        }
        return value > 1'000'000 ? 0 : value;
    }

    std::string sanitize_client_build(std::string_view raw)
    {
        std::string out;
        for (const char c : raw.substr(0, 64))
        {
            out += (c >= 0x20 && c <= 0x7e) ? c : '?';
        }
        const auto first = out.find_first_not_of(' ');
        if (first == std::string::npos)
        {
            return "unknown";
        }
        return out.substr(first, out.find_last_not_of(' ') + 1 - first);
    }

    std::string daemon_build_label()
    {
        return own_client_build_label();
    }

    std::string client_mismatch_sentence(ClientChannel channel, std::string_view client_build, int client_protocol, int daemon_protocol)
    {
        const std::string surface = channel == ClientChannel::Internal ? "internal" : "runner";
        std::string sentence = "Build mismatch: this caller is Kaarne " + sanitize_client_build(client_build) + " speaking " + surface +
            " protocol " + std::to_string(client_protocol) + ", the daemon is Kaarne " + daemon_build_label() + " speaking " + surface +
            " protocol " + std::to_string(daemon_protocol) + "; ";
        if (client_protocol < daemon_protocol)
        {
            sentence += channel == ClientChannel::Internal
                ? "restart the session so its kaarne.exe matches the daemon's build."
                : "upgrade this client (runner, model host or kaarne-index) to the daemon's build.";
        }
        else
        {
            sentence += channel == ClientChannel::Internal
                ? "the daemon is older than the caller: it needs a redeploy, or restart the session with the daemon's build."
                : "the daemon is older than the client: redeploy the daemon, or use a client of the daemon's build.";
        }
        return sentence;
    }

    bool append_sentence_to_error_body(std::string& body, std::string_view sentence) noexcept
    {
        try
        {
            auto json = nlohmann::json::parse(body, nullptr, false);
            if (json.is_discarded() || !json.is_object())
            {
                return false;
            }
            const auto error = json.find("error");
            if (error == json.end())
            {
                return false;
            }
            std::string* message = nullptr;
            if (error->is_string())
            {
                message = error->get_ptr<std::string*>();
            }
            else if (error->is_object())
            {
                const auto inner = error->find("message");
                if (inner != error->end() && inner->is_string())
                {
                    message = inner->get_ptr<std::string*>();
                }
            }
            if (message == nullptr)
            {
                return false;
            }
            if (!message->empty())
            {
                *message += ' ';
            }
            *message += sentence;
            std::string amended = json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            body = std::move(amended);
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool ClientMismatchLogThrottle::should_log(const std::string& build, TimePoint now)
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = last_logged_.find(build); it != last_logged_.end())
        {
            if (now - it->second < window_)
            {
                return false;
            }
            it->second = now;
            return true;
        }
        if (last_logged_.size() >= max_builds_)
        {
            last_logged_.clear();
        }
        last_logged_.emplace(build, now);
        return true;
    }

    std::string client_mismatch_log_line(ClientChannel channel, std::string_view client_build, int client_protocol, int daemon_protocol,
        std::string_view path, int status)
    {
        return "client-protocol-mismatch channel=" + std::string(channel_name(channel)) + " clientBuild=" + sanitize_client_build(client_build) +
            " clientProtocol=" + std::to_string(client_protocol) + " daemonBuild=" + daemon_build_label() +
            " daemonProtocol=" + std::to_string(daemon_protocol) + " status=" + std::to_string(status) +
            " path=" + sanitize_client_build(path) + " -- advise-only, nothing refused; at most one line per client build per hour";
    }

    bool advise_client_mismatch(ClientChannel channel, std::string_view raw_build, std::string_view raw_protocol, std::string_view path,
        int status, std::string& body) noexcept
    {
        return advise_client_mismatch_against(channel, daemon_protocol_for(channel), raw_build, raw_protocol, path, status, body);
    }

    bool advise_client_mismatch_against(ClientChannel channel, int daemon_protocol, std::string_view raw_build,
        std::string_view raw_protocol, std::string_view path, int status, std::string& body) noexcept
    {
        try
        {
            const int client_protocol = parse_client_protocol(raw_protocol);
            if (client_protocol == 0 || client_protocol == daemon_protocol)
            {
                return false;
            }
            const std::string build = sanitize_client_build(raw_build);
            bool amended = false;
            if (status >= 400 && status <= 499 && !body.empty())
            {
                amended = append_sentence_to_error_body(body, client_mismatch_sentence(channel, build, client_protocol, daemon_protocol));
            }
            if (process_mismatch_throttle().should_log(std::string(channel_name(channel)) + " " + build, std::chrono::steady_clock::now()))
            {
                append_server_log_line(client_mismatch_log_line(channel, build, client_protocol, daemon_protocol, path, status));
            }
            return amended;
        }
        catch (...)
        {
            return false;
        }
    }
} // namespace kaarne
