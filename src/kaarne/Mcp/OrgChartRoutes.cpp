// SPDX-License-Identifier: AGPL-3.0-or-later
// The org chart routes. The route table, the auth rules and the wire shapes are
// in OrgChartRoutes.hpp; the chart rules (strict parse, invariants, revisions,
// the default pick) are Storage/OrgChartStore's, not repeated here.

#include "kaarne/Mcp/OrgChartRoutes.hpp"

#include "kaarne/Mcp/Error.hpp" // The assign route maps the refusal codes
#include "kaarne/Mcp/LaunchPreflight.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Storage/OrgChartStore.hpp"
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kaarne::Mcp
{
    namespace
    {
        [[nodiscard]] nlohmann::json org_usage_json(const Storage::OrgNodeUsage& usage)
        {
            return nlohmann::json{{"input", usage.input}, {"cacheCreation", usage.cache_creation}, {"cacheRead", usage.cache_read}, {"output", usage.output}};
        }

        // per node, who holds it now and what it has spent today (raw tiers).
        // A budget of `per: session` also lists each session.
        //
        // The counts are the launch gate's. A live session of
        // `workspace_id` with no chart binding counts on the node the gate counts it on: the gate's own
        // predicate (unbound_counted_on) over `placement`, the chart's NEWEST revision, which is the one
        // the gate reads whatever revision `chart` is. `sessions` names who is counted, bound rows first,
        // each group oldest first. `placement` nullptr = the newest revision cannot be read: the gate
        // checks nothing then, and only bound rows are counted here. `proven_dead` are the running rows
        // the gate's own probe (proven_dead_running_session_ids) found gone: as in a launch, they hold no
        // slot, so they are neither counted nor listed.
        //
        // Reads, N nodes: per node the two count statements (reservations, bound rows) and the bound
        // list; ONE scan of the workspace's unbound live rows for the whole request (the store shows
        // them to the predicate of the first node's count, which keeps them and answers no; each node
        // then asks the gate's predicate about that list in memory); plus the day's usage, as before.
        [[nodiscard]] std::expected<nlohmann::json, Error> org_chart_live_json(Storage::Database& db, std::int64_t workspace_id, std::int64_t chart_id,
            const Storage::OrgChart& chart, const Storage::OrgChart* placement, const std::vector<std::string>& proven_dead, std::int64_t now_unix)
        {
            const std::string day = Storage::org_usage_day(now_unix);
            std::vector<Storage::OrgUnboundSession> unbound_live; // oldest first, the store's order
            bool unbound_read = placement == nullptr;             // nothing to place: never read
            nlohmann::json nodes = nlohmann::json::array();
            for (const auto& node : chart.nodes)
            {
                Storage::OrgNodeSlotRequest request{.chart_id = chart_id, .node = node.id, .excluded_session_ids = proven_dead};
                if (!unbound_read)
                {
                    unbound_read = true;
                    request.workspace_id = workspace_id;
                    request.counts_unbound_here = [&unbound_live](const Storage::OrgUnboundSession& unbound) {
                        unbound_live.push_back(unbound);
                        return false; // collected, not counted by the store: `counts` below is this node's bound rows
                    };
                }
                auto counts = Storage::count_org_node_sessions(db, request);
                if (!counts)
                {
                    return std::unexpected(counts.error());
                }
                // The store's own sum for a row its predicate says yes to (AgentSessionStore.cpp):
                // one more live, one more unbound, one more sleeping when it sleeps.
                std::vector<std::string> unbound_ids;
                if (placement != nullptr)
                {
                    const auto counted_here = unbound_counted_on(*placement, node.id);
                    for (const auto& unbound : unbound_live)
                    {
                        if (!counted_here(unbound))
                        {
                            continue;
                        }
                        ++counts->live;
                        ++counts->unbound;
                        if (unbound.sleeping)
                        {
                            ++counts->sleeping;
                        }
                        unbound_ids.push_back(unbound.session_id);
                    }
                }
                auto bound_ids = Storage::list_live_org_node_sessions(db, chart_id, node.id);
                if (!bound_ids)
                {
                    return std::unexpected(bound_ids.error());
                }
                auto used = Storage::org_node_usage_for_day(db, chart_id, node.id, day);
                if (!used)
                {
                    return std::unexpected(used.error());
                }
                nlohmann::json holders = nlohmann::json::array();
                for (const auto& session_id : *bound_ids)
                {
                    if (std::find(proven_dead.begin(), proven_dead.end(), session_id) != proven_dead.end())
                    {
                        continue;
                    }
                    holders.push_back(nlohmann::json{{"sessionId", session_id}, {"bound", true}});
                }
                for (const auto& session_id : unbound_ids)
                {
                    holders.push_back(nlohmann::json{{"sessionId", session_id}, {"bound", false}});
                }
                nlohmann::json entry{{"node", node.id}, {"live", counts->live}, {"sleeping", counts->sleeping}, {"launching", counts->launching},
                    {"unbound", counts->unbound}, {"sessions", std::move(holders)}, {"usedToday", org_usage_json(used->total)}, {"budget", nullptr}};
                if (node.budget)
                {
                    const auto crossings = Storage::org_budget_crossings(node, *used);
                    entry["budget"] = nlohmann::json{{"per", node.budget->per}, {"overWarnAt", crossings.warn}, {"overRefuseAt", crossings.refuse}};
                    if (node.budget->per == "session")
                    {
                        nlohmann::json sessions = nlohmann::json::array();
                        for (const auto& session : used->sessions)
                        {
                            sessions.push_back(nlohmann::json{{"sessionId", session.session_id}, {"usedToday", org_usage_json(session.usage)}});
                        }
                        entry["budget"]["sessions"] = std::move(sessions);
                    }
                }
                nodes.push_back(std::move(entry));
            }
            return nlohmann::json{{"day", day}, {"nodes", std::move(nodes)}};
        }
    } // namespace

    nlohmann::json org_chart_row_json(const Storage::OrgChartRow& row)
    {
        return nlohmann::json{
            {"chartId", row.chart_id}, // the numeric id a session row's orgChartId names
            {"name", row.name},
            {"kind", row.kind},
            {"enforcement", row.enforcement},
            {"workspaceDefault", row.workspace_default},
            {"latestRevision", row.latest_revision},
            {"revisions", row.revision_count},
            {"sha256", row.latest_sha256},
            {"createdBy", row.created_by ? nlohmann::json(*row.created_by) : nlohmann::json(nullptr)},
            {"createdAt", row.created_at},
            {"updatedAt", row.latest_created_at},
        };
    }

    nlohmann::json org_chart_row_json(const Storage::OrgChartRow& row, std::string_view unreadable_reason)
    {
        // `readable` false: the newest revision is refused by this binary, so the chart governs nothing
        // whatever its enforcement says; `unreadableReason` is the refusal text. The dashboard shows both.
        nlohmann::json out = org_chart_row_json(row);
        out["readable"] = unreadable_reason.empty();
        out["unreadableReason"] = unreadable_reason.empty() ? nlohmann::json(nullptr) : nlohmann::json(std::string(unreadable_reason));
        return out;
    }

    nlohmann::json org_chart_revision_json(const Storage::OrgChartRevisionRow& row, bool with_size)
    {
        nlohmann::json out{
            {"name", row.name},
            {"revision", row.revision},
            {"sha256", row.sha256},
            {"authorId", row.author_id ? nlohmann::json(*row.author_id) : nlohmann::json(nullptr)},
            {"createdAt", row.created_at},
            {"note", row.note.empty() ? nlohmann::json(nullptr) : nlohmann::json(row.note)},
        };
        if (with_size)
        {
            out["bytes"] = row.raw.size();
        }
        return out;
    }

    std::vector<std::string> org_chart_problem_lines(std::string_view message)
    {
        std::vector<std::string> lines;
        bool headline = true;
        while (!message.empty())
        {
            const auto end = message.find('\n');
            std::string_view line = message.substr(0, end);
            message = end == std::string_view::npos ? std::string_view{} : message.substr(end + 1);
            if (headline)
            {
                headline = false;
                continue;
            }
            const auto first = line.find_first_not_of(' ');
            if (first != std::string_view::npos)
            {
                lines.emplace_back(line.substr(first));
            }
        }
        return lines;
    }

    namespace
    {
        void write_chart_error(httplib::Response& res, int status, std::string_view code, std::string_view message)
        {
            res.status = status;
            res.set_content(nlohmann::json{{"error", {{"code", code}, {"message", message}}}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                "application/json");
        }

        void write_chart_json(httplib::Response& res, const nlohmann::json& body, int status = 200)
        {
            res.status = status;
            res.set_content(body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
        }

        // A refused chart: 400 with the headline as the message and every problem line listed.
        void write_chart_refusal(httplib::Response& res, const Error& error)
        {
            res.status = 400;
            res.set_content(nlohmann::json{{"error",
                                {{"code", "invalid_org_chart"}, {"message", error.message}, {"problems", org_chart_problem_lines(error.message)}}}}
                                .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                "application/json");
        }

        // ?revision=N: nullopt = absent. A present but non-positive-integer value sets `bad`.
        [[nodiscard]] std::optional<std::int64_t> revision_param(const httplib::Request& req, bool& bad)
        {
            bad = false;
            if (!req.has_param("revision"))
            {
                return std::nullopt;
            }
            const std::string text = req.get_param_value("revision");
            const bool numeric = !text.empty() && text.size() <= 6 &&
                std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
            if (!numeric || std::stoll(text) < 1)
            {
                bad = true;
                return std::nullopt;
            }
            return std::stoll(text);
        }
    } // namespace

    void Server::register_org_chart_routes(RouteRecorder& http)
    {
        // Same wrapper as WakeRoutes.cpp's wake_authed / DeviceRoutes.cpp's device_authed.
        const auto chart_authed = [this](auto body) {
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

        // The workspace id of :slug when the caller can see it (404 otherwise, the same answer as an unknown
        // slug); with `floor` the caller must also hold at least that role there (an admin passes) -- 403.
        // `admin_reads_all`: the three GETs pass true, so an instance admin who is
        // not a member reads every workspace's charts; the dry-run validate POST keeps the membership gate.
        const auto chart_workspace = [this](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                                         httplib::Response& res, std::optional<Storage::Role> floor,
                                         std::string_view action, bool admin_reads_all = false) -> std::optional<std::int64_t> {
            auto workspace_id = Storage::find_workspace_id(db(), req.path_params.at("slug"));
            if (!workspace_id)
            {
                write_chart_error(res, 500, "internal", workspace_id.error().message);
                return std::nullopt;
            }
            if (!workspace_id->has_value())
            {
                write_chart_error(res, 404, "not_found", "No such workspace.");
                return std::nullopt;
            }
            // Reading needs the workspace to be visible to the caller (membership, never `is_admin` alone),
            // except that an instance admin reads every workspace's charts (`admin_reads_all`).
            // A write passes on the role floor, where an instance admin counts as Maintainer-or-above, so it
            // needs no separate visibility.
            if (!(principal.is_admin && (floor || admin_reads_all)))
            {
                auto visible = Storage::workspace_visible_to(db(), **workspace_id, principal.principal_id);
                if (!visible)
                {
                    write_chart_error(res, 500, "internal", visible.error().message);
                    return std::nullopt;
                }
                if (!*visible)
                {
                    write_chart_error(res, 404, "not_found", "No such workspace.");
                    return std::nullopt;
                }
            }
            if (floor && !principal.is_admin)
            {
                auto role = Storage::membership_role(db(), **workspace_id, principal.principal_id);
                if (!role)
                {
                    write_chart_error(res, 500, "internal", role.error().message);
                    return std::nullopt;
                }
                if (!role->has_value() || **role < *floor)
                {
                    write_chart_error(res, 403, "forbidden",
                        std::string(*floor == Storage::Role::Maintainer ? "Maintainer" : "Contributor") +
                            " access (or higher) in this workspace required to " + std::string(action) + ".");
                    return std::nullopt;
                }
            }
            return **workspace_id;
        };

        // The chart named by :name (a name; an all-digit :name that no chart carries is tried as a chart id).
        const auto find_chart = [this](std::int64_t workspace_id, const httplib::Request& req,
                                    httplib::Response& res) -> std::optional<Storage::OrgChartRow> {
            const std::string name = req.path_params.at("name");
            auto found = Storage::find_org_chart(db(), workspace_id, name);
            if (!found)
            {
                write_chart_error(res, 500, "internal", found.error().message);
                return std::nullopt;
            }
            if (!found->has_value() && !name.empty() && name.size() <= 18 &&
                std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                auto all = Storage::list_org_charts(db(), workspace_id);
                if (!all)
                {
                    write_chart_error(res, 500, "internal", all.error().message);
                    return std::nullopt;
                }
                for (auto& row : *all)
                {
                    if (row.chart_id == std::stoll(name))
                    {
                        return std::move(row);
                    }
                }
            }
            if (!found->has_value())
            {
                write_chart_error(res, 404, "not_found", "No such org chart.");
                return std::nullopt;
            }
            return **found;
        };

        // Parse + validate + store a new revision of `raw` (the request's bytes), answering 201 / 400 / 500.
        const auto store_revision = [this](const Storage::AuthenticatedPrincipal& principal, std::int64_t workspace_id,
                                         const httplib::Request& req, httplib::Response& res, bool existing_only,
                                         std::string_view expected_name) {
            if (req.body.empty())
            {
                write_chart_error(res, 400, "bad_request", "The body is the org chart file's bytes; it was empty.");
                return;
            }
            if (!expected_name.empty() || existing_only)
            {
                // PUT: the name in the bytes must be the one in the path.
                auto parsed = Storage::parse_org_chart(req.body);
                if (!parsed)
                {
                    write_chart_refusal(res, parsed.error());
                    return;
                }
                if (parsed->name != expected_name)
                {
                    write_chart_error(res, 400, "bad_request",
                        "The path names chart \"" + std::string(expected_name) + "\" but the file's `name` is \"" + parsed->name + "\".");
                    return;
                }
            }
            const std::string note = req.has_param("note") ? req.get_param_value("note") : std::string{};
            const std::int64_t author = principal.principal_id;
            auto stored = [&] {
                const auto unlocked = unlock_dispatch_for_slow_io();
                return write_queue()
                    .submit([&](Storage::Database& db) { return Storage::import_org_chart(db, workspace_id, req.body, author, note); })
                    .get();
            }();
            if (!stored)
            {
                if (stored.error().code == Storage::kOrgChartRefusedCode)
                {
                    write_chart_refusal(res, stored.error());
                }
                else
                {
                    write_chart_error(res, 500, "internal", stored.error().message);
                }
                return;
            }
            nlohmann::json out = org_chart_revision_json(*stored, true);
            out["created"] = stored->revision == 1;
            write_chart_json(res, out, 201);
        };

        // GET /org-charts -- every chart of the workspace, its newest revision.
        http.Get("/api/workspaces/:slug/org-charts",
            chart_authed([this, chart_workspace](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                             httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, std::nullopt, "", true);
                if (!workspace_id)
                {
                    return;
                }
                auto rows = Storage::list_org_charts(db(), *workspace_id);
                if (!rows)
                {
                    write_chart_error(res, 500, "internal", rows.error().message);
                    return;
                }
                nlohmann::json charts = nlohmann::json::array();
                for (const auto& row : *rows)
                {
                    const auto reason = Storage::org_chart_unreadable_reason(db(), row);
                    if (!reason)
                    {
                        write_chart_error(res, 500, "internal", reason.error().message);
                        return;
                    }
                    charts.push_back(org_chart_row_json(row, *reason));
                }
                write_chart_json(res, nlohmann::json{{"orgCharts", charts}});
            }));

        // POST /org-charts/import and /validate are literals: registered before the :name routes.
        http.Post("/api/workspaces/:slug/org-charts/import",
            chart_authed([chart_workspace, store_revision](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                             httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, Storage::Role::Maintainer, "import an org chart");
                if (!workspace_id)
                {
                    return;
                }
                store_revision(principal, *workspace_id, req, res, false, std::string_view{});
            }));

        http.Post("/api/workspaces/:slug/org-charts/validate",
            chart_authed([this, chart_workspace](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                             httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, std::nullopt, "");
                if (!workspace_id)
                {
                    return;
                }
                if (req.body.empty())
                {
                    write_chart_error(res, 400, "bad_request", "The body is the org chart file's bytes; it was empty.");
                    return;
                }
                auto checked = [&] {
                    const auto unlocked = unlock_dispatch_for_slow_io();
                    return write_queue()
                        .submit([&](Storage::Database& db) { return Storage::dry_run_import_org_chart(db, *workspace_id, req.body); })
                        .get();
                }();
                if (!checked)
                {
                    if (checked.error().code != Storage::kOrgChartRefusedCode)
                    {
                        write_chart_error(res, 500, "internal", checked.error().message);
                        return;
                    }
                    write_chart_json(res,
                        nlohmann::json{{"ok", false}, {"message", checked.error().message},
                            {"problems", org_chart_problem_lines(checked.error().message)}});
                    return;
                }
                write_chart_json(res,
                    nlohmann::json{{"ok", true}, {"name", checked->name}, {"wouldBeRevision", checked->revision},
                        {"created", checked->revision == 1}, {"sha256", checked->sha256}, {"bytes", req.body.size()}});
            }));

        // GET /org-charts/:name -- the chart, one revision (?revision=N, default newest) with its parsed document.
        http.Get("/api/workspaces/:slug/org-charts/:name",
            chart_authed([this, chart_workspace, find_chart](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                             httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, std::nullopt, "", true);
                if (!workspace_id)
                {
                    return;
                }
                bool bad_revision = false;
                const auto revision = revision_param(req, bad_revision);
                if (bad_revision)
                {
                    write_chart_error(res, 400, "bad_request", "revision must be a positive integer");
                    return;
                }
                const auto chart = find_chart(*workspace_id, req, res);
                if (!chart)
                {
                    return;
                }
                auto row = Storage::find_org_chart_revision(db(), *workspace_id, chart->name, revision.value_or(chart->latest_revision));
                if (!row)
                {
                    write_chart_error(res, 500, "internal", row.error().message);
                    return;
                }
                if (!row->has_value())
                {
                    write_chart_error(res, 404, "not_found", "No such org chart revision.");
                    return;
                }
                auto revisions = Storage::list_org_chart_revisions(db(), *workspace_id, chart->name);
                if (!revisions)
                {
                    write_chart_error(res, 500, "internal", revisions.error().message);
                    return;
                }
                const auto unreadable = Storage::org_chart_unreadable_reason(db(), *chart);
                if (!unreadable)
                {
                    write_chart_error(res, 500, "internal", unreadable.error().message);
                    return;
                }
                nlohmann::json out{{"chart", org_chart_row_json(*chart, *unreadable)}, {"revision", org_chart_revision_json(**row, true)}};
                // The stored bytes are strict JSON (they were parsed on import); a BOM or CRLF survives in the
                // export, not in this parsed view. A document that somehow does not parse is left out, not guessed.
                std::string_view raw = (*row)->raw;
                if (raw.starts_with("\xEF\xBB\xBF"))
                {
                    raw.remove_prefix(3);
                }
                out["document"] = nlohmann::json::parse(raw, nullptr, false);
                if (out["document"].is_discarded())
                {
                    out["document"] = nullptr;
                }
                nlohmann::json list = nlohmann::json::array();
                for (const auto& item : *revisions)
                {
                    list.push_back(org_chart_revision_json(item, false));
                }
                out["revisions"] = std::move(list);
                // Live counts per node. Bytes that do not parse here have no nodes to count.
                if (auto parsed = Storage::parse_org_chart((*row)->raw); parsed)
                {
                    // The running rows a launch would not count: the gate's own probe, called as the launch routes
                    // call it. It releases the dispatch mutex around its OS calls; only value copies (the chart row,
                    // the revision row, `parsed`) are held across that, and every live read below comes after it.
                    auto deps = tool_deps();
                    deps.dispatch_mutex_held_by_caller = dispatch_mutex_.get();
                    deps.dispatch_holder_for_caller = dispatch_holder_.get();
                    const auto proven_dead = proven_dead_running_session_ids(deps);
                    if (!proven_dead)
                    {
                        write_chart_error(res, 500, "internal", proven_dead.error().message);
                        return;
                    }
                    // Where an unbound session counts is the newest revision's call (the gate's), also when an
                    // older revision is the one being shown.
                    std::optional<Storage::OrgChart> newest;
                    const Storage::OrgChart* placement = &*parsed;
                    if ((*row)->revision != chart->latest_revision)
                    {
                        placement = nullptr;
                        auto newest_row = Storage::find_org_chart_revision(db(), *workspace_id, chart->name, chart->latest_revision);
                        if (!newest_row)
                        {
                            write_chart_error(res, 500, "internal", newest_row.error().message);
                            return;
                        }
                        if (newest_row->has_value())
                        {
                            if (auto newest_parsed = Storage::parse_org_chart((*newest_row)->raw); newest_parsed)
                            {
                                newest = std::move(*newest_parsed);
                                placement = &*newest;
                            }
                        }
                    }
                    const std::int64_t pinned = org_chart_clock_pin_->load();
                    auto live = org_chart_live_json(db(), *workspace_id, chart->chart_id, *parsed, placement, *proven_dead,
                        pinned != 0 ? pinned : static_cast<std::int64_t>(std::time(nullptr)));
                    if (!live)
                    {
                        write_chart_error(res, 500, "internal", live.error().message);
                        return;
                    }
                    out["live"] = std::move(*live);
                }
                write_chart_json(res, out);
            }));

        // GET /org-charts/:name/export -- the stored bytes, raw.
        http.Get("/api/workspaces/:slug/org-charts/:name/export",
            chart_authed([this, chart_workspace, find_chart](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                             httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, std::nullopt, "", true);
                if (!workspace_id)
                {
                    return;
                }
                bool bad_revision = false;
                const auto revision = revision_param(req, bad_revision);
                if (bad_revision)
                {
                    write_chart_error(res, 400, "bad_request", "revision must be a positive integer");
                    return;
                }
                const auto chart = find_chart(*workspace_id, req, res);
                if (!chart)
                {
                    return;
                }
                auto row = Storage::find_org_chart_revision(db(), *workspace_id, chart->name, revision.value_or(chart->latest_revision));
                if (!row)
                {
                    write_chart_error(res, 500, "internal", row.error().message);
                    return;
                }
                if (!row->has_value())
                {
                    write_chart_error(res, 404, "not_found", "No such org chart revision.");
                    return;
                }
                res.set_header("X-Org-Chart-Sha256", (*row)->sha256);
                res.set_header("X-Org-Chart-Revision", std::to_string((*row)->revision));
                res.set_content((*row)->raw, "application/json; charset=utf-8");
            }));

        // PUT /org-charts/:name -- a new revision of an existing chart.
        http.Put("/api/workspaces/:slug/org-charts/:name",
            chart_authed([chart_workspace, find_chart, store_revision](const Storage::AuthenticatedPrincipal& principal,
                             const httplib::Request& req, httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, Storage::Role::Maintainer, "edit an org chart");
                if (!workspace_id)
                {
                    return;
                }
                const auto chart = find_chart(*workspace_id, req, res);
                if (!chart)
                {
                    return;
                }
                store_revision(principal, *workspace_id, req, res, true, chart->name);
            }));

        // PUT /org-charts/:name/default -- pick (or, {"default": false}, release) the workspace default.
        http.Put("/api/workspaces/:slug/org-charts/:name/default",
            chart_authed([this, chart_workspace, find_chart](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                             httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, Storage::Role::Maintainer, "pick the default org chart");
                if (!workspace_id)
                {
                    return;
                }
                const auto chart = find_chart(*workspace_id, req, res);
                if (!chart)
                {
                    return;
                }
                bool make_default = true;
                if (!req.body.empty())
                {
                    const auto body = nlohmann::json::parse(req.body, nullptr, false);
                    if (body.is_discarded() || !body.is_object() || (body.contains("default") && !body.at("default").is_boolean()))
                    {
                        write_chart_error(res, 400, "bad_request", "The body is optional; when given it is {\"default\": true|false}.");
                        return;
                    }
                    make_default = body.value("default", true);
                }
                auto picked = [&] {
                    const auto unlocked = unlock_dispatch_for_slow_io();
                    return write_queue()
                        .submit([&](Storage::Database& db) {
                            return Storage::set_default_org_chart(db, *workspace_id, chart->name, make_default);
                        })
                        .get();
                }();
                if (!picked)
                {
                    write_chart_error(res, 500, "internal", picked.error().message);
                    return;
                }
                if (!picked->has_value())
                {
                    write_chart_error(res, 404, "not_found", "No such org chart.");
                    return;
                }
                const auto picked_reason = Storage::org_chart_unreadable_reason(db(), **picked);
                if (!picked_reason)
                {
                    write_chart_error(res, 500, "internal", picked_reason.error().message);
                    return;
                }
                write_chart_json(res, org_chart_row_json(**picked, *picked_reason));
            }));

        // POST /org-charts/:name/assign -- put a running session
        // that has no node onto node `node` of this chart, which must be the chart governing the session. Body
        // {"sessionId", "node"}. Maintainer in the workspace (an instance admin passes). 200 = the binding
        // {sessionId, orgChart, orgChartId, orgChartRevision, orgNode, orgBoundBy, orgBoundAt, chartWarnings};
        // a refusal (assign_session_to_org_node's list) is 409 `refused` with the sentence, and nothing is written;
        // an unknown session (or one of another workspace) is 404; a malformed body 400.
        http.Post("/api/workspaces/:slug/org-charts/:name/assign",
            chart_authed([this, chart_workspace, find_chart](const Storage::AuthenticatedPrincipal& principal, const httplib::Request& req,
                             httplib::Response& res) {
                const auto workspace_id = chart_workspace(principal, req, res, Storage::Role::Maintainer, "assign a session to a node");
                if (!workspace_id)
                {
                    return;
                }
                const auto chart = find_chart(*workspace_id, req, res);
                if (!chart)
                {
                    return;
                }
                const auto body = nlohmann::json::parse(req.body, nullptr, false);
                if (body.is_discarded() || !body.is_object() || !body.contains("sessionId") || !body.at("sessionId").is_string() ||
                    body.at("sessionId").get<std::string>().empty() || !body.contains("node") || !body.at("node").is_string() ||
                    body.at("node").get<std::string>().empty())
                {
                    write_chart_error(res, 400, "bad_request", "The body is {\"sessionId\": \"<session id>\", \"node\": \"<node id>\"}.");
                    return;
                }
                auto deps = tool_deps();
                deps.dispatch_mutex_held_by_caller = dispatch_mutex_.get();
                deps.dispatch_holder_for_caller = dispatch_holder_.get();
                auto assigned = assign_session_to_org_node(deps, OrgAssignRequest{
                    .session_id = body.at("sessionId").get<std::string>(),
                    .node = body.at("node").get<std::string>(),
                    .workspace_id = *workspace_id,
                    .chart_name = chart->name,
                    .assigned_by = "principal:" + std::to_string(principal.principal_id),
                });
                if (!assigned)
                {
                    const int code = assigned.error().code;
                    if (code == ErrorCode::Forbidden)
                    {
                        write_chart_error(res, 409, "refused", assigned.error().message);
                    }
                    else if (code == ErrorCode::NotFound)
                    {
                        write_chart_error(res, 404, "not_found", assigned.error().message);
                    }
                    else
                    {
                        write_chart_error(res, 500, "internal", assigned.error().message);
                    }
                    return;
                }
                write_chart_json(res, nlohmann::json{{"sessionId", assigned->session_id}, {"orgChart", assigned->chart_name},
                                          {"orgChartId", assigned->chart_id}, {"orgChartRevision", assigned->revision}, {"orgNode", assigned->node},
                                          {"orgBoundBy", assigned->bound_by}, {"orgBoundAt", assigned->bound_at}, {"chartWarnings", assigned->warnings}});
            }));
    }
} // namespace kaarne::Mcp
