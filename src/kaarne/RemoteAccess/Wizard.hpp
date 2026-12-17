// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/RemoteAccess/Keys.hpp"
#include "kaarne/RemoteAccess/Render.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The per-wizard-run, IN-MEMORY session that holds the
// private keys (ruling Q-F2-3 = A: PC-generated, shown once, never stored by Kaarne).
//
// One session = one tunnel plan + the PC key pair + one key pair per phone. It lives 30 minutes from creation (never
// extended by use), then it is gone: every call sweeps expired sessions first, so an expired id answers exactly like
// an unknown one. Discard, expiry, eviction (more than max_sessions open: the oldest goes) and the store's destruction
// all WIPE the key buffers (SecretKey::wipe) before the memory is released.
//
// Where a private key leaves this store: phone_config() (the phone's full config, for the one route that serves it,
// marked no-store) -- and, later, R3's install write of the PC config. pc_config_masked() carries kMaskedKey.
//
// Disclosed limits (memory Kaarne does not own, so cannot wipe): the AgentProcess stdin writer's copy of the frame fed
// to `wg pubkey`, the child processes' own memory, and the HTTP response body httplib holds until the phone config
// has been sent.
//
// LOCKING: mutex_ is a leaf. Key generation (two child processes per key pair) runs BEFORE it is taken; under it there
// are only map operations, pure text rendering and wipes -- no process, no file, no log, no other lock.
namespace kaarne::RemoteAccess
{
    inline constexpr std::chrono::seconds kWizardLifetime{30 * 60};
    inline constexpr std::size_t kMaxWizardSessions = 4;

    struct WizardRequest
    {
        std::vector<std::string> phones;
        std::string subnet = std::string(kDefaultSubnet);
        int port = kDefaultListenPort;
        std::string endpoint_host;
    };

    struct WizardPeer
    {
        std::string label;
        std::string address;
        std::string public_key;
    };

    // Everything public about a session: what POST answers.
    struct WizardSummary
    {
        std::string session_id;
        std::string pc_public_key;
        TunnelPlan plan;
        std::vector<WizardPeer> peers;
        long long expires_in_sec = 0;
    };

    struct WizardError
    {
        int status = 400;  // HTTP status the route answers with
        std::string code;  // "invalid_request" | "key_generation_failed"
        std::string message;
    };

    using KeyPairFn = std::function<std::expected<KeyPair, std::string>()>;
    // The store's clock: steady (immune to wall-clock changes). A test injects a fake one through Options::now.
    using WizardTimePoint = std::chrono::steady_clock::time_point;
    using SteadyNowFn = std::function<WizardTimePoint()>;

    class WizardStore
    {
    public:
        struct Options
        {
            SteadyNowFn now;                         // default: steady_clock::now
            std::chrono::seconds lifetime = kWizardLifetime;
            std::size_t max_sessions = kMaxWizardSessions;
            // Called for every private key right after it was wiped, before its memory is released -- the wipe proof
            // a test reads (SecretKey::all_zero). Production leaves it empty.
            std::function<void(const SecretKey&)> on_wiped;
        };

        WizardStore();
        explicit WizardStore(Options options);
        ~WizardStore();
        WizardStore(const WizardStore&) = delete;
        WizardStore& operator=(const WizardStore&) = delete;

        // Validates the request (400 invalid_request), then generates 1 + phones key pairs through `generate` with no
        // lock held (502 key_generation_failed: the error names the step, never output), then stores the session.
        [[nodiscard]] std::expected<WizardSummary, WizardError> create(const WizardRequest& request, const KeyPairFn& generate);

        // The phone's full config text (it carries that phone's private key: the caller wipes its copy once sent).
        // nullopt: no live session with that id, or no phone with that label (case-insensitive).
        [[nodiscard]] std::optional<std::string> phone_config(std::string_view session_id, std::string_view label);
        // The PC config with the private key replaced by kMaskedKey.
        [[nodiscard]] std::optional<std::string> pc_config_masked(std::string_view session_id);
        // The PC config WITH its private key -- the one text the install write
        // (InstallWindows) puts into the user-only temp file. Only that caller uses it; it secure_wipe()s its copy after
        // the write. nullopt: no live session with that id.
        [[nodiscard]] std::optional<std::string> pc_config_unmasked(std::string_view session_id);
        // The public summary of a live session.
        [[nodiscard]] std::optional<WizardSummary> summary(std::string_view session_id);

        // Wipes and removes. False when there was no live session with that id.
        bool discard(std::string_view session_id);
        // Live sessions after a sweep.
        [[nodiscard]] std::size_t size();

    private:
        struct Session
        {
            std::string id;
            WizardTimePoint created;
            TunnelPlan plan;
            KeyPair pc;
            std::vector<KeyPair> phones;
        };

        [[nodiscard]] WizardTimePoint now() const;
        void wipe(Session& session);
        void sweep_locked();
        [[nodiscard]] Session* find_locked(std::string_view session_id);
        [[nodiscard]] WizardSummary summary_locked(const Session& session) const;

        Options options_;
        std::mutex mutex_;
        std::map<std::string, std::unique_ptr<Session>, std::less<>> sessions_;
    };

    // The daemon's one store (steady clock, 30 minutes); the routes use it.
    [[nodiscard]] WizardStore& wizard_store();

    // 32 lowercase hex characters from the OS random generator.
    [[nodiscard]] std::string new_wizard_session_id();
} // namespace kaarne::RemoteAccess
