// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Mcp/LaunchPreflight.hpp"

#include "kaarne/Mcp/Error.hpp"
#include "kaarne/Mcp/Server.hpp"
#include "kaarne/Mcp/ToolDeps.hpp"
#include "kaarne/Orchestrator/AgentSessionRegistry.hpp" // proven_dead_running_session_ids: a row this process still runs is live
#include "kaarne/Orchestrator/HarnessRegistry.hpp"
#include "kaarne/Orchestrator/LaunchPayload.hpp"
#include "kaarne/Platform/ProcessTable.hpp" // pid + start token liveness of running rows
#include "kaarne/Providers/LlamaServerClient.hpp"
#include "kaarne/Providers/OllamaClient.hpp"
#include "kaarne/Storage/EndpointStore.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp" // The assigned session's policy key
#include "kaarne/Storage/TranscriptStore.hpp" // The stale-row close pass notes its reason in the transcript
#include "kaarne/Storage/WorkStore.hpp" // A spent launch grant notes the origin task
#include "kaarne/Utf8Path.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <memory>
#include <sstream>
#include <utility>

namespace kaarne::Mcp
{
    Orchestrator::PreflightEndpoint preflight_endpoint_from_row(const Storage::EndpointRow& row)
    {
        return Orchestrator::PreflightEndpoint{
            .endpoint_id = row.endpoint_id,
            .label = row.label,
            .base_url = row.base_url,
            .server_kind = row.server_kind,
            .protocols = row.protocols,
            .context_tokens = row.context_tokens,
            .allow_remote = row.allow_remote,
        };
    }

    std::optional<std::vector<std::string>> preflight_allowed_tools(const std::string& allowed_tools_json)
    {
        if (allowed_tools_json.empty())
        {
            return std::nullopt;
        }
        const auto parsed = nlohmann::json::parse(allowed_tools_json, nullptr, false);
        if (!parsed.is_array())
        {
            return std::nullopt;
        }
        std::vector<std::string> names;
        for (const auto& entry : parsed)
        {
            if (entry.is_string())
            {
                names.push_back(entry.get<std::string>());
            }
        }
        return names;
    }

    bool launch_preflight_applies(const Orchestrator::PreflightEndpoint& endpoint)
    {
        return Orchestrator::classify_preflight_endpoint(endpoint).kind != Orchestrator::PreflightKind::Skipped;
    }

    std::string served_tools_list_json()
    {
        // Same shape as Server::handle_tools_list (the list every profile is
        // served; the launch-payload route counts the same document).
        nlohmann::json tools = nlohmann::json::array();
        for (const auto& tool : Server::tool_registry())
        {
            tools.push_back(nlohmann::json{
                {"name", std::string(tool.name)},
                {"description", std::string(tool.description)},
                {"inputSchema", tool.input_schema},
            });
        }
        return nlohmann::json{{"tools", tools}}.dump();
    }

    namespace
    {
        Orchestrator::LaunchPayloadInput payload_input(const LaunchPreflightRequest& request)
        {
            Orchestrator::LaunchPayloadInput input;
            input.mode = request.mode;
            input.endpoint_system_prompt = request.endpoint_system_prompt;
            input.role_text = request.role_text;
            input.launch_context = request.launch_context;
            input.tools_list_json = served_tools_list_json();
            input.allowed_tools = request.allowed_tools;
            const auto normalized = Orchestrator::normalize_harness_key(request.harness);
            input.harness_key = normalized ? std::string(*normalized) : request.harness;
            // Same guidance set as GET .../launch-payload, read from the
            // directory the session actually starts in.
            std::vector<std::string> names;
            if (input.harness_key == "claude_code")
            {
                names = {"CLAUDE.md", "AGENTS.md"};
            }
            else if (input.harness_key == "codex")
            {
                names = {"AGENTS.md"};
            }
            for (const auto& name : names)
            {
                Orchestrator::GuidanceFile file{.name = name};
                if (!request.working_dir.empty())
                {
                    std::ifstream stream(kaarne::path_from_utf8(request.working_dir) / name, std::ios::binary);
                    if (stream)
                    {
                        std::ostringstream buffer;
                        buffer << stream.rdbuf();
                        file.content = buffer.str();
                        file.exists = true;
                    }
                }
                input.guidance_files.push_back(std::move(file));
            }
            return input;
        }

        // Ollama: /api/tags (reachability + listing), /api/ps (loaded
        // context), /api/show for the ONE model the session asks for when it
        // is not loaded (Modelfile num_ctx).
        Orchestrator::PreflightProbeFacts probe_ollama(const LaunchPreflightRequest& request)
        {
            Orchestrator::PreflightProbeFacts facts;
            auto client = Providers::OllamaClient::create(Providers::OllamaClient::Config{
                .base_url = request.endpoint.base_url,
                .token = request.token,
                .allow_remote = request.endpoint.allow_remote,
            });
            if (!client)
            {
                facts.error = client.error().message;
                return facts;
            }
            auto listed = client->list_models();
            if (!listed)
            {
                facts.error = listed.error().message;
                return facts;
            }
            facts.reachable = true;
            facts.models = *listed;
            if (request.model.empty() || !Orchestrator::model_in_listing(request.model, *listed))
            {
                return facts; // the decision refuses; no context to look up
            }
            if (auto loaded = client->ps(); loaded)
            {
                for (const auto& live : *loaded)
                {
                    if (Orchestrator::model_in_listing(request.model, std::vector<std::string>{live.name}))
                    {
                        facts.loaded_context = live.context_length;
                        break;
                    }
                }
            }
            else
            {
                facts.notes.push_back("/api/ps failed: " + loaded.error().message);
            }
            if (!facts.loaded_context)
            {
                if (auto shown = client->show(request.model); shown)
                {
                    facts.modelfile_num_ctx = shown->num_ctx;
                }
                else
                {
                    facts.notes.push_back("/api/show failed: " + shown.error().message);
                }
            }
            return facts;
        }

        // llama-server: /health, then /props (per-slot n_ctx) and /v1/models.
        Orchestrator::PreflightProbeFacts probe_llama_server(
            const LaunchPreflightRequest& request, std::optional<Providers::LlamaServerClient>& healthy_client)
        {
            Orchestrator::PreflightProbeFacts facts;
            auto client = Providers::LlamaServerClient::create(Providers::LlamaServerClient::Config{
                .base_url = request.endpoint.base_url,
                .token = request.token,
                .allow_remote = request.endpoint.allow_remote,
            });
            if (!client)
            {
                facts.error = client.error().message;
                return facts;
            }
            auto health = client->health();
            if (!health)
            {
                facts.error = health.error().message;
                return facts;
            }
            facts.reachable = true;
            if (*health == Providers::LlamaServerClient::HealthState::Loading)
            {
                facts.loading = true;
                facts.notes.push_back("llama-server is still loading its model");
            }
            else
            {
                if (auto props = client->props(); props)
                {
                    facts.slot_context = props->n_ctx_per_slot;
                    facts.total_slots = props->total_slots;
                }
                else
                {
                    facts.notes.push_back("/props failed: " + props.error().message);
                }
                healthy_client = *client;
            }
            if (auto listed = client->list_models(); listed)
            {
                facts.models = *listed;
            }
            else
            {
                facts.notes.push_back("/v1/models failed: " + listed.error().message);
            }
            return facts;
        }
    } // namespace

    Orchestrator::PreflightResult run_launch_preflight(const LaunchPreflightRequest& request)
    {
        const auto classification = Orchestrator::classify_preflight_endpoint(request.endpoint);
        Orchestrator::PreflightInput input{
            .endpoint = request.endpoint,
            .model = request.model,
            .payload_tokens = 0,
            .recorded_context_tokens = request.recorded_context_tokens,
            .override_requested = request.override_requested,
        };
        if (classification.kind == Orchestrator::PreflightKind::Skipped)
        {
            return Orchestrator::decide_context_preflight(input, classification, std::nullopt);
        }

        const auto payload_in = payload_input(request);
        std::optional<Orchestrator::PreflightProbeFacts> facts;
        Orchestrator::TokenEstimator estimator;
        std::optional<Providers::LlamaServerClient> tokenizer;
        if (classification.kind == Orchestrator::PreflightKind::Ollama)
        {
            facts = probe_ollama(request);
        }
        else if (classification.kind == Orchestrator::PreflightKind::LlamaServer)
        {
            facts = probe_llama_server(request, tokenizer);
            if (tokenizer)
            {
                // The TokenCounter seam: the server's own tokenizer counts each
                // part; a part it fails on falls back to the ratio (per part).
                estimator.counter = [&tokenizer](std::string_view text) -> std::optional<std::size_t> {
                    auto counted = tokenizer->tokenize(text);
                    return counted ? std::optional<std::size_t>(*counted) : std::nullopt;
                };
            }
        }
        const auto payload = Orchestrator::compute_launch_payload(payload_in, estimator);
        input.payload_tokens = payload.total_tokens;
        if (facts)
        {
            bool any_counted = false;
            for (const auto& part : payload.parts)
            {
                any_counted = any_counted || part.method == "counter";
            }
            facts->payload_counted_by_server = any_counted;
        }
        return Orchestrator::decide_context_preflight(input, classification, facts);
    }

    // ---- the org chart at launch -----------------
    namespace
    {
        [[nodiscard]] const Storage::OrgChartNode* find_chart_node(const Storage::OrgChart& chart, std::string_view id)
        {
            const auto it = std::find_if(chart.nodes.begin(), chart.nodes.end(), [&](const auto& node) { return node.id == id; });
            return it == chart.nodes.end() ? nullptr : &*it;
        }

        // " (incl. 1 sleeping, 2 unbound, 1 still launching)", "" when all are 0. "unbound" = a session started
        // without a chart binding that the chart places on this node.
        [[nodiscard]] std::string incl_note(int sleeping, int launching, int unbound = 0)
        {
            std::string parts;
            const auto add = [&parts](int number, const char* what) {
                if (number > 0)
                {
                    parts += (parts.empty() ? "" : ", ") + std::to_string(number) + " " + what;
                }
            };
            add(sleeping, "sleeping");
            add(unbound, "unbound");
            add(launching, "still launching");
            return parts.empty() ? std::string() : " (incl. " + parts + ")";
        }

        [[nodiscard]] std::string join_problems(const std::vector<std::string>& problems)
        {
            std::string joined;
            for (const auto& problem : problems)
            {
                joined += (joined.empty() ? "" : "; ") + problem;
            }
            return joined;
        }

        constexpr std::string_view kRefusalPrefix = "orchestrator(action=\"launch\"): ";
    } // namespace

    ChartNodeChoice choose_chart_node(
        const Storage::OrgChart& chart, std::string_view explicit_node, std::string_view policy_key, std::string_view parent_node)
    {
        ChartNodeChoice choice;
        if (!explicit_node.empty())
        {
            choice.node = find_chart_node(chart, explicit_node);
            if (choice.node == nullptr)
            {
                choice.unknown_node = true;
                choice.problem = "no node " + std::string(explicit_node) + " in chart " + chart.name;
            }
            else if (choice.node->policy != policy_key)
            {
                choice.problem = "node " + choice.node->id + ": this launch's role is " +
                    (policy_key.empty() ? std::string("not set") : std::string(policy_key)) + ", the node's policy is " + choice.node->policy;
            }
            return choice;
        }
        if (policy_key.empty())
        {
            return choice;
        }

        std::vector<const Storage::OrgChartNode*> candidates;
        for (const auto& node : chart.nodes)
        {
            if (node.policy == policy_key)
            {
                candidates.push_back(&node);
            }
        }
        const auto narrow = [&candidates](auto&& keep) {
            std::vector<const Storage::OrgChartNode*> kept;
            std::copy_if(candidates.begin(), candidates.end(), std::back_inserter(kept), keep);
            if (!kept.empty())
            {
                candidates = std::move(kept);
            }
        };
        if (const auto* parent = parent_node.empty() ? nullptr : find_chart_node(chart, parent_node); parent != nullptr)
        {
            narrow([&](const Storage::OrgChartNode* node) {
                return node->reports_to == parent->id ||
                    std::find(parent->may_launch.begin(), parent->may_launch.end(), node->id) != parent->may_launch.end();
            });
        }
        else
        {
            narrow([&](const Storage::OrgChartNode* node) { return node->reports_to == chart.user.id; });
        }
        if (candidates.size() == 1)
        {
            choice.node = candidates.front();
        }
        else if (candidates.size() > 1)
        {
            std::string names;
            for (const auto* node : candidates)
            {
                names += (names.empty() ? "" : ", ") + node->id;
            }
            choice.note = "policy " + std::string(policy_key) + " fits several nodes of chart " + chart.name + " (" + names +
                "): tagged unassigned, pass node= to pick one";
        }
        return choice;
    }

    std::vector<std::string> chart_cap_violations(const ChartCapInput& input)
    {
        std::vector<std::string> problems;
        const auto& node = input.node;
        const auto& counts = input.counts;
        const std::string name = "node " + node.id + ": ";

        const int live = counts.live + counts.launching;
        const std::string live_text = std::to_string(live) + " live" + incl_note(counts.sleeping, counts.launching, counts.unbound);
        if (live >= node.max_live)
        {
            problems.push_back(name + live_text + " of maxLive " + std::to_string(node.max_live));
        }
        else if (node.stop_launching_at && live >= *node.stop_launching_at)
        {
            problems.push_back(name + live_text + " at stopLaunchingAt " + std::to_string(*node.stop_launching_at));
        }

        if (input.parent_node != nullptr && input.parent_node->max_children)
        {
            Storage::OrgChartContext instance;
            instance.max_children_per_parent = input.max_children_per_parent;
            const auto limit = Storage::effective_max_children(*input.parent_node, instance);
            const int children = counts.parent_children_live + counts.parent_children_launching;
            if (children >= limit)
            {
                problems.push_back("node " + input.parent_node->id + ": this session has " + std::to_string(children) + " live children" +
                    incl_note(counts.parent_children_sleeping, counts.parent_children_launching) + " of maxChildren " + std::to_string(limit));
            }
        }

        if (node.max_per_parent && !input.launcher_is_operator)
        {
            const int under_parent = counts.under_parent_live + counts.under_parent_launching;
            if (under_parent >= *node.max_per_parent)
            {
                problems.push_back(name + std::to_string(under_parent) + " live under this parent" +
                    incl_note(counts.under_parent_sleeping, counts.under_parent_launching, counts.under_parent_unbound) + " of maxPerParent " + std::to_string(*node.max_per_parent));
            }
        }

        if (!node.variants.empty() && !input.variant_key.empty())
        {
            const auto variant = std::find_if(node.variants.begin(), node.variants.end(), [&](const auto& v) { return v.key == input.variant_key; });
            if (variant == node.variants.end())
            {
                std::string names;
                for (const auto& v : node.variants)
                {
                    names += (names.empty() ? "" : ", ") + v.key;
                }
                problems.push_back(name + "variant " + std::string(input.variant_key) + " is not one of this node's variants (" + names + ")");
            }
            else if (variant->max_share && live > 0)
            {
                const int on_variant = counts.variant_live + counts.variant_launching;
                constexpr double kShareEpsilon = 1e-9; // 0.1 + 0.2 must not refuse a share that is exactly at its cap
                if (static_cast<double>(on_variant + 1) > *variant->max_share * static_cast<double>(live + 1) + kShareEpsilon)
                {
                    problems.push_back(name + "variant " + variant->key + " has " + std::to_string(on_variant) + " of " + std::to_string(live) +
                        " live, one more is over maxShare " + nlohmann::json(*variant->max_share).dump());
                }
            }
        }

        if (!node.launch_needs_ok_from.empty() && !input.launcher_is_operator && !input.ok_given &&
            (input.parent_node == nullptr || input.parent_node->id != node.launch_needs_ok_from))
        {
            problems.push_back(name + "launch needs an OK from " + node.launch_needs_ok_from + ", and this launcher does not sit on it" +
                (input.ok_detail.empty() ? std::string() : "; " + input.ok_detail));
        }
        return problems;
    }

    std::string rotation_cap_violation(const Storage::OrgChartNode& node, const Storage::OrgNodeCounts& counts)
    {
        const int others = counts.live + counts.launching;
        if (others < node.max_live)
        {
            return {};
        }
        return "node " + node.id + ": " + std::to_string(others) + " live" + incl_note(counts.sleeping, counts.launching, counts.unbound) +
            " besides this lineage, of maxLive " + std::to_string(node.max_live);
    }

    // Sessions already live without a binding count onto the node a launch of their policy and
    // parent would have chosen (docs/org-chart.md, "Sessions that predate the chart").
    std::function<bool(const Storage::OrgUnboundSession&)> unbound_counted_on(const Storage::OrgChart& chart, std::string node_id)
    {
        return [&chart, node_id = std::move(node_id)](const Storage::OrgUnboundSession& unbound) {
            if (unbound.policy_key.empty())
            {
                return false;
            }
            const auto placed = choose_chart_node(chart, {}, unbound.policy_key, unbound.parent_node);
            return placed.node != nullptr && placed.node->id == node_id;
        };
    }

    namespace
    {
        // What the rotation rule needs from a chart. Held by pointer: `node` and the slot's
        // predicate point into `loaded`.
        struct RotationCapContext
        {
            Storage::LoadedOrgChart loaded;
            const Storage::OrgChartNode* node = nullptr;
            Storage::OrgNodeSlotRequest slot;
            bool enforce = true;
        };

        // nullptr = this successor answers to no cap (unassigned, or the node is gone from the
        // chart). An error = the chart cannot be read, in a sentence.
        [[nodiscard]] std::expected<std::unique_ptr<RotationCapContext>, std::string> load_rotation_cap(
            Storage::Database& db, const Storage::AgentSessionRow& predecessor, const std::vector<std::string>& proven_dead)
        {
            if (!predecessor.org_chart_id || predecessor.org_node.empty() || predecessor.org_node == Storage::kOrgNodeUnassigned)
            {
                return nullptr;
            }
            auto loaded = Storage::load_newest_org_chart(db, *predecessor.org_chart_id);
            if (!loaded)
            {
                return std::unexpected(loaded.error().message);
            }
            if (!loaded->has_value())
            {
                return std::unexpected(std::string("the chart is gone or this binary cannot read it"));
            }
            auto context = std::make_unique<RotationCapContext>();
            context->loaded = std::move(**loaded);
            context->node = find_chart_node(context->loaded.chart, predecessor.org_node);
            if (context->node == nullptr)
            {
                return nullptr;
            }
            context->enforce = context->loaded.row.enforcement != "advise";
            std::vector<std::string> excluded = proven_dead;
            excluded.push_back(predecessor.session_id);
            if (predecessor.lineage_id)
            {
                auto lineage = Storage::list_lineage(db, *predecessor.lineage_id);
                if (!lineage)
                {
                    return std::unexpected(lineage.error().message);
                }
                for (const auto& member : *lineage)
                {
                    excluded.push_back(member.session_id);
                }
            }
            context->slot = Storage::OrgNodeSlotRequest{
                .chart_id = *predecessor.org_chart_id,
                .node = predecessor.org_node,
                .excluded_session_ids = std::move(excluded),
                .workspace_id = predecessor.workspace_id,
                .counts_unbound_here = unbound_counted_on(context->loaded.chart, predecessor.org_node),
            };
            return context;
        }
    } // namespace

    std::optional<std::string> rotation_successor_refusal(
        Storage::Database& db, const Storage::AgentSessionRow& predecessor, const std::vector<std::string>& proven_dead_session_ids)
    {
        auto context = load_rotation_cap(db, predecessor, proven_dead_session_ids);
        if (!context || *context == nullptr || !(*context)->enforce)
        {
            return std::nullopt;
        }
        auto counts = Storage::count_org_node_sessions(db, (*context)->slot);
        if (!counts)
        {
            return std::nullopt;
        }
        std::string violation = rotation_cap_violation(*(*context)->node, *counts);
        return violation.empty() ? std::nullopt : std::optional<std::string>(std::move(violation));
    }

    ChartLaunchGate::~ChartLaunchGate()
    {
        if (key_.empty() || deps_ == nullptr)
        {
            return;
        }
        // Fire-and-forget: no WriteQueue .get() on the way out (the dispatch
        // mutex may be held here). A lost release only means the row stops
        // counting after the TTL.
        deps_->write_queue.post(
            [key = std::move(key_)](Storage::Database& db) { return Storage::release_launch_slot(db, key); }, [](const Error&) {});
    }

    namespace
    {
        // The user hears of a refused launch once per node per UTC day, on
        // the thread a refused wake uses. Posted, so it neither delays nor changes the refusal.
        void tell_user_launch_over_budget(
            ToolDeps& deps, std::int64_t workspace_id, std::int64_t chart_id, const std::string& node, const std::string& day, const std::string& detail)
        {
            deps.write_queue.post(
                [=](Storage::Database& db) -> std::expected<void, Error> {
                    const std::string text = "Budget: a launch was refused: " + detail + ". Launches onto this node and wakes of its sessions stay refused until the next UTC day "
                        "or until the chart's budget is raised. The Wake button on a session, or a message you send it, lets that session through.";
                    auto told = Storage::tell_user_once(db, workspace_id, chart_id, Storage::org_budget_notice_key(chart_id, node, day), "Budget", text);
                    if (!told)
                    {
                        return std::unexpected(told.error());
                    }
                    return {};
                },
                [node](const Error& error) { std::cerr << "Kaarne: telling the user of a refused launch on node " << node << " failed: " << error.message << std::endl; });
        }

        // The grant a launch onto `node` would need.
        // nullopt = none: no OK clause, the operator, or a launcher on the OK node itself.
        [[nodiscard]] std::optional<Storage::LaunchGrantQuery> launch_grant_query(
            const Storage::OrgChartNode& node, std::int64_t chart_id, const ChartLaunchRequest& request, std::string_view parent_node_id)
        {
            if (node.launch_needs_ok_from.empty() || !request.parent_session_id || parent_node_id == node.launch_needs_ok_from)
            {
                return std::nullopt;
            }
            const std::string lineage = request.parent_row != nullptr
                ? request.parent_row->lineage_id.value_or(request.parent_row->session_id)
                : *request.parent_session_id;
            return Storage::LaunchGrantQuery{
                .chart_id = chart_id, .node = node.id, .ok_node = node.launch_needs_ok_from, .grantee_lineage = lineage, .origin_id = request.task_id};
        }

        // What the OK sentence adds when no grant can be spent (b-vs-c section 3.3).
        [[nodiscard]] std::string launch_grant_detail(
            const Storage::LaunchGrantLookup& lookup, const Storage::LaunchGrantQuery& query, std::string_view launcher)
        {
            if (!lookup.stale_ok_node.empty())
            {
                return "a grant from " + lookup.stale_ok_node + " no longer matches OK node " + query.ok_node;
            }
            if (lookup.expired_at)
            {
                return "a grant from " + query.ok_node + " expired at " + Storage::format_launch_grant_time(*lookup.expired_at);
            }
            if (lookup.other_origin)
            {
                return "a grant from " + query.ok_node + " exists for another task";
            }
            if (lookup.other_grantee)
            {
                return "a grant from " + query.ok_node + " exists for another session";
            }
            return "no live grant (ask " + query.ok_node + " for orchestrator(action=\"grant\", sessionId=\"" + std::string(launcher) + "\", node=\"" +
                query.node + "\"))";
        }

        // The audit trail of a spent grant: a note on its task (posted, never waited on).
        void note_launch_grant_spent(ToolDeps& deps, const std::string& task_id, const Storage::LaunchGrantQuery& query, const std::string& chart_name,
            const std::string& launcher, const std::string& key)
        {
            if (task_id.empty())
            {
                return;
            }
            std::string text = "Launch OK for node " + query.node + " (chart " + chart_name + ", from " + query.ok_node + ") consumed by a launch from session " +
                launcher + " (lineage " + query.grantee_lineage + "); grant " + key;
            deps.write_queue.post(
                [task_id, text = std::move(text)](Storage::Database& db) -> std::expected<void, Error> {
                    Storage::TaskUpdate update;
                    update.note = text;
                    return Storage::update_task(db, task_id, update);
                },
                [task_id](const Error& error) { std::cerr << "Kaarne: noting a spent launch grant on task " << task_id << " failed: " << error.message << std::endl; });
        }
    } // namespace

    std::expected<std::optional<std::string>, Error> node_budget_line(
        Storage::Database& db, std::int64_t chart_id, std::string_view node, std::string_view lineage_id, std::string_view day)
    {
        auto loaded = Storage::load_newest_org_chart(db, chart_id);
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        if (!loaded->has_value())
        {
            return std::optional<std::string>{};
        }
        const auto* found = find_chart_node((*loaded)->chart, node);
        if (found == nullptr || !found->budget)
        {
            return std::optional<std::string>{};
        }
        auto used = Storage::org_node_usage_for_day(db, chart_id, node, day);
        if (!used)
        {
            return std::unexpected(used.error());
        }
        const auto tiers = [](const Storage::OrgNodeUsage& usage) {
            return "input " + Storage::format_org_token_count(usage.input) + ", cacheCreation " + Storage::format_org_token_count(usage.cache_creation) +
                ", cacheRead " + Storage::format_org_token_count(usage.cache_read) + ", output " + Storage::format_org_token_count(usage.output);
        };
        std::string line = "node " + std::string(node) + ", " + std::string(day) + " UTC: " + tiers(used->total);
        const auto crossings = Storage::org_budget_crossings(*found, *used, found->budget->per == "session" ? lineage_id : std::string_view{});
        if (!crossings.refuse.empty())
        {
            line += "; over refuseAt: " + Storage::join_org_budget_lines(crossings.refuse);
        }
        else if (!crossings.warn.empty())
        {
            line += "; over warnAt: " + Storage::join_org_budget_lines(crossings.warn);
        }
        return std::optional<std::string>(std::move(line));
    }

    std::expected<ChartLaunchGate, Error> run_chart_launch_gate(ToolDeps& deps, const ChartLaunchRequest& request)
    {
        if (request.rotation_predecessor != nullptr)
        {
            const auto& predecessor = *request.rotation_predecessor;
            if (!predecessor.org_chart_id)
            {
                return ChartLaunchGate{};
            }
            ChartLaunchBinding inherited{
                .chart_id = *predecessor.org_chart_id,
                .revision = predecessor.org_chart_revision,
                .source = "rotation",
                .node = predecessor.org_node,
                .bound_by = predecessor.org_bound_by,
                .bound_at = predecessor.org_bound_at,
            };
            auto cap = load_rotation_cap(deps.db, predecessor, request.proven_dead_session_ids);
            if (!cap)
            {
                inherited.warnings.push_back("node " + predecessor.org_node + ": maxLive was not checked for this successor: " + cap.error());
                return ChartLaunchGate(deps, std::move(inherited), std::string{});
            }
            if (*cap == nullptr)
            {
                return ChartLaunchGate(deps, std::move(inherited), std::string{});
            }
            const RotationCapContext& context = **cap;
            std::string violation;
            std::string reservation;
            if (predecessor.status == "running" || predecessor.status == "sleeping")
            {
                // It replaces a counted row, so there is nothing to reserve: no racing launch can
                // see fewer sessions on the node than before this rotation.
                auto counts = Storage::count_org_node_sessions(deps.db, context.slot);
                if (!counts)
                {
                    inherited.warnings.push_back("node " + predecessor.org_node + ": maxLive was not checked for this successor: " + counts.error().message);
                    return ChartLaunchGate(deps, std::move(inherited), std::string{});
                }
                violation = rotation_cap_violation(*context.node, *counts);
            }
            else
            {
                // A stopped predecessor holds no slot: this one takes a new one, atomically.
                auto reserved = [&] {
                    UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
                    return deps.write_queue
                        .submit([&](Storage::Database& db) {
                            return Storage::reserve_org_node_slot(db, context.slot, [&](const Storage::OrgNodeCounts& counts) {
                                violation = rotation_cap_violation(*context.node, counts);
                                return !context.enforce || violation.empty();
                            });
                        })
                        .get();
                }();
                if (!reserved)
                {
                    return std::unexpected(make_internal_error(reserved.error().message));
                }
                reservation = reserved->reservation_key.value_or(std::string{});
            }
            if (!violation.empty())
            {
                if (context.enforce)
                {
                    return std::unexpected(make_forbidden(std::string(kRefusalPrefix) + violation + request.stale_note));
                }
                inherited.warnings.push_back(std::move(violation));
            }
            return ChartLaunchGate(deps, std::move(inherited), std::move(reservation));
        }

        const auto nothing_to_bind_to = [&](std::string why) -> std::expected<ChartLaunchGate, Error> {
            if (request.explicit_node.empty())
            {
                return ChartLaunchGate{};
            }
            return std::unexpected(make_invalid_params(
                std::string(kRefusalPrefix) + "`node` \"" + request.explicit_node + "\" means nothing here: " + std::move(why)));
        };
        if (!request.workspace_id)
        {
            return nothing_to_bind_to("this launch has no workspace, so no chart governs it");
        }
        auto resolved = Storage::resolve_org_chart(deps.db, *request.workspace_id, request.task_id, request.plan_id);
        if (!resolved)
        {
            return std::unexpected(make_internal_error(resolved.error().message));
        }
        if (!resolved->has_value())
        {
            return nothing_to_bind_to("no chart governs this launch");
        }
        const auto& row = (*resolved)->chart;

        ChartLaunchBinding binding{
            .chart_id = row.chart_id,
            .revision = row.latest_revision,
            .chart_name = row.name,
            .source = (*resolved)->source,
            .enforcement = row.enforcement,
            .node = std::string(Storage::kOrgNodeUnassigned),
        };
        const bool enforce = row.enforcement != "advise"; // enforce is the default

        auto raw = Storage::export_org_chart(deps.db, *request.workspace_id, row.name, row.latest_revision);
        if (!raw)
        {
            return std::unexpected(make_internal_error(raw.error().message));
        }
        auto chart = raw->has_value() ? Storage::parse_org_chart(**raw)
                                      : std::expected<Storage::OrgChart, Error>(std::unexpected(Error{.message = "the revision is not stored"}));
        if (!chart)
        {
            // A chart import validated and this binary cannot read (a downgrade):
            // nothing can be enforced from it, and a chart is never what stops
            // work by accident.
            binding.warnings.push_back("chart " + row.name + " revision " + std::to_string(row.latest_revision) +
                " cannot be read, nothing was checked: " + chart.error().message);
            return ChartLaunchGate(deps, std::move(binding), std::string{});
        }

        std::string parent_node_id;
        if (request.parent_row != nullptr && request.parent_row->org_chart_id == row.chart_id)
        {
            parent_node_id = request.parent_row->org_node;
        }
        const auto choice = choose_chart_node(*chart, request.explicit_node, request.policy_key, parent_node_id);
        if (!choice.problem.empty())
        {
            if (enforce)
            {
                std::string message = std::string(kRefusalPrefix) + choice.problem;
                return std::unexpected(choice.unknown_node ? make_invalid_params(std::move(message)) : make_forbidden(std::move(message)));
            }
            binding.warnings.push_back(choice.problem);
        }
        if (!choice.note.empty())
        {
            binding.warnings.push_back(choice.note);
        }
        if (choice.node == nullptr)
        {
            return ChartLaunchGate(deps, std::move(binding), std::string{}); // unassigned: tagged, allowed, never capped
        }
        binding.node = choice.node->id;

        auto instance_caps = Storage::get_instance_session_caps(deps.db);
        if (!instance_caps)
        {
            return std::unexpected(make_internal_error(instance_caps.error().message));
        }
        ChartCapInput cap_input{
            .node = *choice.node,
            .variant_key = request.variant_key,
            .parent_node = parent_node_id.empty() ? nullptr : find_chart_node(*chart, parent_node_id),
            .launcher_is_operator = !request.parent_session_id.has_value(),
            .max_children_per_parent = instance_caps->max_children_per_parent,
        };
        Storage::OrgNodeSlotRequest slot{
            .chart_id = row.chart_id,
            .node = choice.node->id,
            .variant_id = request.variant_id,
            .parent_session_id = request.parent_session_id,
            .excluded_session_ids = request.proven_dead_session_ids,
            .workspace_id = request.workspace_id,
            .counts_unbound_here = unbound_counted_on(*chart, choice.node->id),
        };

        // The node's spend today. Read before the transaction: a launch racing
        // the line overspends by one session's start, never by a slot.
        std::vector<std::string> budget_refusals;
        const std::string budget_day = Storage::org_usage_day(deps.budget_now_unix());
        if (choice.node->budget)
        {
            auto refused = Storage::org_node_budget_launch_refusals(
                deps.db, row.chart_id, *choice.node, budget_day, request.proven_dead_session_ids);
            if (!refused)
            {
                return std::unexpected(make_internal_error(refused.error().message));
            }
            budget_refusals = std::move(*refused);
        }

        // The count and the reservation are one write transaction (see the store).
        // so is the launch grant -- looked up in it, spent in it only once the caps admitted
        // (a refused cap leaves it), and a DELETE that removes nothing means a racing launch
        // spent it first: the whole transaction, reservation included, rolls back.
        const auto grant_query = launch_grant_query(*choice.node, row.chart_id, request, parent_node_id);
        const std::string launcher = request.parent_session_id.value_or(std::string{});
        struct Reserved
        {
            Storage::OrgNodeSlotOutcome outcome;
            std::string spent_grant;
            std::string spent_grant_origin;
            bool lost_race = false;
        };
        std::vector<std::string> violations;
        auto reserved = [&] {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            return deps.write_queue
                .submit([&](Storage::Database& db) -> std::expected<Reserved, Error> {
                    auto transaction = Storage::Transaction::begin(db);
                    if (!transaction)
                    {
                        return std::unexpected(transaction.error());
                    }
                    std::optional<Storage::LiveLaunchGrant> grant;
                    cap_input.ok_given = false;
                    cap_input.ok_detail.clear();
                    if (grant_query)
                    {
                        auto found = Storage::find_launch_grants(db, *grant_query);
                        if (!found)
                        {
                            return std::unexpected(found.error());
                        }
                        if (!found->live.empty())
                        {
                            grant = found->live.front();
                            cap_input.ok_given = true;
                        }
                        else
                        {
                            cap_input.ok_detail = launch_grant_detail(*found, *grant_query, launcher);
                        }
                    }
                    auto slot_outcome = Storage::reserve_org_node_slot(db, slot, [&](const Storage::OrgNodeCounts& counts) {
                        cap_input.counts = counts;
                        violations = chart_cap_violations(cap_input);
                        violations.insert(violations.end(), budget_refusals.begin(), budget_refusals.end());
                        return !enforce || violations.empty();
                    });
                    if (!slot_outcome)
                    {
                        return std::unexpected(slot_outcome.error());
                    }
                    Reserved result{.outcome = std::move(*slot_outcome)};
                    if (result.outcome.reservation_key && enforce && grant)
                    {
                        auto spent = Storage::consume_launch_grant(db, grant->key);
                        if (!spent)
                        {
                            return std::unexpected(spent.error());
                        }
                        if (!*spent)
                        {
                            result.lost_race = true;
                            return result; // not committed: the reservation goes with the transaction
                        }
                        result.spent_grant = grant->key;
                        result.spent_grant_origin = grant->origin_id;
                    }
                    if (auto committed = transaction->commit(); !committed)
                    {
                        return std::unexpected(committed.error());
                    }
                    return result;
                })
                .get();
        }();
        if (!reserved)
        {
            return std::unexpected(make_internal_error(reserved.error().message));
        }
        if (reserved->lost_race)
        {
            return std::unexpected(make_forbidden(std::string(kRefusalPrefix) + "node " + choice.node->id + ": launch needs an OK from " +
                choice.node->launch_needs_ok_from + "; its grant was spent by another launch at the same moment" + request.stale_note));
        }
        if (!reserved->spent_grant.empty())
        {
            note_launch_grant_spent(deps, reserved->spent_grant_origin.empty() ? request.task_id : reserved->spent_grant_origin, *grant_query, row.name,
                launcher, reserved->spent_grant);
        }
        if (!reserved->outcome.reservation_key)
        {
            if (!budget_refusals.empty())
            {
                tell_user_launch_over_budget(deps, row.workspace_id, row.chart_id, choice.node->id, budget_day, join_problems(budget_refusals));
            }
            return std::unexpected(make_forbidden(std::string(kRefusalPrefix) + join_problems(violations) + request.stale_note));
        }
        binding.warnings.insert(binding.warnings.end(), violations.begin(), violations.end());
        return ChartLaunchGate(deps, std::move(binding), std::move(*reserved->outcome.reservation_key));
    }

    std::expected<void, Error> check_chart_launch_batch(
        ToolDeps& deps, const std::vector<ChartLaunchRequest>& requests, std::string_view action_label)
    {
        struct Placed
        {
            std::int64_t chart_id = 0;
            std::string node; // kOrgNodeUnassigned: a child of the launcher that sits on no node
            std::string variant_id;
        };
        std::vector<Placed> placed;
        std::set<std::string> grants_taken; // The grants earlier members will spend
        // Keyed by chart id + revision; std::map keeps the nodes choose_chart_node points into where they are.
        std::map<std::pair<std::int64_t, std::int64_t>, Storage::OrgChart> charts;
        const auto unassigned = [&](std::int64_t chart_id, const std::string& variant_id) {
            placed.push_back(Placed{.chart_id = chart_id, .node = std::string(Storage::kOrgNodeUnassigned), .variant_id = variant_id});
        };

        for (std::size_t index = 0; index < requests.size(); ++index)
        {
            const auto& request = requests[index];
            if (request.rotation_predecessor != nullptr)
            {
                continue; // inherits its binding; the launch gate applies the rotation rule to it
            }
            const std::string where = " (launch " + std::to_string(index + 1) + " of " + std::to_string(requests.size()) +
                (request.task_id.empty() ? std::string() : ", task " + request.task_id) + ") -- nothing was launched";
            const auto refuse = [&](Error base) -> std::unexpected<Error> {
                base.message = std::string(action_label) + base.message + where + request.stale_note;
                return std::unexpected(std::move(base));
            };
            const auto no_chart = [&](const std::string& why) -> std::expected<void, Error> {
                if (request.explicit_node.empty())
                {
                    unassigned(0, request.variant_id);
                    return {};
                }
                return refuse(make_invalid_params("`node` \"" + request.explicit_node + "\" means nothing here: " + why));
            };
            if (!request.workspace_id)
            {
                if (auto done = no_chart("this launch has no workspace, so no chart governs it"); !done)
                {
                    return done;
                }
                continue;
            }
            auto resolved = Storage::resolve_org_chart(deps.db, *request.workspace_id, request.task_id, request.plan_id);
            if (!resolved)
            {
                return std::unexpected(make_internal_error(resolved.error().message));
            }
            if (!resolved->has_value())
            {
                if (auto done = no_chart("no chart governs this launch"); !done)
                {
                    return done;
                }
                continue;
            }
            const auto& row = (*resolved)->chart;
            const bool enforce = row.enforcement != "advise";

            const auto key = std::make_pair(row.chart_id, row.latest_revision);
            auto cached = charts.find(key);
            if (cached == charts.end())
            {
                auto raw = Storage::export_org_chart(deps.db, *request.workspace_id, row.name, row.latest_revision);
                if (!raw)
                {
                    return std::unexpected(make_internal_error(raw.error().message));
                }
                auto parsed = raw->has_value() ? Storage::parse_org_chart(**raw)
                                               : std::expected<Storage::OrgChart, Error>(std::unexpected(Error{.message = "the revision is not stored"}));
                if (!parsed)
                {
                    unassigned(row.chart_id, request.variant_id); // the launch warns and checks nothing, so neither does this
                    continue;
                }
                cached = charts.emplace(key, std::move(*parsed)).first;
            }
            const auto& chart = cached->second;

            std::string parent_node_id;
            if (request.parent_row != nullptr && request.parent_row->org_chart_id == row.chart_id)
            {
                parent_node_id = request.parent_row->org_node;
            }
            const auto choice = choose_chart_node(chart, request.explicit_node, request.policy_key, parent_node_id);
            if (!choice.problem.empty() && enforce)
            {
                return refuse(choice.unknown_node ? make_invalid_params(choice.problem) : make_forbidden(choice.problem));
            }
            if (choice.node == nullptr || !choice.problem.empty())
            {
                unassigned(row.chart_id, request.variant_id);
                continue;
            }

            auto instance_caps = Storage::get_instance_session_caps(deps.db);
            if (!instance_caps)
            {
                return std::unexpected(make_internal_error(instance_caps.error().message));
            }
            auto counts = Storage::count_org_node_sessions(deps.db,
                Storage::OrgNodeSlotRequest{
                    .chart_id = row.chart_id,
                    .node = choice.node->id,
                    .variant_id = request.variant_id,
                    .parent_session_id = request.parent_session_id,
                    .excluded_session_ids = request.proven_dead_session_ids,
                    // As the launch gate counts: unbound live sessions of this policy + parent.
                    .workspace_id = request.workspace_id,
                    .counts_unbound_here = unbound_counted_on(chart, choice.node->id),
                });
            if (!counts)
            {
                return std::unexpected(make_internal_error(counts.error().message));
            }
            // What the members before this one will have added by the time it launches.
            for (const auto& earlier : placed)
            {
                if (request.parent_session_id)
                {
                    ++counts->parent_children_live;
                }
                if (earlier.chart_id == row.chart_id && earlier.node == choice.node->id)
                {
                    ++counts->live;
                    if (request.parent_session_id)
                    {
                        ++counts->under_parent_live;
                    }
                    if (!request.variant_id.empty() && earlier.variant_id == request.variant_id)
                    {
                        ++counts->variant_live;
                    }
                }
            }
            ChartCapInput cap_input{
                .node = *choice.node,
                .variant_key = request.variant_key,
                .parent_node = parent_node_id.empty() ? nullptr : find_chart_node(chart, parent_node_id),
                .launcher_is_operator = !request.parent_session_id.has_value(),
                .max_children_per_parent = instance_caps->max_children_per_parent,
                .counts = *counts,
            };
            // A live grant meets the OK clause, each grant for one member only.
            if (const auto grant_query = launch_grant_query(*choice.node, row.chart_id, request, parent_node_id))
            {
                auto found = Storage::find_launch_grants(deps.db, *grant_query);
                if (!found)
                {
                    return std::unexpected(make_internal_error(found.error().message));
                }
                const auto unspent = std::find_if(found->live.begin(), found->live.end(), [&](const auto& grant) { return !grants_taken.contains(grant.key); });
                if (unspent != found->live.end())
                {
                    grants_taken.insert(unspent->key);
                    cap_input.ok_given = true;
                }
                else
                {
                    cap_input.ok_detail = launch_grant_detail(*found, *grant_query, request.parent_session_id.value_or(std::string{}));
                }
            }
            auto violations = chart_cap_violations(cap_input);
            if (choice.node->budget && choice.node->budget->per != "session")
            {
                const std::string budget_day = Storage::org_usage_day(deps.budget_now_unix());
                auto used = Storage::org_node_usage_for_day(deps.db, row.chart_id, choice.node->id, budget_day);
                if (!used)
                {
                    return std::unexpected(make_internal_error(used.error().message));
                }
                const auto budget = Storage::org_budget_crossings(*choice.node, *used).refuse;
                violations.insert(violations.end(), budget.begin(), budget.end());
                if (enforce && !budget.empty())
                {
                    tell_user_launch_over_budget(deps, row.workspace_id, row.chart_id, choice.node->id, budget_day, join_problems(budget));
                }
            }
            if (enforce && !violations.empty())
            {
                return refuse(make_forbidden(join_problems(violations)));
            }
            placed.push_back(Placed{.chart_id = row.chart_id, .node = choice.node->id, .variant_id = request.variant_id});
        }
        return {};
    }

    namespace
    {
        // Whether a recorded (pid, start token)
        // still names a live process. is_same_process_alive answers false
        // for an access-denied OpenProcess too; process_liveness telling
        // `unknown` is "cannot tell", which counts as alive (the conservative
        // direction: never free a cap slot on a guess). A zero token is no
        // identity at all (callers skip it).
        [[nodiscard]] bool recorded_identity_alive(std::int64_t pid, std::int64_t token)
        {
            if (Platform::is_same_process_alive(pid, static_cast<unsigned long long>(token)))
            {
                return true;
            }
            return Platform::process_liveness(pid) == Platform::Liveness::unknown;
        }

        // A running row is PROVEN dead only when at
        // least one identity is known for it and none of them is alive:
        //  - the agent host (host_pid, host_start_time), when recorded;
        //  - the session's own child: os_pid with each start token the drain
        //    tick recorded for that pid (session_process), by exact token --
        //    a reused pid carries a different token and proves nothing alive;
        //  - os_pid with NO recorded token: dead only when no process holds
        //    that pid at all (gone) or its process object has exited -- a live
        //    process under that pid cannot be told apart from ours, so it
        //    counts.
        // No identity at all (a launch whose pid is not written yet, a legacy
        // row) counts as live. Never an image name. Pure OS reads.
        //
        // The verdict is three-way so
        // the close pass can LIST a row with no recorded identity instead of
        // folding it into "alive". proven_dead_running_session_ids is the two-way view
        // every cap caller already used.
        enum class RowVerdict
        {
            alive,
            dead,
            no_identity
        };

        [[nodiscard]] RowVerdict running_row_verdict(const Storage::RunningSessionIdentity& row)
        {
            bool evidence = false;
            if (row.host_pid && row.host_start_time && *row.host_pid > 0 && *row.host_start_time != 0)
            {
                evidence = true;
                if (recorded_identity_alive(*row.host_pid, *row.host_start_time))
                {
                    return RowVerdict::alive;
                }
            }
            if (row.os_pid && *row.os_pid > 0)
            {
                evidence = true;
                bool any_token = false;
                for (const std::int64_t token : row.os_pid_start_tokens)
                {
                    if (token == 0)
                    {
                        continue;
                    }
                    any_token = true;
                    if (recorded_identity_alive(*row.os_pid, token))
                    {
                        return RowVerdict::alive;
                    }
                }
                if (!any_token)
                {
                    const auto liveness = Platform::process_liveness(*row.os_pid);
                    if (liveness != Platform::Liveness::gone && liveness != Platform::Liveness::exited)
                    {
                        return RowVerdict::alive;
                    }
                }
            }
            return evidence ? RowVerdict::dead : RowVerdict::no_identity;
        }

        // The running local rows this process's registry does NOT run, judged
        // by running_row_verdict. DB read under the dispatch mutex, OS probes
        // with it released (as proven_dead_running_session_ids always did).
        struct RunningRowScan
        {
            std::vector<Storage::RunningSessionIdentity> dead; // the snapshot, so a writer can tell it moved
            std::vector<std::string> no_identity;
        };

        [[nodiscard]] std::expected<RunningRowScan, Error> scan_running_rows(ToolDeps& deps)
        {
            auto identities = Storage::list_running_local_session_identities(deps.db);
            if (!identities)
            {
                return std::unexpected(identities.error());
            }
            std::vector<Storage::RunningSessionIdentity> candidates;
            candidates.reserve(identities->size());
            for (auto& identity : *identities)
            {
                if (deps.agent_session_registry != nullptr)
                {
                    if (auto process = deps.agent_session_registry->find(identity.session_id);
                        process != nullptr && process->status() == Orchestrator::ProcessStatus::Running)
                    {
                        continue;
                    }
                }
                candidates.push_back(std::move(identity));
            }
            RunningRowScan scan;
            if (candidates.empty())
            {
                return scan;
            }
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            for (auto& candidate : candidates)
            {
                switch (running_row_verdict(candidate))
                {
                case RowVerdict::dead:
                    scan.dead.push_back(std::move(candidate));
                    break;
                case RowVerdict::no_identity:
                    scan.no_identity.push_back(candidate.session_id);
                    break;
                case RowVerdict::alive:
                    break;
                }
            }
            return scan;
        }
    } // namespace

    // The running rows of this machine whose
    // process is proven dead (running_row_verdict): they hold no slot
    // under max_children_per_parent / max_running_sessions. The DB read
    // runs with dispatch_mutex_ held like every other deps.db read; a row
    // THIS process's registry still holds as Running is live without an
    // OS call; the OS calls run with dispatch_mutex_ released (no
    // registry, no DB, no write queue inside).
    [[nodiscard]] std::expected<std::vector<std::string>, Error> proven_dead_running_session_ids(ToolDeps& deps)
    {
        auto scan = scan_running_rows(deps);
        if (!scan)
        {
            return std::unexpected(scan.error());
        }
        std::vector<std::string> dead;
        dead.reserve(scan->dead.size());
        for (const auto& row : scan->dead)
        {
            dead.push_back(row.session_id);
        }
        return dead;
    }

    // See the header. One scan (the
    // LIVE-CAP check above), then ONE writer job closing at most `max_rows`.
    [[nodiscard]] std::expected<StaleRunningRowsReport, Error> close_proven_dead_running_sessions(ToolDeps& deps, std::size_t max_rows)
    {
        auto scan = scan_running_rows(deps);
        if (!scan)
        {
            return std::unexpected(scan.error());
        }
        StaleRunningRowsReport report;
        report.no_identity = std::move(scan->no_identity);
        if (scan->dead.empty())
        {
            return report;
        }
        if (scan->dead.size() > max_rows)
        {
            report.deferred = scan->dead.size() - max_rows;
            scan->dead.resize(max_rows);
        }
        auto outcome = [&] {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            return deps.write_queue
                .submit([&](Storage::Database& db) -> std::expected<StaleRunningRowsReport, Error> {
                    StaleRunningRowsReport done;
                    auto current = Storage::list_running_local_session_identities(db);
                    if (!current)
                    {
                        return std::unexpected(current.error());
                    }
                    for (const auto& snapshot : scan->dead)
                    {
                        // The row must still be the one that was judged: running, with the SAME recorded identity.
                        // A respawn / resume under this id re-records its pid, and then the verdict is stale.
                        const auto it = std::find_if(current->begin(), current->end(), [&](const Storage::RunningSessionIdentity& row) {
                            return row.session_id == snapshot.session_id;
                        });
                        if (it == current->end() || it->os_pid != snapshot.os_pid || it->host_pid != snapshot.host_pid ||
                            it->host_start_time != snapshot.host_start_time || it->os_pid_start_tokens != snapshot.os_pid_start_tokens)
                        {
                            done.changed.push_back(snapshot.session_id);
                            continue;
                        }
                        auto row = Storage::get_agent_session(db, snapshot.session_id);
                        if (!row)
                        {
                            return std::unexpected(row.error());
                        }
                        if (!row->has_value() || (*row)->status != "running")
                        {
                            done.changed.push_back(snapshot.session_id);
                            continue;
                        }
                        // The same writes the natural-exit path makes (drain_and_reap_sessions): a session that asked
                        // to sleep and whose process ended goes to sleeping; any other row becomes exited with no
                        // exit code (unknown). Both go through the store, so closed_at, the thread auto-close, the
                        // open tool-call close and the lead's 'child' wake are the ordinary ones.
                        if (!(*row)->sleep_requested_at.empty())
                        {
                            auto slept = Storage::mark_agent_session_sleeping(db, snapshot.session_id);
                            if (!slept)
                            {
                                return std::unexpected(slept.error());
                            }
                            done.closed.push_back(snapshot.session_id);
                            continue;
                        }
                        if (auto updated = Storage::update_agent_session(
                                db, snapshot.session_id, Storage::AgentSessionUpdate{.status = std::string("exited")});
                            !updated)
                        {
                            return std::unexpected(updated.error());
                        }
                        // The row has no reason column (and no schema step was allowed): the reason is a note in the
                        // session's own transcript, plus the caller's server.log line. Best effort.
                        const nlohmann::json note{
                            {"type", "kaarne_context_note"}, {"phase", "stale_running_closed"}, {"text", std::string(kStaleRunningClosedReason)}};
                        (void)Storage::append_transcript_event(db, snapshot.session_id, note.dump() + "\n");
                        done.closed.push_back(snapshot.session_id);
                    }
                    return done;
                })
                .get();
        }();
        if (!outcome)
        {
            return std::unexpected(outcome.error());
        }
        report.closed = std::move(outcome->closed);
        report.changed = std::move(outcome->changed);
        return report;
    }

    // " -- not counted: N running row(s) whose recorded process has exited"
    // (empty for none) -- appended to a cap refusal so a lead can see the
    // stale rows were already discounted.
    [[nodiscard]] std::string stale_rows_note(std::size_t stale)
    {
        if (stale == 0)
        {
            return {};
        }
        return "; not counted: " + std::to_string(stale) +
            " stale running row(s) whose recorded process (pid + start token) has exited";
    }

    LaunchSlotReservation::~LaunchSlotReservation()
    {
        release();
    }

    std::expected<void, Error> LaunchSlotReservation::acquire(
        const std::optional<std::string>& parent_session_id, const Storage::InstanceSessionCaps& caps)
    {
        // stale running rows (process proven
        // dead by pid + start token) hold no slot.
        auto dead = proven_dead_running_session_ids(deps_);
        if (!dead)
        {
            return std::unexpected(make_internal_error(dead.error().message));
        }
        auto outcome = [&] {
            UnlockForSlowIo unlocked(deps_.dispatch_mutex_held_by_caller, deps_.note_dispatch_unlocked_ms);
            return deps_.write_queue
                .submit([&](Storage::Database& db) {
                    return Storage::reserve_launch_slot(
                        db, parent_session_id, caps.max_running_sessions, caps.max_children_per_parent, *dead);
                })
                .get();
        }();
        if (!outcome)
        {
            return std::unexpected(make_internal_error(outcome.error().message));
        }
        if (outcome->reservation_key)
        {
            key_ = std::move(*outcome->reservation_key);
            proven_dead_ = std::move(*dead); // The chart's counts discount the same rows
            return {};
        }
        const auto launching_note = [](int launching) {
            return launching > 0 ? " (" + std::to_string(launching) + " still launching)" : std::string();
        };
        if (parent_session_id && outcome->running_children + outcome->launching_children >= caps.max_children_per_parent)
        {
            return std::unexpected(make_forbidden(
                "orchestrator(action=\"launch\"): this session already has " +
                std::to_string(outcome->running_children + outcome->launching_children) + " running child session(s)" +
                launching_note(outcome->launching_children) + " — max_children_per_parent is " +
                std::to_string(caps.max_children_per_parent) +
                " concurrent children per lead (instance setting, Settings → Instance)" + stale_rows_note(dead->size())));
        }
        return std::unexpected(make_forbidden(
            "orchestrator(action=\"launch\"): this instance already has " + std::to_string(outcome->running + outcome->launching) +
            " running session(s)" + launching_note(outcome->launching) + " — max_running_sessions is " +
            std::to_string(caps.max_running_sessions) +
            " (instance setting, Settings → Instance); wait for a session to exit or raise the limit" + stale_rows_note(dead->size())));
    }

    void LaunchSlotReservation::release() noexcept
    {
        if (key_.empty())
        {
            return;
        }
        // Fire-and-forget: no WriteQueue .get() on the way out (the
        // dispatch mutex may be held here). A lost release only
        // means the row stops counting after the TTL.
        deps_.write_queue.post(
            [key = std::move(key_)](Storage::Database& db) { return Storage::release_launch_slot(db, key); }, [](const Error&) {});
        key_.clear();
    }

    // ---- See the header ----
    std::expected<OrgAssignResult, Error> assign_session_to_org_node(ToolDeps& deps, const OrgAssignRequest& request)
    {
        const auto refused = [](const std::string& why) -> std::unexpected<Error> {
            return std::unexpected(make_forbidden(std::string(kOrgAssignRefusalPrefix) + why));
        };
        auto row = Storage::get_agent_session(deps.db, request.session_id);
        if (!row)
        {
            return std::unexpected(make_internal_error(row.error().message));
        }
        if (!*row || (request.workspace_id && (*row)->workspace_id != *request.workspace_id))
        {
            return std::unexpected(make_not_found("no session " + request.session_id + (request.workspace_id ? " in this workspace" : "")));
        }
        const Storage::AgentSessionRow session = std::move(**row);
        const std::string& id = session.session_id;
        if (session.status != "running" && session.status != "sleeping")
        {
            return refused("session " + id + " is " + session.status + ", not running");
        }
        if (session.org_chart_id && !session.org_node.empty() && session.org_node != Storage::kOrgNodeUnassigned)
        {
            return refused("session " + id + " already sits on node " + session.org_node + "; moving a session to another node is not possible yet");
        }

        // The governing chart: the launch gate's resolution for this session's workspace and origin.
        std::string task_id;
        std::string plan_id;
        auto backlinks = Storage::list_backlinks(deps.db, "session", id);
        if (!backlinks)
        {
            return std::unexpected(make_internal_error(backlinks.error().message));
        }
        for (const auto& owner : *backlinks)
        {
            if (owner.relation == "spawned" && (owner.owner_kind == "task" || owner.owner_kind == "plan"))
            {
                (owner.owner_kind == "task" ? task_id : plan_id) = owner.owner_id;
                break;
            }
        }
        auto resolved = Storage::resolve_org_chart(deps.db, session.workspace_id, task_id, plan_id);
        if (!resolved)
        {
            return std::unexpected(make_internal_error(resolved.error().message));
        }
        if (!resolved->has_value())
        {
            return refused("no chart governs session " + id);
        }
        const Storage::OrgChartRow chart_row = (*resolved)->chart;
        if (!request.chart_name.empty() && chart_row.name != request.chart_name)
        {
            return refused("chart " + request.chart_name + " does not govern session " + id + "; chart " + chart_row.name + " does");
        }
        if (session.org_chart_id && *session.org_chart_id != chart_row.chart_id)
        {
            return refused("session " + id + " was launched under another chart (" + std::to_string(*session.org_chart_id) + "), not " + chart_row.name);
        }
        auto loaded = Storage::load_newest_org_chart(deps.db, chart_row.chart_id);
        if (!loaded)
        {
            return std::unexpected(make_internal_error(loaded.error().message));
        }
        if (!loaded->has_value())
        {
            return refused("chart " + chart_row.name + " has no revision this binary can read");
        }
        const Storage::LoadedOrgChart chart = std::move(**loaded);
        const auto* node = find_chart_node(chart.chart, request.node);
        if (node == nullptr)
        {
            return refused("node " + request.node + " is not in chart " + chart_row.name + " (revision " + std::to_string(chart.row.latest_revision) + ")");
        }
        std::string policy_key;
        if (!session.policy_id.empty())
        {
            auto policy = Storage::get_role_policy(deps.db, session.policy_id);
            if (!policy)
            {
                return std::unexpected(make_internal_error(policy.error().message));
            }
            if (policy->has_value())
            {
                policy_key = (*policy)->policy_key;
            }
        }
        if (policy_key != node->policy)
        {
            return refused("node " + node->id + " takes policy " + node->policy + "; session " + id + " is " +
                (policy_key.empty() ? std::string("of no role policy") : "policy " + policy_key));
        }

        // Its own lineage holds the seat it is taking: count everyone else, as a rotation does.
        std::vector<std::string> excluded;
        {
            auto dead = proven_dead_running_session_ids(deps);
            if (!dead)
            {
                return std::unexpected(make_internal_error(dead.error().message));
            }
            excluded = std::move(*dead);
        }
        excluded.push_back(id);
        if (session.lineage_id)
        {
            auto lineage = Storage::list_lineage(deps.db, *session.lineage_id);
            if (!lineage)
            {
                return std::unexpected(make_internal_error(lineage.error().message));
            }
            for (const auto& member : *lineage)
            {
                excluded.push_back(member.session_id);
            }
        }
        const bool enforce = chart.row.enforcement != "advise";
        const Storage::OrgNodeBindRequest bind{
            .session_id = id,
            .revision = chart.row.latest_revision,
            .bound_by = request.assigned_by,
            .slot =
                Storage::OrgNodeSlotRequest{
                    .chart_id = chart_row.chart_id,
                    .node = node->id,
                    .excluded_session_ids = std::move(excluded),
                    .workspace_id = session.workspace_id,
                    .counts_unbound_here = unbound_counted_on(chart.chart, node->id),
                },
        };
        std::string violation;
        auto outcome = [&] {
            UnlockForSlowIo unlocked(deps.dispatch_mutex_held_by_caller, deps.note_dispatch_unlocked_ms);
            return deps.write_queue
                .submit([&](Storage::Database& db) {
                    return Storage::bind_agent_session_org_node(db, bind, [&](const Storage::OrgNodeCounts& counts) {
                        violation = rotation_cap_violation(*node, counts);
                        return !enforce || violation.empty();
                    });
                })
                .get();
        }();
        if (!outcome)
        {
            return std::unexpected(make_internal_error(outcome.error().message));
        }
        if (!outcome->refusal.empty())
        {
            return refused(outcome->refusal);
        }
        if (!outcome->bound)
        {
            return refused(violation);
        }
        OrgAssignResult result{
            .session_id = id,
            .chart_id = chart_row.chart_id,
            .chart_name = chart_row.name,
            .revision = chart.row.latest_revision,
            .node = node->id,
            .bound_by = request.assigned_by,
            .bound_at = outcome->bound_at,
        };
        if (!violation.empty())
        {
            result.warnings.push_back(std::move(violation));
        }
        return result;
    }
} // namespace kaarne::Mcp
