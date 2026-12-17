// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The push publisher.
//
// When GET /api/events' tick finds an event that NEEDS the person (a new Inbox thread, a "Needs you" notification,
// an opened question -- the `needs_you` flag every event already carries; a reply, a draft plan, a fired watch,
// a dismissed or answered item are never flagged), this makes ONE plain-HTTP PUT to `$KAARNE_PUSH_URL/<topic>` so a
// relay (a self-run ntfy server) can wake the phone. The environment variable's NAME is the only place the URL
// exists as far as the code is concerned: it is read at publish time, an unset or empty variable switches the whole
// thing off (zero calls), and the value is never logged or stored.
//
//   * Fixed text, no content: "Kaarne: something needs you - <question|notification|message|mention>", with " (N)" appended
//     when one tick found N such events. No title, body, id, workspace or sender ever leaves the process.
//   * One topic per member: "kaarne-<member slug>" (characters outside [A-Za-z0-9_-] become '_'). An admin's devices
//     get the admin set simply because the admin's stream sees every workspace.
//   * At most one PUT per member per window (60 s): the first needs-you event goes out at once, later ones inside the
//     window are dropped (the person was just told; the page shows the rest). An event id is pushed at most once, so
//     several open streams of one member (or a `since=` replay) never repeat a push.
//   * One server-log line per attempt: topic + kind + outcome, never text and never the URL.
//   * Only `http://` is supported (a relay on loopback / LAN / tunnel); anything else is refused
//     with a log line.
//
// The same publisher is also fed by the daemon's own push tick (Server::run_push_tick,
// ApiRoutes.cpp) so a push does not depend on a /api/events stream being open. Both feeders share ONE instance, so
// the event-id de-duplication and the per-member window hold across them: a stream and the tick that both see an
// event push it once.
//
// Thread-safe: every open stream of every member calls publish() from its own HTTP worker (no dispatch mutex held);
// the window decision is taken under the publisher's own mutex, the PUT runs outside it.

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace kaarne::Mcp
{
    // What the publisher needs to know about one event: its family, its id (de-duplication only -- never sent) and
    // whether it needs the person.
    struct PushCandidate
    {
        std::string kind; // "inbox" | "feed" | "question" | "channel" (labelled "mention")
        std::string id;
        bool needs_you = false;
    };

    class PushPublisher
    {
    public:
        using Instant = std::chrono::steady_clock::time_point; // the clock's type (tests inject their own source)
        // The NAME of the environment variable holding the relay base URL. Unset / empty = push is off.
        static constexpr const char* kUrlEnvName = "KAARNE_PUSH_URL";
        static constexpr std::chrono::seconds kDefaultWindow{60};

        struct Options
        {
            // Where the relay base URL comes from; empty = read kUrlEnvName from the environment on every publish.
            std::function<std::optional<std::string>()> url_source;
            // Injectable time so the coalescing window is testable without sleeping; empty = steady_clock.
            std::function<Instant()> clock;
            std::chrono::seconds window = kDefaultWindow;
        };

        explicit PushPublisher(Options options);

        // True when the relay URL source currently yields a non-empty value. The daemon push tick asks this
        // before doing ANY work: unset = no scan, no query, no network. Never exposes the value.
        [[nodiscard]] bool enabled() const;

        // One line per attempt goes to `log` (the caller's server log; null = discard).
        using LogFn = std::function<void(const std::string&)>;

        // Pushes for the push-worthy candidates of one tick of `member`'s stream. Returns the number of PUTs
        // attempted (0 or 1): 0 when off, when nothing needs the person, when every candidate was already pushed,
        // or when the member was pushed inside the window.
        int publish(std::int64_t member_id, std::string_view member_slug, std::span<const PushCandidate> candidates, const LogFn& log = {});

        [[nodiscard]] static std::string topic_for(std::string_view member_slug);
        [[nodiscard]] static std::string message_text(std::string_view kind, std::size_t count);

    private:
        struct MemberState
        {
            bool sent = false;
            Instant last{};
        };

        Options options_;
        std::mutex mutex_;
        std::unordered_map<std::int64_t, MemberState> members_;
        std::unordered_set<std::string> pushed_keys_; // "<member>:<kind>:<id>", bounded
        std::deque<std::string> pushed_order_;
    };
} // namespace kaarne::Mcp
