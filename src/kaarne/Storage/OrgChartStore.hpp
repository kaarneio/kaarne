// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// A declared organisation (a Kaarne record with revisions, strict JSON; the
// file is import/export) stored as append-only raw
// revisions over the `org_chart` + `org_chart_revision` tables, the
// brief/brief_revision pattern (BriefStore.hpp). Every statement on those
// tables lives here (no SQL outside stores).
//
// IMMUTABILITY: there is no DELETE statement in this store, and the only UPDATE
// is set_default_org_chart (the workspace's PICK of its default chart).
//   - A revision is written once. import_org_chart mints N+1 (1 for a new
//     name) and never rewrites N.
//   - The header (`kind`, `enforcement`, `workspace_default`) is written once,
//     by revision 1. Those three are also in every revision's bytes, so a later
//     revision that changes one (against what revision 1 declared) is REFUSED,
//     naming the field. `workspace_default` alone can then be moved, by
//     set_default_org_chart: a pick is a decision about the workspace, not an
//     edit of the chart, so the header holds the live pick and the bytes keep
//     the declaration.
//
// BYTES: export_org_chart answers exactly the bytes import stored (CRLF, a
// UTF-8 BOM, key order, whitespace), and sha256 is the lowercase hex SHA-256 of
// those bytes (kaarne::sha256_hex).
//
// TWO STEPS, BOTH PURE: parse_org_chart turns bytes into a typed OrgChart (the
// shape) and validate_org_chart checks the invariants
// against an OrgChartContext, the roster and the instance caps as plain data,
// so both run without a database. load_org_chart_context reads that context
// from the tables; import_org_chart runs the lot.
//
// A refusal carries Error::code == kOrgChartRefusedCode, and its message has one
// line per problem, each naming the node or field; any other code is a database
// failure.

#include "kaarne/Error.hpp"
#include "kaarne/Storage/Database.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kaarne::Storage
{
    // The format key of a chart file: `kaarneOrgChart`, the only spelling read.
    // A file without it is refused naming it; a format key in any other spelling is no format key.
    inline constexpr std::string_view kOrgChartFormatKey = "kaarneOrgChart";
    // The format key's value this binary reads; a higher one is refused.
    inline constexpr int kOrgChartFormatVersion = 1;
    inline constexpr std::size_t kMaxOrgChartBytes = 256 * 1024;
    // Error::code of a refusal (shape, invariant or header conflict), never an sqlite code.
    inline constexpr int kOrgChartRefusedCode = -4091;

    struct OrgChartVariant
    {
        std::string key;
        std::optional<double> max_share; // (0, 1]; nullopt = no share cap
    };

    struct OrgChartBudgetPerDay
    {
        std::optional<std::int64_t> input;
        std::optional<std::int64_t> cache_creation;
        std::optional<std::int64_t> cache_read;
        std::optional<std::int64_t> output;
    };

    struct OrgChartBudget
    {
        // Exactly one of the two.
        std::optional<OrgChartBudgetPerDay> per_day;
        std::optional<std::int64_t> tokens_per_day;
        std::string per = "node"; // node | session
        std::optional<double> warn_at;   // (0, 1], a share of the budget
        std::optional<double> refuse_at; // (0, 1], a share of the budget
    };

    struct OrgChartRunCaps
    {
        std::optional<std::int64_t> max_turns;
        std::optional<std::int64_t> max_minutes;
        std::optional<std::int64_t> max_tokens_w;
    };

    struct OrgChartNode
    {
        std::string id;
        std::string title; // "" = none
        std::string policy; // a role_policy key
        std::vector<OrgChartVariant> variants; // empty = not narrowed by the chart
        std::string reports_to; // a node id or the user node's id
        std::int64_t max_live = 0;
        std::optional<std::int64_t> stop_launching_at;
        std::optional<std::int64_t> max_children;
        std::optional<std::int64_t> max_per_parent;
        std::vector<std::string> may_launch; // node ids
        std::vector<std::string> rules;      // tier1 | tier2 (tier3 is the user's alone)
        bool may_redirect_up = false;
        std::string launch_needs_ok_from; // a node id or the user node's id; "" = none
        std::optional<OrgChartBudget> budget;
        std::string residency; // resident | heartbeat; "" = not stated
        std::optional<OrgChartRunCaps> run;
        std::optional<std::vector<std::string>> wake_on; // wake_event kinds; nullopt = the default set
        std::optional<std::int64_t> heartbeat_timer_minutes;
        std::optional<std::int64_t> coalesce_seconds;
    };

    // What happens to a question the user does not answer.
    // Present only when the chart states it; absent = today's behaviour (the
    // question waits in the Inbox until the user answers).
    struct OrgChartNoAnswer
    {
        std::int64_t after_seconds = 0; // >= 0
        std::string then;               // escalate | default | hold
        std::string escalate_to;        // a node id; set exactly when then == escalate
    };

    struct OrgChartUser
    {
        std::string id;
        std::string principal; // a principal slug
        std::vector<std::string> rules; // always holds tier3
        std::string reach = "inbox";    // inbox | push
        std::optional<OrgChartNoAnswer> no_answer; // nullopt = not stated
    };

    struct OrgChartQuestionClass
    {
        std::int64_t tier = 0; // 1..3
        std::string name;
        std::vector<std::string> matches;
        std::string ruled_by;          // a node id or the user node's id
        std::vector<std::string> tell; // node ids and/or the user node's id
    };

    struct OrgChartFlow
    {
        std::string at; // a node id
        std::string kind; // "" = not stated
        std::vector<std::string> steps;
        bool daemon_advances = false;
        std::string exceptions_wake; // a node id or the user node's id; "" = `at`
    };

    struct OrgChart
    {
        std::int64_t format_version = 0;
        std::string name;
        std::string kind;      // engineering | marketing | research | custom
        std::string workspace; // a workspace slug; "" = not stated (any import target)
        std::string enforcement = "enforce"; // enforce | advise (enforce by default)
        bool workspace_default = false;
        OrgChartUser user;
        std::vector<OrgChartQuestionClass> question_classes;
        std::vector<OrgChartNode> nodes;
        std::vector<OrgChartFlow> flows;
    };

    // What one policy of the workspace contributes to the invariants.
    struct OrgChartPolicyFacts
    {
        std::int64_t max_delegation_depth = 0;
        std::vector<std::string> approved_variants; // live and approved variant keys
    };

    // The facts a chart is checked against, as plain data.
    struct OrgChartContext
    {
        std::string workspace_slug;
        std::map<std::string, OrgChartPolicyFacts, std::less<>> policies; // by policy key
        std::int64_t max_running_sessions = 0;
        std::int64_t max_children_per_parent = 0;
    };

    // Strict JSON: the format version, unknown and
    // duplicate keys refused, every field typed, every string free of secret,
    // path and model shapes. Reports every shape problem it finds, not the first.
    [[nodiscard]] std::expected<OrgChart, Error> parse_org_chart(std::string_view raw);

    // The invariants on load, all of them reported at once:
    //  - the user node is the only tier-3 ruler: no agent node holds tier3 and
    //    no tier-3 question class is ruled by an agent node;
    //  - every policy is a role_policy key, every variant a live approved
    //    execution_variant of that policy;
    //  - every reference resolves and no reportsTo line has a cycle;
    //  - depth: a node that launches (it has a direct report or a mayLaunch) at
    //    chart depth d needs d + 1 <= max_delegation_depth of its OWN policy, the
    //    check the launch path makes on the caller. A node reporting to the user
    //    is depth 0. A leaf launches nothing and is not constrained: the live
    //    roster has max_delegation_depth 0 on every worker policy;
    //  - the sum of maxLive <= max_running_sessions;
    //  - maxChildren <= max_children_per_parent.
    [[nodiscard]] std::expected<void, Error> validate_org_chart(const OrgChart& chart, const OrgChartContext& context);

    // How many children a node's sessions may run at once under `context`: the
    // lower of the node's maxChildren and the instance cap. An instance cap
    // lowered after the import still wins here.
    [[nodiscard]] std::int64_t effective_max_children(const OrgChartNode& node, const OrgChartContext& context);

    // The context of one workspace, read from the role_policy and
    // execution_variant tables and the instance caps. Refused for an unknown
    // workspace.
    [[nodiscard]] std::expected<OrgChartContext, Error> load_org_chart_context(Database& db, std::int64_t workspace_id);

    // The header + its newest revision.
    struct OrgChartRow
    {
        std::int64_t chart_id = 0;
        std::int64_t workspace_id = 0;
        std::string name;
        std::string kind;
        std::string enforcement;
        bool workspace_default = false;
        std::optional<std::int64_t> created_by; // nullopt = the operator
        std::string created_at;
        std::int64_t latest_revision = 0;
        std::int64_t revision_count = 0;
        std::string latest_sha256;
        std::string latest_created_at;
    };

    struct OrgChartRevisionRow
    {
        std::int64_t chart_id = 0;
        std::string name;
        std::int64_t revision = 0;
        std::string raw; // the stored bytes; empty in list_org_chart_revisions
        std::string sha256;
        std::optional<std::int64_t> author_id; // nullopt = the operator
        std::string created_at;
        std::string note; // "" = none
    };

    // Parse + validate + a new revision (the chart at revision 1 when its name
    // is new). The name comes from the bytes. Refused, nothing written, when the
    // bytes fail either step, when `workspace` names another workspace, when a
    // later revision changes kind, enforcement or workspaceDefault, or when
    // workspaceDefault is set while another chart of the workspace holds it.
    // Joins the caller's transaction when one is open.
    [[nodiscard]] std::expected<OrgChartRevisionRow, Error> import_org_chart(Database& db, std::int64_t workspace_id, std::string_view raw,
        std::optional<std::int64_t> author_id, std::string_view note);

    // The stored bytes of one revision, or of the newest when `revision` is
    // nullopt. Nullopt when that chart or revision is not stored.
    [[nodiscard]] std::expected<std::optional<std::string>, Error> export_org_chart(
        Database& db, std::int64_t workspace_id, std::string_view name, std::optional<std::int64_t> revision = std::nullopt);

    // One revision with its bytes; nullopt when (name, N) is not stored.
    [[nodiscard]] std::expected<std::optional<OrgChartRevisionRow>, Error> find_org_chart_revision(
        Database& db, std::int64_t workspace_id, std::string_view name, std::int64_t revision);

    // Nullopt when the workspace has no chart of that name.
    [[nodiscard]] std::expected<std::optional<OrgChartRow>, Error> find_org_chart(
        Database& db, std::int64_t workspace_id, std::string_view name);

    // Every chart of the workspace, by name.
    [[nodiscard]] std::expected<std::vector<OrgChartRow>, Error> list_org_charts(Database& db, std::int64_t workspace_id);

    // Whether the chart's NEWEST revision can be read by this binary. "" = it parses; otherwise the
    // refusal text parse_org_chart gives (the same text every other surface shows). An Error only for
    // a storage failure. A chart that cannot be read governs nothing, however its enforcement reads.
    [[nodiscard]] std::expected<std::string, Error> org_chart_unreadable_reason(Database& db, const OrgChartRow& chart);

    // A workspace's default chart whose newest revision cannot be read: the doctor's finding.
    struct UnreadableDefaultOrgChart
    {
        std::string workspace_slug;
        OrgChartRow chart;
        std::string reason; // the refusal text, never empty
    };
    [[nodiscard]] std::expected<std::vector<UnreadableDefaultOrgChart>, Error> list_unreadable_default_org_charts(Database& db);

    // Every revision of one chart, oldest first, WITHOUT the bytes. Empty when
    // the chart does not exist.
    [[nodiscard]] std::expected<std::vector<OrgChartRevisionRow>, Error> list_org_chart_revisions(
        Database& db, std::int64_t workspace_id, std::string_view name);

    // ---- resolution -----------------------------
    // Which chart governs a piece of work: the first that exists of
    //   1. the TASK's own `organisation` (task.org_chart_id),
    //   2. the PLAN's (plan.org_chart_id) -- `plan_id`, or the task's own plan
    //      when `plan_id` is empty,
    //   3. the workspace's default chart (workspace_default = 1),
    // else none (nullopt: no organisation is declared, and a caller keeps the
    // delegation tree it has today). Read-only, no side effects; the chart is
    // always the workspace's own (a stored id of another workspace is skipped).
    // The revision is the chart's NEWEST one, with its sha256, so a caller can
    // record exactly which bytes governed. Callers use this and nothing else.
    inline constexpr std::string_view kOrgChartSourceTask = "task";
    inline constexpr std::string_view kOrgChartSourcePlan = "plan";
    inline constexpr std::string_view kOrgChartSourceWorkspaceDefault = "workspace_default";

    struct ResolvedOrgChart
    {
        OrgChartRow chart;      // the header and its newest revision
        std::string source;     // one of the kOrgChartSource* values
    };

    [[nodiscard]] std::expected<std::optional<ResolvedOrgChart>, Error> resolve_org_chart(
        Database& db, std::int64_t workspace_id, std::string_view task_id = {}, std::string_view plan_id = {});

    // Picks (make_default) or releases the workspace's default chart
    // (PUT .../org-charts/:name/default). Picking releases the previous holder in
    // the same step; releasing a chart that is not the default is a no-op.
    // Nullopt when the workspace has no chart of that name; otherwise the
    // header as it now stands. Joins the caller's transaction when one is open.
    [[nodiscard]] std::expected<std::optional<OrgChartRow>, Error> set_default_org_chart(
        Database& db, std::int64_t workspace_id, std::string_view name, bool make_default);

    // import_org_chart's whole decision (parse, validate, header rules, the
    // revision number it would mint) with nothing kept: the dry run behind
    // POST .../org-charts/validate. Refused with the same Error import gives.
    // Needs no open transaction (it opens one and lets it roll back).
    [[nodiscard]] std::expected<OrgChartRevisionRow, Error> dry_run_import_org_chart(Database& db, std::int64_t workspace_id, std::string_view raw);

    // ---- budgets -------------
    // Raw counts per tier, no weighting, no prices.
    //
    // WHAT A DAY IS. agent_session.usage_* only grows and has no day, and a lead
    // woken across midnight keeps its row, so summing those columns cannot answer
    // for a day. org_node_usage_day holds the growth per session per UTC day:
    // accrue_org_node_usage adds whatever a bound session has beyond what was
    // already accrued to the day it is called with. The daemon's wake pass calls
    // it, so a number lags usage by one pass (usage itself flushes up to 10 s
    // late). A session that reports no usage (Codex) has no row and sums to zero.
    // The rules are in docs/org-chart.md, Budgets.
    struct OrgNodeUsage
    {
        std::int64_t input = 0;
        std::int64_t cache_creation = 0;
        std::int64_t cache_read = 0;
        std::int64_t output = 0;

        [[nodiscard]] std::int64_t total() const { return input + cache_creation + cache_read + output; }
    };

    struct OrgSessionUsage
    {
        std::string session_id; // the rotation lineage: its root's id, a session's own id if it never rotated
        OrgNodeUsage usage;
    };

    struct OrgNodeDayUsage
    {
        OrgNodeUsage total;
        std::vector<OrgSessionUsage> sessions; // one per lineage, by id; only those with usage
    };

    struct OrgUsageNode
    {
        std::int64_t chart_id = 0;
        std::string node;
    };

    // "YYYY-MM-DD", the UTC day of a unix time.
    [[nodiscard]] std::string org_usage_day(std::int64_t unix_seconds);

    // Is there growth accrue_org_node_usage would write? A read, so an idle tick
    // costs no write job.
    [[nodiscard]] std::expected<bool, Error> org_node_usage_accrual_due(Database& db);

    // Running it twice adds nothing the second time, and any number of writers may
    // run it at once: it serialises on one kaarne_meta row in its own transaction
    // (or the caller's, which then holds that row until it ends).
    [[nodiscard]] std::expected<void, Error> accrue_org_node_usage(Database& db, std::string_view day);

    // The same for one session, for the path that is about to delete its row.
    [[nodiscard]] std::expected<void, Error> accrue_org_node_usage_of_session(Database& db, std::string_view session_id, std::string_view day);

    // THE roll-up: one node on one day, every chart revision, deleted sessions too.
    // A rotation lineage is one entry of `sessions`, however many sessions it had.
    [[nodiscard]] std::expected<OrgNodeDayUsage, Error> org_node_usage_for_day(
        Database& db, std::int64_t chart_id, std::string_view node, std::string_view day);

    // The roll-up plus what its bound sessions have not had accrued yet, counted as
    // `day`. What a launch reads, so it does not wait for the next wake pass.
    [[nodiscard]] std::expected<OrgNodeDayUsage, Error> org_node_usage_live_for_day(
        Database& db, std::int64_t chart_id, std::string_view node, std::string_view day);

    // Why a budget refuses a launch onto `node` now, one sentence per crossing. A
    // `per: node` budget reads the node's live day. A `per: session` budget reads
    // each live lineage's: a lineage that has ended no longer holds a launch back.
    // `proven_dead_session_ids` are running rows the launch path proved gone.
    [[nodiscard]] std::expected<std::vector<std::string>, Error> org_node_budget_launch_refusals(
        Database& db, std::int64_t chart_id, const OrgChartNode& node, std::string_view day, const std::vector<std::string>& proven_dead_session_ids = {});

    // Every node with usage on that day.
    [[nodiscard]] std::expected<std::vector<OrgUsageNode>, Error> list_org_usage_nodes_for_day(Database& db, std::string_view day);

    // "950", "12.3 K", "3.1 M", "1.2 G".
    [[nodiscard]] std::string format_org_token_count(std::int64_t count);

    // What a node's day has crossed, each one full sentence naming the node and
    // the numbers: "node overseer: cacheRead 3.1 M of 3.0 M/day", with
    // " (refuseAt 0.9)" when the share is below 1. tokensPerDay is the plain sum
    // of the four tiers, "tokens 3.1 M of 3.0 M/day"; perDay checks each stated
    // tier alone. A tier crosses at used >= share * cap. No warnAt = never warned,
    // no refuseAt = never refused.
    struct OrgBudgetCrossings
    {
        std::vector<std::string> warn;
        std::vector<std::string> refuse;
    };

    // Pure. per: node reads the total. per: session reads each lineage, named in
    // the sentence by its root's id, or only `lineage_id` when one is given.
    [[nodiscard]] OrgBudgetCrossings org_budget_crossings(const OrgChartNode& node, const OrgNodeDayUsage& usage, std::string_view lineage_id = {});

    // The sentences as one line, "; " between them.
    [[nodiscard]] std::string join_org_budget_lines(const std::vector<std::string>& lines);

    // ---- telling the user (docs/org-chart.md, Who is told) --------
    // The once-key of a node's day: a refused launch and a refused wake share it,
    // so a node gets one refusal thread a day whichever came first.
    [[nodiscard]] std::string org_budget_notice_key(std::int64_t chart_id, std::string_view node, std::string_view day);
    // The once-key of the same day's warning, a thread of its own.
    [[nodiscard]] std::string org_budget_warn_key(std::int64_t chart_id, std::string_view node, std::string_view day);

    // One Inbox thread from the daemon, with its readers, in one transaction (the
    // caller's, else its own). Readers: the instance's admins and, for a chart
    // (`chart_id` != 0), the principal its newest revision names as the user. That
    // principal still has to be a member of the workspace to read it: a chart never
    // grants membership, so one who is not (or an unknown or revoked slug) is logged.
    // Keyed to the workspace and the key, never to a session, so deleting a session
    // takes nothing with it. true = this call created it.
    [[nodiscard]] std::expected<bool, Error> tell_user_once(
        Database& db, std::int64_t workspace_id, std::int64_t chart_id, std::string_view once_key, std::string_view sender_title, std::string_view text);

    // A chart's newest revision, parsed. Nullopt when the chart is gone or its
    // bytes do not parse here (a downgrade): nothing can be enforced from it.
    struct LoadedOrgChart
    {
        OrgChartRow row;
        OrgChart chart;
    };
    [[nodiscard]] std::expected<std::optional<LoadedOrgChart>, Error> load_newest_org_chart(Database& db, std::int64_t chart_id);

    // ---- question tiers ------
    // The asker proposes a tier AND a daemon rule may raise it;
    // stricter wins; a human may re-tier. The shipped default sends
    // tier 2 to the user: no node of the shipped chart holds tier2 in rules[].
    // Everything here is pure: the caller reads the chart and the question.
    inline constexpr int kQuestionTierDefault = 2;

    // What decides tier 3 when NO chart governs a question: deploy, delete,
    // force-push, migrate, money, external service, credential, org chart.
    [[nodiscard]] const std::vector<OrgChartQuestionClass>& default_question_classes();

    // A keyword of a class matches when it is a case-insensitive substring of the
    // question's title, body or link text, '-' and '_' read as a space (so
    // "force-push" matches "force push" and "FORCE_PUSH"). A class with no
    // keywords never matches.
    struct QuestionTierRuling
    {
        int tier = kQuestionTierDefault; // the final tier: max(asker, rule)
        std::string source = "asker";    // asker | rule (rule = the rule raised it)
        std::string rule_class;          // the class that raised it ("" = none did)
        std::string rule_match;          // the keyword that matched
    };

    // `chart` null = no chart: the default classes apply. A chart's own
    // questionClasses[] apply as stated (a chart with none has no rule). The rule
    // only ever raises: an asker's tier 3 stays 3, an asker's tier 1 on a
    // "force-push" question becomes 3. `link_texts` are one string per link.
    [[nodiscard]] QuestionTierRuling decide_question_tier(
        const OrgChart* chart, int asker_tier, std::string_view title, std::string_view body, const std::vector<std::string>& link_texts);

    // The highest tier a node's rules[] names (0 = none); tier3 is never counted,
    // it belongs to the user node alone.
    [[nodiscard]] int org_node_rule_tier(const OrgChartNode& node);

    // May the node rule a question of `tier`? A node holding tier2 covers tier 1
    // and 2 ("tier <= its rules"); nothing but the user covers tier 3.
    [[nodiscard]] bool org_node_covers_tier(const OrgChartNode& node, int tier);

    // Who rules and who is told. The chart's question
    // CLASS of the final tier -- the first class whose tier equals it and one of
    // whose keywords matches the question -- states `ruledBy` and `tell[]`:
    //   * ruledBy the user node: the user rules it, even where a node's rules[]
    //     would cover the tier;
    //   * ruledBy a node whose rules[] cover the tier: that node rules it;
    //   * ruledBy a node whose rules[] do NOT cover the tier, or no class matched:
    //     the tier rule above (the answer gate never lets a node rule past its
    //     own rules[], so a class cannot hand a question to a node that could not
    //     answer it);
    //   * tier 3 and no chart: the user.
    // `tell_nodes` / `tell_user` are the class's tell[] (the ruler itself left out):
    // who hears of the question without ruling it.
    struct QuestionRuler
    {
        std::string node;                    // "" = the user
        std::string class_name;              // the class that decided; "" = none matched
        std::vector<std::string> tell_nodes; // node ids
        bool tell_user = false;
    };
    [[nodiscard]] QuestionRuler org_question_ruler(
        const OrgChart* chart, int tier, std::string_view title, std::string_view body, const std::vector<std::string>& link_texts);

    // The node id that rules `tier` under the chart: tier 3 and a tier no node
    // covers go to the user ("" is returned for the user). Otherwise the covering
    // node with the LOWEST rule tier (the cheapest ruler), the first in chart
    // order on a tie. No chart = the user.
    [[nodiscard]] std::string org_question_ruled_by(const OrgChart* chart, int tier);

    // May a session bound to `org_node` answer a question of `tier`? `allowed`
    // false carries a sentence naming the node, the tier and the rule.
    struct OrgAnswerCheck
    {
        bool allowed = false;
        std::string reason;
    };
    [[nodiscard]] OrgAnswerCheck check_org_agent_answer(const OrgChart& chart, std::string_view org_node, int tier);
} // namespace kaarne::Storage
