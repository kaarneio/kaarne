// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The daemon side of kaarne-agent-host: a ProcessBackend (ProcessSeam.hpp) that AgentProcess delegates to, so the
// harness child is owned by a per-session host process that outlives the daemon, and the daemon is only its
// client over a same-user local pipe (Platform::LocalPipe, the frames in AgentHost/Frames.hpp).
//
// SELECTION. AgentProcess::spawn (ProcessSupervisor.cpp, after the test spawn hook, before any pipe) asks
// select_agent_host_launch(): a host is used only when (a) the calling thread is inside an AgentHostLaunchScope --
// AgentSessionRegistry::start()/restart() open one around their one spawn call, nothing else does, so builds, git,
// probes and every test that does not opt in never reach a host -- and (b) resolve_agent_host_backend()
// (RootsConfig.hpp, default off) covers the scope's launch kind: `new` = Fresh only, `all` = Fresh and Restart.
//
// LAUNCH: mint the token (32 random bytes, hex) and the pipe nonce -> write the row's five host columns
// (host_acked_offset = 0) when the row already exists (a restart) -> start the host with Platform::DetachedChild
// (two pipes only; the launch spec, token included, goes over its stdin -- never a command line) -> READY within
// 10 s, else the host is killed through its creation handle -> connect -> HELLO(token) -> WELCOME -> READ(0) ->
// live -> fill host_pid / host_start_time. A FRESH launch has no row yet (the route creates it after
// AgentSessionRegistry::start() returns), so the columns are written by a bounded retry (100 ms, 30 s) from this
// client's own thread once the row exists -- the same "no row yet" window SessionDelivery::persist_launch_facts
// uses. Any failure after the host started kills the host and its child (exact identities) and clears the
// columns, so nothing is left running and no row points at a dead host.
//
// TOKEN: never logged (lines say token=<redacted>), never on any command line, never in a file other than the
// agent_session row (the writer the scope carries is the only place it goes).
//
// TEARDOWN: the destructor sends DETACH and kills nothing -- the host keeps the child and keeps spooling.
// kill() is the only path that sends KILL. A connection that ends WITHOUT an EXITED is
// classified once (connection_loss(): host dead, or host alive) before the client reads as gone.
//
// RE-ATTACH: a connection that ends WITHOUT an EXITED while the host is alive is not the end
// of the session. The reader thread re-attaches the SAME client (same State, so the same AgentProcess, registry
// entry, row and control_harness adapter) through the adopt handshake attach() uses -- HELLO(current token) ->
// WELCOME (identity must match) -> ROTATE -> ROTATED -> persist the token (token-only writer, never the acked
// offset) -> READ(delivered_offset()): bytes received but not yet handed out are dropped and replayed, so nothing
// is lost or duplicated, and the adapter sees every stdout byte once (offset watermark). Bounded tries with
// backoff (kReattachTries / kReattachBackoff in the .cpp); status() stays Running meanwhile, so the reap tick and
// the SSE route never see the gap. Pending INPUT / CLOSE_INPUT / INTERRUPT / PROCS round trips of the lost
// connection fail ("delivery uncertain"); a kill() asked for meanwhile is re-sent on the new connection. Host dead
// -> HostDead (unchanged); tries exhausted -> one log line and HostAlive (the row stays running, the next
// daemon start adopts). Never after abandon_input() (daemon teardown) or once the destructor runs.
// The tries run on a DEDICATED retry thread (State::retry), not the reader: the reader closes
// the lost connection, starts one retry run and parks (stop-aware) until it ends; the run's backoff waits are woken by
// abandon_input() and by the destructor (the reader's stop token), so a teardown never sits out a backoff. The
// destructor joins the reader first, then the retry thread (only the reader ever starts it). agent_host_session_state
// surfaces the outcome as a status word ("host-unreachable" once the tries gave up with the host alive).
//
// ACKS: by default the client ACKs every byte read_output() has handed out (the reader thread sends it), i.e.
// today's stdio semantics -- a byte the daemon read is the daemon's -- so a host whose child exited can delete its
// spool and exit. The first explicit ack() switches auto-ack off for good -- from then on only
// what a persist site acked after its write committed is ACKed (delivered_offset() + ack(), exactly-once);
// an adopted client starts in that mode. The destructor still ACKs everything handed out once the CHILD has exited
// (the reap pass persisted it; nothing would ever replay it), so a finished host can delete its spool and exit.
//
// RECORD BOUNDARIES: a READ is only accepted at a delimiter boundary, and the row's replay cursor is
// whatever a persist site recorded from delivered_offset(). So read_output() hands out bytes only up to the last
// delimiter in its buffer while the stream is open (a partial trailing record waits for its delimiter; a record
// longer than max_bytes is handed out whole) -- every persisted offset is then a valid READ offset. Once the child
// exited / stdout closed / the host is gone, everything is handed out.
//
// ADOPT: attach() connects to a host a previous daemon launched (row columns), HELLO(row token),
// ROTATE(new token) -> ROTATED -> persist the new token (rotate first, persist second: the host keeps the previous
// token valid until the next ROTATE), READ(row.host_acked_offset), then the same reader thread as a launch. The
// AgentProcess around it is made by AgentSessionRegistry::adopt_host() through an AgentHostLaunchScope of kind
// Adopt (launch() hands back the scope's client instead of starting a host) -- switch-independent.
//
// INTERRUPT: the DAEMON keeps the control_request. launch() takes the same protocol
// adapter AgentProcess::spawn would have used (LaunchRequest::control_harness, else a fresh Claude adapter when
// supports_control_request_interrupt); the reader thread hands every DATA payload to its
// observe_control_output() in order, off every lock, exactly as the in-process reader does. interrupt() then
// writes begin_interrupt()'s frame with INPUT and waits for the adapter's acknowledgement (the in-process 3000 ms
// bound, the same outcomes and error texts). Only the console fallback goes to the host: INTERRUPT(fallback=0),
// the host runs kaarne-interrupt-helper from the spec's interruptHelper path against its child. With
// InterruptFallback::None no INTERRUPT frame is ever sent. The host never reads the
// harness bytes. An ADOPTED client gets the same adapter -- the
// Adopt launch installs the one AgentSessionRegistry::adopt_host hands over (the Session's own) once its reader already
// runs; it starts at the oldest byte read_output() has not handed out (a record boundary) and sees the rest once.
//
// PERSIST FILTER: read_output() hands out what the adapter's filter_persisted_output() returns
// for the raw bytes (once more with final=true at end of stream) followed by take_transcript_output() -- the
// in-process read_output rule -- while delivered_offset()/ack() keep counting RAW spool offsets (the replay cursor).

#include "kaarne/AgentHost/Frames.hpp"
#include "kaarne/Error.hpp"
#include "kaarne/Orchestrator/ProcessSeam.hpp"
#include "kaarne/Orchestrator/RootsConfig.hpp"
#include "kaarne/Platform/Process.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kaarne::Orchestrator
{
    class SessionHarness; // SessionHarness.hpp (the daemon-side control_request adapter)

    enum class AgentHostLaunchKind
    {
        Fresh,   // AgentSessionRegistry::start -- a new session row
        Restart, // AgentSessionRegistry::restart -- resume / respawn under an existing row
        Adopt,   // AgentSessionRegistry::adopt_host -- an already attached host, whatever the switch says
    };

    class AgentHostClient;

    // The five agent_session host columns as the client writes them (Storage::AgentSessionHost).
    struct AgentHostRow
    {
        std::optional<long long> host_pid;
        std::optional<unsigned long long> host_start_time;
        std::string host_pipe;
        std::string host_token;
        std::uint64_t host_acked_offset = 0;
    };

    // Writes `row` for `session_id` (nullopt = clear all five columns). true = a row matched, false = no such row
    // (yet). Runs on the spawning thread (restart: before the host starts) or on the client's own persist thread
    // (fresh launch); never under a registry or dispatch lock. Must never log the token.
    using AgentHostRowWriter = std::function<std::expected<bool, Error>(const std::string& session_id, const std::optional<AgentHostRow>& row)>;

    // Writes ONLY host_token for (`session_id`, `pipe`) -- a re-attach's rotated token. true = the
    // row still names this host. Runs on the client's reader thread, never under a registry or dispatch lock; must
    // never log the token.
    using AgentHostTokenWriter = std::function<std::expected<bool, Error>(const std::string& session_id, const std::string& pipe,
        const std::string& token)>;

    // RAII, thread-local: "the AgentProcess::spawn this thread makes next is an agent-session launch of `kind`".
    class AgentHostLaunchScope
    {
    public:
        // `token_writer`: handed to the client for its in-process re-attach; empty = the rotated token is not
        // persisted (in-memory mode).
        AgentHostLaunchScope(AgentHostLaunchKind kind, AgentHostRowWriter writer, AgentHostTokenWriter token_writer = {});
        // Kind Adopt -- the AgentProcess::spawn this thread makes next wraps `adopted` (no host is started).
        AgentHostLaunchScope(AgentHostRowWriter writer, std::shared_ptr<AgentHostClient> adopted, AgentHostTokenWriter token_writer = {});
        ~AgentHostLaunchScope();
        AgentHostLaunchScope(const AgentHostLaunchScope&) = delete;
        AgentHostLaunchScope& operator=(const AgentHostLaunchScope&) = delete;

        [[nodiscard]] AgentHostLaunchKind kind() const { return kind_; }
        [[nodiscard]] const AgentHostRowWriter& writer() const { return writer_; }
        [[nodiscard]] const std::shared_ptr<AgentHostClient>& adopted() const { return adopted_; }
        [[nodiscard]] const AgentHostTokenWriter& token_writer() const { return token_writer_; }
        // The innermost scope open on this thread, nullptr when none.
        [[nodiscard]] static const AgentHostLaunchScope* current();

    private:
        AgentHostLaunchKind kind_;
        AgentHostRowWriter writer_;
        std::shared_ptr<AgentHostClient> adopted_;
        AgentHostTokenWriter token_writer_;
        const AgentHostLaunchScope* previous_;
    };

    // Does `backend` put a launch of `kind` on the host? (off: never; new: Fresh; all: both; Adopt: always -- an
    // existing host is adopted whatever the switch says.)
    [[nodiscard]] bool agent_host_backend_covers(AgentHostBackend backend, AgentHostLaunchKind kind);

    // kaarne-agent-host(.exe) beside this process's own executable (the interrupt helper's sibling rule).
    [[nodiscard]] std::filesystem::path agent_host_exe_path();
    // The same rule in `dir`: kaarne-agent-host only (an old-named host file beside it is never started).
    [[nodiscard]] std::filesystem::path agent_host_exe_path_in(const std::filesystem::path& dir);
    // The named launch error for a missing host binary.
    [[nodiscard]] std::string agent_host_missing_error_text();

    // Test-only knobs (no production caller). Unset fields keep the production behaviour.
    struct AgentHostTestOverrides
    {
        std::optional<std::filesystem::path> host_exe;          // instead of agent_host_exe_path()
        std::vector<std::string> host_args;                     // arguments for host_exe (a stand-in that needs a mode)
        std::optional<std::chrono::milliseconds> ready_timeout; // instead of 10 s
        std::optional<std::string> hello_token;                 // HELLO sends this instead of the minted token
        std::optional<std::chrono::milliseconds> row_retry_window; // instead of 30 s (fresh-launch column write)
        // attach() drops the connection right after ROTATED, before the new token is persisted (a daemon crash
        // in that window) and reports RefusedOther.
        bool crash_after_rotate = false;
        // The destructor drops the connection with no final ACK and no DETACH (what a killed daemon leaves).
        bool abandon_on_destroy = false;
        // The launch spec's interruptHelper instead of kaarne-interrupt-helper beside this binary.
        std::optional<std::filesystem::path> interrupt_helper;
        // in-process re-attach tries (0 = never re-attach) and the first backoff (doubles per
        // try). hello_token above also applies to a re-attach's HELLO (a refused re-attach).
        std::optional<int> reattach_tries;
        std::optional<std::chrono::milliseconds> reattach_backoff;
        // The first N stream cancels abandon_input() makes are skipped -- the race a cancel can lose (it
        // lands between the stream's cancelled-flag check and its WriteFile/poll), made deterministic.
        int abandon_cancel_misses = 0;
    };
    // Installs `overrides` and returns the previous ones (an RAII owner restores them).
    AgentHostTestOverrides exchange_agent_host_test_overrides_for_test(AgentHostTestOverrides overrides);

    // The attach outcome classify_startup_adopt (AgentSessionRegistry.hpp) consumes.
    enum class AgentHostHello
    {
        Welcome,         // attached
        RefusedToken,    // REFUSED(1): not provably our host (token mismatch)
        RefusedAttached, // REFUSED(2): another client is attached (double adopt)
        RefusedOther,    // REFUSED(3 version / 5 shutting down) or a protocol failure after connecting
        Unreachable,     // no connection within 3 tries 500 ms apart
    };
    [[nodiscard]] std::string_view agent_host_hello_name(AgentHostHello hello);

    // The live host client of `session_id` (launched or adopted by this process), nullptr when none. Persist
    // sites use it to tag a chunk with delivered_offset() and to ack() after the write committed. Never blocks on
    // the pipe; safe from any thread (its own mutex, then the client's).
    [[nodiscard]] std::shared_ptr<AgentHostClient> find_agent_host_client(const std::string& session_id);

    // The dead-host tail of a spool: the bytes [from, end) of `<dir>/<sessionId>.<16hex>.out`
    // read straight from the segments (no host). `gap` = bytes between `from` and the oldest retained segment (the
    // host truncated past the row's cursor; logged by the caller). Empty `bytes` and end == from when no segment.
    struct AgentHostSpoolTail
    {
        std::string bytes;
        std::uint64_t start = 0; // absolute offset of bytes[0]
        std::uint64_t end = 0;   // absolute offset after the last byte
        std::uint64_t gap = 0;
        std::size_t segments = 0;
    };
    [[nodiscard]] std::expected<AgentHostSpoolTail, std::string> read_agent_host_spool_tail(
        const std::filesystem::path& spool_dir, const std::string& session_id, std::uint64_t from);
    // Deletes the spool of `session_id` (stdout + stderr segments and both index files; the host log stays). The
    // number of files removed; files that could not be removed are listed in `failed`.
    std::size_t remove_agent_host_spool(const std::filesystem::path& spool_dir, const std::string& session_id,
        std::vector<std::string>* failed = nullptr);
    // <KAARNE_HOME>/agent-spool -- where every host this daemon launches spools.
    [[nodiscard]] std::filesystem::path agent_host_spool_dir();

    // How a client's connection ended when it ended WITHOUT an EXITED frame.
    // The reader thread decides it once, off every lock: after the pipe breaks it waits (bounded, kHostLossSettle in
    // the .cpp) for the host's (pid, start token) to be gone. HostDead = the row closes `exited`, exit code
    // unknown, with agent_host_lost_note(); HostAlive = the host still runs the child, so nothing may flip the row
    // or terminate the child's recorded processes -- the next daemon start adopts it.
    enum class AgentHostLoss
    {
        None,      // still connected (or re-attaching), or the connection ended after an EXITED (a normal end)
        HostDead,  // the host died under us
        HostAlive, // the connection ended but the host is alive (after the in-process re-attach gave up)
    };
    // True when `session_id`'s host client lost its connection to a host that is still alive
    // (connection_loss() == HostAlive) or is re-attaching right now: the session is NOT over, so nothing may write
    // its row 'exited' (the SSE close path asks this). Memory only, never waits; false for no client.
    [[nodiscard]] bool agent_host_session_awaiting_host(const std::string& session_id);
    // The host connection state of `session_id` as a status word, computed from memory
    // (nothing persisted, never waits): "attached" (connected), "reattaching" (the in-process re-attach is running),
    // "host-unreachable" (the re-attach gave up, the host is alive: the row stays running, the next daemon start
    // adopts), "host-dead", "ended" (the child exited / the stream ended normally). nullopt = no host
    // client in this process (not host-backed, or not attached here). Status only -- nothing acts on it.
    [[nodiscard]] std::optional<std::string> agent_host_session_state(const std::string& session_id);

    // Deletes renamed-away host images in `install_dir` (the directory
    // kaarne-agent-host lives in): EXACTLY `kaarne-agent-host<exe suffix>.old-<digits>` (the deploy script's
    // rename; the host image name compared case-insensitively on Windows, the suffix ASCII digits only), regular
    // files only (never a directory or a link), never another name and never recursively. At most `cap` removals
    // are attempted per call (the rest wait for the next reap tick: `capped`). A file that cannot be removed -- a
    // host still runs that image, so Windows keeps it locked -- is skipped and listed, never an error.
    struct AgentHostImageSweep
    {
        std::vector<std::string> removed;  // file names
        std::vector<std::string> skipped;  // file names that could not be removed (locked / in use)
        bool capped = false;               // more matching files were left for the next call
    };
    inline constexpr std::size_t kAgentHostImageSweepCap = 8;
    // How long ~AgentHostClient waits, after a DETACH it sent, for the host to close the connection
    // (= the host processed the DETACH). A dead, hung or slow host costs at most this; then the client cancels.
    inline constexpr std::chrono::milliseconds kAgentHostDetachCloseWait{2000};
    [[nodiscard]] bool is_stale_agent_host_image_name(std::string_view file_name);
    AgentHostImageSweep sweep_stale_agent_host_images(const std::filesystem::path& install_dir, std::size_t cap = kAgentHostImageSweepCap);
    // The transcript note (kaarne_context_note text) a session whose host died gets when it is reaped.
    [[nodiscard]] std::string agent_host_lost_note(long long host_pid, long long child_pid);

    class AgentHostClient final : public ProcessBackend
    {
    public:
        struct AttachRequest
        {
            std::string session_id;
            std::string pipe;
            std::string token;              // the row's token (never logged)
            std::uint64_t acked_offset = 0; // the row's replay cursor
            // Persists the rotated token (after ROTATED). A failure is logged and the adopt goes on: the host still
            // accepts the row's (previous) token until the next ROTATE.
            std::function<std::expected<void, Error>(const std::string& new_token)> persist_token;
        };
        struct AttachResult
        {
            AgentHostHello hello = AgentHostHello::Unreachable;
            std::shared_ptr<AgentHostClient> client; // hello == Welcome and the handshake completed
            std::uint64_t attached_pid = 0;          // RefusedAttached: the attached client's pid
            AgentHost::HostStatus welcome;           // hello == Welcome
            std::uint64_t spool_end = 0;             // WELCOME's arg
            std::uint64_t read_offset = 0;           // where the replay actually starts
            bool token_persisted = false;
            std::string message; // why, when not attached
        };
        // The adopt handshake (see the file comment). Never kills anything; on any failure the connection is just
        // closed (the host keeps the child).
        [[nodiscard]] static AttachResult attach(const AttachRequest& request);

        struct LaunchRequest
        {
            std::string session_id;
            Platform::CommandSpec command; // the harness child: program/args/cwd/env_overrides/env_removals/separate_stderr
            bool supports_control_request_interrupt = false;
            std::string delimiter = "\n";
            AgentHostLaunchKind kind = AgentHostLaunchKind::Fresh;
            AgentHostRowWriter writer; // may be empty (no persistence: a registry without a write queue)
            // The adapter AgentProcess::spawn was handed (empty = a fresh Claude adapter when
            // supports_control_request_interrupt, else none) -- the daemon-side control_request (file comment).
            std::shared_ptr<SessionHarness> control_harness;
        };

        // Starts the host and attaches (see the file comment). Errors start with "agent host: ".
        [[nodiscard]] static std::expected<std::shared_ptr<AgentHostClient>, Error> launch(const LaunchRequest& request);

        // Sends the final ACK and DETACH (never KILL), then waits until the host closes this
        // connection -- it does once it processed the DETACH and cleared its attached client -- bounded by
        // kAgentHostDetachCloseWait, so a next client's HELLO right after this returns is never REFUSED(2) by us.
        ~AgentHostClient() override;
        AgentHostClient(const AgentHostClient&) = delete;
        AgentHostClient& operator=(const AgentHostClient&) = delete;

        // ProcessBackend (same contracts as the AgentProcess methods of the same name).
        [[nodiscard]] std::string read_output(std::optional<std::size_t> max_bytes) override;
        [[nodiscard]] std::string read_error() override;
        [[nodiscard]] bool output_closed() override;
        [[nodiscard]] std::expected<void, Error> write_input(
            const std::string& text, std::optional<std::chrono::steady_clock::time_point> deadline) override;
        [[nodiscard]] std::expected<void, Error> close_input() override;
        [[nodiscard]] ProcessStatus status() override;
        [[nodiscard]] bool has_root_exited() override;
        void kill() override;
        [[nodiscard]] std::expected<InterruptOutcome, Error> interrupt(InterruptFallback fallback) override;
        [[nodiscard]] std::optional<int> wait(std::optional<int> timeout_ms) override;
        [[nodiscard]] std::optional<std::uint64_t> delivered_offset() override;
        void ack(std::uint64_t offset) override;

        // Identity (from READY / WELCOME).
        [[nodiscard]] long long child_pid() const;
        [[nodiscard]] unsigned long long child_start_token() const;
        [[nodiscard]] long long host_pid() const;
        [[nodiscard]] unsigned long long host_start_token() const;
        [[nodiscard]] const std::string& pipe() const;
        // The host's Job-tracker members (PROCS -> PROCS_REPLY), bounded; empty when the host is gone or slow.
        [[nodiscard]] std::vector<AgentHost::ProcEntry> procs(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000));
        // The last PROCS_REPLY the reader thread polled (every second): memory only, never waits on the pipe.
        [[nodiscard]] std::vector<AgentHost::ProcEntry> cached_procs() const;
        // true once the fresh-launch column write landed (or a restart's did); tests.
        [[nodiscard]] bool row_persisted() const;
        // Auto-ack (default on): see the file comment.
        void set_auto_ack(bool enabled);
        // See AgentHostLoss. Memory only, never waits.
        [[nodiscard]] AgentHostLoss connection_loss() const;
        // True exactly once per client (the reap pass logs a HostAlive loss once, not every tick).
        [[nodiscard]] bool take_loss_report();
        // Wakes a write_input() blocked on the host's reply (it fails "input abandoned ... delivery uncertain")
        // and refuses later writes -- WITHOUT CLOSE_INPUT: the child keeps its stdin (a closed stdin ends `claude
        // -p`). SessionDelivery::stop() calls this instead of close_input() for a host-backed session, so the
        // daemon's teardown (~Server -> stop_deliveries) disconnects instead of ending the agent.
        // A writer blocked INSIDE the pipe write (the host stopped reading; up to the 10 s frame bound) is
        // woken too: when an INPUT send is in flight the stream is cancelled (CancelIoEx on Windows, shutdown on
        // POSIX -- Platform::LocalPipeStream::cancel) and re-cancelled until that writer has left, bounded by
        // ~1 s (closes the window between the stream's cancelled-flag check and its WriteFile). The connection is
        // then gone (a partial INPUT frame cannot be continued): the host drops this client and keeps the child; no
        // re-attach follows. Nothing is sent to the host either way.
        // NEVER waits -- the caller may hold AgentSessionRegistry::mutex_ (erase() ->
        // SessionDelivery::stop()). It cancels once and hands the bounded re-cancel to this client's own canceller
        // thread (joined by the destructor). A re-attach in its backoff ends at once. wait_input_writers_gone()
        // is the wait, for a caller that holds no registry lock.
        void abandon_input();
        // Waits up to `bound` until no INPUT frame is inside send() any more; true = none is. Call with no
        // registry lock held (AgentSessionRegistry::erase does, before it takes mutex_).
        [[nodiscard]] bool wait_input_writers_gone(std::chrono::milliseconds bound);
        // agent_host_session_state() for this client.
        [[nodiscard]] std::string host_state() const;
        // How many in-process re-attaches succeeded / whether one is running now (tests, the SSE predicate).
        [[nodiscard]] std::uint64_t reattach_count() const;
        [[nodiscard]] bool reattaching() const;
        // Test-only: drops the connection from this side (the host keeps running), as a host-side drop would.
        void drop_connection_for_test();

        struct State;
        explicit AgentHostClient(std::unique_ptr<State> state);

    private:
        std::unique_ptr<State> state_;
    };
} // namespace kaarne::Orchestrator
