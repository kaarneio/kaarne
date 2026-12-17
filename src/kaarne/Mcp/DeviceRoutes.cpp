// SPDX-License-Identifier: AGPL-3.0-or-later
// Device per member: the messages must reach the correct principal, and an
// admin can see all.
//
// The phone channel's own routes, registered next to register_api_routes
// (HttpServer.cpp) so the edits to ApiRoutes.cpp stay limited to the auth
// path and the handlers the allowlist narrows:
//
//   POST /api/devices/pairings      admin, loopback peer: a pairing code for a chosen member
//   POST /api/devices/pair          NO auth: {code, label} -> the device token, once
//   GET  /api/devices               admin: every device with its member and who paired it
//   POST /api/devices/:id/revoke    admin
//   POST /api/devices/:id/repair    admin, loopback peer: new token on the SAME row + a pairing code for it
//   DELETE /api/devices/:id         admin: a revoked or expired row only, else 409
//   GET  /api/devices/self          the calling device's own row
//   POST /api/devices/self/forget   the calling device revokes itself
//   GET  /api/work/plans/:id/doc    the plan document's text (server resolves doc_path)
//   GET  /m                         302 -> /m.html
//
// Plus the allowlist table itself (DeviceRoutes.hpp, exported) and the
// two Server helpers the /api wrappers call for a device request.
//
// Pairing codes live in memory only (DeviceChannelState): never in the
// database, never in the log. Device tokens are stored hashed by
// DeviceTokenStore; the raw token exists only in the pair response.

#include "kaarne/Mcp/DeviceRoutes.hpp"

#include "kaarne/Env.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Net.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Storage/DeviceTokenStore.hpp"
#include "kaarne/Storage/FileContent.hpp"
#include "kaarne/Storage/PrincipalStore.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/RepoStore.hpp"
#include "kaarne/Storage/WorkStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

// Same MSVC /W4 accommodation as HttpServer.cpp / ApiRoutes.cpp.
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <format>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kaarne::Mcp
{
    // ------------------------------------------------------------------
    // The allowlist (numbered rows). Order matters only
    // for readability; patterns do not overlap except where
    // reserved_segment says so.
    // ------------------------------------------------------------------
    namespace
    {
        constexpr std::array kDeviceRouteAllowlist{
            // 1
            DeviceRouteRule{"GET", "/api/me", DeviceRouteFilter::AddDeviceField},
            // 2
            DeviceRouteRule{"GET", "/api/workspaces", DeviceRouteFilter::MemberWorkspaces},
            // 3
            DeviceRouteRule{"GET", "/api/work/questions", DeviceRouteFilter::MemberWorkspaces},
            // The phone READS the images, it does
            // not send any yet: the bytes of an image of a question, of its ruling and of one of its proposals.
            // The handler narrows a non-admin device to its owner's MEMBER workspaces exactly as the questions
            // list above does (a question of another workspace is 404, like an unknown id). GET only: the
            // ruling route's body check is unchanged, so `attachments` in a phone ruling stays 400 device_body.
            DeviceRouteRule{"GET", "/api/work/questions/:id/attachments/:n", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"GET", "/api/work/questions/:id/answer/attachments/:n", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"GET", "/api/work/questions/:id/proposals/:pid/attachments/:n", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"GET", "/api/work/plans", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"GET", "/api/work/plans/:id", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"GET", "/api/work/plans/:id/doc", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"GET", "/api/work/goals", DeviceRouteFilter::MemberWorkspaces},
            // 4
            DeviceRouteRule{"PATCH", "/api/work/questions/:id", DeviceRouteFilter::QuestionRulingBody},
            // 5
            DeviceRouteRule{"GET", "/api/inbox", DeviceRouteFilter::None},
            // 6
            DeviceRouteRule{"GET", "/api/inbox/:thread/messages", DeviceRouteFilter::None},
            // A thread row's attachment bytes. The handler
            // applies the SAME participant-or-admin gate as GET .../messages (a foreign thread, another
            // thread's row or an index out of range is 404), so -- like the read -- no device filter.
            DeviceRouteRule{"GET", "/api/inbox/:thread/messages/:id/attachments/:n", DeviceRouteFilter::None},
            DeviceRouteRule{"POST", "/api/inbox/:thread/read", DeviceRouteFilter::None},
            DeviceRouteRule{"PATCH", "/api/inbox/:thread", DeviceRouteFilter::None},
            // 7
            DeviceRouteRule{"POST", "/api/agent-sessions/:id/messages", DeviceRouteFilter::ThreadOrOwnSession},
            // 8
            DeviceRouteRule{"GET", "/api/workspaces/:slug/notifications", DeviceRouteFilter::None},
            DeviceRouteRule{"POST", "/api/workspaces/:slug/notifications/:id/dismiss", DeviceRouteFilter::None},
            // 9
            DeviceRouteRule{"POST", "/api/agent-sessions", DeviceRouteFilter::AskAiLaunch},
            // 10 -- GET /api/agent-sessions/worktrees is a sibling route
            // registered BEFORE /api/agent-sessions/:id; without the reserved
            // segment a device would reach it through this row.
            // GET /:id is
            // widened from "launched by this device" to VisibleSession (the
            // session's workspace is one of the member's; an admin's device
            // sees all; else 404). The three sub-routes below stay own-chat only.
            DeviceRouteRule{"GET", "/api/agent-sessions/:id", DeviceRouteFilter::VisibleSession, "worktrees"},
            DeviceRouteRule{"GET", "/api/agent-sessions/:id/events", DeviceRouteFilter::OwnLaunchedSession},
            DeviceRouteRule{"GET", "/api/agent-sessions/:id/transcript", DeviceRouteFilter::OwnLaunchedSession},
            // The READ half -- the transcript pane polls it so Ask AI can show
            // the pending request. The decide half has its own rule below, same filter.
            DeviceRouteRule{"GET", "/api/agent-sessions/:id/permission-requests", DeviceRouteFilter::OwnLaunchedSession},
            // 11
            DeviceRouteRule{"GET", "/api/devices/self", DeviceRouteFilter::DeviceSelf},
            DeviceRouteRule{"POST", "/api/devices/self/forget", DeviceRouteFilter::DeviceSelf},
            // 12 -- the PATCH half only, body limited
            // to status + note. PATCH /api/work/plans/:id stays off the list.
            DeviceRouteRule{"PATCH", "/api/work/tasks/:id", DeviceRouteFilter::TaskStatusNoteBody},
            // 13 -- the session
            // list, row metadata only. ?workspace=all already resolves a
            // non-admin member to their memberships; a ?workspace=<slug>
            // outside them is 404 for a device (ApiRoutes.cpp).
            DeviceRouteRule{"GET", "/api/agent-sessions", DeviceRouteFilter::MemberWorkspaces},
            // 14 -- resume of the Ask AI
            // chat THIS device launched, nothing wider. OwnLaunchedSession is
            // enforced in the authed() wrapper (an unknown id or another
            // session -> 403 device_scope); the handler then drops the whole
            // body and skips the admin gate for a device (ApiRoutes.cpp).
            DeviceRouteRule{"POST", "/api/agent-sessions/:id/resume", DeviceRouteFilter::OwnLaunchedSession},
            // 15 -- the instance-wide
            // change-signal stream. MemberWorkspaces-shaped: the handler resolves
            // the owner's membership set itself (an admin's device: all) on every
            // tick and emits ids and kinds only, never a title or text.
            DeviceRouteRule{"GET", "/api/events", DeviceRouteFilter::MemberWorkspaces},
            // 16 -- the channel list, the
            // posts read / write, the read cursor and the SELF join. Every handler narrows a non-admin
            // device to its owner's MEMBER workspaces (an unlisted channel is 404, like an unknown id).
            // Create, PATCH, leave and adding another member stay off the list (403 device_scope).
            DeviceRouteRule{"GET", "/api/channels", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"GET", "/api/channels/:ch/posts", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"POST", "/api/channels/:ch/posts", DeviceRouteFilter::MemberWorkspaces},
            // A post's attachment bytes, behind the same member-workspace narrowing.
            DeviceRouteRule{"GET", "/api/channels/:ch/posts/:post/attachments/:n", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"POST", "/api/channels/:ch/read", DeviceRouteFilter::MemberWorkspaces},
            DeviceRouteRule{"POST", "/api/channels/:ch/members", DeviceRouteFilter::MemberWorkspaces},
            // 17 -- who takes part in a thread. The
            // handler applies the same participant-or-admin gate as GET .../messages (a foreign thread is 404).
            DeviceRouteRule{"GET", "/api/inbox/:thread/participants", DeviceRouteFilter::None},
            // 18 -- allow / deny a pending
            // permission request of the chat THIS device launched, nothing wider (no other
            // session's tool can be approved from a phone). OwnLaunchedSession is enforced in
            // the authed() wrapper (another session or an unknown id -> 403 device_scope); the
            // handler then skips the admin gate for a device, accepts only `status` and a short
            // `message` (updatedInput -- edit-before-approve -- stays desktop-only: 400
            // device_body) and logs member + device id (ApiRoutes.cpp).
            DeviceRouteRule{"POST", "/api/agent-sessions/:id/permission-requests/:requestId/decide", DeviceRouteFilter::OwnLaunchedSession},
        };

        // One "/"-separated segment at a time; a ":name" pattern segment
        // matches exactly one non-empty request segment (never one that
        // equals `reserved`). No wildcards, no trailing-slash tolerance: an
        // unexpected spelling is simply not on the list (refused).
        [[nodiscard]] bool path_matches(std::string_view pattern, std::string_view path, std::string_view reserved)
        {
            while (true)
            {
                const auto pattern_end = pattern.find('/', 1);
                const auto path_end = path.find('/', 1);
                const std::string_view pattern_segment = pattern.substr(0, pattern_end);
                const std::string_view path_segment = path.substr(0, path_end);
                if (pattern_segment.size() > 1 && pattern_segment[1] == ':')
                {
                    // "/:name" vs "/value": the value must be non-empty.
                    if (path_segment.size() <= 1 || path_segment[0] != '/')
                    {
                        return false;
                    }
                    if (!reserved.empty() && path_segment.substr(1) == reserved)
                    {
                        return false;
                    }
                }
                else if (pattern_segment != path_segment)
                {
                    return false;
                }
                if (pattern_end == std::string_view::npos || path_end == std::string_view::npos)
                {
                    return pattern_end == std::string_view::npos && path_end == std::string_view::npos;
                }
                pattern = pattern.substr(pattern_end);
                path = path.substr(path_end);
            }
        }
    } // namespace

    std::span<const DeviceRouteRule> device_route_allowlist()
    {
        return kDeviceRouteAllowlist;
    }

    std::optional<DeviceRouteFilter> match_device_route(std::string_view method, std::string_view path)
    {
        for (const auto& rule : kDeviceRouteAllowlist)
        {
            if (rule.method == method && path_matches(rule.pattern, path, rule.reserved_segment))
            {
                return rule.filter;
            }
        }
        return std::nullopt;
    }

    // ------------------------------------------------------------------
    // KAARNE_LAN_SCOPE and the LAN rule
    // ------------------------------------------------------------------
    std::expected<LanScope, std::string> parse_lan_scope(const std::optional<std::string>& raw)
    {
        if (!raw || raw->empty() || *raw == "full")
        {
            return LanScope::Full;
        }
        if (*raw == "mobile")
        {
            return LanScope::Mobile;
        }
        return std::unexpected("KAARNE_LAN_SCOPE=\"" + *raw + "\" is not a valid value; the valid values are: "
            + std::string(kLanScopeValidValues) + " (unset means full)");
    }

    namespace
    {
        // The first path segment, lower-cased, without its leading '/':
        // "/API/me" -> "api". Routes are case-sensitive, so "/API/me"
        // reaches no handler anyway; the fold only makes the refusal of the
        // closed prefixes independent of spelling.
        [[nodiscard]] std::string first_segment_lower(std::string_view path)
        {
            if (path.starts_with('/'))
            {
                path.remove_prefix(1);
            }
            std::string out;
            for (const char c : path.substr(0, path.find('/')))
            {
                out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c));
            }
            return out;
        }
    } // namespace

    bool lan_request_allowed(bool peer_is_loopback, std::string_view method, std::string_view path, LanCredential credential)
    {
        if (peer_is_loopback)
        {
            return true;
        }
        const bool read = method == "GET" || method == "HEAD";
        if (read && (path == "/healthz" || path == "/api/version"))
        {
            return true;
        }
        if (method == "POST" && path == "/api/devices/pair")
        {
            return true; // the pairing code in the body is the credential
        }
        const std::string segment = first_segment_lower(path);
        if (segment == "api")
        {
            // The ONE allowlist table, and only with a device token: a
            // principal token from the network is refused even on an
            // allowlisted route (its owner uses the PC).
            return credential == LanCredential::Device && match_device_route(method, path).has_value();
        }
        if (segment == "mcp" || segment == "v1" || segment == "internal")
        {
            return false;
        }
        // Static files (the mount answers GET/HEAD only) and GET /m.
        return read;
    }

    std::string_view lan_route_class(std::string_view path)
    {
        const std::string segment = first_segment_lower(path);
        if (segment == "api")
        {
            return "class:api";
        }
        if (segment == "mcp")
        {
            return "class:mcp";
        }
        if (segment == "v1")
        {
            return "class:ingest";
        }
        if (segment == "internal")
        {
            return "class:internal";
        }
        return "class:static";
    }

    // ------------------------------------------------------------------
    // DeviceChannelLimits
    // ------------------------------------------------------------------
    namespace
    {
        [[nodiscard]] std::chrono::seconds ceil_seconds(std::chrono::steady_clock::duration d)
        {
            const auto s = std::chrono::ceil<std::chrono::seconds>(d);
            return s < std::chrono::seconds(1) ? std::chrono::seconds(1) : s;
        }

        // Keeps the per-DEVICE budget map bounded (device ids come from
        // authenticated tokens only): past this size, an insert first drops
        // the windows that have ended. The per-ADDRESS tables have a hard
        // cap instead (kLimitsMaxAddresses, Server.hpp).
        constexpr std::size_t kLimitsSweepThreshold = 1024;
    } // namespace

    std::optional<std::chrono::seconds> DeviceChannelLimits::remaining(AddressTable& table, const std::string& key, TimePoint now)
    {
        auto& map = table.entries;
        const auto it = map.find(key);
        if (it == map.end())
        {
            // Not tracked: refused only while the table is saturated with
            // running lockouts (fail-closed for a NEW address).
            if (table.saturated_until && now >= *table.saturated_until)
            {
                table.saturated_until.reset();
            }
            if (table.saturated_until)
            {
                return ceil_seconds(*table.saturated_until - now);
            }
            return std::nullopt;
        }
        if (!it->second.locked_until)
        {
            return std::nullopt;
        }
        if (now >= *it->second.locked_until)
        {
            it->second.locked_until.reset(); // served; counting starts afresh
            it->second.recent.clear();
            return std::nullopt;
        }
        return ceil_seconds(*it->second.locked_until - now);
    }

    bool DeviceChannelLimits::note_failure(AddressTable& table, const std::string& key, TimePoint now, int threshold,
        std::chrono::seconds window, std::chrono::seconds lockout)
    {
        auto& map = table.entries;
        if (map.size() >= kLimitsMaxAddresses && !map.contains(key))
        {
            if (table.saturated_until && now < *table.saturated_until)
            {
                return false; // saturated: not tracked; remaining() refuses it (no scan per request)
            }
            table.saturated_until.reset();
            const auto locked_at = [&](const Failures& f) { return f.locked_until && now < *f.locked_until; };
            // 1. The sweep: neither a running lockout nor a failure inside the window.
            std::erase_if(map, [&](const auto& entry) {
                const auto& f = entry.second;
                const bool fresh = !f.recent.empty() && now - f.recent.back() < window;
                return !locked_at(f) && !fresh;
            });
            // 2. Still full: evict UNLOCKED entries, oldest last failure
            //    first, down to 7/8 of the cap. Never a locked entry.
            if (map.size() >= kLimitsMaxAddresses)
            {
                std::vector<std::pair<TimePoint, std::string>> unlocked;
                for (const auto& [address, f] : map)
                {
                    if (!locked_at(f))
                    {
                        unlocked.emplace_back(f.recent.empty() ? TimePoint{} : f.recent.back(), address);
                    }
                }
                const std::size_t low_water = kLimitsMaxAddresses - kLimitsMaxAddresses / 8;
                const std::size_t evict = std::min(unlocked.size(), map.size() - low_water);
                if (evict > 0)
                {
                    std::nth_element(unlocked.begin(), unlocked.begin() + static_cast<std::ptrdiff_t>(evict - 1), unlocked.end());
                    for (std::size_t i = 0; i < evict; ++i)
                    {
                        map.erase(unlocked[i].second);
                    }
                }
            }
            // 3. Every slot holds a running lockout: saturated until the
            //    earliest one ends; this NEW address is not tracked and is
            //    refused meanwhile (fail-closed, see kLimitsMaxAddresses).
            if (map.size() >= kLimitsMaxAddresses)
            {
                std::optional<TimePoint> earliest;
                for (const auto& [address, f] : map)
                {
                    if (f.locked_until && (!earliest || *f.locked_until < *earliest))
                    {
                        earliest = f.locked_until;
                    }
                }
                table.saturated_until = earliest;
                return false;
            }
        }
        auto& failures = map[key];
        if (failures.locked_until && now < *failures.locked_until)
        {
            return false; // already locked out; the caller refuses before comparing
        }
        failures.locked_until.reset();
        while (!failures.recent.empty() && now - failures.recent.front() >= window)
        {
            failures.recent.pop_front();
        }
        failures.recent.push_back(now);
        if (static_cast<int>(failures.recent.size()) < threshold)
        {
            return false;
        }
        failures.recent.clear();
        failures.locked_until = now + lockout;
        return true;
    }

    std::optional<std::chrono::seconds> DeviceChannelLimits::pairing_lockout_remaining(const std::string& address, TimePoint now)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return remaining(pairing_, address, now);
    }

    bool DeviceChannelLimits::note_pairing_failure(const std::string& address, TimePoint now)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return note_failure(pairing_, address, now, kPairingFailuresPerAddress, kPairingFailureWindow, kPairingLockout);
    }

    std::optional<std::chrono::seconds> DeviceChannelLimits::token_lockout_remaining(const std::string& address, TimePoint now)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return remaining(tokens_, address, now);
    }

    bool DeviceChannelLimits::note_bad_token(const std::string& address, TimePoint now)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return note_failure(tokens_, address, now, kBadTokensPerAddress, kBadTokenWindow, kBadTokenLockout);
    }

    std::size_t DeviceChannelLimits::pairing_addresses()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return pairing_.entries.size();
    }

    std::size_t DeviceChannelLimits::token_addresses()
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return tokens_.entries.size();
    }

    DeviceChannelLimits::Budget DeviceChannelLimits::admit_device_request(
        const std::string& device_id, TimePoint now, std::chrono::seconds& retry_after)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (devices_.size() >= kLimitsSweepThreshold && !devices_.contains(device_id))
        {
            std::erase_if(devices_, [&](const auto& entry) { return now - entry.second.window_start >= kDeviceRequestWindow; });
        }
        auto& window = devices_[device_id];
        if (window.requests == 0 || now - window.window_start >= kDeviceRequestWindow)
        {
            window = DeviceWindow{.window_start = now, .requests = 0, .refusal_logged = false};
        }
        if (window.requests < kDeviceRequestsPerWindow)
        {
            ++window.requests;
            return Budget::Allowed;
        }
        retry_after = ceil_seconds(window.window_start + kDeviceRequestWindow - now);
        if (!window.refusal_logged)
        {
            window.refusal_logged = true;
            return Budget::LimitedFirst;
        }
        return Budget::Limited;
    }

    // ------------------------------------------------------------------
    // In-memory state
    // ------------------------------------------------------------------
    struct DeviceChannelState
    {
        struct PendingCode
        {
            std::string code; // never logged, never persisted
            std::int64_t principal_id{};
            std::string principal_slug;
            std::int64_t paired_by_principal_id{};
            std::string paired_by_slug;
            std::chrono::steady_clock::time_point expires_at;
            std::int64_t failures = 0; // wrong codes while this one is active (logged as the running count)
            // Non-empty = this code re-pairs an EXISTING row. The row's token
            // was already rotated when the code was made (the old token refused at once); redeeming the
            // code hands out `repair_token`, the rotated row's raw token -- memory only, like the code,
            // never logged, never persisted, gone with the slot when the code expires or is replaced.
            std::string repair_device_id;
            std::string repair_token;
        };

        std::mutex mutex;
        std::optional<PendingCode> pending; // one active code at a time
        std::int64_t failures_without_code = 0;
        std::unordered_map<std::string, std::chrono::steady_clock::time_point> last_touch; // device_id -> last write

        // The lockouts and the per-device budget
        // (own mutex), and the two per-Server test seams (their own mutex,
        // never held across another acquisition).
        DeviceChannelLimits limits;
        mutable std::mutex seam_mutex;
        std::string peer_override;
        std::function<std::chrono::steady_clock::time_point()> clock;
    };

    std::shared_ptr<DeviceChannelState> make_device_channel_state()
    {
        return std::make_shared<DeviceChannelState>();
    }

    namespace
    {
        // Same browser-facing error contract as ApiRoutes.cpp's
        // write_api_error: {"error":{"code","message"}}. A
        // deliberate small duplicate -- that one is file-local there.
        void write_device_error(httplib::Response& res, int status, std::string_view code, std::string_view message)
        {
            res.status = status;
            res.set_content(nlohmann::json{{"error", {{"code", code}, {"message", message}}}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
        }

        // "YYYY-MM-DD HH:MM:SS" (stored, UTC) -> "YYYY-MM-DDTHH:MM:SSZ";
        // empty -> null. Same rule as ApiRoutes.cpp's iso_or_null.
        [[nodiscard]] nlohmann::json iso_or_null(std::string stored)
        {
            if (stored.empty())
            {
                return nullptr;
            }
            if (auto space = stored.find(' '); space != std::string::npos)
            {
                stored[space] = 'T';
            }
            if (!stored.ends_with('Z'))
            {
                stored += 'Z';
            }
            return stored;
        }

        [[nodiscard]] std::optional<nlohmann::json> parse_body(const httplib::Request& req, httplib::Response& res)
        {
            if (req.body.empty())
            {
                return nlohmann::json::object();
            }
            auto body = nlohmann::json::parse(req.body, nullptr, false);
            if (body.is_discarded() || !body.is_object())
            {
                write_device_error(res, 400, "bad_request", "Request body must be a JSON object.");
                return std::nullopt;
            }
            return body;
        }

        // The typed code against the active
        // one without an early exit on the first differing character. The
        // length is not secret (always kPairingCodeLength).
        [[nodiscard]] bool codes_equal(std::string_view typed, std::string_view active)
        {
            if (typed.size() != active.size())
            {
                return false;
            }
            unsigned char diff = 0;
            for (std::size_t i = 0; i < typed.size(); ++i)
            {
                diff |= static_cast<unsigned char>(typed[i] ^ active[i]);
            }
            return diff == 0;
        }

        // The 429 every rate limit answers with: the browser error shape plus
        // Retry-After (whole seconds).
        void write_too_many(httplib::Response& res, std::string_view code, std::string_view message, std::chrono::seconds retry_after)
        {
            res.set_header("Retry-After", std::to_string(retry_after.count()));
            write_device_error(res, 429, code, message);
        }

        // A label is shown on the desktop list and written to server.log:
        // one line, bounded.
        [[nodiscard]] std::string clean_label(std::string_view raw)
        {
            std::string out;
            for (const char c : raw)
            {
                out.push_back((c == '\r' || c == '\n' || c == '\t') ? ' ' : c);
            }
            const auto first = out.find_first_not_of(' ');
            if (first == std::string::npos)
            {
                return {};
            }
            out = out.substr(first, out.find_last_not_of(' ') - first + 1);
            return out;
        }
        constexpr std::size_t kMaxDeviceLabelBytes = 80;

        // The phone page's normalizeCode (web/m/auth.js): drop spaces and
        // '-', upper-case.
        [[nodiscard]] std::string normalize_code(std::string_view raw)
        {
            std::string out;
            for (const char c : raw)
            {
                if (c == ' ' || c == '-' || c == '\t')
                {
                    continue;
                }
                out.push_back(static_cast<char>((c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c));
            }
            return out;
        }

        // kPairingCodeLength characters of kPairingCodeAlphabet from
        // std::random_device, rejection-sampled (no modulo bias).
        [[nodiscard]] std::string generate_pairing_code()
        {
            std::random_device rd;
            const auto alphabet_size = static_cast<unsigned>(kPairingCodeAlphabet.size());
            const unsigned limit = (256u / alphabet_size) * alphabet_size;
            std::string code;
            while (code.size() < kPairingCodeLength)
            {
                const unsigned byte = rd() & 0xFFu;
                if (byte < limit)
                {
                    code.push_back(kPairingCodeAlphabet[byte % alphabet_size]);
                }
            }
            return code;
        }

        // KAARNE_TEST_DEVICE_PAIRING_CODE_TTL_MS: a test-only override of the
        // 5-minute code lifetime, read fresh each time (the KAARNE_TEST_*
        // knob convention of ApiRoutes.cpp). Unset in production.
        [[nodiscard]] std::chrono::milliseconds pairing_code_lifetime()
        {
            if (const auto raw = kaarne::brand_env("TEST_DEVICE_PAIRING_CODE_TTL_MS"); raw && !raw->empty())
            {
                try
                {
                    return std::chrono::milliseconds(std::stoll(*raw));
                }
                catch (const std::exception&)
                {
                }
            }
            return std::chrono::seconds(kPairingCodeLifetimeSeconds);
        }

        [[nodiscard]] std::string utc_iso_after(std::chrono::milliseconds delta)
        {
            const auto at = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now() + delta);
            return std::format("{:%Y-%m-%dT%H:%M:%SZ}", at);
        }

        [[nodiscard]] const Storage::PrincipalRecord* find_principal(
            const std::vector<Storage::PrincipalRecord>& principals, std::int64_t principal_id)
        {
            const auto it = std::ranges::find_if(principals, [&](const auto& record) { return record.principal_id == principal_id; });
            return it == principals.end() ? nullptr : &*it;
        }

        [[nodiscard]] nlohmann::json device_row_json(
            const Storage::DeviceTokenRecord& device, const std::vector<Storage::PrincipalRecord>& principals)
        {
            const auto* owner = find_principal(principals, device.principal_id);
            const auto* paired_by = find_principal(principals, device.paired_by_principal_id);
            nlohmann::json principal = nullptr;
            if (owner != nullptr)
            {
                principal = nlohmann::json{
                    {"slug", owner->slug},
                    {"label", owner->label.empty() ? owner->slug : owner->label},
                    {"isAdmin", owner->is_admin},
                };
            }
            return nlohmann::json{
                {"deviceId", device.device_id},
                {"label", device.label},
                {"principal", principal},
                {"pairedBy", paired_by != nullptr ? nlohmann::json(paired_by->slug) : nlohmann::json(nullptr)},
                {"createdAt", iso_or_null(device.created_at)},
                {"expiresAt", iso_or_null(device.expires_at)},
                {"lastUsedAt", iso_or_null(device.last_used_at)},
                {"lastRemoteAddr", device.last_remote_addr.empty() ? nlohmann::json(nullptr) : nlohmann::json(device.last_remote_addr)},
                {"revokedAt", iso_or_null(device.revoked_at)},
            };
        }

        // The plan document's file row: the path as written, or with the
        // vault folder's leading "Kaarne/" stripped (the vault repo's rows
        // are relative to that folder). The same rule as ApiRoutes.cpp's
        // plan_doc_json, duplicated because that helper is file-local there.
        struct PlanDocFile
        {
            std::int64_t repo_id{};
            std::string path;
        };
        [[nodiscard]] std::optional<PlanDocFile> resolve_plan_doc_file(Storage::Database& db, const std::string& doc_path)
        {
            std::string stripped = doc_path;
            if (constexpr std::string_view kVaultPrefix = "Kaarne/"; stripped.starts_with(kVaultPrefix))
            {
                stripped = stripped.substr(kVaultPrefix.size());
            }
            // The lookup lives in RepoStore.
            auto found = Storage::find_file_repo_path_by_either_path(db, doc_path, stripped);
            if (!found)
            {
                return std::nullopt;
            }
            return PlanDocFile{.repo_id = found->repo_id, .path = std::move(found->path)};
        }
        constexpr std::int64_t kMaxPlanDocBytes = 2 * 1024 * 1024;
    } // namespace

    // ------------------------------------------------------------------
    // Server helpers the /api wrappers call
    // ------------------------------------------------------------------
    void Server::record_device_use(const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req)
    {
        if (!principal.device)
        {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        {
            const std::lock_guard<std::mutex> lock(device_channel_->mutex);
            auto& last = device_channel_->last_touch[principal.device->device_id];
            if (last.time_since_epoch().count() != 0 && now - last < Storage::kDeviceTouchInterval)
            {
                return;
            }
            last = now;
        }
        // Fire-and-forget through the WriteQueue (never a direct write under
        // dispatch_mutex_, never a wait on the request path). The store
        // throttles again by its own clock, so a lost race is harmless.
        write_queue().post(
            [device_id = principal.device->device_id, remote = req.remote_addr](Storage::Database& db) {
                return Storage::touch_device_token(db, device_id, remote);
            },
            [](const Error&) {});
    }

    bool Server::refuse_device_token_on_runner_route(const httplib::Request& req, httplib::Response& res)
    {
        const std::string auth_header = req.get_header_value("Authorization");
        constexpr std::string_view kBearer = "Bearer ";
        if (!auth_header.starts_with(kBearer) || auth_header.size() == kBearer.size())
        {
            return false;
        }
        const std::string token = auth_header.substr(kBearer.size());
        auto device = [&] {
            const ScopedMutexHoldTimer db_lock(*dispatch_mutex_, "HTTP device-on-runner-route " + req.path, dispatch_holder_.get());
            return Storage::authenticate_device_token(db(), token);
        }();
        if (!device || !*device)
        {
            return false;
        }
        log_api_denied(&db(), req, "device-scope", "device:" + (*device)->device_id);
        res.headers.erase("WWW-Authenticate");
        write_device_error(res, 403, "device_scope", "This route is not available to a paired device.");
        return true;
    }

    // ------------------------------------------------------------------
    // LAN scope, lockouts, per-device budget
    // ------------------------------------------------------------------
    void Server::set_lan_scope(LanScope scope)
    {
        lan_scope_override_ = scope;
    }

    void Server::set_peer_address_for_test(std::string address)
    {
        const std::lock_guard<std::mutex> lock(device_channel_->seam_mutex);
        device_channel_->peer_override = std::move(address);
    }

    std::size_t Server::http_denied_keys_for_test()
    {
        return http_denied_key_count(&db());
    }

    void Server::set_device_clock_for_test(std::function<std::chrono::steady_clock::time_point()> clock)
    {
        const std::lock_guard<std::mutex> lock(device_channel_->seam_mutex);
        device_channel_->clock = std::move(clock);
    }

    std::string Server::peer_address(const httplib::Request& req) const
    {
        const std::lock_guard<std::mutex> lock(device_channel_->seam_mutex);
        return device_channel_->peer_override.empty() ? req.remote_addr : device_channel_->peer_override;
    }

    std::chrono::steady_clock::time_point Server::device_clock_now() const
    {
        std::function<std::chrono::steady_clock::time_point()> clock;
        {
            const std::lock_guard<std::mutex> lock(device_channel_->seam_mutex);
            clock = device_channel_->clock;
        }
        return clock ? clock() : std::chrono::steady_clock::now();
    }

    void Server::refuse_lan_scope(const httplib::Request& req, httplib::Response& res, std::string_view who)
    {
        // log_http_denied's own throttle (first hit, every 100th, a
        // per-minute summary) keeps a network scan from flooding server.log
        // -- because the key is the FIXED route class (lan_route_class),
        // never the peer-chosen path: N distinct paths in one class are one
        // key, one first-hit line (not one line and one map entry per
        // distinct path).
        log_api_denied(&db(), req, "lan-scope", who, lan_route_class(req.path));
        res.headers.erase("WWW-Authenticate");
        write_device_error(res, 403, "lan_scope", "This address is not available from the local network (KAARNE_LAN_SCOPE=mobile).");
    }

    bool Server::refuse_token_lockout(httplib::Response& res, const std::string& peer, bool api_shape)
    {
        const auto remaining = device_channel_->limits.token_lockout_remaining(peer, device_clock_now());
        if (!remaining)
        {
            return false;
        }
        if (api_shape)
        {
            write_too_many(res, "locked_out", "Too many invalid tokens from this address; try again later.", *remaining);
        }
        else
        {
            res.status = 429;
            res.set_header("Retry-After", std::to_string(remaining->count()));
            res.set_content(nlohmann::json{{"error", "too many invalid tokens from this address; try again later"}}.dump(), "application/json");
        }
        return true;
    }

    void Server::note_bad_token(const std::string& peer)
    {
        if (device_channel_->limits.note_bad_token(peer, device_clock_now()))
        {
            kaarne::append_server_log_line("device-lockout-started kind=token remote=" + peer + " failures=" + std::to_string(kBadTokensPerAddress)
                + " windowSeconds=" + std::to_string(kBadTokenWindow.count()) + " lockoutSeconds=" + std::to_string(kBadTokenLockout.count()));
        }
    }

    bool Server::admit_device_request(const Storage::AuthenticatedPrincipal& principal, httplib::Response& res)
    {
        if (!principal.device)
        {
            return true;
        }
        std::chrono::seconds retry_after{0};
        const auto budget = device_channel_->limits.admit_device_request(principal.device->device_id, device_clock_now(), retry_after);
        if (budget == DeviceChannelLimits::Budget::Allowed)
        {
            return true;
        }
        if (budget == DeviceChannelLimits::Budget::LimitedFirst)
        {
            kaarne::append_server_log_line("device-rate-limited device=" + principal.device->device_id + " member=" + principal.slug
                + " limit=" + std::to_string(kDeviceRequestsPerWindow) + "/" + std::to_string(kDeviceRequestWindow.count()) + "s");
        }
        write_too_many(res, "rate_limited", "Too many requests from this device; slow down.", retry_after);
        return false;
    }

    bool Server::refuse_busy_ask_ai(const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res)
    {
        if (!principal.device || req.method != "POST" || req.path != "/api/agent-sessions")
        {
            return false;
        }
        // KNOWN TOCTOU, deliberate: this
        // check and the launch handler that follows are NOT one critical
        // section -- the SELECT below and the registry snapshot release
        // their locks before the launch inserts its row, so two launches
        // from the same device racing each other (or a launch racing a
        // message that turns an idle chat busy) can both pass and leave two
        // working chats. The rule is a courtesy limit on one device's
        // casual use, not a security boundary (the per-device request
        // budget is the limit that bounds a phone's load), so
        // the race is accepted rather than holding dispatch_mutex_ across
        // a launch.
        //
        // This device's phone-launched sessions the database still calls
        // running. One SELECT under dispatch_mutex_, released before the
        // registry is asked (its own mutex; never the WriteQueue).
        std::vector<std::string> running;
        {
            const ScopedMutexHoldTimer db_lock(*dispatch_mutex_, "HTTP device ask-ai check " + req.path, dispatch_holder_.get());
            // The SELECT lives in AgentSessionStore.
            auto listed = Storage::list_running_sessions_for_device(db(), principal.device->device_id);
            if (!listed)
            {
                write_device_error(res, 500, "internal", "internal error while checking this device's Ask AI sessions");
                return true;
            }
            running = std::move(*listed);
        }
        if (running.empty() || !agent_session_registry_)
        {
            return false;
        }
        // Live and mid-turn = busy. Idle (waiting for the next message) or
        // no live process (ended, or lost across a daemon restart) = free.
        const auto live = agent_session_registry_->snapshot_live_sessions();
        for (const auto& session_id : running)
        {
            if (const auto it = live.find(session_id); it != live.end() && !it->second)
            {
                write_device_error(res, 409, "ask_ai_busy",
                    "This phone already has an Ask AI chat working. Wait for its answer, or end it, before starting another.");
                return true;
            }
        }
        return false;
    }

    // ------------------------------------------------------------------
    // Routes
    // ------------------------------------------------------------------
    void Server::register_device_routes(RouteRecorder& http)
    {
        // The /api wrapper for this file's authenticated routes: identical
        // to register_api_routes' `authed` (dispatch_mutex_ for the whole
        // handler, authenticate_api_bearer -- which also applies the
        // device allowlist -- then the device last-use touch).
        const auto device_authed = [this](auto body) {
            return [this, body](const httplib::Request& req, httplib::Response& res) {
                const ScopedMutexHoldTimer db_lock(*dispatch_mutex_, "HTTP " + req.path, dispatch_holder_.get());
                auto principal = authenticate_api_bearer(db(), req, res);
                if (!principal)
                {
                    return;
                }
                if (principal->device)
                {
                    record_device_use(*principal, req);
                }
                body(*principal, req, res);
            };
        };

        const auto require_admin = [this](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                                          httplib::Response& res) {
            if (!principal.is_admin)
            {
                log_api_denied(&db(), req, "role-denied", principal.slug);
                write_device_error(res, 403, "forbidden", "Administrator access required.");
                return false;
            }
            return true;
        };

        // POST /api/devices/pairings {principal: <slug>} -- admin, from the
        // machine kaarned runs on. The member the phone is FOR is required
        // (task body (c)): missing -> 400; unknown or revoked -> 404. A new
        // code replaces any active one (one at a time).
        http.Post(
            "/api/devices/pairings",
            device_authed([this, require_admin](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                              httplib::Response& res) {
                if (!require_admin(principal, req, res))
                {
                    return;
                }
                if (!kaarne::is_loopback_peer(peer_address(req)))
                {
                    log_api_denied(&db(), req, "non-loopback", principal.slug);
                    write_device_error(res, 403, "forbidden", "Pairing codes can only be created on the machine the kaarne daemon runs on.");
                    return;
                }
                auto body = parse_body(req, res);
                if (!body)
                {
                    return;
                }
                if (!body->contains("principal") || !body->at("principal").is_string() || body->at("principal").get<std::string>().empty())
                {
                    write_device_error(res, 400, "bad_request", "`principal` (the member the phone is for) is required.");
                    return;
                }
                const std::string member_slug = body->at("principal").get<std::string>();
                auto principals = Storage::list_principals(db());
                if (!principals)
                {
                    write_device_error(res, 500, "internal", principals.error().message);
                    return;
                }
                const auto member = std::ranges::find_if(*principals, [&](const auto& record) { return record.slug == member_slug; });
                if (member == principals->end() || !member->revoked_at.empty())
                {
                    write_device_error(res, 404, "not_found", "No such member.");
                    return;
                }

                const auto lifetime = pairing_code_lifetime();
                const std::string code = generate_pairing_code();
                {
                    const std::lock_guard<std::mutex> lock(device_channel_->mutex);
                    device_channel_->pending = DeviceChannelState::PendingCode{
                        .code = code,
                        .principal_id = member->principal_id,
                        .principal_slug = member->slug,
                        .paired_by_principal_id = principal.principal_id,
                        .paired_by_slug = principal.slug,
                        .expires_at = device_clock_now() + lifetime,
                    };
                }
                const std::string expires_at = utc_iso_after(lifetime);
                kaarne::append_server_log_line(
                    "device-pairing-code-created by=" + principal.slug + " for=" + member->slug + " expires=" + expires_at);
                res.set_content(
                    nlohmann::json{{"code", code}, {"expiresAt", expires_at}, {"principal", member->slug}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));

        // POST /api/devices/pair {code, label} -- NO auth (the phone has no
        // token yet; run_http's pre-request gate carves this one path out).
        // A wrong, expired or already-used code all answer the same 400
        // bad_code. The token belongs to the code's MEMBER; paired_by is the
        // admin who created the code.
        http.Post("/api/devices/pair", [this](const httplib::Request& req, httplib::Response& res) {
            // An address with
            // kPairingFailuresPerAddress wrong codes inside
            // kPairingFailureWindow is refused for kPairingLockout -- checked
            // first, before dispatch_mutex_ and before the code is compared,
            // so a locked-out guesser learns nothing and costs nothing.
            const std::string peer = peer_address(req);
            if (const auto locked = device_channel_->limits.pairing_lockout_remaining(peer, device_clock_now()))
            {
                write_too_many(res, "locked_out", "Too many wrong codes from this address; try again later.", *locked);
                return;
            }
            const ScopedMutexHoldTimer db_lock(*dispatch_mutex_, "HTTP " + req.path, dispatch_holder_.get());
            auto body = parse_body(req, res);
            if (!body)
            {
                return;
            }
            const std::string raw_code = body->contains("code") && body->at("code").is_string() ? body->at("code").get<std::string>() : "";
            const std::string label =
                clean_label(body->contains("label") && body->at("label").is_string() ? body->at("label").get<std::string>() : "");
            if (raw_code.empty() || label.empty())
            {
                write_device_error(res, 400, "bad_request", "A code and a device name are required.");
                return;
            }
            if (label.size() > kMaxDeviceLabelBytes)
            {
                write_device_error(res, 400, "bad_request", "The device name is too long.");
                return;
            }
            const std::string code = normalize_code(raw_code);

            std::optional<DeviceChannelState::PendingCode> matched;
            std::int64_t failures = 0;
            std::optional<std::string> cancelled_for; // the member whose code too many wrong guesses cancelled
            const auto now = device_clock_now();
            {
                const std::lock_guard<std::mutex> lock(device_channel_->mutex);
                auto& pending = device_channel_->pending;
                if (pending && now >= pending->expires_at)
                {
                    pending.reset(); // expired: gone, the same as never issued
                }
                if (pending && codes_equal(code, pending->code))
                {
                    matched = std::move(*pending);
                    pending.reset(); // single use, consumed before the write
                }
                else
                {
                    failures = pending ? ++pending->failures : ++device_channel_->failures_without_code;
                    // kPairingFailuresPerCode wrong codes from all
                    // addresses together while one code is active cancel it
                    // (a distributed guess); the admin makes a new one.
                    if (pending && pending->failures >= kPairingFailuresPerCode)
                    {
                        cancelled_for = pending->principal_slug;
                        pending.reset();
                    }
                }
            }
            if (!matched)
            {
                kaarne::append_server_log_line("device-pairing-failed remote=" + peer + " failures=" + std::to_string(failures));
                if (cancelled_for)
                {
                    kaarne::append_server_log_line("device-pairing-code-cancelled for=" + *cancelled_for
                        + " reason=too-many-wrong-codes failures=" + std::to_string(failures));
                }
                if (device_channel_->limits.note_pairing_failure(peer, now))
                {
                    kaarne::append_server_log_line("device-lockout-started kind=pairing remote=" + peer
                        + " failures=" + std::to_string(kPairingFailuresPerAddress) + " windowSeconds=" + std::to_string(kPairingFailureWindow.count())
                        + " lockoutSeconds=" + std::to_string(kPairingLockout.count()));
                }
                write_device_error(res, 400, "bad_code", "That code is wrong or has expired.");
                return;
            }

            auto principals = Storage::list_principals(db());
            if (!principals)
            {
                write_device_error(res, 500, "internal", principals.error().message);
                return;
            }
            const auto* member = find_principal(*principals, matched->principal_id);
            if (member == nullptr || !member->revoked_at.empty())
            {
                // The member was revoked between the code and its use.
                write_device_error(res, 400, "bad_code", "That code is wrong or has expired.");
                return;
            }
            if (!matched->repair_device_id.empty())
            {
                // Re-pair: the row was rotated when the code was made; hand out that
                // token for the SAME row (its label kept -- the phone's typed name is not applied). An
                // admin revoke, delete or another re-pair since then means the token no longer
                // authenticates: the same bad_code as any spent code.
                auto still = Storage::authenticate_device_token(db(), matched->repair_token);
                if (!still)
                {
                    write_device_error(res, 500, "internal", still.error().message);
                    return;
                }
                if (!*still || (*still)->device_id != matched->repair_device_id)
                {
                    write_device_error(res, 400, "bad_code", "That code is wrong or has expired.");
                    return;
                }
                kaarne::append_server_log_line("device-paired device=" + (*still)->device_id + " label=\"" + (*still)->label + "\" member="
                    + member->slug + " pairedBy=" + matched->paired_by_slug + " remote=" + peer + " repair=1");
                res.set_content(
                    nlohmann::json{
                        {"token", matched->repair_token},
                        {"device", {{"id", (*still)->device_id}, {"label", (*still)->label}, {"expiresAt", iso_or_null((*still)->expires_at)}}},
                        {"principal",
                         {{"slug", member->slug}, {"label", member->label.empty() ? member->slug : member->label}, {"isAdmin", member->is_admin}}},
                        {"repaired", true},
                    }
                        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                    "application/json");
                return;
            }
            auto created = [&] {
                const auto unlocked = unlock_dispatch_for_slow_io();
                return write_queue()
                    .submit([&](Storage::Database& db) {
                        return Storage::create_device_token(db, matched->principal_id, matched->paired_by_principal_id, label);
                    })
                    .get();
            }();
            if (!created)
            {
                write_device_error(res, 500, "internal", created.error().message);
                return;
            }
            kaarne::append_server_log_line("device-paired device=" + created->device_id + " label=\"" + label + "\" member="
                + member->slug + " pairedBy=" + matched->paired_by_slug + " remote=" + peer);
            res.set_content(
                nlohmann::json{
                    {"token", created->token},
                    {"device", {{"id", created->device_id}, {"label", label}, {"expiresAt", iso_or_null(created->expires_at)}}},
                    {"principal",
                     {{"slug", member->slug}, {"label", member->label.empty() ? member->slug : member->label}, {"isAdmin", member->is_admin}}},
                }
                    .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                "application/json");
        });

        // GET /api/devices -- admin: every device, revoked and expired ones
        // included (the desktop list shows them).
        http.Get(
            "/api/devices",
            device_authed([this, require_admin](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                              httplib::Response& res) {
                if (!require_admin(principal, req, res))
                {
                    return;
                }
                auto devices = Storage::list_device_tokens(db());
                auto principals = Storage::list_principals(db());
                if (!devices || !principals)
                {
                    write_device_error(res, 500, "internal", !devices ? devices.error().message : principals.error().message);
                    return;
                }
                nlohmann::json rows = nlohmann::json::array();
                for (const auto& device : *devices)
                {
                    rows.push_back(device_row_json(device, *principals));
                }
                res.set_content(nlohmann::json{{"devices", std::move(rows)}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));

        // POST /api/devices/:id/revoke -- admin. A revoked token answers 401
        // from its next request on.
        http.Post(
            "/api/devices/:id/revoke",
            device_authed([this, require_admin](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                              httplib::Response& res) {
                if (!require_admin(principal, req, res))
                {
                    return;
                }
                const std::string device_id = req.path_params.at("id");
                auto revoked = [&] {
                    const auto unlocked = unlock_dispatch_for_slow_io();
                    return write_queue().submit([&](Storage::Database& db) { return Storage::revoke_device_token(db, device_id); }).get();
                }();
                if (!revoked)
                {
                    write_device_error(res, 500, "internal", revoked.error().message);
                    return;
                }
                if (!*revoked)
                {
                    write_device_error(res, 404, "not_found", "No such device.");
                    return;
                }
                kaarne::append_server_log_line("device-revoked device=" + device_id + " by=" + principal.slug);
                res.set_content(nlohmann::json{{"deviceId", device_id}, {"revoked", true}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));

        // POST /api/devices/:id/repair -- admin, loopback peer (it mints a
        // pairing code, as /pairings does). The SAME row
        // gets a new token now -- device id, member and label kept,
        // created_at/expires_at reset, revoked_at cleared, paired_by = this
        // admin (the audit "who"; created_at the "when"; plus the
        // device-repaired log line) -- so the old token is refused from its
        // next request. The new token is handed out once, to whoever redeems
        // the returned code through POST /api/devices/pair (the QR or the
        // typed code, exactly as a fresh pairing). The code takes the ONE
        // pending slot: it replaces any active code, and a newer code
        // replaces it (the row then needs New code again).
        http.Post(
            "/api/devices/:id/repair",
            device_authed([this, require_admin](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                              httplib::Response& res) {
                if (!require_admin(principal, req, res))
                {
                    return;
                }
                if (!kaarne::is_loopback_peer(peer_address(req)))
                {
                    log_api_denied(&db(), req, "non-loopback", principal.slug);
                    write_device_error(res, 403, "forbidden", "Pairing codes can only be created on the machine the kaarne daemon runs on.");
                    return;
                }
                const std::string device_id = req.path_params.at("id");
                auto devices = Storage::list_device_tokens(db());
                auto principals = Storage::list_principals(db());
                if (!devices || !principals)
                {
                    write_device_error(res, 500, "internal", !devices ? devices.error().message : principals.error().message);
                    return;
                }
                const auto device = std::ranges::find_if(*devices, [&](const auto& d) { return d.device_id == device_id; });
                if (device == devices->end())
                {
                    write_device_error(res, 404, "not_found", "No such device.");
                    return;
                }
                const auto* member = find_principal(*principals, device->principal_id);
                if (member == nullptr || !member->revoked_at.empty())
                {
                    write_device_error(res, 409, "member_revoked", "This device's member is revoked; it cannot be paired again.");
                    return;
                }
                const std::string label = device->label;
                auto rotated = [&] {
                    const auto unlocked = unlock_dispatch_for_slow_io();
                    return write_queue()
                        .submit([&](Storage::Database& db) { return Storage::rotate_device_token(db, device_id, principal.principal_id); })
                        .get();
                }();
                if (!rotated)
                {
                    write_device_error(res, 500, "internal", rotated.error().message);
                    return;
                }
                if (!*rotated)
                {
                    write_device_error(res, 404, "not_found", "No such device."); // deleted while we waited for the writer
                    return;
                }

                const auto lifetime = pairing_code_lifetime();
                const std::string code = generate_pairing_code();
                {
                    const std::lock_guard<std::mutex> lock(device_channel_->mutex);
                    device_channel_->pending = DeviceChannelState::PendingCode{
                        .code = code,
                        .principal_id = member->principal_id,
                        .principal_slug = member->slug,
                        .paired_by_principal_id = principal.principal_id,
                        .paired_by_slug = principal.slug,
                        .expires_at = device_clock_now() + lifetime,
                        .repair_device_id = device_id,
                        .repair_token = (*rotated)->token,
                    };
                }
                const std::string expires_at = utc_iso_after(lifetime);
                kaarne::append_server_log_line("device-repaired device=" + device_id + " label=\"" + label + "\" member=" + member->slug
                    + " by=" + principal.slug + " codeExpires=" + expires_at + " (old token refused)");
                res.set_content(
                    nlohmann::json{
                        {"code", code},
                        {"expiresAt", expires_at},
                        {"principal", member->slug},
                        {"deviceId", device_id},
                        {"label", label},
                    }
                        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                    "application/json");
            }));

        // DELETE /api/devices/:id -- admin. Removes a
        // REVOKED or EXPIRED row for good; an active device is 409
        // device_active (revoke it first). Nothing references device_token
        // by foreign key: agent_session.launched_device_id and
        // mailbox.author_device_id keep the bare id string.
        http.Delete(
            "/api/devices/:id",
            device_authed([this, require_admin](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                              httplib::Response& res) {
                if (!require_admin(principal, req, res))
                {
                    return;
                }
                const std::string device_id = req.path_params.at("id");
                // The label and member for the log line, read before the row goes.
                std::string label;
                std::string member_slug;
                if (auto devices = Storage::list_device_tokens(db()); devices)
                {
                    if (const auto it = std::ranges::find_if(*devices, [&](const auto& d) { return d.device_id == device_id; }); it != devices->end())
                    {
                        label = it->label;
                        if (auto principals = Storage::list_principals(db()); principals)
                        {
                            if (const auto* owner = find_principal(*principals, it->principal_id); owner != nullptr)
                            {
                                member_slug = owner->slug;
                            }
                        }
                    }
                }
                auto deleted = [&] {
                    const auto unlocked = unlock_dispatch_for_slow_io();
                    return write_queue().submit([&](Storage::Database& db) { return Storage::delete_device_token(db, device_id); }).get();
                }();
                if (!deleted)
                {
                    write_device_error(res, 500, "internal", deleted.error().message);
                    return;
                }
                if (*deleted == Storage::DeleteDeviceResult::NotFound)
                {
                    write_device_error(res, 404, "not_found", "No such device.");
                    return;
                }
                if (*deleted == Storage::DeleteDeviceResult::Active)
                {
                    write_device_error(res, 409, "device_active", "This device is still active. Revoke it before deleting it.");
                    return;
                }
                {
                    const std::lock_guard<std::mutex> lock(device_channel_->mutex);
                    device_channel_->last_touch.erase(device_id);
                }
                kaarne::append_server_log_line("device-deleted device=" + device_id + " label=\"" + label + "\" member=" + member_slug
                    + " by=" + principal.slug);
                res.set_content(nlohmann::json{{"deviceId", device_id}, {"deleted", true}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));

        // GET /api/devices/self -- the calling phone's own row.
        http.Get(
            "/api/devices/self",
            device_authed([this](const Storage::AuthenticatedPrincipal& principal, const httplib::Request&, httplib::Response& res) {
                if (!principal.device)
                {
                    write_device_error(res, 400, "not_a_device", "This route answers a paired device's own token only.");
                    return;
                }
                auto devices = Storage::list_device_tokens(db(), principal.principal_id);
                auto principals = Storage::list_principals(db());
                if (!devices || !principals)
                {
                    write_device_error(res, 500, "internal", !devices ? devices.error().message : principals.error().message);
                    return;
                }
                const auto self = std::ranges::find_if(*devices, [&](const auto& d) { return d.device_id == principal.device->device_id; });
                if (self == devices->end())
                {
                    write_device_error(res, 404, "not_found", "No such device.");
                    return;
                }
                res.set_content(device_row_json(*self, *principals).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));

        // POST /api/devices/self/forget -- the phone revokes its own token
        // (the page's "forget this phone").
        http.Post(
            "/api/devices/self/forget",
            device_authed([this](const Storage::AuthenticatedPrincipal& principal, const httplib::Request&, httplib::Response& res) {
                if (!principal.device)
                {
                    write_device_error(res, 400, "not_a_device", "This route answers a paired device's own token only.");
                    return;
                }
                const std::string device_id = principal.device->device_id;
                auto revoked = [&] {
                    const auto unlocked = unlock_dispatch_for_slow_io();
                    return write_queue().submit([&](Storage::Database& db) { return Storage::revoke_device_token(db, device_id); }).get();
                }();
                if (!revoked)
                {
                    write_device_error(res, 500, "internal", revoked.error().message);
                    return;
                }
                kaarne::append_server_log_line("device-revoked device=" + device_id + " by=" + principal.slug + " (forgotten by the device)");
                res.set_content(nlohmann::json{{"forgotten", true}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));

        // GET /api/work/plans/:id/doc -- the plan document's text only; the
        // server resolves doc_path among indexed files. Visibility as GET
        // /api/work/plans/:id: a principal token sees every plan (today's
        // rule); a non-admin member's device only plans of the member's
        // workspaces, anything else 404.
        http.Get(
            "/api/work/plans/:id/doc",
            device_authed([this](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req, httplib::Response& res) {
                auto detail = Storage::get_plan(db(), req.path_params.at("id"));
                if (!detail)
                {
                    write_device_error(res, 500, "internal", detail.error().message);
                    return;
                }
                if (!*detail)
                {
                    write_device_error(res, 404, "not_found", "No such plan.");
                    return;
                }
                const auto& plan = (*detail)->plan;
                if (principal.device && !principal.is_admin)
                {
                    auto memberships = Storage::workspaces_for_principal(db(), principal.principal_id);
                    if (!memberships)
                    {
                        write_device_error(res, 500, "internal", memberships.error().message);
                        return;
                    }
                    bool member_of_plan_workspace = false;
                    for (const auto& membership : *memberships)
                    {
                        auto id = Storage::find_workspace_id(db(), membership.slug);
                        if (id && id->has_value() && **id == plan.workspace_id)
                        {
                            member_of_plan_workspace = true;
                            break;
                        }
                    }
                    if (!member_of_plan_workspace)
                    {
                        write_device_error(res, 404, "not_found", "No such plan.");
                        return;
                    }
                }
                if (plan.doc_path.empty())
                {
                    write_device_error(res, 404, "no_doc", "This plan has no document.");
                    return;
                }
                const auto file = resolve_plan_doc_file(db(), plan.doc_path);
                if (!file)
                {
                    write_device_error(res, 404, "no_doc", "The plan's document is not indexed on this server.");
                    return;
                }
                auto content = Storage::read_file_content(db(), file->repo_id, file->path);
                if (!content)
                {
                    write_device_error(res, 500, "internal", content.error().message);
                    return;
                }
                if (!*content || !(*content)->content_stored)
                {
                    write_device_error(res, 404, "no_doc", "The plan's document is not indexed on this server.");
                    return;
                }
                if ((*content)->byte_len > kMaxPlanDocBytes)
                {
                    write_device_error(res, 413, "too_large", "The plan's document exceeds the 2 MB limit.");
                    return;
                }
                res.set_content(
                    nlohmann::json{
                        {"planId", plan.plan_id},
                        {"docPath", plan.doc_path},
                        {"path", file->path},
                        {"text", (*content)->content},
                    }
                        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                    "application/json");
            }));

        // GET /m -> /m.html: the short address the user types on the phone.
        // Outside /api, so no auth gate applies (the page itself is static).
        http.Get("/m", [](const httplib::Request&, httplib::Response& res) { res.set_redirect("/m.html", 302); });
    }
} // namespace kaarne::Mcp
