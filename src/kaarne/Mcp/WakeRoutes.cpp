// SPDX-License-Identifier: AGPL-3.0-or-later
// The dashboard's two routes over the wake_event queue (WakeEventStore):
//
//   GET  /api/agent-sessions/:id/wake-log   the wake log of one session, newest
//                                           first: kind, subject, created,
//                                           delivered, form (resume|successor)
//   POST /api/agent-sessions/:id/wake       the Wake button: records a `poke`
//                                           wake_event for a SLEEPING session
//                                           (the wake scheduler does the rest)
//
// Auth: a bearer principal; an admin reaches every session,
// a member only a session of a workspace visible to them
// (Storage::workspace_visible_to). A session the caller may not see reads as
// absent (404), the same answer as an unknown id. A device token is not on
// the device allowlist (DeviceRoutes.hpp) and is refused before this code.
//
// `form` is not stored per event: the scheduler picks resume or successor at
// wake time. For a delivered row it is derived: "successor" when the session
// was rotated into a successor (a successor wake rotates it), else "resume";
// an undelivered row has none yet (null).

#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/WakeEventStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace kaarne::Mcp
{
    namespace
    {
        void write_wake_error(httplib::Response& res, int status, std::string_view code, std::string_view message)
        {
            res.status = status;
            res.set_content(nlohmann::json{{"error", {{"code", code}, {"message", message}}}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
        }

        // "YYYY-MM-DD HH:MM:SS" (stored, UTC) -> "YYYY-MM-DDTHH:MM:SSZ"; empty -> null.
        [[nodiscard]] nlohmann::json wake_iso_or_null(std::string stored)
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

        constexpr std::size_t kWakeLogLimit = 100;
    } // namespace

    void Server::register_wake_routes(RouteRecorder& http)
    {
        // Same wrapper as DeviceRoutes.cpp's device_authed / ApiRoutes.cpp's authed.
        const auto wake_authed = [this](auto body) {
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

        // The session, when the caller may see it; otherwise the response is written (404/500) and nullopt returned.
        const auto visible_session = [this](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                                         httplib::Response& res) -> std::optional<Storage::AgentSessionRow> {
            auto row = Storage::get_agent_session(db(), req.path_params.at("id"));
            if (!row)
            {
                write_wake_error(res, 500, "internal", row.error().message);
                return std::nullopt;
            }
            bool visible = row->has_value();
            if (visible && !principal.is_admin)
            {
                auto member = Storage::workspace_visible_to(db(), (*row)->workspace_id, principal.principal_id);
                if (!member)
                {
                    write_wake_error(res, 500, "internal", member.error().message);
                    return std::nullopt;
                }
                visible = *member;
            }
            if (!visible)
            {
                write_wake_error(res, 404, "not_found", "No such agent session.");
                return std::nullopt;
            }
            return **row;
        };

        http.Get(
            "/api/agent-sessions/:id/wake-log",
            wake_authed([this, visible_session](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                            httplib::Response& res) {
                const auto session = visible_session(principal, req, res);
                if (!session)
                {
                    return;
                }
                auto events = Storage::list_wake_event_log(db(), Storage::WakeTarget::session(session->session_id), kWakeLogLimit);
                if (!events)
                {
                    write_wake_error(res, 500, "internal", events.error().message);
                    return;
                }
                const std::string ids[] = {session->session_id};
                auto successors = Storage::list_rotation_successor_links(db(), ids);
                if (!successors)
                {
                    write_wake_error(res, 500, "internal", successors.error().message);
                    return;
                }
                const std::string delivered_form = successors->empty() ? "resume" : "successor";
                nlohmann::json rows = nlohmann::json::array();
                for (const auto& event : *events)
                {
                    rows.push_back(nlohmann::json{
                        {"eventId", event.event_id},
                        {"kind", event.kind},
                        {"subject", event.subject_id},
                        {"payload", event.payload},
                        {"repeatCount", event.repeat_count},
                        {"created", wake_iso_or_null(event.created_at)},
                        {"updated", wake_iso_or_null(event.updated_at)},
                        {"delivered", wake_iso_or_null(event.delivered_at.value_or(""))},
                        {"attempts", event.attempts},
                        {"refusalReason", event.refusal_reason ? nlohmann::json(*event.refusal_reason) : nlohmann::json(nullptr)},
                        {"refusalDetail", event.refusal_detail ? nlohmann::json(*event.refusal_detail) : nlohmann::json(nullptr)},
                        {"form", event.delivered_at ? nlohmann::json(delivered_form) : nlohmann::json(nullptr)},
                    });
                }
                res.set_content(nlohmann::json{{"sessionId", session->session_id}, {"status", session->status}, {"events", std::move(rows)}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));

        http.Post(
            "/api/agent-sessions/:id/wake",
            wake_authed([this, visible_session](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                            httplib::Response& res) {
                const auto session = visible_session(principal, req, res);
                if (!session)
                {
                    return;
                }
                // A poke spends a wake: an admin, or a member who can write in the session's own workspace.
                if (!principal.is_admin)
                {
                    auto role = Storage::membership_role(db(), session->workspace_id, principal.principal_id);
                    if (!role)
                    {
                        write_wake_error(res, 500, "internal", role.error().message);
                        return;
                    }
                    if (!role->has_value() || **role < Storage::Role::Contributor)
                    {
                        write_wake_error(res, 403, "forbidden", "Waking a session needs Contributor access to its workspace.");
                        return;
                    }
                }
                if (session->status != "sleeping")
                {
                    write_wake_error(res, 409, "not_sleeping", "Only a sleeping session can be woken; this one is " + session->status + ".");
                    return;
                }
                // Subject = who poked: a second poke by the same member folds into the undelivered one.
                const std::string subject = "poke:" + principal.slug;
                const std::string payload = "poked by " + principal.slug;
                auto recorded = [&] {
                    const auto unlocked = unlock_dispatch_for_slow_io();
                    return write_queue()
                        .submit([&](Storage::Database& db) {
                            return Storage::record_wake_event(db, "poke", Storage::WakeTarget::session(session->session_id), subject, payload);
                        })
                        .get();
                }();
                if (!recorded)
                {
                    write_wake_error(res, recorded.error().code == Storage::kWakeEventRefusedCode ? 400 : 500, "internal", recorded.error().message);
                    return;
                }
                res.status = 202;
                res.set_content(nlohmann::json{{"sessionId", session->session_id}, {"eventId", recorded->event_id}, {"created", recorded->created}, {"kind", "poke"}, {"subject", subject}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
            }));
    }
} // namespace kaarne::Mcp
