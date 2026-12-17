// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The host's brain, kept free of processes, pipes and clocks so every protocol rule is unit-testable:
//
//   LaunchSpec   the one JSON document the launcher writes on the host's stdin, parsed and validated.
//   ChildPort    what the server needs from the harness child (the exe adapts Orchestrator::AgentProcess).
//   Connection   one accepted client end (the exe adapts Platform::LocalPipeStream; tests use a fake).
//   HostServer   the state machine: HELLO/token/attach rules, READ/DATA replay + live, ACK retention, the spool
//                cap, INPUT/CLOSE_INPUT/INTERRUPT/KILL as jobs, STATUS/PROCS/ROTATE/DETACH, the exit rules.
//                Time is a u64 millisecond count supplied by the caller. Not thread-safe: one lock outside.
//   HostRuntime  the threads around it (acceptor, per-connection reader + writer, two job workers, the tick).
//
// FORMAT-AGNOSTIC: the child's bytes are spooled and served as they are; the only
// thing the host ever looks for in them is the delimiter, to build the resume index.
//
// TOKEN: the current token and the previous one (until the next ROTATE) are accepted, compared
// in constant time, never logged (log lines say token=<redacted>), never written to disk, never on a command line.

#include "kaarne/AgentHost/Frames.hpp"
#include "kaarne/AgentHost/Spool.hpp"
#include "kaarne/Platform/Process.hpp"

#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Platform
{
    class LocalPipeListener;
}

namespace kaarne::AgentHost
{
    inline constexpr std::uint64_t kDefaultIdleTtlSeconds = 86400;
    inline constexpr std::uint64_t kDefaultInputDeadlineMs = 30000;

    // ---- launch spec ----------------------------------------------------------------------------------

    struct LaunchSpec
    {
        int version = 1;
        std::string session_id;             // [A-Za-z0-9_-]{1,128}: it names files
        std::string token;                  // 64 hex chars; NEVER logged or echoed in an error
        std::string pipe;                   // the endpoint to serve (Platform::local_pipe_endpoint form)
        std::filesystem::path spool_dir;
        std::string delimiter = "\n";       // the only harness-specific knob (1..64 bytes)
        Platform::CommandSpec command;      // the harness child; top-level workingDir/env*/separateStderr merge in
        bool supports_control_request_interrupt = false; // carried for the client (the DAEMON owns that frame)
        std::uint64_t spool_cap_bytes = kDefaultSpoolCapBytes;
        std::uint64_t idle_ttl_seconds = kDefaultIdleTtlSeconds;
        std::string interrupt_helper;       // the helper INTERRUPT(fallback=0) runs (kaarne-interrupt-helper path)
        std::uint64_t input_deadline_ms = kDefaultInputDeadlineMs; // INPUT carries no deadline field
        std::uint64_t segment_bytes = kSpoolSegmentBytes;          // tuning / test knob
    };

    // Parses and validates; the error text never contains the token.
    [[nodiscard]] std::expected<LaunchSpec, std::string> parse_launch_spec(std::string_view json);
    // The document parse_launch_spec reads (the launcher side; tests).
    [[nodiscard]] std::string launch_spec_to_json(const LaunchSpec& spec);

    // ---- the child -----------------------------------------------------------------------------------------

    class ChildPort
    {
    public:
        virtual ~ChildPort() = default;
        // Everything captured since the last call, raw; never blocks.
        [[nodiscard]] virtual std::string read_output() = 0;
        [[nodiscard]] virtual std::string read_error() = 0;
        // stdout reached EOF (the child may still live).
        [[nodiscard]] virtual bool output_closed() = 0;
        // The child has exited AND its output capture has ended: a read_output() after this returns the rest.
        [[nodiscard]] virtual bool exited() = 0;
        [[nodiscard]] virtual std::optional<int> exit_code() = 0;
        // One whole frame or an error whose text is the INPUT_FAIL reason ("deadline", "stdin closed",
        // "child exited", ...). `deadline_ms` is on the server's clock.
        [[nodiscard]] virtual std::expected<void, std::string> write_input(const std::string& bytes, std::uint64_t deadline_ms) = 0;
        [[nodiscard]] virtual std::expected<void, std::string> close_input() = 0;
        // Tree kill (idempotent).
        virtual void kill() = 0;
        [[nodiscard]] virtual std::pair<InterruptResultCode, std::string> interrupt(bool allow_console_helper) = 0;
        [[nodiscard]] virtual std::uint64_t pid() const = 0;
        [[nodiscard]] virtual std::uint64_t start_token() const = 0;
        [[nodiscard]] virtual std::vector<ProcEntry> procs() = 0;
    };

    // ---- one client end ------------------------------------------------------------------------------------

    class Connection
    {
    public:
        virtual ~Connection() = default;
        // Queues bytes for the peer; never blocks.
        virtual void send(std::string bytes) = 0;
        // Bytes queued or being written right now (0 = everything sent so far has been handed to the OS).
        [[nodiscard]] virtual std::size_t queued_bytes() const = 0;
        // Sends what is queued, then disconnects. Idempotent.
        virtual void close() = 0;
    };

    // ---- jobs the server hands to worker threads ----------------------------------------------------------

    enum class JobLane
    {
        input,   // INPUT, CLOSE_INPUT -- in arrival order, one at a time
        control, // KILL, INTERRUPT -- never queued behind a blocked stdin write
    };

    struct ChildJob
    {
        enum class Kind
        {
            input,
            close_input,
            interrupt,
            kill,
        };
        Kind kind = Kind::input;
        std::uint64_t connection = 0; // who gets the reply (0 = nobody: an idle-TTL kill)
        std::uint64_t request_id = 0;
        std::string bytes;
        std::uint64_t deadline_ms = 0;
        bool allow_console_helper = true;
    };

    struct ChildJobResult
    {
        bool ok = true;
        std::string error;
        InterruptResultCode interrupt_code = InterruptResultCode::failed;
    };

    // Runs `job` against `child` (call it WITHOUT the server lock: a stdin write can block until its deadline).
    [[nodiscard]] ChildJobResult run_child_job(ChildPort& child, const ChildJob& job);

    // ---- the server ----------------------------------------------------------------------------------------

    struct HostServerConfig
    {
        std::string session_id;
        std::string token;
        std::uint64_t spool_cap_bytes = kDefaultSpoolCapBytes;
        std::uint64_t idle_ttl_ms = kDefaultIdleTtlSeconds * 1000;
        std::uint64_t input_deadline_ms = kDefaultInputDeadlineMs;
        std::uint64_t host_pid = 0;
        std::uint64_t host_start = 0;
        std::uint64_t hello_timeout_ms = 10000;
        std::size_t max_connections = 8;
        std::size_t send_window_bytes = 1024 * 1024;
        std::size_t data_chunk_bytes = 256 * 1024;
        std::function<void(const std::string&)> log; // one host-log line per call (may be empty)
    };

    class HostServer
    {
    public:
        // `err` is the separate-stderr spool, nullptr in merged mode.
        HostServer(HostServerConfig config, std::unique_ptr<Spool> out, std::unique_ptr<Spool> err, ChildPort& child, std::uint64_t now_ms);

        // Returns the connection id, 0 when refused (too many connections; `io` was closed).
        std::uint64_t on_connect(std::shared_ptr<Connection> io, std::uint64_t now_ms);
        void on_bytes(std::uint64_t id, std::string_view bytes, std::uint64_t now_ms);
        void on_disconnect(std::uint64_t id, std::uint64_t now_ms);

        // Pumps the child into the spool and the spool to the reader, applies timeouts and the exit rules.
        // Returns the process exit code once the host should exit (and keeps returning it).
        std::optional<int> tick(std::uint64_t now_ms);

        [[nodiscard]] bool has_job(JobLane lane) const;
        [[nodiscard]] std::optional<ChildJob> take_job(JobLane lane);
        void finish_job(const ChildJob& job, const ChildJobResult& result);

        // Introspection (tests, the exe's final log line).
        [[nodiscard]] HostStatus status() const;
        [[nodiscard]] const Spool& spool() const { return *out_; }
        [[nodiscard]] const Spool* error_spool() const { return err_.get(); }
        [[nodiscard]] bool spool_full() const { return spool_full_; }
        [[nodiscard]] std::optional<std::uint64_t> attached_client_pid() const;
        [[nodiscard]] bool shutting_down() const { return exit_code_.has_value(); }
        [[nodiscard]] std::size_t connection_count() const { return connections_.size(); }
        [[nodiscard]] std::size_t pending_output_bytes() const { return pending_out_.size(); }

    private:
        struct Conn
        {
            std::shared_ptr<Connection> io;
            enum class State
            {
                awaiting_hello,
                attached,
                closing,
            } state = State::awaiting_hello;
            std::uint64_t connected_ms = 0;
            FrameDecoder decoder;
            std::uint64_t client_pid = 0;
            bool reading = false;
            std::uint64_t sent = 0;
            std::uint64_t err_sent = 0;
            bool exited_sent = false;
            bool output_closed_sent = false;
        };

        void log(const std::string& line) const;
        void send(Conn& conn, FrameKind kind, std::uint64_t arg, std::string_view payload = {});
        void close_conn(std::uint64_t id, Conn& conn);
        void handle_frame(std::uint64_t id, Conn& conn, Frame& frame, std::uint64_t now_ms);
        void handle_hello(std::uint64_t id, Conn& conn, const Frame& frame, std::uint64_t now_ms);
        void pump_child();
        void pump_connection(Conn& conn);
        void detach_attached(std::uint64_t now_ms);
        [[nodiscard]] std::int32_t exit_code_value() const;

        HostServerConfig config_;
        std::unique_ptr<Spool> out_;
        std::unique_ptr<Spool> err_;
        ChildPort& child_;

        std::string token_current_;
        std::string token_previous_;

        std::map<std::uint64_t, Conn> connections_;
        std::uint64_t next_id_ = 1;
        std::optional<std::uint64_t> attached_;
        bool ever_attached_ = false;
        bool attached_before_ = false; // for the current attachment: did somebody attach before it?
        std::uint64_t idle_since_ms_ = 0;
        std::uint64_t last_now_ms_ = 0;

        std::string pending_out_; // pulled from the child, not yet spooled (the cap was reached)
        bool spool_full_ = false;
        bool exit_observed_ = false;
        std::optional<int> child_exit_code_;
        bool output_complete_ = false;
        bool output_closed_observed_ = false;
        bool exited_delivered_ = false;
        bool ttl_kill_issued_ = false;
        bool kill_requested_ = false;
        std::optional<int> exit_code_;

        std::deque<ChildJob> input_jobs_;
        std::deque<ChildJob> control_jobs_;
    };

    // ---- the threads ---------------------------------------------------------------------------------------

    class HostRuntime
    {
    public:
        // `server` must have been built over `child`. `now_ms` is the clock handed to the server.
        HostRuntime(Platform::LocalPipeListener& listener, HostServer& server, ChildPort& child, std::function<std::uint64_t()> now_ms);
        ~HostRuntime();
        HostRuntime(const HostRuntime&) = delete;
        HostRuntime& operator=(const HostRuntime&) = delete;

        // Serves until the server decides to exit; returns that exit code.
        int run();

    private:
        struct State;
        std::unique_ptr<State> state_;
    };
} // namespace kaarne::AgentHost
