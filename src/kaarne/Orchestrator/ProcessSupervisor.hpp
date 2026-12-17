// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Platform/Process.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Orchestrator
{
    class SessionHarness; // SessionHarness.hpp -- the protocol adapter
    enum class ProcessStatus
    {
        Running,
        Exited,
        Killed,
    };

    // What actually
    // delivered a successful interrupt(), so a caller (AgentSessionRegistry,
    // and above it ApiRoutes.cpp's /interrupt route) can react correctly:
    // the two mechanisms have genuinely different consequences for the
    // process, not just different plumbing.
    enum class InterruptMechanism
    {
        // The process had already exited before this call — interrupt()'s
        // long-standing idempotent no-op (same convention as kill()).
        // Nothing was actually delivered, so a caller with its own
        // post-interrupt "is the process still alive?" check (ApiRoutes.cpp's
        // respawn dance) must still run it exactly as before — this outcome is deliberately NOT lumped in with
        // ControlRequest below.
        AlreadyExited,
        // Delivered via kaarne-interrupt-helper.exe's console-attach Ctrl+C
        // dance (the original mechanism) — used
        // when the harness wasn't spawned with control_request support, or
        // when it was but no control_response arrived within the bound (see
        // AgentProcess::interrupt()'s own comment). Historically fragile
        // and, when it works, can END the process rather
        // than pause it — a caller must still run
        // its old wait-for-exit/respawn dance after this outcome.
        ConsoleHelper,
        // The harness-level mechanism: a stream-json control_request
        // written to the child's own stdin, acknowledged by a matching
        // control_response. The process stays alive
        // and un-killed, the interrupted tool call stops, and a result
        // event is emitted for that turn — a caller must NOT run the old
        // respawn dance after this outcome; the existing FollowUpQueue
        // flush-on-result path delivers anything
        // queued once that result event lands, same as any ordinary turn
        // boundary.
        ControlRequest,
    };

    struct InterruptOutcome
    {
        InterruptMechanism mechanism;
    };

    // Whether AgentProcess::interrupt()
    // may fall back to kaarne-interrupt-helper.exe's console Ctrl+C dance
    // when the harness-level control_request path is unavailable (not
    // spawned with control_request support, the stdin write failed, or no
    // control_response within the bound). ConsoleHelper is the historical
    // behavior every existing caller (ApiRoutes.cpp's dashboard interrupt,
    // orchestrator(action="interrupt")) keeps by default. None is the
    // lead-interrupt path (orchestrator(action="send", interrupt=true)): the
    // a lead's interrupt is harness-level ONLY — never a
    // console Ctrl event — so those same three conditions become a typed
    // failure the caller reports as interrupted:false (and still queues the
    // message) instead of a Ctrl+C that historically ENDS the process.
    enum class InterruptFallback
    {
        ConsoleHelper,
        None,
    };

    // Job Object as a TRACKER:
    // one process as observed at one moment, identified by the ONLY pair
    // that survives pid reuse: (pid, start_time). `start_time` is an OPAQUE
    // per-platform start token (no
    // migration -- Platform/ProcessTable.hpp): on Windows the raw creation
    // FILETIME (100ns ticks since 1601-01-01 UTC) exactly as GetProcessTimes
    // reports it, on Linux the /proc starttime tagged with a boot-id hash. It
    // is compared for EQUALITY before any kill (terminate_recorded_processes
    // below), never rounded, never re-derived from a formatted string, and
    // never compared across hosts. `image` is the full image path
    // when QueryFullProcessImageNameW resolved it, else the Toolhelp exe
    // basename, else empty. `command_line` is best-effort (empty when the
    // process denies PROCESS_QUERY_LIMITED_INFORMATION or has already
    // exited) and capped — see ProcessSupervisor.cpp's own
    // kMaxTrackedCommandLineChars. `parent_pid` is Windows' own recorded
    // ParentProcessId (stale once the parent exits — informational only,
    // never used for any kill decision here).
    struct TrackedProcess
    {
        long long pid = 0;
        long long parent_pid = 0;
        unsigned long long start_time = 0;
        std::string image;
        std::string command_line;
    };

    // One memory-limit hit of a
    // spawn's Job Object: the OS refused an allocation of process `pid`
    // because it would have passed the per-process limit (kind process,
    // JOB_OBJECT_MSG_PROCESS_MEMORY_LIMIT) or the tree's limit (kind job,
    // JOB_OBJECT_MSG_JOB_MEMORY_LIMIT).
    struct MemoryLimitHit
    {
        enum class Kind : std::uint8_t
        {
            process,
            job,
        };
        Kind kind = Kind::process;
        long long pid = 0;
    };

    // The text a memory-limited spawn's error carries when the
    // limit could not be set (no job object, SetInformationJobObject or the
    // assignment failed): such a spawn is fail-closed, nothing runs. The build
    // tool maps it to summary.reason "memory-limit-unavailable".
    inline constexpr std::string_view kMemoryLimitUnavailableMarker = "memory limit could not be set";

    // AgentProcess::memory_usage(): the tree's commit record,
    // read from the spawn's own Job Object (QueryInformationJobObject,
    // JobObjectExtendedLimitInformation). `supported` false = nothing was
    // measured (POSIX, no job tracker, an agent-host child, a fake that
    // scripts none); every number is then 0. `limit` is what the OS reports
    // as SET on the job (read back, not what was asked), so an unlimited
    // spawn reads {0, 0}. `hits` accumulates every limit message seen since
    // the spawn (capped at kMaxMemoryLimitHits; only a limited spawn has a
    // completion port, so an unlimited one never has any).
    struct JobMemoryUsage
    {
        static constexpr std::size_t kMaxMemoryLimitHits = 64;
        bool supported = false;
        std::uint64_t peak_process_bytes = 0;
        std::uint64_t peak_job_bytes = 0;
        Platform::ProcessMemoryLimit limit;
        std::vector<MemoryLimitHit> hits;
    };

    // What terminate_recorded_processes / AgentProcess::terminate_job_members
    // did with each candidate, counted — never a reason for a caller to fail
    // the stop/reap it's part of (best-effort, same tolerance kill() has).
    //   killed   — TerminateProcess succeeded on a handle whose identity was
    //              proven first (see each function's own comment for which
    //              proof).
    //   gone     — the pid names no live process right now (already exited).
    //   mismatch — the pid is alive but is NOT the recorded process (its
    //              creation time differs: pid reuse) / not a member of the
    //              job — refused, never killed. THE pid-reuse guard.
    //   refused  — proven ours, but the image is on the never-kill list
    //              (browsers/shell/IDE hard floor, shared build servers such
    //              as sccache.exe/mspdbsrv.exe, or kaarned itself).
    struct TerminateTrackedResult
    {
        int killed = 0;
        int gone = 0;
        int mismatch = 0;
        int refused = 0;
        std::vector<long long> killed_pids;
    };

    // Resolves `pid`'s live identity (start time, full image path, parent
    // pid via a Toolhelp lookup, best-effort command line). nullopt when no
    // live process has that pid, or it denies even
    // PROCESS_QUERY_LIMITED_INFORMATION.
    [[nodiscard]] std::optional<TrackedProcess> query_tracked_process(long long pid);

    // True iff `record.pid` is alive right now AND its creation time equals
    // `record.start_time` exactly — "this is still the same process".
    [[nodiscard]] bool is_tracked_process_alive(const TrackedProcess& record);

    // The recorded-snapshot kill path for `stop`/reap
    // (session_process rows persisted by the drain tick). For each record:
    // OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION),
    // GetProcessTimes on THAT handle, TerminateProcess on THAT SAME handle
    // only if the creation time equals record.start_time exactly and the
    // image is not on the never-kill list. The handle pins the kernel
    // process object between the check and the kill, so there is no
    // check-then-reuse window. NEVER matches anything by image name — the
    // image list is only ever a REFUSAL.
    [[nodiscard]] TerminateTrackedResult terminate_recorded_processes(const std::vector<TrackedProcess>& records);

    // Every process on the machine right now (Toolhelp snapshot), each
    // enriched with start time / full image / best-effort command line
    // where this process has the access to read them. Read-only; used by
    // orchestrator(action="processes", scope="machine").
    [[nodiscard]] std::vector<TrackedProcess> enumerate_machine_processes();

    // Formats a raw FILETIME start time as ISO-8601 UTC ("2026-09-23T10:11:12Z");
    // empty for 0.
    [[nodiscard]] std::string format_process_start_time(unsigned long long start_time);

    // A long-running, streamable child process. This is the ONE primitive
    // everything else in the Runner Core stage builds on: the SSE relay
    // tails read_output(), agent_session-as-work-graph-citizen
    // wraps a live AgentProcess with provenance, the harness
    // abstraction picks WHICH command_line to spawn. Deliberately
    // narrow for v0 — no SSE, no dashboard binding, no NDJSON parsing here;
    // read_output() hands back raw bytes, whatever consumes them decides
    // what stream-json means. Windows: CreateProcessW + a Job Object
    // tracker. POSIX: Platform::ChildProcess underneath
    // (fork/exec, a cgroup v2 leaf or process group + PR_SET_PDEATHSIG, a
    // poll()-driven reader), Platform::ProcessTable for identity.
    class AgentProcess
    {
    public:
        AgentProcess(const AgentProcess&) = delete;
        AgentProcess& operator=(const AgentProcess&) = delete;
        AgentProcess(AgentProcess&&) = delete;
        AgentProcess& operator=(AgentProcess&&) = delete;
        ~AgentProcess();

        // Spawns `command_line` (a single fully-formed command line —
        // CreateProcessW's own convention; the caller quotes arguments) in
        // `working_dir`. A background reader thread starts capturing stdout
        // immediately, before this call even returns, so nothing emitted
        // between spawn and the first read_output() is lost.
        //
        // `env_overrides` (e.g. pointing ClaudeHarness at an Ollama's
        // Anthropic-compatible endpoint via
        // ANTHROPIC_BASE_URL/ANTHROPIC_AUTH_TOKEN) — name/value
        // pairs applied AFTER the ordinary inherited-and-scrubbed
        // environment (environment_block_without_serving_config's own
        // block): each name here replaces any inherited entry of the same
        // name (case-insensitively, matching Windows' own env semantics)
        // rather than appending a duplicate key, so a caller can override
        // e.g. this process's own ambient ANTHROPIC_BASE_URL for exactly
        // one spawned child without touching kaarned's own environment.
        // Empty (the default) reproduces today's plain-inheritance
        // behavior byte-for-byte.
        //
        // `session_id_for_log`: purely for this process's own spawn/pipe-close/exit
        // lifecycle logging (see ProcessSupervisor.cpp) — never touches
        // spawn behavior. Optional and separate from `env_overrides`'
        // own KAARNE_AGENT_SESSION_ID entry (AgentSessionRegistry sets
        // both, for two different consumers of the same value: the CHILD
        // process reads the env var, this process's own reader thread
        // reads this parameter) rather than having ProcessSupervisor.cpp
        // parse it back out of env_overrides itself. Empty logs "unknown"
        // rather than omitting the session entirely, so every lifecycle
        // line has the same shape whether or not a caller supplied one.
        // `supports_control_request_interrupt`
        // (harness-agnostic by construction, not a
        // claude-code-only rewrite): the CALLER states whether the harness
        // it's actually spawning understands a stream-json control_request
        // (see interrupt()'s own comment below) — this class never guesses
        // from the command line string itself. Defaults to false, matching
        // every pre-existing spawn() caller (including every test in this
        // file) byte-for-byte: interrupt() falls straight to the
        // console-helper mechanism exactly as it always has unless a
        // caller explicitly opts in. Today's one real opt-in is
        // ApiRoutes.cpp's own claude-code launch/resume/interrupt-respawn
        // call sites (build_claude_command_line output) — a future second
        // harness that doesn't support this simply never passes true, and
        // AgentProcess::interrupt() falls back to the same console-helper
        // path it always used, with zero code changes needed here.
        //
        // `env_removals` (the `build` tool's own
        // ENV RULE: a job's child environment is BUILT, not inherited).
        // Names here are stripped OUT of the block entirely — never
        // present, not even empty — AFTER `env_overrides` above is
        // applied (so a name listed in both wins as "absent", not
        // "present but overridden"; today's one real caller never lists
        // the same name in both, but removal is the stronger promise the
        // isolation needs: "the child can never
        // reach the live DB, config.json or daemon" means gone, not
        // merely blanked). This is deliberately NOT the same seam as
        // `env_overrides`' own existing "replace-in-place-with-empty"
        // convention (Worktree.cpp's kaarne_ensure_test_isolation `[ -z
        // "$VAR" ]` comment documents that older convention) — an empty
        // KAARNE_DAEMON_URL="" is still an environment entry a naive
        // child-side `if defined KAARNE_DAEMON_URL` check could trip on;
        // an actually-absent one cannot. Empty (the default) reproduces
        // every pre-existing caller's behavior byte-for-byte — nothing
        // removed, same as before this parameter existed.
        [[nodiscard]] static std::expected<std::unique_ptr<AgentProcess>, Error> spawn(
            const std::string& command_line, const std::filesystem::path& working_dir,
            const std::vector<std::pair<std::string, std::string>>& env_overrides = {},
            const std::string& session_id_for_log = {}, bool supports_control_request_interrupt = false,
            const std::vector<std::string>& env_removals = {}, bool separate_stderr = false,
            std::shared_ptr<SessionHarness> control_harness = {},
            Platform::ProcessPriority priority = Platform::ProcessPriority::normal,
            const Platform::ProcessMemoryLimit& memory_limit = {});

        // The argv entry, and the one
        // new call sites use. `command` (Platform/Process.hpp) carries the
        // program and its args, cwd, env_overrides, env_removals and
        // separate_stderr (`priority` -- see
        // Platform::ProcessPriority); the remaining parameters mean exactly
        // what they mean above. It is rendered ONCE into this OS's own form
        // (Platform::native_command_line: on Windows the CreateProcessW line,
        // byte-identical to the hand-quoted strings it replaced) and handed
        // to the string spawn above, so a test spawn hook sees the same
        // SpawnRequest::command_line. The string overload above is the
        // LEGACY entry, kept only for the call sites not migrated yet
        // (src/kaarne/Platform/COMMANDSPEC.md lists them). POSIX:
        // this entry hands posix_argv(command) to execve
        // unrendered; the legacy string entry splits a plain word list into
        // an argv and runs anything shell-shaped through /bin/sh -c.
        [[nodiscard]] static std::expected<std::unique_ptr<AgentProcess>, Error> spawn(const Platform::CommandSpec& command,
            const std::string& session_id_for_log = {}, bool supports_control_request_interrupt = false,
            std::shared_ptr<SessionHarness> control_harness = {});

        // `separate_stderr`: opt-in mode for protocols
        // whose stdout must stay byte-exact (Codex app-server) -- stderr is
        // drained independently into read_error() and can never stall
        // stdout (one reader services both pipes without blocking on
        // either); the default keeps merging both into read_output(), byte
        // for byte as before. No order is promised between the two streams.
        // `control_harness`: an explicit protocol adapter for interrupt()
        // (begin_interrupt's frame, reply correlation on the reader
        // thread); it overrides the legacy flag. Empty + the flag = the
        // Claude adapter (make_claude_session_harness); empty + no flag =
        // no protocol interrupt, console helper only. Use a fresh adapter
        // per process; this process pins its lifetime. Both reach a test
        // ProcessBackend through SpawnRequest.

        // Everything the child wrote to stderr since the last
        // call (separate_stderr only; always empty in merged mode). Never
        // blocks; uncapped like read_output(), so drain it regularly.
        [[nodiscard]] std::string read_error();

        // True once stdout capture has ended (transport EOF),
        // even while the child is still alive. Drain read_output() AFTER
        // observing true to collect the final bytes. This is not a
        // successful process or turn completion.
        [[nodiscard]] bool output_closed() const;

        // Returns everything captured since the last call and clears it.
        // Never blocks; an empty string is "nothing new yet", not an error.
        //
        // `max_bytes` (an SSE viewer disconnected for minutes while its
        // still-active, freshly-respawned process kept writing; the next
        // drain pulled back the ENTIRE accumulated backlog in one call,
        // all under the caller's own long-held mutex — same unbounded
        // shape as a background sweep, just triggered by
        // within-one-session accumulation instead of across-many-sessions
        // backlog): std::nullopt (the default) reproduces the old
        // drain-everything behavior byte-for-byte, for callers that
        // genuinely want that (e.g. Worktree.cpp's run-to-completion). A
        // caller that instead wants a bounded read passes a byte cap —
        // AT MOST that many bytes are returned, and the remainder stays
        // buffered internally for the NEXT call rather than being lost.
        // Splitting never happens mid-multibyte-sequence-aware or
        // mid-line-aware — it's a raw byte cut — but every known consumer
        // of this output (transcript persistence, the external-session-id
        // scanner, the follow-up turn-boundary scanner, and the frontend's
        // own NDJSON line buffer) already tolerates and reassembles a line
        // split arbitrarily across two calls, since ordinary 200ms-tick
        // draining already produces that same shape in the common case.
        [[nodiscard]] std::string read_output(std::optional<std::size_t> max_bytes = std::nullopt);

        // Writes to the child's stdin (a queued follow-up message, in
        // follow-up vocabulary). Errors if the pipe write fails —
        // including because the process has already exited.
        //
        // One owned writer thread per process performs every
        // stdin WriteFile and keeps the copied frame and the pipe alive
        // until that I/O has really ended. At most one frame is in flight;
        // contending callers wait for it (whole frames, never interleaved).
        // Success still means write-complete, never harness acceptance.
        // `deadline` (optional, steady_clock) covers waiting for an earlier
        // writer AND the write itself; expiry closes stdin permanently
        // ("deadline expired") and fails every other waiter -- a partial
        // frame must never be followed by another frame. A failed,
        // cancelled or expired write does not prove non-delivery.
        [[nodiscard]] std::expected<void, Error> write_input(
            const std::string& text, std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt);

        [[nodiscard]] ProcessStatus status();

        // The OS pid of this spawned child, exposed
        // so a caller with its own Storage::Database handle (this class
        // deliberately has none of its own — see AgentSessionRegistry.hpp's
        // own file comment on what THAT layer doesn't own either, for the
        // same "keep this a pure process-tracking primitive" reason) can
        // persist it as agent_session.os_pid — a last-resort recovery
        // handle for Storage::stop_by_pid once the owning
        // AgentSessionRegistry becomes unreachable (a row whose registry
        // can't be reached would otherwise have
        // no fallback identifier at all). Set once at
        // spawn() time and never mutated afterward, same lifetime as
        // process_info itself — valid to read after the process exits too
        // (history survives; status() is what says whether it's live, not
        // this accessor). nullopt only for a test fake.
        [[nodiscard]] std::optional<long long> pid() const;

        // A graceful
        // alternative to kill()'s hard TerminateProcess. Closes the
        // child's stdin write end WITHOUT touching the process itself —
        // a "no more input is coming" signal a well-behaved child (e.g.
        // `claude -p` in `--input-format stream-json` mode, see
        // ClaudeHarness.hpp) can react to by finishing whatever it's
        // doing and exiting on its own once idle, rather than being cut
        // off mid-turn. Idempotent like kill(): closing an already-closed
        // (or never-open, on a platform stub) stdin is a no-op success,
        // not an error. Does NOT wait for the process to actually exit —
        // pair with wait() for that.
        //
        // Cancels a write blocked on a full pipe (retrying
        // CancelSynchronousIo for up to 2 s) and wakes every waiting
        // writer with an error. Returns an Error only if the kernel I/O did
        // not settle within that bound; stdin refuses all new writes either
        // way.
        [[nodiscard]] std::expected<void, Error> close_input();

        // Requests termination. Idempotent: calling it on an already-exited
        // process is a no-op, not an error.
        //
        // TerminateProcess on the direct child ALONE is not
        // enough when that child is itself a shell (this codebase's own
        // test harness spawns `cmd /c <command>`) — cmd.exe launches its
        // own target as a grandchild with bInheritHandles=TRUE, which
        // Windows defines to duplicate EVERY inheritable handle currently
        // open in cmd.exe (not just the ones named in that grandchild's
        // own STARTUPINFO) into the new process, including this
        // AgentProcess's own stdout pipe write end. Killing only cmd.exe
        // can therefore leave that grandchild alive holding a live
        // duplicate of the pipe open, which blocks the reader thread's
        // ReadFile loop from ever observing EOF until the grandchild exits
        // on its own — leaving AgentSessionRegistry::stop() reporting
        // success while the real process (and this process's own status())
        // stayed Running for the harness's full run length. kill() now
        // best-effort terminates the whole descendant tree (every process
        // whose lineage traces back to this direct child, found via a
        // TH32CS_SNAPPROCESS walk — exact PIDs only, same discipline as
        // this codebase's PID-only-kill standing rule, never by image
        // name), THEN the direct child itself.
        //
        // A single snapshot-then-terminate pass still has a
        // race: a grandchild spawned AFTER the TH32CS_SNAPPROCESS snapshot
        // but BEFORE this method's terminate loop finishes is invisible to
        // that pass and survives it. Closed by re-snapshotting and
        // re-terminating (collect_descendant_pids's own call site,
        // ProcessSupervisor.cpp) until a fresh snapshot finds nothing left
        // alive under the direct child, bounded to 3 passes so a
        // descendant this process can never reach (a permissions boundary,
        // or one that keeps forking) can't hang kill() itself.
        //
        // The snapshot-then-terminate
        // loop itself now lives in the free function kill_descendant_tree
        // (below, this header) rather than inline here, so
        // Storage::stop_by_pid's own last-resort pid-only path (which has
        // no live AgentProcess/kill() to call through — see that
        // function's own header comment, AgentSessionStore.hpp) can give
        // its own recorded pid the exact same treatment instead of a
        // second, independently-maintained copy of this same walk.
        //
        // After the walk and the root's own
        // TerminateProcess, kill() also calls terminate_job_members() —
        // reaching what the parent-pid walk structurally cannot: a
        // `--detach`ed/`start /b` descendant whose intermediate parent
        // already exited. Such an orphan typically still holds an inherited
        // copy of this child's stdout pipe, so without this step status()
        // never reaches Exited and AgentSessionRegistry::stop()'s bound
        // wait times out.
        void kill();

        // The SIGINT-equivalent — interrupts the
        // CURRENT generation without ending the process, unlike
        // close_input() (which in practice ends a well-behaved harness's
        // session entirely) or kill() (a hard TerminateProcess). On
        // POSIX this is exactly kill(pid, SIGINT); on Windows there is no
        // direct kill(pid, SIGINT) equivalent — GenerateConsoleCtrlEvent
        // is the only OS-sanctioned way to deliver the moral equivalent,
        // and it requires temporarily attaching the CALLING process to
        // the target's own console (FreeConsole/AttachConsole/
        // SetConsoleCtrlHandler), which is process-wide state. Doing that
        // dance inside kaarned itself would risk corrupting console state
        // for every other live session (or kaarned's own stdio MCP console
        // use) if two interrupts ever raced — so this spawns a tiny,
        // disposable, its-own-binary helper process
        // (kaarne-interrupt-helper.exe, see KaarneInterruptHelper.cpp) that
        // performs the whole dance and exits, fully isolating the
        // mutation. Isolation from kaarned (and every other live session)
        // comes from spawn()'s CREATE_NO_WINDOW already giving this child
        // its OWN distinct hidden console — the helper AttachConsoles to
        // THIS specific child's console, not kaarned's, so the resulting
        // broadcast only reaches processes on that one console.
        // (CREATE_NEW_PROCESS_GROUP is NOT also required for that
        // isolation: adding it makes the target IMMUNE to the
        // CTRL_C_EVENT broadcast entirely, since Windows deliberately
        // excludes new process groups from it; spawn() does not set that
        // flag, and must not, for interrupt() to work at all.) Idempotent
        // like kill(): calling it on an already-exited process is a
        // no-op success, not an error (reported as InterruptMechanism::
        // AlreadyExited — see that enum's own comment on why it is
        // deliberately NOT ControlRequest).
        //
        // When this
        // process was spawned with `supports_control_request_interrupt`
        // true (spawn()'s own header comment), this now tries the
        // harness's OWN stream-json control_request protocol FIRST — write
        // {"type":"control_request","request_id":<generated>,"request":
        // {"subtype":"interrupt"}}\n to stdin (encoder:
        // ClaudeHarness.cpp's encode_control_request_interrupt) and wait,
        // bounded, for a matching control_response. The response arrives
        // fast — this is a local signal to the harness's own event loop, no
        // network call, no model inference — unlike
        // the NEXT message's own full answer, a completely different
        // wait this method never performs. Falls back to the console-helper
        // mechanism above (unchanged — still the ONLY path when
        // `supports_control_request_interrupt` is false) when: the harness
        // wasn't spawned with that support, the stdin write itself fails,
        // or no control_response arrives within the bound (see the .cpp for
        // the exact bound and reasoning). An explicit control_response
        // error (a response DID arrive, just not success) is reported
        // honestly as a delivery failure instead of silently falling back —
        // the harness demonstrably received and understood the request, so
        // trying the fragile console-helper afterward would hide a real
        // answer, not recover from an absent one.
        //
        // The request frame, its id and reply parsing now live in
        // the spawn's SessionHarness (control_harness, or the Claude adapter
        // the legacy flag selects); the reader thread feeds it every stdout
        // chunk. This method writes the adapter's frame and waits the same
        // 3000 ms for its acknowledgement, mapped onto InterruptOutcome:
        // Acknowledged -> ControlRequest; Rejected -> an Error, never the
        // console helper; Unknown, no reply in time, or a failed frame
        // write -> the fallback below, exactly as before. An adapter that
        // cannot even encode an interrupt (begin_interrupt error) returns
        // that Error without console fallback. Only a STRUCTURED
        // control_response for an outstanding request id counts now -- the
        // word "success" elsewhere on a line no longer does.
        //
        // Success reports WHICH mechanism actually delivered it
        // (InterruptOutcome::mechanism) — callers with mechanism-dependent
        // follow-up (ApiRoutes.cpp's post-interrupt respawn dance) key off
        // that, not off a guess.
        //
        // `fallback` — InterruptFallback::None skips the
        // console-helper fallback entirely (see that enum's own comment):
        // the three conditions that would otherwise reach it return an
        // Error instead. An already-exited process is still AlreadyExited
        // success either way.
        [[nodiscard]] std::expected<InterruptOutcome, Error> interrupt(InterruptFallback fallback = InterruptFallback::ConsoleHelper);

        // Blocks until the process exits or `timeout_ms` elapses (nullopt =
        // wait forever). Returns the exit code once available, nullopt on
        // timeout.
        //
        // Every blocking wait (timeout
        // nullopt or > 0; a 0 poll cannot block and stays span-free) is a
        // Storage::slow_io_spans() span for its duration, budgeted at
        // timeout + the 5 s reader-join bound below (0 for "forever"), so
        // the hang watchdog's slow-io category names a child wait that
        // overran its own bound — the one kind of wedge no dispatch_mutex_
        // sample can see. `caller` (defaulted, so no call site changes) is
        // the waiting call site's own file:line, carried into that span.
        [[nodiscard]] std::optional<int> wait(
            std::optional<int> timeout_ms = std::nullopt, std::source_location caller = std::source_location::current());

        // The Job Object TRACKER.
        // spawn() creates one unnamed Job Object per AgentProcess, with NO
        // limits set at all (no KILL_ON_JOB_CLOSE — closing/leaking the
        // handle never kills anything; and deliberately no BREAKAWAY_OK —
        // see ProcessSupervisor.cpp's own comment at the creation site for
        // why allowing breakaway would let every libuv-spawned grandchild
        // of a node/bun harness silently escape tracking), and assigns the
        // child to it while still CREATE_SUSPENDED, so nothing the child
        // ever starts — directly, via a shell, or `--detach`ed and
        // reparented after its parent exits — can be created outside it.
        // Job membership is kernel state and outlives our handle, but
        // ENUMERATING it needs the handle (an unnamed job cannot be
        // reopened) — it lives exactly as long as this object. After a
        // respawn or a daemon restart, the snapshots the drain tick
        // persisted (session_process) are the only record; that is why
        // both mechanisms exist.
        //
        // Tracking is best-effort: if the job can't be created or the
        // assignment fails (e.g. an unusual parent job configuration),
        // spawn() still succeeds, logs it, and these return empty /
        // has_job_tracker() false.
        [[nodiscard]] bool has_job_tracker() const;

        // The tree's peak commit,
        // the memory limit set on its Job Object and every limit hit so far
        // (JobMemoryUsage). Drains the job's completion port (a limited spawn
        // only) without blocking. Pure OS calls under this object's own job
        // mutex, like job_members(); callable after the child exited (the
        // counters live as long as the job handle, i.e. this object).
        [[nodiscard]] JobMemoryUsage memory_usage();

        // True once the DIRECT child's own process object is signaled
        // (exited), regardless of whether status() has flipped yet —
        // status() waits for stdout-pipe EOF, which a still-alive job member
        // holding an inherited copy of the pipe can postpone indefinitely.
        // The reap tick uses this to find "root gone, orphans left" sessions
        // (Tools::drain_and_reap_sessions).
        [[nodiscard]] bool has_root_exited() const;

        // Every process currently in this AgentProcess's job (the direct
        // child included while it lives), as TrackedProcess records. Details
        // (image/command line) are read once per (pid, start_time) and
        // cached for this object's lifetime. Pure OS calls; takes only this
        // object's own internal job mutex — safe to call from any thread,
        // including under dispatch_mutex_ (bounded, cheap).
        [[nodiscard]] std::vector<TrackedProcess> job_members();

        // job_members(), minus every (pid, start_time) already acknowledged
        // through mark_job_members_persisted() — what the drain tick writes
        // to session_process. A record is only marked once its write
        // actually committed, so a failed/BUSY write is retried next tick.
        [[nodiscard]] std::vector<TrackedProcess> unpersisted_job_members();
        void mark_job_members_persisted(const std::vector<TrackedProcess>& records);

        // Terminates every live member of this AgentProcess's job, each on
        // a handle whose membership was re-proven with IsProcessInJob right
        // before TerminateProcess (kernel identity — immune to pid reuse);
        // never-kill images (see TerminateTrackedResult) are refused. The
        // `stop`/reap path for `--detach`ed orphans a Toolhelp parent-pid
        // walk can no longer reach. No-op without a job.
        TerminateTrackedResult terminate_job_members();

    private:
        AgentProcess();
        // The POSIX backend's one spawn: `argv` goes to execve as is; `command_line`
        // is what a test spawn hook sees (SpawnRequest::command_line), the same string as on Windows. Not
        // defined on Windows (the Windows arm spawns from the command line itself).
        [[nodiscard]] static std::expected<std::unique_ptr<AgentProcess>, Error> spawn_argv(const std::vector<std::string>& argv,
            const std::string& command_line, const std::filesystem::path& working_dir,
            const std::vector<std::pair<std::string, std::string>>& env_overrides, const std::string& session_id_for_log,
            bool supports_control_request_interrupt, const std::vector<std::string>& env_removals, bool separate_stderr,
            std::shared_ptr<SessionHarness> control_harness, Platform::ProcessPriority priority,
            const Platform::ProcessMemoryLimit& memory_limit);
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    // AgentProcess::kill()'s own descendant-tree snapshot-then-terminate
    // walk (that method's own header comment above), exposed
    // as a free function so a caller with a bare recorded pid and NO live
    // AgentProcess to call kill() through — Storage::stop_by_pid
    // (Storage/AgentSessionStore.cpp), the pid-only last-resort stop for a
    // session whose owning AgentSessionRegistry (and so its AgentProcess)
    // is unreachable — gets the identical treatment instead of a second,
    // independently-maintained copy of the same TH32CS_SNAPPROCESS walk +
    // TOCTOU-safe re-snapshot loop that could silently drift from this one
    // over time. The root cause: stop_by_pid used to
    // terminate ONLY the recorded pid, so a grandchild holding a duplicate
    // of that process's own stdout pipe write end (kill()'s own header
    // comment explains exactly why — this codebase's `cmd /c <command>`
    // test-harness shape is the same one that hazard bites) kept that pipe
    // open for its own full natural run length even after the recorded pid
    // was already gone.
    //
    // Best-effort, same tolerance kill() itself already has for both a
    // descendant this process can never gain PROCESS_TERMINATE on (a
    // permissions boundary) and one that's already gone by the time its
    // own TerminateProcess runs — this is hazard-avoidance, not something
    // a caller's own success/failure should hinge on. `root_pid` is
    // whatever this call's OWN identity check already confirmed live and
    // correctly-imaged (stop_by_pid's own pid-reuse guard, its header
    // comment) — this function trusts that identity and only ever walks
    // and terminates PIDs found live UNDER it via a fresh kernel snapshot,
    // never by name, matching this codebase's standing PID-only-kill rule.
    // POSIX: the same passes/settle/deadline over a
    // /proc snapshot; the root's start token is the identity anchor
    // (`root_process_handle` is ignored), the lineage is walked only while
    // that token still matches (Linux reparents orphans, so a dead root has
    // no descendants), and every victim is signalled through
    // Platform::signal_process after the StopPolicy refusals.
    //
    // What kill_descendant_tree
    // reports back instead of nothing. `passes`/`killed` are diagnostic
    // counters (every immediate pass plus every settle-window poll that
    // found something); `leftover_pids` is populated ONLY when `deadline`
    // (below) was exceeded before the tree was confirmed clean — a fresh
    // snapshot taken right then, so a caller with a periodic retry point
    // (a reap tick) can try again later instead of the deadline silently
    // meaning "some descendants may still be alive, nobody was told".
    // Empty in the ordinary case (tree confirmed clean well inside the
    // deadline), same as every _for_test seam elsewhere defaulting to a
    // no-op.
    //
    // `leftover_pids` is NOT a
    // guarantee that every listed pid is still alive by the time the
    // caller reads it, only that a fresh snapshot at report time still
    // enumerated it. TerminateProcess() returns as soon as termination is
    // requested, not once the process has actually left the kernel's own
    // process table — a descendant this same call already killed in an
    // earlier pass can still show up in the leftover snapshot taken
    // moments later, purely because it hasn't finished exiting yet. This
    // is accepted as-is rather than "fixed" by waiting for it to
    // disappear: the only consumer of leftover_pids is a periodic retry
    // (the reap tick), and retrying against a pid that's actually already
    // gone is harmless (OpenProcess/TerminateProcess just fails again,
    // same as any other already-gone pid) — see the test-side comment in
    // ProcessSupervisor_test.cpp for the
    // consequence (membership, not position/identity, is what's
    // guaranteed for any one leftover entry).
    struct KillDescendantTreeResult
    {
        int passes = 0;
        int killed = 0;
        std::vector<long long> leftover_pids;
    };

    // `settle_budget` — 0 (default)
    // keeps this function's ORIGINAL behavior byte-for-byte: the
    // kMaxDescendantPasses re-snapshot loop above closes the TOCTOU window
    // between one pass's snapshot and its own terminate calls finishing,
    // but does nothing for a descendant `root_pid` hasn't spawned AT ALL
    // yet by the time every pass already ran and returned empty — under
    // real CPU pressure (a concurrent build, a concurrent test gate)
    // root_pid's own process can take real wall-clock time just to get
    // scheduled and reach its own CreateProcess call for that descendant.
    // Without a settle window the stoppedByPid
    // last-resort case misses such a descendant, but only while a
    // concurrent build/gate is running. A nonzero settle_budget, AFTER the passes above
    // (and any TerminateProcess of root_pid itself) already ran, keeps
    // re-snapshotting and killing whatever it finds, bounded by this
    // budget — capped, not indefinite, so a descendant that never
    // actually comes (the ordinary, fast case for every OTHER caller)
    // doesn't cost anything: only Storage::stop_by_pid's own last-resort
    // path opts into a nonzero budget today; kill()'s own ordinary fast
    // path (the zero-budget default, unchanged) does not pay this tax.
    // `deadline` — an overall wall-clock
    // ceiling across BOTH the immediate re-snapshot passes above AND the
    // settle window below (never just one or the other): the immediate passes'
    // per-descendant OpenProcess/TerminateProcess loop would otherwise have
    // no wall-clock ceiling (only a pass count) against a tree of hundreds
    // of live descendants under AV load, occupying an httplib worker thread
    // the whole time. 15s default is generous relative to every real settle_budget
    // this file's own callers use today (0/1000/3000ms) — it exists purely
    // as a backstop against an abnormally large/slow tree, not to change
    // behavior for any call site that isn't already in that situation
    // (kill()'s own tests, the destructor's own tests, stop_by_pid's own
    // 3000ms settle window — none of them come remotely close to 15s, so
    // this default changes nothing observable for any of them). When
    // exceeded, logs one `kill-tree deadline passes=N killed=N leftover=N`
    // line (write_process_log, the same shared .kaarne/server.log every
    // other process-log line in this codebase lands in) and returns
    // immediately with whatever a fresh snapshot finds still alive, rather
    // than silently continuing to burn the caller's own thread past the
    // ceiling it was promised.
    //
    // The "kill()'s own ordinary fast path...
    // does not pay this tax" claim above is stale -- a
    // nonzero (1000ms) settle_budget is now passed at AgentProcess::kill()'s
    // own call site (ProcessSupervisor.cpp), so every kill() DOES pass a
    // nonzero budget now, not just stop_by_pid's last-resort path.
    // The settle loop below runs unconditionally
    // whenever settle_budget is nonzero, so every kill() of a CHILDLESS
    // process still burns the settle loop's own mandatory ~300ms floor
    // (kRequiredConsecutiveEmptyPolls x kSettlePollInterval) for nothing,
    // which adds up across many spawns, most of them childless.
    //
    // `skip_settle_if_confirmed_clean_immediately` --
    // false (default) preserves this function's behavior byte-for-byte for
    // every EXISTING caller (Storage::stop_by_pid's own last-resort path,
    // AgentSessionStore.cpp; every direct test below, including the
    // "hadn't spawned yet at snapshot time" one in process_supervisor_
    // test.cpp, which deliberately exercises a descendant that does
    // not exist AT ALL when the pass loop above runs its first snapshot --
    // gating the settle loop on "was anything ever observed" would blind
    // that exact case, silently discarding settle_budget's own documented
    // purpose). Only AgentProcess::kill()'s own call site opts in with
    // true: for THAT specific call site, a childless-at-first-snapshot
    // root is common (roughly every stand-in the test suite spawns) and
    // NOT the scenario the descendant tracking was built for (a descendant already present,
    // or actively being replaced, when kill() is called -- the harness-
    // respawned sidecar case, still covered: see any_descendant_observed
    // below), so paying the floor there is pure waste. When true AND the
    // pass loop's very first snapshot already came back empty, the settle
    // loop is skipped entirely and this function returns as soon as the
    // pass loop does.
    //
    // `root_process_handle` -- this function's own
    // settle loop keeps re-enumerating descendants of `root_pid`
    // AFTER the root process may already have exited: the moment that
    // exact numeric pid gets reused by ANY new process (a browser launched
    // from a short-lived terminal/launcher has a dead, reusable parent pid
    // -- exactly this shape), Windows' stale ParentProcessId field makes
    // the new process's own children look like `root_pid`'s descendants,
    // unless the function checks that `root_pid` still names the SAME
    // process, that a victim was ever actually a descendant while root was
    // alive, and the image path.
    //
    // nullptr (the default) reproduces this function's old identity
    // resolution exactly (a fresh OpenProcess(root_pid,
    // PROCESS_QUERY_LIMITED_INFORMATION) + GetProcessTimes at entry, and
    // again at every later re-check). A caller that already holds a live,
    // open HANDLE for `root_pid` (AgentProcess::kill()'s own
    // impl_->process_info.hProcess, this class's own call site below)
    // should pass it instead -- a HANDLE is a kernel object reference, not
    // looked up by pid, so it is authoritative about whether THIS EXACT
    // process is still alive regardless of whether root_pid itself gets
    // reused elsewhere; this function never closes a handle passed this
    // way, ownership stays with the caller.
    //
    // Root identity is re-classified on EVERY pass/poll of both loops
    // below into one of three states (never just checked once at entry):
    // Alive (root_pid still names the exact same process -- an ordinary
    // BFS from it is exactly as trustworthy as it always was),
    // GoneNotReused (root_pid names no live process right now -- Windows
    // does not scrub a dead process's ParentProcessId out of its exited
    // children's own records, so a BFS-by-PPID from this exact numeric pid
    // is STILL safe -- this is the ordinary settle-window
    // shape: root already terminated, a late grandchild's PPID still
    // correctly points at it, nothing else has claimed the pid to be
    // confused with), or Reused (root_pid now names a DIFFERENT live
    // process -- a fresh BFS from here would walk the NEW process's own
    // tree, not ours, so it is never done again for the rest of this
    // call). Once Reused, this function only ever re-derives candidates
    // from descendants it already recorded while root was Alive or
    // GoneNotReused (a snapshot of (pid, creation-time) pairs), plus their
    // own later children whose creation time is newer than that snapshot
    // AND whose parent chain resolves right now to a snapshot member with
    // a matching creation time -- never a fresh, unknown tree. Every
    // victim additionally gets: (a) a fresh (pid, creation-time) re-check
    // immediately before its own TerminateProcess, refusing on a mismatch
    // (the same reuse hazard, just for a descendant pid instead of the
    // root); (b) an image-path guard -- refused (and logged, pid+image)
    // unless it was recorded as a live descendant while root was Alive/
    // GoneNotReused, or its image is one of this codebase's own binaries/
    // established stand-ins (cmd/ping/powershell under a test root, the
    // claude/node/git processes Kaarne legitimately spawns) -- and NEVER a
    // process whose image is a browser/shell/IDE (firefox/chrome/msedge/
    // explorer/clion/...), an absolute floor no other signal can override.
    KillDescendantTreeResult kill_descendant_tree(
        long long root_pid, std::chrono::milliseconds settle_budget = std::chrono::milliseconds(0),
        std::chrono::milliseconds deadline = std::chrono::milliseconds(15000),
        bool skip_settle_if_confirmed_clean_immediately = false, void* root_process_handle = nullptr);

    // The
    // pure lineage walk kill_descendant_tree's own Toolhelp snapshot feeds.
    // One process-table row: `parent_pid` is Windows' RECORDED
    // ParentProcessId, which is never updated when that parent exits, so
    // once the parent's pid is reused by a newer process it points at the
    // wrong process ("stale ppid").
    struct ProcessTreeEntry
    {
        long long pid = 0;
        long long parent_pid = 0;
        bool is_console_host = false; // conhost/OpenConsole: walked through, never returned
    };

    // Every descendant of (`root_pid`, `root_creation_time`) in `snapshot`,
    // breadth-first, console hosts excluded from the result (still walked
    // through). A ppid edge parent -> child is followed ONLY when
    // `creation_time_of(child)` is known and >= the parent's own creation
    // time: a process cannot be the child of one created after it, so that
    // rule alone rejects every stale-ppid link (an older process whose dead
    // parent's pid was later reused by `root` or one of its descendants)
    // and makes a cycle impossible. A visited set on top guarantees
    // termination unconditionally, even for a lookup that returns
    // nonsense.
    //
    // Why both matter: the detached
    // daemon (`kaarne.exe --detach`) has a DEAD launcher, so its recorded
    // ppid is stale. When a process spawned under that daemon gets that
    // exact pid, a ppid-only walk from it climbs daemon -> claude -> bash ->
    // kaarne_tests -> root -> daemon forever.
    // A visited set alone would stop the loop but return the daemon and
    // every sibling session as this root's "descendants", which the kill
    // path trusts while the root is alive. Callers must pass an HONEST
    // lookup (the real process creation time), never a test seam.
    [[nodiscard]] std::vector<long long> walk_descendants_by_lineage(const std::vector<ProcessTreeEntry>& snapshot,
        long long root_pid, unsigned long long root_creation_time,
        const std::function<std::optional<unsigned long long>(long long pid)>& creation_time_of);

    // One row of the upward
    // walk shared_server_ancestor makes: a process's recorded parent, its own
    // start token (0 = unknown) and its image (full path or file name).
    struct AncestryEntry
    {
        long long parent_pid = 0;
        unsigned long long start_token = 0;
        std::string image;
    };

    // The pid of a LIVE shared build server (StopPolicy::is_shared_server_image:
    // sccache/mspdbsrv) that is a proven ancestor of (`pid`, `start_token`), or
    // nullopt. Its children (the cl.exe / rustc it runs for EVERY session's
    // build) are as untouchable as the server itself: the shared server lives
    // in whichever session's job started it, and that session's drain must not
    // end the compiles other sessions are waiting on (a killed cl.exe exits 1
    // with no text: ninja's bare `FAILED: [code=1]`). Walks recorded parents at
    // most kMaxSharedServerAncestorHops hops up; each hop needs the parent's
    // start token known (alive, `entry_of` answered) and <= the child's -- the
    // walk_descendants_by_lineage rule -- so a stale ppid (dead parent, pid
    // reused by a newer process) never counts, and a cycle cannot loop. A
    // REFUSAL input only: nothing selects a process to stop by this.
    inline constexpr int kMaxSharedServerAncestorHops = 8;
    [[nodiscard]] std::optional<long long> shared_server_ancestor(long long pid, unsigned long long start_token,
        const std::function<std::optional<AncestryEntry>(long long pid)>& entry_of);

    // The ENDED-PROCESS LEDGER: every process this
    // process's session drains ended (AgentProcess::terminate_job_members and
    // terminate_recorded_processes, both OSes), newest last, in a bounded
    // in-memory ring (kEndedProcessLedgerCapacity; memory only, never
    // persisted). A build job reads it at its end so a compile ended by
    // ANOTHER session's drain is named in its summary (reason
    // killed-by-daemon-drain) instead of a bare exit code 1. `seq` is a
    // process-wide counter: ended_process_ledger_mark() before the job, then
    // ended_processes_since(mark) after it. Bookkeeping only -- nothing here
    // ever selects a process to stop.
    struct EndedProcessRecord
    {
        std::uint64_t seq = 0;
        long long pid = 0;
        std::string image;
        std::string command_line; // best effort, capped like TrackedProcess::command_line
        std::string session;      // the session_id_for_log of the drain that ended it ("" for a recorded-row kill)
    };
    inline constexpr std::size_t kEndedProcessLedgerCapacity = 512;
    [[nodiscard]] std::uint64_t ended_process_ledger_mark();
    [[nodiscard]] std::vector<EndedProcessRecord> ended_processes_since(std::uint64_t mark);
    // Appends one record (the kill paths above; tests).
    void note_ended_process(long long pid, std::string image, std::string command_line, std::string session);
    // The records among `ended` that were this build's own compiles: the
    // command line names `working_dir` (compared with '\\'/'/' unified and
    // ASCII case folded -- a compiler's source and -I paths live under the
    // worktree) and the drain was not the job's own (`job_session`).
    [[nodiscard]] std::vector<EndedProcessRecord> ended_processes_of_worktree(
        const std::vector<EndedProcessRecord>& ended, const std::string& working_dir, const std::string& job_session);

    // Test seam: when set to a positive duration,
    // kill_descendant_tree's own collect_descendant_pids (ProcessSupervisor.cpp,
    // anonymous namespace) sleeps for this long on every call before doing
    // its real snapshot walk -- stands in for a genuinely slow enumeration
    // under real load/AV (the Investigator's own ~300-live-children-under-
    // a third-party real-time filter driver finding) so a test can drive the deadline above
    // deterministically without spawning hundreds of real processes. Zero
    // (the default) is a no-op, same convention as every other _for_test
    // seam in this codebase (e.g. Worktree.hpp's own
    // set_slow_build_dir_walk_for_test). Global and test-only -- never read
    // outside a doctest binary.
    void set_slow_descendant_enumeration_for_test(std::chrono::milliseconds delay);

    // Test seam: when set to a nonzero
    // pid, collect_descendant_pids unconditionally appends this literal
    // value to every snapshot it returns, for as long as the seam stays
    // set -- a fake descendant that is never actually alive, so
    // OpenProcess(PROCESS_TERMINATE, ...) on it always fails and the kill
    // loop can never remove it from the tree, by construction. This
    // replaces the previous approach of racing a real cmd.exe-respawned
    // process against kill_descendant_tree's own deadline to produce a
    // leftover (the original test) -- that depended on OS
    // scheduling actually landing the respawn inside the same narrow
    // window the deadline plumbing was exercising, which is why it passed
    // in two earlier gates and then failed in a third under different
    // machine load. With this seam set, ANY
    // call to kill_descendant_tree that reaches its own deadline-exceeded
    // branch (ProcessSupervisor.cpp) is GUARANTEED to report this pid back
    // in leftover_pids, independent of how fast or slow any real spawned
    // process actually runs. Zero (the default) is a no-op, same
    // convention as set_slow_descendant_enumeration_for_test above. Global
    // and test-only -- never read outside a doctest binary.
    void set_inject_fake_leftover_pid_for_test(long long pid);

    // Test seam -- a deterministic stand-in for a real PID-reuse event,
    // since actually forcing Windows to hand out a specific reused pid is
    // not reliably achievable in a test. `real_calls_before_reuse` calls
    // to this file's own internal query_process_creation_time(pid) pass
    // through to the real OpenProcess+GetProcessTimes result unchanged
    // (letting kill_descendant_tree's own FIRST identity resolution for
    // this exact pid see the TRUE value, establishing a correct baseline
    // exactly like a real caller would); every call after that returns
    // `fake_creation_time` instead of querying the OS at all -- simulating
    // "this exact numeric pid now belongs to a different, real process
    // with a different creation time" (a genuine reuse), so
    // classify_root_state's real, unmodified comparison logic legitimately
    // concludes RootState::Reused from then on. Only affects lookups for
    // `pid` specifically; every other pid still resolves for real. `pid`
    // = 0 (the default) disables the seam entirely. Global and test-only —
    // never read outside a doctest binary, same convention as this file's
    // other _for_test seams above.
    void set_inject_fake_root_reuse_for_test(
        long long pid, unsigned long long fake_creation_time, int real_calls_before_reuse = 1);

    // The seam
    // above only ever fakes the ROOT's own identity going stale
    // (query_process_creation_time, consulted by classify_root_state /
    // resolve_root_identity / expand_trusted_descendants). The rule
    // "victim identity: TerminateProcess only after re-checking (pid,
    // CreationTime) matches the enumerated record" lives entirely in
    // kill_candidates_with_guards' own fresh call to this file's OTHER
    // identity function, query_process_identity(pid), which that seam does
    // not reach. This seam is query_process_identity's own equivalent:
    // `real_calls_before_reuse` calls for this exact `pid` resolve the REAL
    // (creation-time, image-path) pair unchanged (letting gather_candidates'
    // own enumeration -- the FIRST caller, which records the pid into
    // trusted_descendants -- see the true baseline, exactly like a real
    // caller would); every call after that still performs the real
    // OpenProcess/QueryFullProcessImageNameW work (so image_path stays
    // genuine) but overrides just the resolved creation_time with
    // `fake_creation_time`, simulating this exact pid having been reused by
    // a different process in the window between enumeration and
    // kill_candidates_with_guards' own re-check -- without needing to
    // actually win that race against Windows' own pid allocator. Only
    // affects lookups for `pid` specifically; every other pid still resolves
    // for real. `pid` = 0 (the default) disables the seam entirely. Global
    // and test-only -- never read outside a doctest binary, same convention
    // as this file's other _for_test seams above.
    void set_inject_fake_victim_reuse_for_test(
        long long pid, unsigned long long fake_creation_time, int real_calls_before_reuse = 1);

    // The kill guard:
    // true when kill_descendant_tree's absolute image floor refuses
    // `image_path` (full path or bare file name, case-insensitive basename
    // match) -- browsers, explorer, IDEs, and the console hosts
    // (WindowsTerminal.exe, OpenConsole.exe, conhost.exe) plus
    // kaarne-desktop.exe. Pure; exposed so the list is pinned by a test per
    // image. Besides this floor, kill_descendant_tree and the Job Object
    // tracker's kill paths (terminate_job_members/terminate_recorded_processes)
    // never terminate a shared build server (sccache.exe/mspdbsrv.exe -- the
    // descendant walk too), the calling process itself, or the live http daemon named by
    // <kaarne_home_dir()>/daemon-process.json (pid + creation time) --
    // kaarne.exe cannot be image-blocked because a session's own stdio MCP
    // kaarne.exe is a legitimate member of its tree. The
    // lists live in the portable StopPolicy (StopPolicy.hpp); off Windows
    // this answers with the Linux list (ASCII names; anything else cannot
    // match).
    [[nodiscard]] bool is_hard_blocked_kill_image(const std::wstring& image_path);

    // True for an environment entry ("NAME=value") that an agent child
    // never inherits from this process -- the HTTP-serving config (KAARNE_HTTP_PORT, KAARNE_HTTP_BIND,
    // KAARNE_WEB_ROOT) and the generic PORT / HOST a launcher may export. Names compare case-insensitively on
    // Windows, exactly elsewhere. Pure; both spawn arms scrub with it, and a test pins the list.
    [[nodiscard]] bool is_scrubbed_agent_env_entry(std::string_view entry);

    // Hidden desktop spawn (docs/agent-desktop.md). Windows: the
    // "<window station>\<desktop>" (UTF-8) every agent-session harness starts on -- this process's private desktop
    // kaarne-agents-<pid>, created lazily on the first call (Platform/win32/ChildStdio.hpp agent_desktop()), so a
    // console or GUI window any descendant of the harness opens lands there, never on the user's screen. spawn()
    // applies it to the launch an AgentHostLaunchScope marks (AgentSessionRegistry::start()/restart() -- the harness
    // spawns, nothing else: builds, git, probes, the interrupt helper and Terminal.cpp keep the caller's desktop), and
    // AgentHostClient hands it to the agent host it starts (the host's harness inherits it). Empty = no private
    // desktop: KAARNE_AGENT_DESKTOP=off, creation failed (a service session with no
    // usable window station), or POSIX -- the child then inherits the caller's desktop exactly as before. The first
    // resolution is logged once to server.log ("agent-desktop ..."). Never blocks beyond one CreateDesktopW.
    [[nodiscard]] std::string agent_desktop_for_spawn();

    // The texts that name the interrupt helper say its one file name.
    // interrupt_helper_file_text: "kaarne-interrupt-helper.exe" whether or not it is in `dir` (an old-named file beside it is
    // not the helper); `dir` stays in the signature for the callers.
    // AgentProcess::interrupt()'s "failed or was not found" error names it for the daemon's own directory.
    [[nodiscard]] std::string interrupt_helper_file_text(const std::filesystem::path& dir);
    // The daemon's startup line about the helper beside its own binary (HttpServer.cpp writes it to server.log), for the
    // daemon's directory `dir`: "interrupt-helper present: <file> found next to kaarne.exe" or "interrupt-helper MISSING: ...".
    [[nodiscard]] std::string interrupt_helper_startup_line(const std::filesystem::path& dir);
} // namespace kaarne::Orchestrator
