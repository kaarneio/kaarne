// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The model-host
// process: `kaarne model-host run` keeps the servers named in
// <KAARNE_HOME>/model-host.json running with exactly those settings.
//
// CONFIG (parse_host_config, pure): {"servers": [ {name, kind, binary?,
// model, modelSource?, contextTokens, parallel?, bind?, port, apiKeyRef?} ]}.
// Strict: an unknown field, a duplicate name or port, or an entry that does
// not render (build_recipe) makes the whole file invalid. apiKeyRef is the
// NAME of an environment variable; its value is read when the server starts
// and is never written anywhere (status, log, command line echo).
//
// LAN (directly on the LAN, key required). bind defaults
// to 127.0.0.1. A non-loopback bind is accepted only for
//   * llama_server with a key: apiKeyRef, or "generateKey": true (the host
//     makes the key, keeps it in the secret store and shows it once:
//     ServerKey.hpp), and
//   * ollama with "allowUnauthenticated": true written in the file (Ollama's
//     API has no login; the remote control channel cannot set it).
// Everything else is refused with a message that says why. The status file
// reports per server bind, port, lan, keyed, keySource and
// allowUnauthenticated -- never a key. The host never edits a firewall.
//
// LIFECYCLE. ModelHostProcess owns one ModelServerSupervisor (Supervisor.hpp)
// per entry. tick() is one step: re-read the file (by content), apply a
// valid change per entry -- a changed entry's server is stopped and started
// again with the new numbers, every other server is left alone; an invalid
// file keeps the servers as they are and reports the error -- then tick
// every supervisor, probe the effective context once per ready server (on a worker, R-2c)
// (llama-server /props n_ctx per slot; Ollama has none to read: null), and
// write the status file when anything in it changed. stop_all() stops every
// server first and then writes state "stopped".
//
// THREADS. One owner thread calls tick()/run()/stop_all(); report() may be
// called from any thread (a snapshot under report_mutex_, nothing else held).
// No lock is held across a supervisor tick or a probe. The post_ready and
// model_facts calls run on worker threads (see below).
//
// STATUS FILE (<KAARNE_HOME>/model-host-status.json), written atomically
// (sibling .tmp, then rename): host state/pid/start token, the config path
// and error, and per server: state, reason, pid + start token of the child
// it holds, desired and effective context, restart counts, last error.
//
// HARD-KILL RECOVERY (recover_recorded_children). A host killed hard leaves
// its children running (AgentProcess's job is a tracker, not kill-on-close)
// and its status file naming them by (pid, start token). The next `run`
// calls this before it starts anything: a recorded child that is still that
// very process is stopped together with its descendants (lineage rule:
// Orchestrator::walk_descendants_by_lineage); a pid now held by another
// process (token mismatch) and any process the file does not name are never
// touched. Not re-adopted: AgentProcess cannot attach to a pipe it did not
// create, and a server the host cannot read is a server it cannot keep up.
//
// Three optional
// additions, all absent = today's behaviour byte for byte: servers[].runtime
// (Runtime.hpp: one strict validator), top-level device {ramBudgetGb} and
// top-level modelStore (an absolute path: OLLAMA_MODELS for an ollama server;
// a llama_server model "store:<name>[:tag]" is resolved against it through
// HostOptions::store_resolver -- S-1's index fills that seam, until then the
// entry is refused with "store index not available yet"). The status file's
// per-server runtime {configured, applied{key:{value, via, effective}},
// derivedModel} appears for an entry that has a runtime block. Two more
// seams for later tasks: HostOptions::post_ready (R-2 creates the derived
// Ollama model once a server is ready) and HostOptions::device_sampler (F-1
// reports RAM/VRAM/store).
//
// The post_ready step
// (production: OllamaAdmin.hpp make_post_ready_hook) runs once per spawned
// child once it reads ready, and again on the SAME child when an entry
// changed in runtime knobs only and restart_required() says no restart is
// needed (Ollama sampling keys): that slot keeps its supervisor and child and
// only its entry is swapped -- every other change still restarts as above. Its
// result fills derivedModel and runtime.applied[key].effective; a failure
// leaves the server ready, sets lastError and is retried with bounded
// backoff (PostReadyHook).
//
// OFF THE OWNER TICK. The
// post_ready step and the model_facts provider never run on the owner
// thread: each call runs on a worker of its own (one std::thread per call),
// at most ONE in flight per server and kind, and its result is applied by
// the owner on the NEXT tick() after it finished (a stalled Ollama no longer
// holds stop, control requests, status publish or the other servers). A call
// whose result no longer applies (a new child, the server not ready, a
// runtime-only change, a hold, the entry changed or removed) is cancelled
// through PostReadyContext::stop and its result is dropped; a new call for
// that server starts only once the old one returned. A worker is detached at
// launch and owns everything it touches (copies of the hook, the entry and
// the URL, its job record and the signal -- never the host), so nothing ever
// joins it: the owner reads its `done` flag. stop_all() cancels every call
// first, stops the servers, then waits at most supervisor_template.stop_wait
// for the calls to return; one that still runs is left behind.
// The only state shared with a worker is the job's own record and one
// BackgroundSignal (mutex + condition variable + running count), neither ever
// held across a hook, provider or supervisor call.
//
// R-2c -- the context probe (llama-server /props, the Ollama equivalent) takes the same road: one worker per new
// child, at most one per server, keyed by the supervisor's spawn count. Its reading is applied on the next tick()
// after it returned and dropped when the child changed meanwhile; a new child's probe starts once the old one
// returned. effectiveContextTokens therefore shows from the tick after the one that saw the child ready.
//
// CONTROL. The control
// channel client (ModelHostClient.hpp) runs on its own thread and talks to
// this object through two calls only: post_control() (hold one server
// stopped / release it / note an error on it) and set_control_status() (the
// channel's own state, shown as "control" in the status file). Both take
// control_mutex_ alone -- a leaf lock: the owner holds it only to swap the
// queue out or copy the status, never across a supervisor call, a probe, or
// any file or network I/O -- and the owner's next tick() applies them. A
// model_apply never comes this way: it rewrites the config file, which stays
// the single truth, and the next tick() reloads it.
//
// No OS types here: processes go through AgentProcess (the
// supervisor) and Platform::ProcessTable.

#include "kaarne/ModelHost/ServerRecipe.hpp"
#include "kaarne/ModelHost/Supervisor.hpp"
#include "kaarne/Orchestrator/ClockSeam.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::ModelHost
{
    inline constexpr std::string_view kConfigFileName = "model-host.json";
    inline constexpr std::string_view kStatusFileName = "model-host-status.json";
    inline constexpr std::string_view kServerLogDirName = "model-host-logs";

    struct ServerEntry
    {
        std::string name;
        DesiredState desired;     // api_key always empty here: see api_key_ref
        std::string api_key_ref;  // environment variable NAME, empty = no key
        // llama_server only -- the host makes the key and keeps it in the secret store (ServerKey.hpp).
        bool generate_key = false;
        // ollama only -- the person wrote it in the file: a non-loopback Ollama (no login) is allowed.
        bool allow_unauthenticated = false;
    };

    // Where a server's key comes from: an apiKeyRef (a user-managed environment variable) or generateKey (the host's).
    [[nodiscard]] inline bool entry_has_key(const ServerEntry& entry)
    {
        return !entry.api_key_ref.empty() || entry.generate_key;
    }

    struct HostConfig
    {
        std::vector<ServerEntry> servers;
        std::optional<int> ram_budget_gb; // device.ramBudgetGb
        std::string model_store;          // modelStore (absolute path), empty = unset
    };

    // 127.0.0.0/8, ::1 ([::1]) and "localhost". A wildcard (0.0.0.0, ::, "")
    // is NOT loopback: it listens on every interface.
    [[nodiscard]] bool is_loopback_bind(std::string_view bind);

    // Pure. The error names the entry (by index and name) and the field.
    [[nodiscard]] std::expected<HostConfig, std::string> parse_host_config(std::string_view json_text);

    // Same name, kind, binary, model, model source, context, parallel,
    // bind, port, key reference, runtime and (ollama / "store:" entries) the
    // model store.
    [[nodiscard]] bool same_entry(const ServerEntry& a, const ServerEntry& b);

    // What the host reads from the server once it is ready (nullopt: none
    // to read, or the read failed). The production one: llama-server /props
    // n_ctx per slot; Ollama nullopt (its context is a per-request setting).
    using ContextProbe = std::function<std::optional<int>(const ProbeTarget&)>;
    [[nodiscard]] std::optional<int> default_context_probe(const ProbeTarget& target);

    using EnvLookup = std::function<std::optional<std::string>(const std::string& name)>;

    enum class HostState
    {
        running,
        stopping,
        stopped,
    };
    [[nodiscard]] std::string_view host_state_name(HostState state);

    struct HostServerReport
    {
        ServerEntry entry;
        SupervisorStatus status;               // state "failed" + reason when the server could not be set up
        std::optional<int> effective_context;  // as probed once ready; nullopt until then / when unreadable
        int restarts = 0;                      // every restart: crash/unhealthy (supervisor) + entry changed
        int config_restarts = 0;               // restarts because this entry changed in the file
        std::string last_error;                // the newest failure reason, kept until the next one
        std::optional<std::string> derived_model; // set by the post_ready hook (R-2) for the current child
        std::map<std::string, std::string> effective_runtime; // R-2: runtime key -> JSON text read back (absent = null)
        std::string fit_json;                  // F-1: the fit estimate's JSON object text ("" = none: unknown model, no provider)
        std::string budget_warning;            // F-1: set only when device.ramBudgetGb is set and the estimate is over it
    };

    // The control channel's state, as ModelHostClient last set it.
    struct ControlStatus
    {
        std::string server;                       // the Kaarne server's URL (never a credential)
        std::string state;                        // polling | unreachable | unauthorised | not_registered
        std::string last_error;                   // empty = none
        std::optional<long long> last_command_id; // the newest command handled
    };

    enum class ControlAction
    {
        hold,       // stop that one server and keep it stopped (model_stop; not persisted)
        release,    // end a hold: the server starts again (model_apply for it)
        note_error, // set that server's lastError (a refused command)
    };

    struct ControlRequest
    {
        ControlAction action = ControlAction::note_error;
        std::string server; // servers[].name
        std::string text;   // hold: the reason shown; note_error: the error
    };

    struct HostReport
    {
        HostState state = HostState::running;
        long long pid = 0;
        unsigned long long start_token = 0;
        std::string config_path;
        std::optional<std::string> config_error;
        std::vector<std::string> recovered; // recover_recorded_children's lines, for the record
        std::vector<HostServerReport> servers;
        std::optional<ControlStatus> control; // only while a control client runs
        std::optional<int> ram_budget_gb;     // device.ramBudgetGb of the file in force
        std::string model_store;              // modelStore of the file in force
        std::string device_json;              // the device_sampler's JSON object text ("" = none)
        std::string extras_json;              // S-2: status_extras' JSON object text ("" = none)
    };

    // Sibling .tmp, then rename over the target (three short retries while a
    // reader holds the file without delete sharing). false = not written.
    bool write_text_atomically(const std::filesystem::path& path, const std::string& text);

    // The status file's JSON (no secret can reach it: entries carry the key's
    // NAME only, reasons are redacted by the supervisor). `updated_at` is
    // stamped by the caller.
    [[nodiscard]] std::string status_json(const HostReport& report, std::string_view updated_at);

    // R-1 seams (see the file comment). Resolves a llama_server model
    // "store:<name>[:tag]" to a .gguf path inside `model_store`; empty = the
    // index does not exist yet.
    using StoreResolver = std::function<std::expected<std::string, std::string>(const std::string& model_store, const std::string& name)>;
    struct PostReadyContext
    {
        const ServerEntry& entry;
        std::string base_url;
        std::string api_key; // the key's VALUE for the call only: the hook must not log or store it
        // Requested when the host no longer wants this call's result (stop_all, a new child, a runtime change, the
        // entry removed). A hook should return promptly once it is; one that does not is waited for at most
        // supervisor_template.stop_wait at shutdown, then left behind.
        std::stop_token stop;
    };
    // What the post-ready step reports. `error` empty =
    // done for this child and this runtime; non-empty = failed (the server
    // stays ready; lastError says why; retried with backoff, see below).
    struct PostReadyResult
    {
        std::optional<std::string> derived_model; // the status file's derivedModel
        std::map<std::string, std::string> effective; // runtime key ("topP") -> JSON text of what the server reports
        std::string error;                         // never carries a key value
    };
    // Called (on a worker thread) when a spawned child first reads ready, and again (same child,
    // no restart) after a runtime change restart_required() says needs no
    // restart (Ollama sampling keys). A failure is retried after
    // backoff_initial * 2^(n-1) (capped at backoff_max) of the supervisor
    // template, at most max_consecutive_failures times, then not again until
    // the next child or the next runtime change. Exceptions count as a failure.
    using PostReadyHook = std::function<PostReadyResult(const PostReadyContext&)>;
    // A JSON object text for the status file's "device" block (RAM/VRAM/store);
    // "" = nothing. Called on every publish: the sampler throttles itself.
    using DeviceSampler = std::function<std::string()>;
    // Extra TOP-LEVEL status keys (pendingDownloads[], downloads[], markedForDeletion[]) as a JSON
    // object text; "" or anything not an object = none. A key the host writes itself is never overwritten. Called on
    // every publish, owner thread: it must be cheap (the production one returns a cache on_tick refreshed).
    using StatusExtras = std::function<std::string()>;
    // S-2: one step of the host's own housekeeping (the model store's DeletionReaper), run by tick() after the
    // supervisors and before publish, owner thread. Exceptions are swallowed. Must be bounded and must not call back into
    // the host.
    using TickHook = std::function<void()>;

    // What the fit estimate needs to know about the model one server loads. `resolved_path` is the
    // .gguf a llama-server entry loads (a "store:" model already resolved); `model_store` is the entry's store (Ollama /
    // "store:" entries). The provider is called once per spawned child, on a worker thread (R-2b; its result shows from
    // the tick after it returned), and must be bounded (a header read, a store index); nullopt = unknown -> the server's
    // status carries no fit block. It must not reach the host.
    struct ModelFactsQuery
    {
        ServerKind kind = ServerKind::llama_server;
        std::string model;
        ModelSource model_source = ModelSource::file;
        std::string resolved_path;
        std::string model_store;
    };
    struct ModelFacts
    {
        std::uint64_t weights_bytes = 0;
        std::optional<int> layer_count; // <arch>.block_count; nullopt = unknown (the estimate assumes kAssumedLayerCount)
    };
    using ModelFactsProvider = std::function<std::optional<ModelFacts>(const ModelFactsQuery&)>;

    // The key of a generateKey entry, made and stored when missing (ensure_server_key in production). The error text
    // never holds a key. Empty provider = such an entry is not started.
    using GeneratedKeyProvider = std::function<std::expected<std::string, std::string>(const std::string& server_name)>;

    struct HostOptions
    {
        std::filesystem::path config_path;
        std::filesystem::path status_path;
        std::filesystem::path log_dir; // <log_dir>/<name>.log per server; empty = output discarded
        // Timings and probe for every supervisor (desired and log_path are
        // filled in per entry).
        SupervisorOptions supervisor_template;
        ContextProbe context_probe; // empty = default_context_probe
        EnvLookup env;              // empty = the process environment
        GeneratedKeyProvider generated_key; // empty = a generateKey entry fails with "no secret store"
        StoreResolver store_resolver; // empty = "store:" models are refused (index not available yet)
        PostReadyHook post_ready;     // empty = nothing runs after ready
        DeviceSampler device_sampler; // empty = no sampled device block
        ModelFactsProvider model_facts; // empty = no per-server fit estimate (F-1)
        StatusExtras status_extras;     // empty = no extra top-level keys (S-2)
        TickHook on_tick;               // empty = nothing (S-2)
        std::chrono::milliseconds poll_interval{500};
        std::vector<std::string> recovered; // shown in the status file
    };

    class ModelHostProcess
    {
    public:
        [[nodiscard]] static std::unique_ptr<ModelHostProcess> create(HostOptions options);

        // stop_all() if the owner did not.
        ~ModelHostProcess();
        ModelHostProcess(const ModelHostProcess&) = delete;
        ModelHostProcess& operator=(const ModelHostProcess&) = delete;

        // One step; see the file comment. Owner thread only.
        void tick();

        // tick() every poll_interval until `stop` is requested, then
        // stop_all(). Owner thread only.
        void run(std::stop_token stop);

        // Every server stopped (own children only), then state "stopped" in
        // the status file. Idempotent. Owner thread only.
        void stop_all();

        [[nodiscard]] HostReport report() const;

        // R-2b. Owner thread. Blocks (real time, never the Clock seam) until no post_ready / model_facts call of this host
        // is running any more, or `timeout` passed; true = none runs. Applies nothing: the next tick() does. stop_all()
        // uses it; tests use it as their settle point between ticks.
        [[nodiscard]] bool wait_background(std::chrono::milliseconds timeout);

        // Any thread; see CONTROL in the file comment. Never
        // blocks on anything but control_mutex_.
        void post_control(ControlRequest request);
        void set_control_status(ControlStatus status);

    private:
        explicit ModelHostProcess(HostOptions options);

        // R-2b: one post_ready / model_facts call on its own worker thread (ModelHostProcess.cpp).
        struct BackgroundJob;
        struct BackgroundSignal;
        using JobHandle = std::shared_ptr<BackgroundJob>;

        struct Slot
        {
            ServerEntry entry;
            std::unique_ptr<ModelServerSupervisor> supervisor; // null: setup_error says why
            std::string setup_error;
            std::string api_key;                       // the resolved key value (env or generated): probes only, never reported
            std::optional<int> effective_context;
            std::optional<std::string> derived_model;
            std::map<std::string, std::string> effective_runtime;
            std::string resolved_model;               // llama-server "store:" model resolved to a path (F-1's fit estimate)
            std::optional<ModelFacts> model_facts;     // F-1: read once per spawned child
            int facts_spawn = -1;                      // supervisor spawn count model_facts was asked for
            JobHandle facts_job;                       // R-2b: the model_facts call in flight (null = none)
            JobHandle probe_job;                       // R-2c: the context probe in flight (null = none); key = the spawn count
            int probed_spawn = -1; // supervisor spawn count the context was read for
            // R-2 post-ready step: due for the current child / runtime until
            // it succeeds or gives up; failures back off on the Clock seam.
            bool post_ready_due = false;
            int post_ready_failures = 0;
            std::optional<Orchestrator::Clock::TimePoint> post_ready_retry_at;
            // R-2b: the post-ready call in flight (null = none) and the generation its result must still match (bumped
            // whenever the result would no longer apply).
            JobHandle post_ready_job;
            int post_ready_generation = 0;
            int restarts_base = 0;
            int config_restarts = 0;
            std::string last_error;
            std::string last_failure_reason_seen;
            bool held = false;       // model_stop: stopped and not ticked until released
            std::string hold_reason; // shown as the status reason while held
        };

        void apply_control_requests();
        void reload_config();
        void apply_config(const HostConfig& config);
        [[nodiscard]] Slot make_slot(const ServerEntry& entry) const;
        void probe_contexts();
        void start_context_probe(Slot& slot, const SupervisorStatus& status);
        void collect_probe(Slot& slot, int spawns);
        void start_post_ready(Slot& slot, const SupervisorStatus& status);
        void apply_post_ready(Slot& slot, PostReadyResult result, const std::string& api_key);
        void invalidate_post_ready(Slot& slot);
        void collect_post_ready(Slot& slot);
        void refresh_model_facts();
        void cancel_jobs(Slot& slot);
        [[nodiscard]] JobHandle launch(std::function<void(BackgroundJob&)> work, int key);
        void publish(HostState state);

        const HostOptions options_;
        const ContextProbe context_probe_;
        const EnvLookup env_;

        // Owner thread only.
        std::vector<Slot> slots_;
        std::optional<std::string> config_text_; // last content read (valid or not)
        std::optional<std::string> config_error_;
        std::optional<int> ram_budget_gb_;
        std::string model_store_;
        bool stopped_ = false;
        std::string last_written_;
        std::shared_ptr<BackgroundSignal> background_; // R-2b: shared with every worker (outlives a detached one)

        mutable std::mutex report_mutex_;
        HostReport report_;

        // Leaf lock (see CONTROL). Guards these two members only.
        mutable std::mutex control_mutex_;
        std::vector<ControlRequest> control_queue_;
        std::optional<ControlStatus> control_status_;
    };

    struct RecoveryResult
    {
        std::vector<std::string> lines;
        int stopped = 0; // recorded children (with their descendants) ended
        int skipped = 0; // recorded but not that process any more, or not running
    };

    // See the file comment. `self_pid` is never stopped (a status file this
    // process wrote itself). Refuses everything while the host that wrote
    // the file is still that live process.
    [[nodiscard]] RecoveryResult recover_recorded_children(const std::filesystem::path& status_path, long long self_pid);
} // namespace kaarne::ModelHost
