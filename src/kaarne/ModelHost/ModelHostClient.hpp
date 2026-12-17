// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The model host as a client of its Kaarne server's control channel (outbound
// only, a runner token an admin mints; the server half is the control channel API).
//
// REGISTRATION (`kaarne model-host register --server <url> --token-env NAME`).
// The token is read ONCE from the environment variable NAME (never argv) and
// stored in this machine's secret store: Providers::LocalSecretStore at
// <KAARNE_HOME>/model-host-secrets.local.json, key "runnerToken", the file
// pre-created owner-only (Platform::create_private_file_if_missing: 0600 on
// POSIX, the profile ACL on Windows -- the secret-file policy config.json
// and daemon.json follow). The server URL goes to
// <KAARNE_HOME>/model-host-client.json ({"server": url}). Neither ever goes
// into model-host.json, the status file, a log line or a command line.
//
// THE LOOP (ModelHostClient, its own thread; `run` starts it when registered).
// poll_once() is one round:
//   1. GET /api/runners/me/commands (Bearer token). The call also counts as
//      the heartbeat. 200 + array: the commands, oldest first, each claimed
//      at most once by the server.
//   2. Each command, in order: one whose commandId was handled before
//      (<KAARNE_HOME>/model-host-commands.json, the newest 256 ids, survives
//      a restart) is skipped. model_apply: every field type-checked; the
//      local entry of that name gets `desired` merged onto it (absent
//      fields keep their local values); the merged file must pass
//      parse_host_config; then model-host.json is written atomically and the
//      host's own reload restarts that one server. No local entry of that
//      name, a bad field, or an invalid merge: refused, the file untouched,
//      the error in control.lastError (and the server's lastError when it
//      exists). model_stop: that one server is stopped and HELD stopped --
//      NOT persisted: the file stays the single truth, so a model_apply for
//      that server or a host restart starts it again.
//      model_pull {link, requestedBy?} is
//      PARKED through S-2's park_pending_download (<home>/model-host-
//      pending.json) -- nothing is downloaded; the yes is typed on this
//      device (`kaarne model-host pull --confirm <id>`).
//      model_serve {name, kind, port, contextTokens, parallel?, runtime?}
//      runs S-2's serve path (run_serve_cli: a READY store model, the whole
//      new file through parse_host_config, an atomic write; the host's own
//      reload starts it); refused when the host runs a --config other than
//      <home>/model-host.json (the file serve writes). store_set {path}
//      sets modelStore in model-host.json (parse_host_config, atomic write),
//      refused while the host reports an Ollama server starting, loading,
//      ready or in backoff (a live Ollama cannot be re-pointed). Every kind
//      is idempotent by commandId (the applied-ids file). Any other kind is
//      logged and skipped.
//      The poll carries ?machineFingerprint=<machine_fingerprint> (S-3: the
//      server's sameMachine check for the dashboard's typed yes, Q-M-5).
//   3. The status file (model-host-status.json, verbatim) is posted to
//      POST /api/runners/me/model-host-status when its content changed since
//      the last accepted post, or report_every after it.
// 401 (on either call): unauthorised -- polling stops for good (until the
// host is restarted), control.state says "unauthorised", nothing more is
// sent. A transport error or any other answer: control.state "unreachable",
// the next round after backoff_delay() (bounded, exponential, no jitter).
// The model servers are never touched by any of this: the file is the truth.
//
// LOCKS. The client holds NO lock of the host's while it is on the network
// (or anywhere else): it reaches the host only through
// ModelHostProcess::post_control / set_control_status (a leaf mutex, held
// for a push or a copy), ModelHostProcess::report() (S-3 store_set: a copy
// under the host's leaf report mutex, taken with no lock of the client's
// held) and through files (atomic rename). Its own state is
// touched by its own thread only, except control_status(), which copies under
// state_mutex_ (never held across I/O).

#include "kaarne/ModelHost/ModelHostProcess.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <ostream>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::ModelHost
{
    inline constexpr std::string_view kClientFileName = "model-host-client.json";
    inline constexpr std::string_view kSecretsFileName = "model-host-secrets.local.json";
    inline constexpr std::string_view kRunnerTokenKey = "runnerToken";
    inline constexpr std::string_view kAppliedCommandsFileName = "model-host-commands.json";
    inline constexpr std::size_t kAppliedIdsKept = 256;
    inline constexpr std::size_t kMaxStatusReportBytes = 256 * 1024; // The status-report size limit

    inline constexpr std::string_view kCommandsPath = "/api/runners/me/commands";
    inline constexpr std::string_view kStatusReportPath = "/api/runners/me/model-host-status";

    // "http://host[:port]" with no user info, path, query or fragment (a
    // trailing "/" is dropped). https only when this build can speak TLS.
    [[nodiscard]] std::expected<std::string, std::string> normalize_server_url(std::string_view url);

    struct ClientRegistration
    {
        std::string server_url;
        std::string token; // never logged, never written outside the secret store
    };

    // Writes the secret store and the client file under `home`.
    [[nodiscard]] std::expected<void, std::string> save_registration(
        const std::filesystem::path& home, std::string_view server_url, std::string_view token);

    // nullopt: not registered (no client file). An error: registered, but
    // unusable (bad client file, no token on file); the text never holds the
    // token.
    [[nodiscard]] std::expected<std::optional<ClientRegistration>, std::string> load_registration(const std::filesystem::path& home);

    // `kaarne model-host register --server <url> --token-env <NAME>` for an
    // explicit home and environment (run_register in Host.hpp passes
    // KAARNE_HOME and the process environment).
    [[nodiscard]] int run_register_in(const std::filesystem::path& home, const std::vector<std::string>& args, const EnvLookup& env,
        std::ostream& out, std::ostream& err);

    // "mf1-" + 32 hex of sha256("kaarne-machine-v1:" + the
    // ASCII-lower-cased, trimmed host name); "" for an empty name (unknown:
    // never the same machine). The daemon and the model host compute it the
    // same way, so equal fingerprints = the same machine name. Deliberately
    // the NAME, not an OS machine id: a model host inside WSL on the PC that
    // runs kaarned reads as the same device (it is, physically). An identity hint, not a credential: the runner
    // token is what authenticates a host.
    [[nodiscard]] std::string machine_fingerprint(std::string_view host_name);
    // machine_fingerprint(Platform::host_name()).
    [[nodiscard]] std::string this_machine_fingerprint();

    // Pure. failures >= 1: min(initial x 2^(failures-1), max); 0: initial.
    [[nodiscard]] std::chrono::milliseconds backoff_delay(int consecutive_failures, std::chrono::milliseconds initial, std::chrono::milliseconds max);

    struct ClientOptions
    {
        std::string server_url; // normalized
        std::string token;
        std::filesystem::path config_path;  // the host's model-host.json
        std::filesystem::path status_path;  // the host's model-host-status.json
        std::filesystem::path applied_path; // model-host-commands.json
        std::chrono::milliseconds poll_interval{10000}; // Poll every 5-15 s (stale after 60 s)
        std::chrono::milliseconds backoff_initial{2000};
        std::chrono::milliseconds backoff_max{60000};
        std::chrono::milliseconds report_every{60000}; // At least once a minute
        std::chrono::milliseconds connect_timeout{5000};
        std::chrono::milliseconds read_timeout{10000};
        std::function<void(const std::string&)> log; // one line per call; empty = discarded. Never given the token.
        std::filesystem::path home;            // KAARNE_HOME (pending file, serve's model-host.json); empty = applied_path's folder
        EnvLookup env;                         // KAARNE_MODEL_STORE for model_serve; empty = the process environment
        std::string machine_fingerprint;       // sent on every poll; empty = this_machine_fingerprint()
        std::function<std::string()> now_text; // a parked request's requestedAt; empty = UTC now
    };

    struct PollStep
    {
        bool keep_polling = true;            // false after a 401
        std::chrono::milliseconds next_delay{0}; // how long until the next poll_once
    };

    class ModelHostClient
    {
    public:
        // `host` must outlive this object.
        ModelHostClient(ClientOptions options, ModelHostProcess& host);

        ModelHostClient(const ModelHostClient&) = delete;
        ModelHostClient& operator=(const ModelHostClient&) = delete;

        // One round (see the file comment). One thread at a time.
        PollStep poll_once();

        // poll_once, wait next_delay (or until `stop`), repeat; returns on
        // stop or after a 401.
        void run(std::stop_token stop);

        // Any thread.
        [[nodiscard]] ControlStatus control_status() const;
        [[nodiscard]] int commands_applied() const; // model-host commands applied or refused -- never a skipped duplicate or unknown kind

    private:
        struct Response
        {
            int status = 0;     // 0: no HTTP answer
            std::string error;  // transport error text when status == 0
            std::string body;
        };

        struct Command; // one parsed command (defined in the .cpp: it holds a JSON payload)

        [[nodiscard]] Response request(bool post, std::string_view path, const std::string& body) const;
        PollStep failure(std::string why);
        PollStep unauthorised(std::string_view where);
        void handle_command(const Command& command);
        // nullopt: applied; otherwise why it was refused. `server` is set as
        // soon as the payload names one.
        [[nodiscard]] std::optional<std::string> apply_model(const Command& command, std::string& server);
        [[nodiscard]] std::optional<std::string> stop_model(const Command& command, std::string& server);
        [[nodiscard]] std::optional<std::string> park_model(const Command& command);
        [[nodiscard]] std::optional<std::string> serve_model(const Command& command, std::string& server);
        [[nodiscard]] std::optional<std::string> set_store(const Command& command);
        [[nodiscard]] std::filesystem::path home() const;
        void refuse(const Command& command, const std::string& server, const std::string& why);
        void remember(long long id);
        void report_status();
        void publish();
        void log(const std::string& line) const;

        const ClientOptions options_;
        ModelHostProcess& host_;
        std::string fingerprint_; // options_.machine_fingerprint or this machine's

        // Own thread only.
        std::set<long long> applied_;
        int consecutive_failures_ = 0;
        bool unauthorised_ = false;
        std::optional<std::string> last_posted_;
        std::optional<std::chrono::steady_clock::time_point> last_post_at_;

        mutable std::mutex state_mutex_; // guards the two below; never held across I/O
        ControlStatus status_;
        int commands_applied_ = 0;
    };
} // namespace kaarne::ModelHost
