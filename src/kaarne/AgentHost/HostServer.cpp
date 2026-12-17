// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/AgentHost/HostServer.hpp"

#include "kaarne/Platform/LocalPipe.hpp"
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace kaarne::AgentHost
{
    // =========================================================================================================
    // Launch spec
    // =========================================================================================================

    namespace
    {
        using nlohmann::json;

        struct QuotingName
        {
            Platform::WindowsQuoting value;
            const char* name;
        };
        constexpr QuotingName kQuotingNames[] = {
            {Platform::WindowsQuoting::argv, "argv"},
            {Platform::WindowsQuoting::escape_quotes, "escape_quotes"},
            {Platform::WindowsQuoting::wrap_if_needed, "wrap_if_needed"},
            {Platform::WindowsQuoting::always_wrap, "always_wrap"},
            {Platform::WindowsQuoting::verbatim, "verbatim"},
        };

        struct HostName
        {
            Platform::CommandHost value;
            const char* name;
        };
        constexpr HostName kHostNames[] = {
            {Platform::CommandHost::direct, "direct"},
            {Platform::CommandHost::script, "script"},
            {Platform::CommandHost::windows_cmd_shim, "windows_cmd_shim"},
            {Platform::CommandHost::command_line, "command_line"},
        };

        [[nodiscard]] std::optional<Platform::WindowsQuoting> quoting_from(const std::string& name)
        {
            for (const auto& entry : kQuotingNames)
            {
                if (name == entry.name)
                {
                    return entry.value;
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] const char* quoting_name(Platform::WindowsQuoting value)
        {
            for (const auto& entry : kQuotingNames)
            {
                if (entry.value == value)
                {
                    return entry.name;
                }
            }
            return "argv";
        }

        [[nodiscard]] const char* host_name(Platform::CommandHost value)
        {
            for (const auto& entry : kHostNames)
            {
                if (entry.value == value)
                {
                    return entry.name;
                }
            }
            return "direct";
        }

        [[nodiscard]] std::expected<Platform::CommandArg, std::string> arg_from(const json& node, const char* what)
        {
            if (node.is_string())
            {
                return Platform::CommandArg(node.get<std::string>());
            }
            if (node.is_object() && node.contains("value") && node["value"].is_string())
            {
                Platform::CommandArg arg(node["value"].get<std::string>());
                if (node.contains("windowsQuoting"))
                {
                    if (!node["windowsQuoting"].is_string())
                    {
                        return std::unexpected(std::string(what) + ".windowsQuoting must be a string");
                    }
                    const auto quoting = quoting_from(node["windowsQuoting"].get<std::string>());
                    if (!quoting)
                    {
                        return std::unexpected(std::string(what) + ".windowsQuoting is unknown");
                    }
                    arg.windows_quoting = *quoting;
                }
                return arg;
            }
            return std::unexpected(std::string(what) + " must be a string or {value, windowsQuoting}");
        }

        [[nodiscard]] json arg_to(const Platform::CommandArg& arg)
        {
            if (!arg.windows_quoting)
            {
                return arg.value;
            }
            return json{{"value", arg.value}, {"windowsQuoting", quoting_name(*arg.windows_quoting)}};
        }

        [[nodiscard]] std::expected<void, std::string> env_pairs_from(
            const json& node, const char* what, std::vector<std::pair<std::string, std::string>>& out)
        {
            if (!node.is_array())
            {
                return std::unexpected(std::string(what) + " must be an array of [name, value]");
            }
            for (const auto& pair : node)
            {
                if (!pair.is_array() || pair.size() != 2 || !pair[0].is_string() || !pair[1].is_string())
                {
                    return std::unexpected(std::string(what) + " entries must be [name, value] strings");
                }
                out.emplace_back(pair[0].get<std::string>(), pair[1].get<std::string>());
            }
            return {};
        }

        [[nodiscard]] std::expected<void, std::string> names_from(const json& node, const char* what, std::vector<std::string>& out)
        {
            if (!node.is_array())
            {
                return std::unexpected(std::string(what) + " must be an array of strings");
            }
            for (const auto& name : node)
            {
                if (!name.is_string())
                {
                    return std::unexpected(std::string(what) + " entries must be strings");
                }
                out.push_back(name.get<std::string>());
            }
            return {};
        }

        [[nodiscard]] std::expected<std::uint64_t, std::string> positive_from(const json& root, const char* key, std::uint64_t fallback)
        {
            if (!root.contains(key))
            {
                return fallback;
            }
            const json& node = root[key];
            if (!node.is_number_unsigned() && !(node.is_number_integer() && node.get<long long>() > 0))
            {
                return std::unexpected(std::string(key) + " must be a positive integer");
            }
            const std::uint64_t value = node.get<std::uint64_t>();
            if (value == 0)
            {
                return std::unexpected(std::string(key) + " must be a positive integer");
            }
            return value;
        }

        [[nodiscard]] bool valid_session_id(const std::string& id)
        {
            if (id.empty() || id.size() > 128)
            {
                return false;
            }
            return std::all_of(id.begin(), id.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
            });
        }

        [[nodiscard]] std::expected<Platform::CommandSpec, std::string> command_from(const json& node)
        {
            if (!node.is_object())
            {
                return std::unexpected(std::string("command must be an object"));
            }
            Platform::CommandSpec spec;
            if (!node.contains("program"))
            {
                return std::unexpected(std::string("command.program is required"));
            }
            auto program = arg_from(node["program"], "command.program");
            if (!program)
            {
                return std::unexpected(program.error());
            }
            if (program->value.empty())
            {
                return std::unexpected(std::string("command.program is empty"));
            }
            spec.program = std::move(*program);
            if (node.contains("args"))
            {
                if (!node["args"].is_array())
                {
                    return std::unexpected(std::string("command.args must be an array"));
                }
                for (const auto& entry : node["args"])
                {
                    auto arg = arg_from(entry, "command.args[]");
                    if (!arg)
                    {
                        return std::unexpected(arg.error());
                    }
                    spec.args.push_back(std::move(*arg));
                }
            }
            if (node.contains("host"))
            {
                bool found = false;
                if (node["host"].is_string())
                {
                    for (const auto& entry : kHostNames)
                    {
                        if (node["host"].get<std::string>() == entry.name)
                        {
                            spec.host = entry.value;
                            found = true;
                        }
                    }
                }
                if (!found)
                {
                    return std::unexpected(std::string("command.host is unknown"));
                }
            }
            if (node.contains("windowsQuoting"))
            {
                const auto quoting = node["windowsQuoting"].is_string() ? quoting_from(node["windowsQuoting"].get<std::string>()) : std::nullopt;
                if (!quoting)
                {
                    return std::unexpected(std::string("command.windowsQuoting is unknown"));
                }
                spec.windows_quoting = *quoting;
            }
            if (node.contains("andThen"))
            {
                if (!node["andThen"].is_array())
                {
                    return std::unexpected(std::string("command.andThen must be an array of arrays"));
                }
                for (const auto& step : node["andThen"])
                {
                    if (!step.is_array())
                    {
                        return std::unexpected(std::string("command.andThen must be an array of arrays"));
                    }
                    std::vector<Platform::CommandArg> invocation;
                    for (const auto& entry : step)
                    {
                        auto arg = arg_from(entry, "command.andThen[][]");
                        if (!arg)
                        {
                            return std::unexpected(arg.error());
                        }
                        invocation.push_back(std::move(*arg));
                    }
                    spec.and_then.push_back(std::move(invocation));
                }
            }
            if (node.contains("cwd"))
            {
                if (!node["cwd"].is_string())
                {
                    return std::unexpected(std::string("command.cwd must be a string"));
                }
                spec.cwd = kaarne::path_from_utf8(node["cwd"].get<std::string>());
            }
            if (node.contains("envOverrides"))
            {
                if (auto ok = env_pairs_from(node["envOverrides"], "command.envOverrides", spec.env_overrides); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            if (node.contains("envRemovals"))
            {
                if (auto ok = names_from(node["envRemovals"], "command.envRemovals", spec.env_removals); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            if (node.contains("separateStderr"))
            {
                if (!node["separateStderr"].is_boolean())
                {
                    return std::unexpected(std::string("command.separateStderr must be a boolean"));
                }
                spec.separate_stderr = node["separateStderr"].get<bool>();
            }
            return spec;
        }
    } // namespace

    std::expected<LaunchSpec, std::string> parse_launch_spec(std::string_view text)
    {
        const json root = json::parse(text.begin(), text.end(), nullptr, false);
        if (root.is_discarded() || !root.is_object())
        {
            return std::unexpected(std::string("launch spec is not a JSON object"));
        }
        LaunchSpec spec;
        if (!root.contains("v") || !root["v"].is_number_integer() || root["v"].get<int>() != 1)
        {
            return std::unexpected(std::string("launch spec version (v) must be 1"));
        }
        if (!root.contains("sessionId") || !root["sessionId"].is_string() || !valid_session_id(root["sessionId"].get<std::string>()))
        {
            return std::unexpected(std::string("sessionId missing or not [A-Za-z0-9_-]{1,128}"));
        }
        spec.session_id = root["sessionId"].get<std::string>();
        if (!root.contains("token") || !root["token"].is_string() || !is_well_formed_token(root["token"].get<std::string>()))
        {
            return std::unexpected(std::string("token missing or not 64 hex characters (token=<redacted>)"));
        }
        spec.token = root["token"].get<std::string>();
        if (!root.contains("pipe") || !root["pipe"].is_string() || root["pipe"].get<std::string>().empty())
        {
            return std::unexpected(std::string("pipe missing or empty"));
        }
        spec.pipe = root["pipe"].get<std::string>();
        if (!root.contains("spoolDir") || !root["spoolDir"].is_string() || root["spoolDir"].get<std::string>().empty())
        {
            return std::unexpected(std::string("spoolDir missing or empty"));
        }
        spec.spool_dir = kaarne::path_from_utf8(root["spoolDir"].get<std::string>());
        if (root.contains("delimiter"))
        {
            if (!root["delimiter"].is_string() || root["delimiter"].get<std::string>().empty() || root["delimiter"].get<std::string>().size() > 64)
            {
                return std::unexpected(std::string("delimiter must be a 1..64 byte string"));
            }
            spec.delimiter = root["delimiter"].get<std::string>();
        }
        if (!root.contains("command"))
        {
            return std::unexpected(std::string("command is required"));
        }
        auto command = command_from(root["command"]);
        if (!command)
        {
            return std::unexpected(command.error());
        }
        spec.command = std::move(*command);
        if (root.contains("workingDir"))
        {
            if (!root["workingDir"].is_string())
            {
                return std::unexpected(std::string("workingDir must be a string"));
            }
            if (!root["workingDir"].get<std::string>().empty())
            {
                spec.command.cwd = kaarne::path_from_utf8(root["workingDir"].get<std::string>());
            }
        }
        if (root.contains("envOverrides"))
        {
            if (auto ok = env_pairs_from(root["envOverrides"], "envOverrides", spec.command.env_overrides); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        if (root.contains("envRemovals"))
        {
            if (auto ok = names_from(root["envRemovals"], "envRemovals", spec.command.env_removals); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        if (root.contains("separateStderr"))
        {
            if (!root["separateStderr"].is_boolean())
            {
                return std::unexpected(std::string("separateStderr must be a boolean"));
            }
            spec.command.separate_stderr = root["separateStderr"].get<bool>();
        }
        if (root.contains("supportsControlRequestInterrupt"))
        {
            if (!root["supportsControlRequestInterrupt"].is_boolean())
            {
                return std::unexpected(std::string("supportsControlRequestInterrupt must be a boolean"));
            }
            spec.supports_control_request_interrupt = root["supportsControlRequestInterrupt"].get<bool>();
        }
        if (root.contains("interruptHelper"))
        {
            if (!root["interruptHelper"].is_string())
            {
                return std::unexpected(std::string("interruptHelper must be a string"));
            }
            spec.interrupt_helper = root["interruptHelper"].get<std::string>();
        }
        const auto cap = positive_from(root, "spoolCapBytes", kDefaultSpoolCapBytes);
        const auto ttl = positive_from(root, "idleTtlSeconds", kDefaultIdleTtlSeconds);
        const auto deadline = positive_from(root, "inputDeadlineMs", kDefaultInputDeadlineMs);
        const auto segment = positive_from(root, "segmentBytes", kSpoolSegmentBytes);
        for (const auto* value : {&cap, &ttl, &deadline, &segment})
        {
            if (!*value)
            {
                return std::unexpected(value->error());
            }
        }
        spec.spool_cap_bytes = *cap;
        spec.idle_ttl_seconds = *ttl;
        spec.input_deadline_ms = *deadline;
        spec.segment_bytes = *segment;
        return spec;
    }

    std::string launch_spec_to_json(const LaunchSpec& spec)
    {
        json command;
        command["program"] = arg_to(spec.command.program);
        command["args"] = json::array();
        for (const auto& arg : spec.command.args)
        {
            command["args"].push_back(arg_to(arg));
        }
        command["host"] = host_name(spec.command.host);
        command["windowsQuoting"] = quoting_name(spec.command.windows_quoting);
        if (!spec.command.and_then.empty())
        {
            command["andThen"] = json::array();
            for (const auto& step : spec.command.and_then)
            {
                json invocation = json::array();
                for (const auto& arg : step)
                {
                    invocation.push_back(arg_to(arg));
                }
                command["andThen"].push_back(invocation);
            }
        }
        command["cwd"] = kaarne::utf8_string(spec.command.cwd);
        command["envOverrides"] = json::array();
        for (const auto& [name, value] : spec.command.env_overrides)
        {
            command["envOverrides"].push_back(json::array({name, value}));
        }
        command["envRemovals"] = spec.command.env_removals;
        command["separateStderr"] = spec.command.separate_stderr;

        json root;
        root["v"] = spec.version;
        root["sessionId"] = spec.session_id;
        root["token"] = spec.token;
        root["pipe"] = spec.pipe;
        root["spoolDir"] = kaarne::utf8_string(spec.spool_dir);
        root["delimiter"] = spec.delimiter;
        root["command"] = command;
        root["separateStderr"] = spec.command.separate_stderr;
        root["supportsControlRequestInterrupt"] = spec.supports_control_request_interrupt;
        root["spoolCapBytes"] = spec.spool_cap_bytes;
        root["idleTtlSeconds"] = spec.idle_ttl_seconds;
        root["inputDeadlineMs"] = spec.input_deadline_ms;
        root["segmentBytes"] = spec.segment_bytes;
        root["interruptHelper"] = spec.interrupt_helper;
        return root.dump();
    }

    // =========================================================================================================
    // Jobs
    // =========================================================================================================

    ChildJobResult run_child_job(ChildPort& child, const ChildJob& job)
    {
        ChildJobResult result;
        switch (job.kind)
        {
        case ChildJob::Kind::input:
        {
            auto written = child.write_input(job.bytes, job.deadline_ms);
            result.ok = written.has_value();
            if (!written)
            {
                result.error = written.error();
            }
            break;
        }
        case ChildJob::Kind::close_input:
        {
            auto closed = child.close_input();
            result.ok = closed.has_value();
            if (!closed)
            {
                result.error = closed.error();
            }
            break;
        }
        case ChildJob::Kind::interrupt:
        {
            auto [code, text] = child.interrupt(job.allow_console_helper);
            result.interrupt_code = code;
            result.error = std::move(text);
            result.ok = code != InterruptResultCode::failed;
            break;
        }
        case ChildJob::Kind::kill:
            child.kill();
            break;
        }
        return result;
    }

    // =========================================================================================================
    // HostServer
    // =========================================================================================================

    HostServer::HostServer(HostServerConfig config, std::unique_ptr<Spool> out, std::unique_ptr<Spool> err, ChildPort& child, std::uint64_t now_ms)
        : config_(std::move(config)), out_(std::move(out)), err_(std::move(err)), child_(child)
    {
        token_current_ = config_.token;
        config_.token.clear(); // one copy of the secret is enough
        idle_since_ms_ = now_ms;
    }

    void HostServer::log(const std::string& line) const
    {
        if (config_.log)
        {
            config_.log(line);
        }
    }

    void HostServer::send(Conn& conn, FrameKind kind, std::uint64_t arg, std::string_view payload)
    {
        conn.io->send(encode_frame(kind, arg, payload));
    }

    void HostServer::close_conn(std::uint64_t id, Conn& conn)
    {
        if (conn.state == Conn::State::closing)
        {
            return;
        }
        if (attached_ && *attached_ == id)
        {
            detach_attached(last_now_ms_);
            log("detach clientPid=" + std::to_string(conn.client_pid) + " reason=closed-by-host");
        }
        conn.state = Conn::State::closing;
        conn.io->close();
    }

    std::uint64_t HostServer::on_connect(std::shared_ptr<Connection> io, std::uint64_t now_ms)
    {
        last_now_ms_ = now_ms;
        if (connections_.size() >= config_.max_connections)
        {
            io->close();
            log("connection refused reason=too-many connections=" + std::to_string(connections_.size()));
            return 0;
        }
        const std::uint64_t id = next_id_++;
        Conn conn;
        conn.io = std::move(io);
        conn.connected_ms = now_ms;
        connections_.emplace(id, std::move(conn));
        return id;
    }

    void HostServer::detach_attached(std::uint64_t now_ms)
    {
        attached_.reset();
        idle_since_ms_ = now_ms;
    }

    void HostServer::on_disconnect(std::uint64_t id, std::uint64_t now_ms)
    {
        last_now_ms_ = now_ms;
        const auto it = connections_.find(id);
        if (it == connections_.end())
        {
            return;
        }
        const bool was_attached_conn = it->second.state == Conn::State::attached
            || (attached_ && *attached_ == id);
        if (was_attached_conn && it->second.state != Conn::State::closing)
        {
            log("detach clientPid=" + std::to_string(it->second.client_pid) + " reason=disconnect");
        }
        if (attached_ && *attached_ == id)
        {
            detach_attached(now_ms);
        }
        else if (was_attached_conn)
        {
            idle_since_ms_ = now_ms; // closed by us (DETACH) earlier: idle counts from the actual disconnect
        }
        // A client may read EXITED, ACK and go before a tick saw its send queue drain: if EXITED was queued and
        // nothing is left queued now, it was handed to the OS -- delivered.
        if (it->second.exited_sent && it->second.io->queued_bytes() == 0)
        {
            exited_delivered_ = true;
        }
        connections_.erase(it);
    }

    void HostServer::on_bytes(std::uint64_t id, std::string_view bytes, std::uint64_t now_ms)
    {
        last_now_ms_ = now_ms;
        auto it = connections_.find(id);
        if (it == connections_.end())
        {
            return;
        }
        Conn& conn = it->second;
        if (conn.state == Conn::State::closing)
        {
            return;
        }
        conn.decoder.feed(bytes);
        while (conn.state != Conn::State::closing)
        {
            auto event = conn.decoder.next();
            if (!event)
            {
                break;
            }
            if (event->type == DecodeEvent::Type::malformed)
            {
                log("connection dropped reason=malformed-frame");
                close_conn(id, conn);
                break;
            }
            if (event->type == DecodeEvent::Type::oversized)
            {
                if (conn.state == Conn::State::attached && event->frame.kind == FrameKind::input)
                {
                    send(conn, FrameKind::input_fail, event->frame.arg, "frame too large");
                    continue;
                }
                log(std::string("connection dropped reason=oversized-frame kind=") + frame_kind_name(event->frame.kind));
                close_conn(id, conn);
                break;
            }
            handle_frame(id, conn, event->frame, now_ms);
        }
        if (conn.state == Conn::State::attached)
        {
            pump_connection(conn);
        }
    }

    void HostServer::handle_hello(std::uint64_t id, Conn& conn, const Frame& frame, std::uint64_t now_ms)
    {
        (void)now_ms;
        if (exit_code_)
        {
            send(conn, FrameKind::refused, static_cast<std::uint64_t>(RefuseReason::shutting_down));
            close_conn(id, conn);
            return;
        }
        if (frame.arg != kProtocolVersion)
        {
            send(conn, FrameKind::refused, static_cast<std::uint64_t>(RefuseReason::version));
            log("hello refused reason=version version=" + std::to_string(frame.arg));
            close_conn(id, conn);
            return;
        }
        const auto hello = decode_hello(frame.payload);
        // Both comparisons always run: the time taken does not say which token (if any) matched.
        const bool current_ok = hello && tokens_equal(hello->token, token_current_);
        const bool previous_ok = hello && !token_previous_.empty() && tokens_equal(hello->token, token_previous_);
        if (!hello || !(current_ok || previous_ok))
        {
            send(conn, FrameKind::refused, static_cast<std::uint64_t>(RefuseReason::bad_token));
            log("hello refused reason=token token=<redacted>");
            close_conn(id, conn);
            return;
        }
        if (attached_)
        {
            const auto other = connections_.find(*attached_);
            const std::uint64_t other_pid = other != connections_.end() ? other->second.client_pid : 0;
            send(conn, FrameKind::refused, static_cast<std::uint64_t>(RefuseReason::already_attached), encode_attached_pid(other_pid));
            log("hello refused reason=attached attachedPid=" + std::to_string(other_pid) + " clientPid=" + std::to_string(hello->client_pid));
            close_conn(id, conn);
            return;
        }
        conn.state = Conn::State::attached;
        conn.client_pid = hello->client_pid;
        attached_ = id;
        attached_before_ = ever_attached_;
        ever_attached_ = true;
        log("attach clientPid=" + std::to_string(conn.client_pid) + " token=<redacted>" + (previous_ok && !current_ok ? " (previous)" : ""));
        send(conn, FrameKind::welcome, out_->end(), encode_host_status(status()));
    }

    void HostServer::handle_frame(std::uint64_t id, Conn& conn, Frame& frame, std::uint64_t now_ms)
    {
        if (conn.state == Conn::State::awaiting_hello)
        {
            if (frame.kind != FrameKind::hello)
            {
                log(std::string("connection dropped reason=frame-before-hello kind=") + frame_kind_name(frame.kind));
                close_conn(id, conn);
                return;
            }
            handle_hello(id, conn, frame, now_ms);
            return;
        }
        switch (frame.kind)
        {
        case FrameKind::read:
            if (conn.reading || !out_->valid_read_offset(frame.arg))
            {
                send(conn, FrameKind::refused, static_cast<std::uint64_t>(RefuseReason::bad_offset));
                log("read refused offset=" + std::to_string(frame.arg) + " base=" + std::to_string(out_->base())
                    + " end=" + std::to_string(out_->end()) + (conn.reading ? " reason=second-read" : " reason=not-a-boundary"));
                return;
            }
            conn.reading = true;
            conn.sent = frame.arg;
            conn.err_sent = err_ ? err_->base() : 0;
            log("read offset=" + std::to_string(frame.arg) + " end=" + std::to_string(out_->end()));
            return;
        case FrameKind::ack:
        {
            const Spool::AckResult result = out_->ack(frame.arg);
            if (result.segments_deleted > 0 || !result.warning.empty())
            {
                log("ack offset=" + std::to_string(result.acked) + " segmentsDeleted=" + std::to_string(result.segments_deleted)
                    + " indexDropped=" + std::to_string(result.index_entries_dropped) + " base=" + std::to_string(out_->base())
                    + (result.warning.empty() ? "" : " warning=" + result.warning));
            }
            return;
        }
        case FrameKind::input:
        {
            ChildJob job;
            job.kind = ChildJob::Kind::input;
            job.connection = id;
            job.request_id = frame.arg;
            job.bytes = std::move(frame.payload);
            job.deadline_ms = now_ms + config_.input_deadline_ms;
            input_jobs_.push_back(std::move(job));
            return;
        }
        case FrameKind::close_input:
        {
            ChildJob job;
            job.kind = ChildJob::Kind::close_input;
            job.connection = id;
            input_jobs_.push_back(std::move(job));
            return;
        }
        case FrameKind::interrupt:
        {
            ChildJob job;
            job.kind = ChildJob::Kind::interrupt;
            job.connection = id;
            job.allow_console_helper = frame.arg == 0;
            // One line per INTERRUPT frame -- the proof a fallback=None interrupt never sent one.
            log("interrupt requested clientPid=" + std::to_string(conn.client_pid) + " fallback=" + std::to_string(frame.arg)
                + " childPid=" + std::to_string(child_.pid()));
            control_jobs_.push_back(std::move(job));
            return;
        }
        case FrameKind::kill:
        {
            ChildJob job;
            job.kind = ChildJob::Kind::kill;
            job.connection = id;
            control_jobs_.push_back(std::move(job));
            kill_requested_ = true;
            log("kill requested clientPid=" + std::to_string(conn.client_pid));
            return;
        }
        case FrameKind::status:
            send(conn, FrameKind::status_reply, out_->end(), encode_host_status(status()));
            return;
        case FrameKind::detach:
            log("detach clientPid=" + std::to_string(conn.client_pid) + " reason=detach");
            if (attached_ && *attached_ == id)
            {
                detach_attached(now_ms);
            }
            conn.state = Conn::State::closing;
            conn.io->close();
            return;
        case FrameKind::rotate:
            if (frame.payload.size() != kTokenChars || !is_well_formed_token(frame.payload))
            {
                log("rotate refused reason=malformed token=<redacted>");
                close_conn(id, conn);
                return;
            }
            token_previous_ = std::move(token_current_);
            token_current_ = std::move(frame.payload);
            send(conn, FrameKind::rotated, 0);
            log("rotate token=<redacted>");
            return;
        case FrameKind::procs:
        {
            const std::vector<ProcEntry> procs = child_.procs();
            send(conn, FrameKind::procs_reply, procs.size(), encode_procs(procs));
            return;
        }
        default:
            log(std::string("connection dropped reason=unexpected-frame kind=") + frame_kind_name(frame.kind));
            close_conn(id, conn);
            return;
        }
    }

    std::int32_t HostServer::exit_code_value() const
    {
        return child_exit_code_ ? static_cast<std::int32_t>(*child_exit_code_) : -1;
    }

    HostStatus HostServer::status() const
    {
        HostStatus status;
        status.host_pid = config_.host_pid;
        status.host_start = config_.host_start;
        status.child_pid = child_.pid();
        status.child_start = child_.start_token();
        status.exited = exit_observed_;
        status.exit_code = exit_observed_ ? exit_code_value() : 0;
        status.spool_full = spool_full_;
        status.acked_offset = out_->acked();
        status.attached_before = attached_ ? attached_before_ : ever_attached_;
        return status;
    }

    std::optional<std::uint64_t> HostServer::attached_client_pid() const
    {
        if (!attached_)
        {
            return std::nullopt;
        }
        const auto it = connections_.find(*attached_);
        return it == connections_.end() ? std::nullopt : std::optional<std::uint64_t>(it->second.client_pid);
    }

    void HostServer::pump_child()
    {
        // Exit first, pull second: a pull that follows an observed exit collects the final bytes.
        if (!exit_observed_ && child_.exited())
        {
            exit_observed_ = true;
            child_exit_code_ = child_.exit_code();
            log("child exited code=" + std::to_string(exit_code_value()));
        }
        bool pulled_empty = false;
        std::uint64_t room = config_.spool_cap_bytes > out_->unacked() ? config_.spool_cap_bytes - out_->unacked() : 0;
        if (pending_out_.empty() && room > 0)
        {
            pending_out_ = child_.read_output();
            pulled_empty = pending_out_.empty();
        }
        if (!pending_out_.empty() && room > 0)
        {
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(room, pending_out_.size()));
            if (auto appended = out_->append(std::string_view(pending_out_).substr(0, take)); !appended)
            {
                log("spool write failed: " + appended.error());
            }
            else
            {
                pending_out_.erase(0, take);
            }
        }
        const bool full = out_->unacked() >= config_.spool_cap_bytes;
        if (full && !spool_full_)
        {
            log("spool-full session=" + config_.session_id + " unacked=" + std::to_string(out_->unacked())
                + " cap=" + std::to_string(config_.spool_cap_bytes));
        }
        else if (!full && spool_full_)
        {
            log("spool-resumed session=" + config_.session_id + " unacked=" + std::to_string(out_->unacked()));
        }
        spool_full_ = full;

        if (err_)
        {
            const std::string err = child_.read_error();
            if (!err.empty())
            {
                if (auto appended = err_->append(err); !appended)
                {
                    log("stderr spool write failed: " + appended.error());
                }
            }
        }
        if (!output_closed_observed_ && child_.output_closed())
        {
            output_closed_observed_ = true;
        }
        if (exit_observed_ && !output_complete_ && pulled_empty && pending_out_.empty())
        {
            output_complete_ = true;
            log("child output complete end=" + std::to_string(out_->end()));
        }
    }

    void HostServer::pump_connection(Conn& conn)
    {
        if (conn.state != Conn::State::attached)
        {
            return;
        }
        if (conn.reading)
        {
            conn.sent = std::max(conn.sent, out_->base());
            while (conn.io->queued_bytes() < config_.send_window_bytes && conn.sent < out_->end())
            {
                auto chunk = out_->read(conn.sent, config_.data_chunk_bytes);
                if (!chunk)
                {
                    log("spool read failed: " + chunk.error());
                    break;
                }
                if (chunk->empty())
                {
                    break;
                }
                const std::uint64_t at = conn.sent;
                conn.sent += chunk->size();
                send(conn, FrameKind::data, at, *chunk);
            }
            if (err_)
            {
                conn.err_sent = std::max(conn.err_sent, err_->base());
                while (conn.io->queued_bytes() < config_.send_window_bytes && conn.err_sent < err_->end())
                {
                    auto chunk = err_->read(conn.err_sent, config_.data_chunk_bytes);
                    if (!chunk || chunk->empty())
                    {
                        break;
                    }
                    const std::uint64_t at = conn.err_sent;
                    conn.err_sent += chunk->size();
                    send(conn, FrameKind::stderr_data, at, *chunk);
                }
            }
        }
        const bool caught_up = !conn.reading || conn.sent >= out_->end();
        if (output_complete_ && !conn.exited_sent && caught_up)
        {
            send(conn, FrameKind::exited, static_cast<std::uint64_t>(static_cast<std::uint32_t>(exit_code_value())));
            conn.exited_sent = true;
        }
        if (output_closed_observed_ && !exit_observed_ && conn.reading && caught_up && !conn.output_closed_sent)
        {
            send(conn, FrameKind::output_closed, out_->end());
            conn.output_closed_sent = true;
        }
    }

    std::optional<int> HostServer::tick(std::uint64_t now_ms)
    {
        last_now_ms_ = now_ms;
        if (exit_code_)
        {
            return exit_code_;
        }
        pump_child();
        for (auto& [id, conn] : connections_)
        {
            if (conn.state == Conn::State::awaiting_hello && now_ms - conn.connected_ms >= config_.hello_timeout_ms)
            {
                log("connection dropped reason=hello-timeout");
                close_conn(id, conn);
                continue;
            }
            pump_connection(conn);
            if (conn.exited_sent && conn.state != Conn::State::closing && conn.io->queued_bytes() == 0)
            {
                exited_delivered_ = true;
            }
        }

        const bool idle_expired = !attached_ && now_ms - idle_since_ms_ >= config_.idle_ttl_ms;
        if (output_complete_)
        {
            // Rule 1: the child's whole output is acked and its exit was delivered -> nothing left to keep.
            if (out_->acked() >= out_->end() && exited_delivered_)
            {
                const bool removed = out_->remove_all() && (!err_ || err_->remove_all());
                log(std::string("exit code=0 spool=deleted") + (removed ? "" : " (some files could not be removed)"));
                exit_code_ = 0;
                return exit_code_;
            }
            // Rule 2: nobody came back for the idle TTL -> exit, leaving the tail for the next daemon.
            if (idle_expired)
            {
                log("exit code=0 spool=left unacked=" + std::to_string(out_->unacked()) + " reason=idle-ttl");
                exit_code_ = 0;
                return exit_code_;
            }
        }
        else if (idle_expired && !ttl_kill_issued_)
        {
            // Rule 3: the child lives but nobody attached for the TTL -> tree kill, then rule 2 once it is gone.
            ttl_kill_issued_ = true;
            log("idle-ttl kill idleMs=" + std::to_string(now_ms - idle_since_ms_) + " childPid=" + std::to_string(child_.pid()));
            ChildJob job;
            job.kind = ChildJob::Kind::kill;
            control_jobs_.push_back(std::move(job));
        }
        return std::nullopt;
    }

    bool HostServer::has_job(JobLane lane) const
    {
        return lane == JobLane::input ? !input_jobs_.empty() : !control_jobs_.empty();
    }

    std::optional<ChildJob> HostServer::take_job(JobLane lane)
    {
        auto& queue = lane == JobLane::input ? input_jobs_ : control_jobs_;
        if (queue.empty())
        {
            return std::nullopt;
        }
        ChildJob job = std::move(queue.front());
        queue.pop_front();
        return job;
    }

    void HostServer::finish_job(const ChildJob& job, const ChildJobResult& result)
    {
        if (job.kind == ChildJob::Kind::kill)
        {
            log("child tree kill done childPid=" + std::to_string(child_.pid()));
            return;
        }
        if (job.kind == ChildJob::Kind::interrupt)
        {
            log("interrupt result code=" + std::to_string(static_cast<std::uint64_t>(result.interrupt_code))
                + (result.interrupt_code == InterruptResultCode::failed ? " reason=" + result.error : std::string()));
        }
        const auto it = connections_.find(job.connection);
        if (it == connections_.end() || it->second.state != Conn::State::attached)
        {
            return; // the requester is gone; nobody to answer
        }
        Conn& conn = it->second;
        switch (job.kind)
        {
        case ChildJob::Kind::input:
            if (result.ok)
            {
                send(conn, FrameKind::input_ok, job.request_id);
            }
            else
            {
                send(conn, FrameKind::input_fail, job.request_id, result.error);
            }
            break;
        case ChildJob::Kind::close_input:
            if (result.ok)
            {
                send(conn, FrameKind::input_ok, 0);
            }
            else
            {
                send(conn, FrameKind::input_fail, 0, result.error);
            }
            break;
        case ChildJob::Kind::interrupt:
            send(conn, FrameKind::interrupt_result, static_cast<std::uint64_t>(result.interrupt_code),
                result.interrupt_code == InterruptResultCode::failed ? result.error : std::string());
            break;
        case ChildJob::Kind::kill:
            break;
        }
    }

    // =========================================================================================================
    // HostRuntime
    // =========================================================================================================

    namespace
    {
        constexpr auto kReadPoll = std::chrono::milliseconds(100);
        constexpr auto kAcceptPoll = std::chrono::milliseconds(100);
        constexpr auto kWriteTimeout = std::chrono::seconds(30);
        constexpr auto kTickInterval = std::chrono::milliseconds(5);
        constexpr auto kFinalFlushBudget = std::chrono::seconds(2);

        class PipeConnection final : public Connection
        {
        public:
            explicit PipeConnection(std::unique_ptr<Platform::LocalPipeStream> stream) : stream_(std::move(stream)) {}

            void send(std::string bytes) override
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (aborted_ || broken_)
                {
                    return;
                }
                queued_ += bytes.size();
                queue_.push_back(std::move(bytes));
                cv_.notify_one();
            }

            [[nodiscard]] std::size_t queued_bytes() const override
            {
                std::lock_guard<std::mutex> lock(mutex_);
                return queued_ + in_flight_;
            }

            void close() override
            {
                std::lock_guard<std::mutex> lock(mutex_);
                closing_ = true;
                cv_.notify_one();
            }

            void abort()
            {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    aborted_ = true;
                    cv_.notify_one();
                }
                stream_->cancel();
            }

            void writer_loop()
            {
                std::unique_lock<std::mutex> lock(mutex_);
                for (;;)
                {
                    cv_.wait(lock, [&] { return aborted_ || closing_ || !queue_.empty(); });
                    if (aborted_ || queue_.empty())
                    {
                        break; // aborted, or closing with everything sent
                    }
                    std::string bytes = std::move(queue_.front());
                    queue_.pop_front();
                    queued_ -= bytes.size();
                    in_flight_ = bytes.size();
                    lock.unlock();
                    const auto written = stream_->write_all(bytes, kWriteTimeout);
                    lock.lock();
                    in_flight_ = 0;
                    if (!written)
                    {
                        broken_ = true;
                        break;
                    }
                }
                lock.unlock();
                stream_->cancel(); // ends the reader too; bytes already written stay readable by the peer
                writer_done.store(true);
            }

            [[nodiscard]] Platform::LocalPipeStream& stream() { return *stream_; }
            [[nodiscard]] bool aborted() const
            {
                std::lock_guard<std::mutex> lock(mutex_);
                return aborted_;
            }

            std::atomic<bool> reader_done{false};
            std::atomic<bool> writer_done{false};

        private:
            std::unique_ptr<Platform::LocalPipeStream> stream_;
            mutable std::mutex mutex_;
            std::condition_variable cv_;
            std::deque<std::string> queue_;
            std::size_t queued_ = 0;
            std::size_t in_flight_ = 0;
            bool closing_ = false;
            bool aborted_ = false;
            bool broken_ = false;
        };

        struct ConnThreads
        {
            std::uint64_t id = 0;
            std::shared_ptr<PipeConnection> conn;
            std::thread reader;
            std::thread writer;
        };
    } // namespace

    struct HostRuntime::State
    {
        Platform::LocalPipeListener& listener;
        HostServer& server;
        ChildPort& child;
        std::function<std::uint64_t()> now;

        std::mutex mutex; // THE server lock
        std::condition_variable jobs_cv;
        std::atomic<bool> stop{false};

        std::mutex conns_mutex;
        std::vector<std::unique_ptr<ConnThreads>> conns;

        State(Platform::LocalPipeListener& l, HostServer& s, ChildPort& c, std::function<std::uint64_t()> n)
            : listener(l), server(s), child(c), now(std::move(n))
        {
        }

        void reader_loop(std::uint64_t id, const std::shared_ptr<PipeConnection>& conn)
        {
            std::vector<char> buffer(64 * 1024);
            for (;;)
            {
                const auto result = conn->stream().read_some(buffer.data(), buffer.size(), kReadPoll);
                if (result.status == Platform::LocalPipeStream::ReadStatus::data)
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    server.on_bytes(id, std::string_view(buffer.data(), result.bytes), now());
                    jobs_cv.notify_all();
                    continue;
                }
                if (result.status == Platform::LocalPipeStream::ReadStatus::timeout && !conn->aborted())
                {
                    continue;
                }
                break;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                server.on_disconnect(id, now());
            }
            conn->abort(); // the peer is gone: nothing queued can reach it any more
            conn->reader_done.store(true);
        }

        void accept_loop()
        {
            while (!stop.load())
            {
                auto accepted = listener.accept(kAcceptPoll);
                if (!accepted)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
                if (!*accepted)
                {
                    continue;
                }
                auto conn = std::make_shared<PipeConnection>(std::move(*accepted));
                std::uint64_t id = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (stop.load())
                    {
                        break;
                    }
                    id = server.on_connect(conn, now());
                }
                if (id == 0)
                {
                    conn->abort();
                    continue;
                }
                auto threads = std::make_unique<ConnThreads>();
                threads->id = id;
                threads->conn = conn;
                threads->writer = std::thread([conn] { conn->writer_loop(); });
                threads->reader = std::thread([this, id, conn] { reader_loop(id, conn); });
                std::lock_guard<std::mutex> lock(conns_mutex);
                conns.push_back(std::move(threads));
            }
        }

        void worker_loop(JobLane lane)
        {
            std::unique_lock<std::mutex> lock(mutex);
            for (;;)
            {
                jobs_cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return stop.load() || server.has_job(lane); });
                if (stop.load())
                {
                    return;
                }
                auto job = server.take_job(lane);
                if (!job)
                {
                    continue;
                }
                lock.unlock();
                const ChildJobResult result = run_child_job(child, *job);
                lock.lock();
                server.finish_job(*job, result);
            }
        }

        void reap_finished()
        {
            std::lock_guard<std::mutex> lock(conns_mutex);
            for (auto it = conns.begin(); it != conns.end();)
            {
                if ((*it)->conn->reader_done.load() && (*it)->conn->writer_done.load())
                {
                    (*it)->reader.join();
                    (*it)->writer.join();
                    it = conns.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
    };

    HostRuntime::HostRuntime(Platform::LocalPipeListener& listener, HostServer& server, ChildPort& child, std::function<std::uint64_t()> now_ms)
        : state_(std::make_unique<State>(listener, server, child, std::move(now_ms)))
    {
    }

    HostRuntime::~HostRuntime() = default;

    int HostRuntime::run()
    {
        State& s = *state_;
        std::thread acceptor([&s] { s.accept_loop(); });
        std::thread input_worker([&s] { s.worker_loop(JobLane::input); });
        std::thread control_worker([&s] { s.worker_loop(JobLane::control); });

        int code = 0;
        for (;;)
        {
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                const auto decided = s.server.tick(s.now());
                s.jobs_cv.notify_all();
                if (decided)
                {
                    code = *decided;
                    break;
                }
            }
            s.reap_finished();
            std::this_thread::sleep_for(kTickInterval);
        }

        s.stop.store(true);
        s.listener.cancel();
        acceptor.join();
        s.jobs_cv.notify_all();
        input_worker.join();
        control_worker.join();

        // Give every writer a bounded chance to flush what it holds, then cut everything.
        std::vector<std::unique_ptr<ConnThreads>> remaining;
        {
            std::lock_guard<std::mutex> lock(s.conns_mutex);
            remaining = std::move(s.conns);
        }
        for (auto& threads : remaining)
        {
            threads->conn->close();
        }
        const auto flush_deadline = std::chrono::steady_clock::now() + kFinalFlushBudget;
        for (auto& threads : remaining)
        {
            while (!threads->conn->writer_done.load() && std::chrono::steady_clock::now() < flush_deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            threads->conn->abort();
        }
        for (auto& threads : remaining)
        {
            threads->reader.join();
            threads->writer.join();
        }
        return code;
    }
} // namespace kaarne::AgentHost
