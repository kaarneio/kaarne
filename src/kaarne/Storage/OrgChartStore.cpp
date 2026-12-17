// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/OrgChartStore.hpp"

#include "kaarne/Hash.hpp"
#include "kaarne/Orchestrator/SecretRedaction.hpp"
#include "kaarne/Storage/AgentSessionStore.hpp"
#include "kaarne/Platform/Time.hpp"
#include "kaarne/Storage/InstanceHarnessSettings.hpp"
#include "kaarne/Storage/MessageThreadStore.hpp" // tell_user_once
#include "kaarne/Storage/MetaStore.hpp"
#include "kaarne/Storage/RolePolicyStore.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/ThreadParticipantStore.hpp" // tell_user_once
#include "kaarne/Storage/WorkspaceStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <utility>

namespace kaarne::Storage
{
    namespace
    {
        using nlohmann::json;

        // A count in a chart (maxLive and its kin) above this is a typo, not an
        // organisation; the ceiling also keeps the maxLive sum from overflowing.
        constexpr std::int64_t kMaxOrgChartCount = 1000000;
        constexpr std::int64_t kMaxOrgChartNoAnswerSeconds = 31536000; // a year

        constexpr std::array<std::string_view, 3> kTiers{"tier1", "tier2", "tier3"};
        // The wake_event kinds (Schema.cpp kWakeEventDdl).
        constexpr std::array<std::string_view, 10> kWakeKinds{
            "report", "attestation", "lane", "question", "message", "child", "budget", "timer", "flow", "poke"};

        [[nodiscard]] Error refused(std::string message)
        {
            return Error{.code = kOrgChartRefusedCode, .message = std::move(message)};
        }

        [[nodiscard]] Error refused_lines(std::string_view headline, const std::vector<std::string>& problems)
        {
            std::string message(headline);
            for (const auto& problem : problems)
            {
                message += "\n  " + problem;
            }
            return refused(std::move(message));
        }

        // "YYYY-MM-DD HH:MM:SS" UTC, computed here and bound (portable subset).
        [[nodiscard]] std::string now_text()
        {
            std::tm tm{};
            if (!Platform::utc_tm(std::time(nullptr), tm))
            {
                return "1970-01-01 00:00:00";
            }
            char buffer[32] = {};
            const auto n = std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
            return std::string(buffer, n);
        }

        [[nodiscard]] std::string lower_ascii(std::string_view text)
        {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(),
                [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
            return out;
        }

        // A key or value echoed into a refusal: printable ASCII, clipped.
        [[nodiscard]] std::string shown(std::string_view text)
        {
            std::string out;
            for (const char c : text.substr(0, 80))
            {
                out += (c >= 0x20 && c < 0x7F) ? c : '?';
            }
            return out;
        }

        // The first few top-level keys of a document, printable and clipped, for a refusal that found no
        // format key. Bounded: at most kMaxKeysShown keys, each at most 80 characters.
        [[nodiscard]] std::string top_level_keys_found(const json& doc)
        {
            constexpr std::size_t kMaxKeysShown = 5;
            std::string out;
            std::size_t count = 0;
            for (auto it = doc.begin(); it != doc.end(); ++it, ++count)
            {
                if (count == kMaxKeysShown)
                {
                    out += ", ... (" + std::to_string(doc.size() - kMaxKeysShown) + " more)";
                    break;
                }
                out += (count == 0 ? "" : ", ") + shown(it.key());
            }
            return out.empty() ? "none" : out;
        }

        // The brief-name grammar: [A-Za-z0-9][A-Za-z0-9_-]*, at most 200 bytes.
        [[nodiscard]] bool is_identifier(std::string_view text)
        {
            const auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
            return !text.empty() && text.size() <= 200 && alnum(text.front()) &&
                std::all_of(text.begin(), text.end(), [&](char c) { return alnum(c) || c == '_' || c == '-'; });
        }

        // ---- no secrets, paths or models in a value ------------------------------------------------

        [[nodiscard]] bool token_is_path(std::string_view token)
        {
            while (!token.empty() && (token.front() == '(' || token.front() == '"' || token.front() == '\''))
            {
                token.remove_prefix(1);
            }
            if (token.empty())
            {
                return false;
            }
            const auto starts = [&](std::string_view prefix) { return token.substr(0, prefix.size()) == prefix; };
            if (token.front() == '/' || starts("~/") || starts("./") || starts("../"))
            {
                return true;
            }
            const bool drive = token.size() >= 3 && std::isalpha(static_cast<unsigned char>(token[0])) != 0 && token[1] == ':' &&
                (token[2] == '/' || token[2] == '\\');
            // No ordinary word of a chart holds a backslash: `\\host\share`, `..\up`, `~\x`.
            return drive || token.find('\\') != std::string_view::npos;
        }

        [[nodiscard]] bool looks_like_path(std::string_view value)
        {
            std::size_t begin = 0;
            while (begin < value.size())
            {
                const auto end = std::min(value.find_first_of(" \t\r\n", begin), value.size());
                if (end > begin && token_is_path(value.substr(begin, end - begin)))
                {
                    return true;
                }
                begin = end + 1;
            }
            return false;
        }

        // A model id, not a harness or variant word ("claude", "claude-api", "codex" are fine).
        [[nodiscard]] bool looks_like_model(std::string_view value)
        {
            const std::string text = lower_ascii(value);
            for (const std::string_view family : {"claude-opus", "claude-sonnet", "claude-haiku", "claude-fable", "gemini-", "llama-", "mistral-"})
            {
                if (text.find(family) != std::string::npos)
                {
                    return true;
                }
            }
            for (const std::string_view family : {"gpt-", "claude-"}) // followed by a digit
            {
                for (auto at = text.find(family); at != std::string::npos; at = text.find(family, at + 1))
                {
                    const auto next = at + family.size();
                    if (next < text.size() && std::isdigit(static_cast<unsigned char>(text[next])) != 0)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        // An unknown key that also names what a chart must never hold gets the reason.
        [[nodiscard]] bool key_names_forbidden_thing(std::string_view key)
        {
            const std::string text = lower_ascii(key);
            for (const std::string_view needle : {"secret", "password", "passwd", "credential", "apikey", "api_key", "token", "bearer", "model", "endpoint", "path", "dir"})
            {
                if (text.find(needle) != std::string::npos)
                {
                    return true;
                }
            }
            return false;
        }

        // ---- the strict reader ---------------------------------------------------------------------

        // A SAX pass before the real parse: nlohmann's DOM keeps the LAST of two
        // equal keys without a word, which would let a chart read one way and
        // load another. It also carries the parser's own syntax error text.
        class StrictJsonCheck final : public json::json_sax_t
        {
        public:
            bool null() override { return true; }
            bool boolean(bool) override { return true; }
            bool number_integer(number_integer_t) override { return true; }
            bool number_unsigned(number_unsigned_t) override { return true; }
            bool number_float(number_float_t, const string_t&) override { return true; }
            bool string(string_t&) override { return true; }
            bool binary(binary_t&) override { return true; }
            bool start_object(std::size_t) override
            {
                keys_.emplace_back();
                return true;
            }
            bool key(string_t& name) override
            {
                if (!keys_.back().insert(name).second && duplicate_.empty())
                {
                    duplicate_ = name;
                }
                return true;
            }
            bool end_object() override
            {
                keys_.pop_back();
                return true;
            }
            bool start_array(std::size_t) override { return true; }
            bool end_array() override { return true; }
            bool parse_error(std::size_t, const std::string&, const json::exception& error) override
            {
                syntax_error_ = error.what();
                return false;
            }

            [[nodiscard]] const std::string& duplicate() const { return duplicate_; }
            [[nodiscard]] const std::string& syntax_error() const { return syntax_error_; }

        private:
            std::vector<std::set<std::string>> keys_;
            std::string duplicate_;
            std::string syntax_error_;
        };

        // One object of the file: reads each allowed key typed, and reports what
        // is missing, mistyped or left over. Every string value goes through
        // check_text.
        class ObjectReader
        {
        public:
            ObjectReader(const json& object, std::string path, std::vector<std::string>& problems)
                : object_(object), path_(std::move(path)), problems_(problems)
            {
            }

            [[nodiscard]] std::string field(std::string_view key) const
            {
                return path_.empty() ? std::string(key) : path_ + "." + std::string(key);
            }

            void problem(std::string_view key, std::string_view what) { problems_.push_back(field(key) + ": " + std::string(what)); }
            void problem_here(std::string_view what) { problems_.push_back(path_ + ": " + std::string(what)); }

            [[nodiscard]] const json* find(std::string_view key)
            {
                seen_.emplace(key);
                const auto it = object_.find(std::string(key));
                return it == object_.end() ? nullptr : &*it;
            }

            [[nodiscard]] bool has(std::string_view key) const { return object_.find(std::string(key)) != object_.end(); }

            // Absent -> `fallback`.
            [[nodiscard]] std::string optional_string(std::string_view key, std::string fallback = {})
            {
                const json* value = find(key);
                if (value == nullptr)
                {
                    return fallback;
                }
                if (!value->is_string())
                {
                    problem(key, "must be a string");
                    return fallback;
                }
                auto text = value->get<std::string>();
                if (text.empty())
                {
                    problem(key, "must not be empty");
                    return fallback;
                }
                check_text(field(key), text);
                return text;
            }

            [[nodiscard]] std::string required_string(std::string_view key)
            {
                if (!has(key))
                {
                    problem(key, "is required");
                }
                return optional_string(key);
            }

            [[nodiscard]] std::string optional_identifier(std::string_view key) { return checked_identifier(key, optional_string(key)); }
            [[nodiscard]] std::string required_identifier(std::string_view key) { return checked_identifier(key, required_string(key)); }

            // Absent -> `fallback`. One of `allowed`, else a problem naming them.
            [[nodiscard]] std::string one_of(std::string_view key, std::initializer_list<std::string_view> allowed, std::string fallback, bool required = false)
            {
                std::string text = required ? required_string(key) : optional_string(key, fallback);
                if (text.empty() || std::find(allowed.begin(), allowed.end(), std::string_view(text)) != allowed.end())
                {
                    return text;
                }
                std::string list;
                for (const auto item : allowed)
                {
                    list += (list.empty() ? "" : " | ") + std::string(item);
                }
                problem(key, "\"" + shown(text) + "\" is not one of " + list);
                return fallback;
            }

            [[nodiscard]] bool optional_bool(std::string_view key, bool fallback = false)
            {
                const json* value = find(key);
                if (value == nullptr)
                {
                    return fallback;
                }
                if (!value->is_boolean())
                {
                    problem(key, "must be true or false");
                    return fallback;
                }
                return value->get<bool>();
            }

            // A whole JSON integer in [minimum, maximum]; 1.0, "1" and true are not.
            [[nodiscard]] std::optional<std::int64_t> optional_int(
                std::string_view key, std::int64_t minimum = 0, std::int64_t maximum = std::numeric_limits<std::int64_t>::max())
            {
                const json* value = find(key);
                if (value == nullptr)
                {
                    return std::nullopt;
                }
                const bool in_int64 = value->is_number_integer() &&
                    (!value->is_number_unsigned() || value->get<std::uint64_t>() <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
                const std::int64_t number = in_int64 ? value->get<std::int64_t>() : 0;
                if (!in_int64 || number < minimum || number > maximum)
                {
                    problem(key, "must be a whole number from " + std::to_string(minimum) + " to " + std::to_string(maximum));
                    return std::nullopt;
                }
                return number;
            }

            [[nodiscard]] std::optional<std::int64_t> required_int(std::string_view key, std::int64_t minimum, std::int64_t maximum)
            {
                if (!has(key))
                {
                    problem(key, "is required");
                }
                return optional_int(key, minimum, maximum);
            }

            [[nodiscard]] std::optional<std::int64_t> optional_count(std::string_view key) { return optional_int(key, 0, kMaxOrgChartCount); }

            // A share of something: a number in (0, 1].
            [[nodiscard]] std::optional<double> optional_share(std::string_view key)
            {
                const json* value = find(key);
                if (value == nullptr)
                {
                    return std::nullopt;
                }
                const double number = value->is_number() ? value->get<double>() : 0.0;
                if (number <= 0.0 || number > 1.0)
                {
                    problem(key, "must be a number above 0 and at most 1");
                    return std::nullopt;
                }
                return number;
            }

            [[nodiscard]] std::vector<std::string> string_list(std::string_view key)
            {
                std::vector<std::string> out;
                const json* value = find(key);
                if (value == nullptr)
                {
                    return out;
                }
                if (!value->is_array())
                {
                    problem(key, "must be an array of strings");
                    return out;
                }
                for (const auto& item : *value)
                {
                    if (!item.is_string())
                    {
                        problem(key, "must be an array of strings");
                        return out;
                    }
                    auto text = item.get<std::string>();
                    check_text(field(key), text);
                    out.push_back(std::move(text));
                }
                return out;
            }

            // A list whose entries must each be one of `allowed`.
            [[nodiscard]] std::vector<std::string> closed_list(std::string_view key, std::span<const std::string_view> allowed)
            {
                std::vector<std::string> out = string_list(key);
                for (const auto& item : out)
                {
                    if (std::find(allowed.begin(), allowed.end(), std::string_view(item)) == allowed.end())
                    {
                        problem(key, "\"" + shown(item) + "\" is not a known value");
                    }
                }
                return out;
            }

            // The array under `key`, or nullptr (absent, or reported as not an array).
            [[nodiscard]] const json* array(std::string_view key, bool required = false)
            {
                const json* value = find(key);
                if (value == nullptr)
                {
                    if (required)
                    {
                        problem(key, "is required");
                    }
                    return nullptr;
                }
                if (!value->is_array())
                {
                    problem(key, "must be an array");
                    return nullptr;
                }
                return value;
            }

            [[nodiscard]] std::optional<ObjectReader> nested(std::string_view key, bool required = false)
            {
                const json* value = find(key);
                if (value == nullptr)
                {
                    if (required)
                    {
                        problem(key, "is required");
                    }
                    return std::nullopt;
                }
                if (!value->is_object())
                {
                    problem(key, "must be an object");
                    return std::nullopt;
                }
                return ObjectReader(*value, field(key), problems_);
            }

            // A reader over an array item, sharing this reader's problem list.
            [[nodiscard]] std::optional<ObjectReader> item(const json& value, const std::string& where)
            {
                if (!value.is_object())
                {
                    problems_.push_back(where + ": must be an object");
                    return std::nullopt;
                }
                return ObjectReader(value, where, problems_);
            }

            // Every key of the object that no read asked for is unknown.
            void finish()
            {
                for (auto it = object_.begin(); it != object_.end(); ++it)
                {
                    if (!seen_.contains(it.key()))
                    {
                        problems_.push_back((path_.empty() ? std::string("top level") : path_) + ": unknown key \"" + shown(it.key()) + "\"" +
                            (key_names_forbidden_thing(it.key()) ? " (no secrets, paths or models in a chart: those stay on the roster)" : ""));
                    }
                }
            }

            void check_text(const std::string& where, std::string_view text)
            {
                if (looks_like_path(text))
                {
                    problems_.push_back(where + ": holds a path; a chart is workspace data and names none");
                }
                else if (Orchestrator::redact_secrets(text).total() != 0)
                {
                    problems_.push_back(where + ": holds what looks like a secret; a chart never carries one"); // the value is never echoed
                }
                else if (looks_like_model(text))
                {
                    problems_.push_back(where + ": names a model; models stay on the roster");
                }
            }

        private:
            [[nodiscard]] std::string checked_identifier(std::string_view key, std::string text)
            {
                if (!text.empty() && !is_identifier(text))
                {
                    problem(key, "\"" + shown(text) + "\" is invalid -- expected [A-Za-z0-9][A-Za-z0-9_-]* (at most 200 bytes)");
                    return {};
                }
                return text;
            }

            const json& object_;
            std::string path_;
            std::vector<std::string>& problems_;
            std::set<std::string, std::less<>> seen_;
        };

        [[nodiscard]] OrgChartBudget read_budget(ObjectReader& in)
        {
            OrgChartBudget budget;
            if (in.has("tokensPerDay") == in.has("perDay"))
            {
                in.problem_here("needs exactly one of perDay and tokensPerDay");
            }
            budget.tokens_per_day = in.optional_int("tokensPerDay");
            if (auto per_day = in.nested("perDay"))
            {
                OrgChartBudgetPerDay tiers;
                tiers.input = per_day->optional_int("input");
                tiers.cache_creation = per_day->optional_int("cacheCreation");
                tiers.cache_read = per_day->optional_int("cacheRead");
                tiers.output = per_day->optional_int("output");
                per_day->finish();
                budget.per_day = tiers;
            }
            budget.per = in.one_of("per", {"node", "session"}, "node");
            budget.warn_at = in.optional_share("warnAt");
            budget.refuse_at = in.optional_share("refuseAt");
            if (budget.warn_at && budget.refuse_at && *budget.refuse_at < *budget.warn_at)
            {
                in.problem("refuseAt", "must not be below warnAt");
            }
            in.finish();
            return budget;
        }

        [[nodiscard]] std::vector<OrgChartVariant> read_variants(ObjectReader& in)
        {
            std::vector<OrgChartVariant> variants;
            const json* list = in.array("variants");
            if (list == nullptr)
            {
                return variants;
            }
            if (list->empty())
            {
                in.problem("variants", "must not be empty; leave the key out to not narrow the policy's variants");
                return variants;
            }
            std::set<std::string> keys;
            std::size_t index = 0;
            for (const auto& value : *list)
            {
                const std::string where = "variants[" + std::to_string(index++) + "]";
                OrgChartVariant variant;
                if (value.is_string())
                {
                    variant.key = value.get<std::string>();
                    in.check_text(in.field(where), variant.key);
                }
                else if (value.is_object())
                {
                    auto entry = in.item(value, in.field(where));
                    variant.key = entry->required_string("key");
                    variant.max_share = entry->optional_share("maxShare");
                    entry->finish();
                }
                else
                {
                    in.problem(where, "must be a variant key or { key, maxShare }");
                    continue;
                }
                if (!variant.key.empty() && !keys.insert(variant.key).second)
                {
                    in.problem("variants", "\"" + shown(variant.key) + "\" is listed twice");
                }
                variants.push_back(std::move(variant));
            }
            return variants;
        }

        [[nodiscard]] OrgChartNode read_node(ObjectReader& in)
        {
            OrgChartNode node;
            node.id = in.required_identifier("id");
            node.title = in.optional_string("title");
            node.policy = in.required_identifier("policy");
            node.variants = read_variants(in);
            node.reports_to = in.required_identifier("reportsTo");
            node.max_live = in.required_int("maxLive", 0, kMaxOrgChartCount).value_or(0);
            node.stop_launching_at = in.optional_count("stopLaunchingAt");
            if (node.stop_launching_at && *node.stop_launching_at > node.max_live)
            {
                in.problem("stopLaunchingAt", std::to_string(*node.stop_launching_at) + " is over maxLive " + std::to_string(node.max_live));
            }
            node.max_children = in.optional_count("maxChildren");
            node.max_per_parent = in.optional_count("maxPerParent");
            node.may_launch = in.string_list("mayLaunch");
            node.rules = in.closed_list("rules", kTiers);
            node.may_redirect_up = in.optional_bool("mayRedirectUp");
            node.launch_needs_ok_from = in.optional_identifier("launchNeedsOkFrom");
            if (auto budget = in.nested("budget"))
            {
                node.budget = read_budget(*budget);
            }
            node.residency = in.one_of("residency", {"resident", "heartbeat"}, "");
            if (auto run = in.nested("run"))
            {
                OrgChartRunCaps caps;
                caps.max_turns = run->optional_int("maxTurns");
                caps.max_minutes = run->optional_int("maxMinutes");
                caps.max_tokens_w = run->optional_int("maxTokensW");
                run->finish();
                node.run = caps;
            }
            if (in.has("wakeOn"))
            {
                node.wake_on = in.closed_list("wakeOn", kWakeKinds);
            }
            if (auto heartbeat = in.nested("heartbeat"))
            {
                node.heartbeat_timer_minutes = heartbeat->optional_int("timerMinutes");
                heartbeat->finish();
            }
            node.coalesce_seconds = in.optional_int("coalesceSeconds");
            in.finish();
            return node;
        }

        // nodes[<id>] once the id reads as one, nodes[<index>] before that.
        [[nodiscard]] std::string node_path(const json& value, std::size_t index)
        {
            if (value.is_object())
            {
                const auto id = value.find("id");
                if (id != value.end() && id->is_string() && is_identifier(id->get_ref<const std::string&>()))
                {
                    return "nodes[" + id->get<std::string>() + "]";
                }
            }
            return "nodes[" + std::to_string(index) + "]";
        }

        // Joins the caller's transaction when one is open (Transaction does not
        // nest), else opens one -- the ChannelStore idiom.
        [[nodiscard]] std::expected<std::optional<Transaction>, Error> own_transaction(Database& db)
        {
            std::optional<Transaction> own;
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                own.emplace(std::move(*begun));
            }
            return own;
        }

        [[nodiscard]] std::expected<void, Error> bind_chart_key(Statement& stmt, std::int64_t workspace_id, std::string_view name)
        {
            if (auto r = stmt.bind(1, workspace_id); !r)
            {
                return r;
            }
            return stmt.bind(2, name);
        }

        // The name of the chart holding the workspace's default flag, if any.
        [[nodiscard]] std::expected<std::optional<std::string>, Error> find_default_chart_name(Database& db, std::int64_t workspace_id)
        {
            auto stmt = Statement::create(db, "SELECT name FROM org_chart WHERE workspace_id = ? AND workspace_default = 1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<std::string>{};
            }
            return std::optional<std::string>(stmt->column_text(0));
        }

        [[nodiscard]] std::expected<std::int64_t, Error> insert_chart(Database& db, std::int64_t workspace_id, const OrgChart& chart,
            std::optional<std::int64_t> created_by, std::string_view created_at)
        {
            auto insert = Statement::create(db,
                "INSERT INTO org_chart (workspace_id, name, kind, enforcement, workspace_default, created_by, created_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?) RETURNING chart_id");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            std::expected<void, Error> r = insert->bind(1, workspace_id);
            if (r)
            {
                r = insert->bind(2, std::string_view(chart.name));
            }
            if (r)
            {
                r = insert->bind(3, std::string_view(chart.kind));
            }
            if (r)
            {
                r = insert->bind(4, std::string_view(chart.enforcement));
            }
            if (r)
            {
                r = insert->bind(5, static_cast<std::int64_t>(chart.workspace_default ? 1 : 0));
            }
            if (r)
            {
                r = created_by ? insert->bind(6, *created_by) : insert->bind_null(6);
            }
            if (r)
            {
                r = insert->bind(7, created_at);
            }
            if (!r)
            {
                return std::unexpected(r.error());
            }
            auto row = insert->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            const std::int64_t chart_id = insert->column_int64(0);
            if (auto done = insert->step(); !done)
            {
                return std::unexpected(done.error());
            }
            return chart_id;
        }

        [[nodiscard]] std::expected<void, Error> insert_revision(Database& db, const OrgChartRevisionRow& row)
        {
            auto insert = Statement::create(db,
                "INSERT INTO org_chart_revision (chart_id, revision, raw, sha256, author_id, created_at, note) VALUES (?, ?, ?, ?, ?, ?, ?)");
            if (!insert)
            {
                return std::unexpected(insert.error());
            }
            std::expected<void, Error> r = insert->bind(1, row.chart_id);
            if (r)
            {
                r = insert->bind(2, row.revision);
            }
            if (r)
            {
                r = insert->bind(3, std::string_view(row.raw));
            }
            if (r)
            {
                r = insert->bind(4, std::string_view(row.sha256));
            }
            if (r)
            {
                r = row.author_id ? insert->bind(5, *row.author_id) : insert->bind_null(5);
            }
            if (r)
            {
                r = insert->bind(6, std::string_view(row.created_at));
            }
            if (r)
            {
                r = row.note.empty() ? insert->bind_null(7) : insert->bind(7, std::string_view(row.note));
            }
            if (!r)
            {
                return r;
            }
            if (auto done = insert->step(); !done)
            {
                return std::unexpected(done.error());
            }
            return {};
        }

        // Column order of kChartRowSelect.
        constexpr std::string_view kChartRowSelect =
            "SELECT c.chart_id, c.workspace_id, c.name, c.kind, c.enforcement, c.workspace_default, c.created_by, c.created_at, r.revision, "
            "(SELECT COUNT(*) FROM org_chart_revision n WHERE n.chart_id = c.chart_id), r.sha256, r.created_at "
            "FROM org_chart c JOIN org_chart_revision r ON r.chart_id = c.chart_id "
            "WHERE r.revision = (SELECT MAX(m.revision) FROM org_chart_revision m WHERE m.chart_id = c.chart_id) AND c.workspace_id = ? ";

        [[nodiscard]] OrgChartRow read_chart_row(const Statement& stmt)
        {
            OrgChartRow row;
            row.chart_id = stmt.column_int64(0);
            row.workspace_id = stmt.column_int64(1);
            row.name = stmt.column_text(2);
            row.kind = stmt.column_text(3);
            row.enforcement = stmt.column_text(4);
            row.workspace_default = stmt.column_int64(5) != 0;
            if (!stmt.column_is_null(6))
            {
                row.created_by = stmt.column_int64(6);
            }
            row.created_at = stmt.column_text(7);
            row.latest_revision = stmt.column_int64(8);
            row.revision_count = stmt.column_int64(9);
            row.latest_sha256 = stmt.column_text(10);
            row.latest_created_at = stmt.column_text(11);
            return row;
        }

        // Column order of the revision reads; `raw` follows as column 7 when asked for.
        constexpr std::string_view kRevisionSelect =
            "SELECT r.chart_id, c.name, r.revision, r.sha256, r.author_id, r.created_at, COALESCE(r.note, '') ";

        [[nodiscard]] OrgChartRevisionRow read_revision_row(const Statement& stmt)
        {
            OrgChartRevisionRow row;
            row.chart_id = stmt.column_int64(0);
            row.name = stmt.column_text(1);
            row.revision = stmt.column_int64(2);
            row.sha256 = stmt.column_text(3);
            if (!stmt.column_is_null(4))
            {
                row.author_id = stmt.column_int64(4);
            }
            row.created_at = stmt.column_text(5);
            row.note = stmt.column_text(6);
            return row;
        }
    } // namespace

    std::expected<OrgChart, Error> parse_org_chart(std::string_view raw)
    {
        constexpr std::string_view kHeadline = "org chart refused:";
        if (raw.size() > kMaxOrgChartBytes)
        {
            return std::unexpected(refused_lines(kHeadline,
                {std::to_string(raw.size()) + " bytes, over the " + std::to_string(kMaxOrgChartBytes) + "-byte chart limit"}));
        }
        // nlohmann's lexer reads a NUL as the end of the input, so `<chart>\0<anything>`
        // would parse while a TEXT column stops short of what it was given.
        if (raw.find('\0') != std::string_view::npos)
        {
            return std::unexpected(refused_lines(kHeadline, {"not valid JSON: holds a NUL byte"}));
        }
        StrictJsonCheck check;
        if (!json::sax_parse(raw, &check))
        {
            return std::unexpected(refused_lines(kHeadline, {"not valid JSON: " + check.syntax_error()}));
        }
        if (!check.duplicate().empty())
        {
            return std::unexpected(refused_lines(kHeadline, {"duplicate key \"" + shown(check.duplicate()) + "\""}));
        }
        const json doc = json::parse(raw, nullptr, /*allow_exceptions=*/false);
        if (!doc.is_object())
        {
            return std::unexpected(refused_lines(kHeadline, {"the top level must be an object"}));
        }

        std::vector<std::string> problems;
        ObjectReader top(doc, "", problems);
        OrgChart chart;

        // The format version first: the keys of another version mean nothing to this reader.
        // The key is kOrgChartFormatKey, the only spelling read: a file
        // without it is refused naming it, and a key in another spelling is an unknown key like any
        // other. The key is only read: the stored bytes stay the bytes that were sent.
        std::optional<std::int64_t> version;
        if (!top.has(kOrgChartFormatKey))
        {
            // A stored revision or file written by another version has no such key. Say which keys the
            // document does carry, so the reader of the refusal can see what it is looking at.
            top.problem(kOrgChartFormatKey,
                "is required (top-level keys found: " + top_level_keys_found(doc) +
                    "); a chart file written by another version must be exported, given this key and imported as a new revision");
        }
        else
        {
            version =
                top.required_int(kOrgChartFormatKey, std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::max());
        }
        if (version && *version != kOrgChartFormatVersion)
        {
            top.problem(kOrgChartFormatKey,
                "this binary reads format " + std::to_string(kOrgChartFormatVersion) + ", the file says " + std::to_string(*version));
        }
        if (!problems.empty())
        {
            return std::unexpected(refused_lines(kHeadline, problems));
        }
        chart.format_version = *version;

        chart.name = top.required_identifier("name");
        chart.kind = top.one_of("kind", {"engineering", "marketing", "research", "custom"}, "", /*required=*/true);
        chart.workspace = top.optional_identifier("workspace");
        chart.enforcement = top.one_of("enforcement", {"enforce", "advise"}, "enforce");
        chart.workspace_default = top.optional_bool("workspaceDefault");

        if (auto user = top.nested("user", /*required=*/true))
        {
            chart.user.id = user->required_identifier("id");
            chart.user.principal = user->required_identifier("principal");
            chart.user.rules = user->closed_list("rules", kTiers);
            chart.user.reach = user->one_of("reach", {"inbox", "push"}, "inbox");
            if (auto no_answer = user->nested("no_answer"))
            {
                OrgChartNoAnswer parsed;
                parsed.after_seconds = no_answer->required_int("after_seconds", 0, kMaxOrgChartNoAnswerSeconds).value_or(0);
                parsed.then = no_answer->one_of("then", {"escalate", "default", "hold"}, "", /*required=*/true);
                parsed.escalate_to = no_answer->optional_identifier("escalate_to");
                if (parsed.then == "escalate" && parsed.escalate_to.empty() && !no_answer->has("escalate_to"))
                {
                    no_answer->problem("escalate_to", "is required when then is \"escalate\"");
                }
                else if (!parsed.escalate_to.empty() && parsed.then != "escalate")
                {
                    no_answer->problem("escalate_to", "is only allowed when then is \"escalate\"");
                }
                no_answer->finish();
                chart.user.no_answer = std::move(parsed);
            }
            user->finish();
        }

        if (const json* classes = top.array("questionClasses"))
        {
            std::size_t index = 0;
            for (const auto& value : *classes)
            {
                auto in = top.item(value, "questionClasses[" + std::to_string(index++) + "]");
                if (!in)
                {
                    continue;
                }
                OrgChartQuestionClass question;
                question.tier = in->required_int("tier", 1, 3).value_or(0);
                question.name = in->required_string("name");
                question.matches = in->string_list("matches");
                question.ruled_by = in->required_identifier("ruledBy");
                question.tell = in->string_list("tell");
                in->finish();
                chart.question_classes.push_back(std::move(question));
            }
        }

        if (const json* nodes = top.array("nodes", /*required=*/true))
        {
            if (nodes->empty())
            {
                top.problem("nodes", "must not be empty");
            }
            std::size_t index = 0;
            for (const auto& value : *nodes)
            {
                auto in = top.item(value, node_path(value, index));
                ++index;
                if (in)
                {
                    chart.nodes.push_back(read_node(*in));
                }
            }
        }

        if (const json* flows = top.array("flows"))
        {
            std::size_t index = 0;
            for (const auto& value : *flows)
            {
                auto in = top.item(value, "flows[" + std::to_string(index++) + "]");
                if (!in)
                {
                    continue;
                }
                OrgChartFlow flow;
                flow.at = in->required_identifier("at");
                flow.kind = in->optional_string("kind");
                flow.steps = in->string_list("steps");
                if (flow.steps.empty())
                {
                    in->problem("steps", "must name at least one step");
                }
                flow.daemon_advances = in->optional_bool("daemonAdvances");
                flow.exceptions_wake = in->optional_identifier("exceptionsWake");
                in->finish();
                chart.flows.push_back(std::move(flow));
            }
        }

        top.finish();
        if (!problems.empty())
        {
            return std::unexpected(refused_lines(kHeadline, problems));
        }
        return chart;
    }

    std::expected<void, Error> validate_org_chart(const OrgChart& chart, const OrgChartContext& context)
    {
        std::vector<std::string> problems;
        const auto contains = [](const std::vector<std::string>& list, std::string_view item) {
            return std::find(list.begin(), list.end(), item) != list.end();
        };
        const auto label = [](const OrgChartNode& node) { return "nodes[" + node.id + "]"; };

        if (!chart.workspace.empty() && chart.workspace != context.workspace_slug)
        {
            problems.push_back("workspace: the chart names \"" + chart.workspace + "\", this is \"" + context.workspace_slug + "\"");
        }

        // Ids: one namespace, the user node included. `unassigned` is the tag a launch gets when the chart
        // has no node for it (kOrgNodeUnassigned); a node of that id would be indistinguishable from it.
        std::map<std::string, const OrgChartNode*, std::less<>> by_id;
        if (chart.user.id == kOrgNodeUnassigned)
        {
            problems.push_back("user.id: \"" + std::string(kOrgNodeUnassigned) + "\" is reserved for launches the chart has no node for");
        }
        for (const auto& node : chart.nodes)
        {
            if (node.id == kOrgNodeUnassigned)
            {
                problems.push_back(label(node) + ".id: \"" + std::string(kOrgNodeUnassigned) +
                    "\" is reserved for launches the chart has no node for -- pick another id");
            }
            if (node.id == chart.user.id)
            {
                problems.push_back(label(node) + ".id: the user node already has this id");
            }
            else if (!by_id.emplace(node.id, &node).second)
            {
                problems.push_back(label(node) + ".id: used by more than one node");
            }
        }
        const auto is_node = [&](std::string_view id) { return by_id.find(id) != by_id.end(); };
        const auto is_known = [&](std::string_view id) { return id == chart.user.id || is_node(id); };

        // The user node is the only tier-3 ruler.
        if (!contains(chart.user.rules, "tier3"))
        {
            problems.push_back("user.rules: must hold tier3, the user node always rules it");
        }
        for (const auto& node : chart.nodes)
        {
            if (contains(node.rules, "tier3"))
            {
                problems.push_back(label(node) + ".rules: tier3 belongs to the user node alone");
            }
        }
        // user.no_answer: an escalation names a node of this chart (the user node itself
        // would be a loop back to the one who did not answer).
        if (chart.user.no_answer && chart.user.no_answer->then == "escalate" && !is_node(chart.user.no_answer->escalate_to))
        {
            problems.push_back("user.no_answer.escalate_to: \"" + shown(chart.user.no_answer->escalate_to) + "\" is not a node of this chart");
        }
        for (std::size_t i = 0; i < chart.question_classes.size(); ++i)
        {
            const auto& question = chart.question_classes[i];
            const std::string where = "questionClasses[" + std::to_string(i) + "]";
            if (!is_known(question.ruled_by))
            {
                problems.push_back(where + ".ruledBy: \"" + question.ruled_by + "\" is not a node of this chart");
            }
            else if (question.tier == 3 && question.ruled_by != chart.user.id)
            {
                problems.push_back(where + ".ruledBy: \"" + question.ruled_by + "\" -- a tier 3 class is ruled by the user node alone");
            }
            for (const auto& told : question.tell)
            {
                if (!is_known(told))
                {
                    problems.push_back(where + ".tell: \"" + shown(told) + "\" is not a node of this chart");
                }
            }
        }

        // Policies, variants and the node references.
        for (const auto& node : chart.nodes)
        {
            const auto policy = context.policies.find(node.policy);
            if (policy == context.policies.end())
            {
                problems.push_back(label(node) + ".policy: \"" + node.policy + "\" is not a role_policy key in workspace \"" + context.workspace_slug + "\"");
            }
            else
            {
                for (const auto& variant : node.variants)
                {
                    if (!contains(policy->second.approved_variants, variant.key))
                    {
                        problems.push_back(label(node) + ".variants: \"" + shown(variant.key) + "\" is not a live approved execution_variant of policy \"" + node.policy + "\"");
                    }
                }
            }
            if (!is_known(node.reports_to))
            {
                problems.push_back(label(node) + ".reportsTo: \"" + node.reports_to + "\" is not a node of this chart");
            }
            for (const auto& target : node.may_launch)
            {
                if (!is_node(target))
                {
                    problems.push_back(label(node) + ".mayLaunch: \"" + shown(target) + "\" is not a node of this chart");
                }
            }
            if (!node.launch_needs_ok_from.empty() && !is_known(node.launch_needs_ok_from))
            {
                problems.push_back(label(node) + ".launchNeedsOkFrom: \"" + node.launch_needs_ok_from + "\" is not a node of this chart");
            }
        }
        for (std::size_t i = 0; i < chart.flows.size(); ++i)
        {
            const auto& flow = chart.flows[i];
            const std::string where = "flows[" + std::to_string(i) + "]";
            if (!is_node(flow.at))
            {
                problems.push_back(where + ".at: \"" + flow.at + "\" is not an agent node of this chart");
            }
            if (!flow.exceptions_wake.empty() && !is_known(flow.exceptions_wake))
            {
                problems.push_back(where + ".exceptionsWake: \"" + flow.exceptions_wake + "\" is not a node of this chart");
            }
        }

        // The reporting lines: every node's chart depth (0 = reports to the user),
        // each node walked once. nullopt = its line never reaches the user.
        enum class Walk
        {
            InProgress,
            Done,
        };
        std::map<std::string, Walk, std::less<>> walked;
        std::map<std::string, std::optional<std::int64_t>, std::less<>> depth;
        for (const auto& [start, unused] : by_id)
        {
            (void)unused;
            std::vector<std::string> chain;
            std::string current = start;
            while (is_node(current) && !walked.contains(current))
            {
                walked[current] = Walk::InProgress;
                chain.push_back(current);
                current = by_id.find(current)->second->reports_to;
            }
            std::optional<std::int64_t> above; // the depth of what `current` is
            if (current == chart.user.id)
            {
                above = -1;
            }
            else if (is_node(current) && walked.at(current) == Walk::Done)
            {
                above = depth.at(current);
            }
            else if (is_node(current))
            {
                std::string cycle;
                bool in_cycle = false;
                for (const auto& id : chain)
                {
                    in_cycle = in_cycle || id == current;
                    if (in_cycle)
                    {
                        cycle += id + " -> ";
                    }
                }
                problems.push_back("nodes[" + current + "].reportsTo: a reporting cycle: " + cycle + current);
            }
            for (auto it = chain.rbegin(); it != chain.rend(); ++it)
            {
                above = above ? std::optional<std::int64_t>(*above + 1) : std::nullopt;
                depth[*it] = above;
                walked[*it] = Walk::Done;
            }
        }

        // The depth rule, as the launch path applies it to the CALLER (see the header).
        std::set<std::string, std::less<>> launchers;
        for (const auto& node : chart.nodes)
        {
            launchers.insert(node.reports_to);
            if (!node.may_launch.empty())
            {
                launchers.insert(node.id);
            }
        }
        for (const auto& node : chart.nodes)
        {
            const auto policy = context.policies.find(node.policy);
            const auto at = depth.find(node.id);
            if (policy == context.policies.end() || at == depth.end() || !at->second || !launchers.contains(node.id))
            {
                continue;
            }
            const std::int64_t launched_at = *at->second + 1;
            if (launched_at > policy->second.max_delegation_depth)
            {
                problems.push_back(label(node) + ": at chart depth " + std::to_string(*at->second) + " it launches at depth " + std::to_string(launched_at) +
                    ", over max_delegation_depth " + std::to_string(policy->second.max_delegation_depth) + " of policy \"" + node.policy + "\"");
            }
        }

        // The instance caps.
        std::int64_t live = 0;
        for (const auto& node : chart.nodes)
        {
            live += node.max_live;
            if (node.max_children && *node.max_children > context.max_children_per_parent)
            {
                problems.push_back(label(node) + ".maxChildren: " + std::to_string(*node.max_children) + " is over max_children_per_parent " +
                    std::to_string(context.max_children_per_parent));
            }
        }
        if (live > context.max_running_sessions)
        {
            problems.push_back("nodes: the maxLive values add up to " + std::to_string(live) + ", over max_running_sessions " +
                std::to_string(context.max_running_sessions));
        }

        if (!problems.empty())
        {
            return std::unexpected(refused_lines("org chart \"" + chart.name + "\" refused:", problems));
        }
        return {};
    }

    std::int64_t effective_max_children(const OrgChartNode& node, const OrgChartContext& context)
    {
        return node.max_children ? std::min(*node.max_children, context.max_children_per_parent) : context.max_children_per_parent;
    }

    std::expected<OrgChartContext, Error> load_org_chart_context(Database& db, std::int64_t workspace_id)
    {
        auto workspace = find_workspace_summary(db, workspace_id);
        if (!workspace)
        {
            return std::unexpected(workspace.error());
        }
        if (!*workspace)
        {
            return std::unexpected(refused("org chart refused: no workspace with id " + std::to_string(workspace_id)));
        }
        OrgChartContext context;
        context.workspace_slug = (*workspace)->slug;

        auto caps = get_instance_session_caps(db);
        if (!caps)
        {
            return std::unexpected(caps.error());
        }
        context.max_running_sessions = caps->max_running_sessions;
        context.max_children_per_parent = caps->max_children_per_parent;

        auto policies = list_role_policies(db, workspace_id);
        if (!policies)
        {
            return std::unexpected(policies.error());
        }
        for (const auto& policy : *policies)
        {
            auto revision = get_policy_revision(db, policy.policy_id, policy.current_revision);
            if (!revision)
            {
                return std::unexpected(revision.error());
            }
            auto variants = list_live_variants(db, policy.policy_id);
            if (!variants)
            {
                return std::unexpected(variants.error());
            }
            OrgChartPolicyFacts facts;
            facts.max_delegation_depth = *revision ? (*revision)->max_delegation_depth : 0;
            for (const auto& variant : *variants)
            {
                if (variant.approved())
                {
                    facts.approved_variants.push_back(variant.variant_key);
                }
            }
            context.policies.emplace(policy.policy_key, std::move(facts));
        }
        return context;
    }

    std::expected<OrgChartRevisionRow, Error> import_org_chart(Database& db, std::int64_t workspace_id, std::string_view raw,
        std::optional<std::int64_t> author_id, std::string_view note)
    {
        auto chart = parse_org_chart(raw);
        if (!chart)
        {
            return std::unexpected(chart.error());
        }
        auto context = load_org_chart_context(db, workspace_id);
        if (!context)
        {
            return std::unexpected(context.error());
        }
        if (auto valid = validate_org_chart(*chart, *context); !valid)
        {
            return std::unexpected(valid.error());
        }

        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        const std::string headline = "org chart \"" + chart->name + "\" refused:";
        const std::string now = now_text();

        auto stored = find_org_chart(db, workspace_id, chart->name);
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        // A NEW chart that declares itself the default must not displace the holder. For an existing chart the
        // flag is not re-decided by a revision: the header holds the live pick (set_default_org_chart moves it),
        // the bytes only the chart's declaration at revision 1 (compared below).
        if (chart->workspace_default && !*stored)
        {
            auto holder = find_default_chart_name(db, workspace_id);
            if (!holder)
            {
                return std::unexpected(holder.error());
            }
            if (*holder)
            {
                return std::unexpected(refused_lines(headline,
                    {"workspaceDefault: chart \"" + **holder + "\" is already this workspace's default"}));
            }
        }

        OrgChartRevisionRow row;
        row.name = chart->name;
        row.raw = std::string(raw);
        row.sha256 = sha256_hex(raw);
        row.author_id = author_id;
        row.created_at = now;
        row.note = std::string(note);
        if (*stored)
        {
            // The header is written once and every revision restates it, so a
            // revision that disagrees is refused rather than left to go stale.
            std::vector<std::string> problems;
            const auto differs = [&](std::string_view key, const std::string& held, const std::string& given) {
                if (held != given)
                {
                    problems.push_back(std::string(key) + ": this chart was created with \"" + held + "\" and the file says \"" + given +
                        "\"; it is fixed when the chart is created");
                }
            };
            differs("kind", (*stored)->kind, chart->kind);
            differs("enforcement", (*stored)->enforcement, chart->enforcement);
            // workspaceDefault is compared with what revision 1 DECLARED, not with the header: a pick made
            // later (set_default_org_chart) moves the header and must not turn the chart's own revisions away.
            auto first = find_org_chart_revision(db, workspace_id, chart->name, 1);
            if (!first)
            {
                return std::unexpected(first.error());
            }
            bool declared_default = (*stored)->workspace_default;
            if (*first)
            {
                if (auto declared = parse_org_chart((*first)->raw); declared)
                {
                    declared_default = declared->workspace_default;
                }
            }
            differs("workspaceDefault", declared_default ? "true" : "false", chart->workspace_default ? "true" : "false");
            if (!problems.empty())
            {
                return std::unexpected(refused_lines(headline, problems));
            }
            row.chart_id = (*stored)->chart_id;
            row.revision = (*stored)->latest_revision + 1;
        }
        else
        {
            auto chart_id = insert_chart(db, workspace_id, *chart, author_id, now);
            if (!chart_id)
            {
                return std::unexpected(chart_id.error());
            }
            row.chart_id = *chart_id;
            row.revision = 1;
        }
        if (auto r = insert_revision(db, row); !r)
        {
            return std::unexpected(r.error());
        }
        if (*own)
        {
            if (auto r = (*own)->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return row;
    }

    std::expected<std::optional<std::string>, Error> export_org_chart(
        Database& db, std::int64_t workspace_id, std::string_view name, std::optional<std::int64_t> revision)
    {
        if (!revision)
        {
            auto stored = find_org_chart(db, workspace_id, name);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            if (!*stored)
            {
                return std::optional<std::string>{};
            }
            revision = (*stored)->latest_revision;
        }
        auto row = find_org_chart_revision(db, workspace_id, name, *revision);
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>(std::move((*row)->raw));
    }

    std::expected<std::optional<OrgChartRevisionRow>, Error> find_org_chart_revision(
        Database& db, std::int64_t workspace_id, std::string_view name, std::int64_t revision)
    {
        auto stmt = Statement::create(db, std::string(kRevisionSelect) +
                                              ", r.raw FROM org_chart_revision r JOIN org_chart c ON c.chart_id = r.chart_id "
                                              "WHERE c.workspace_id = ? AND c.name = ? AND r.revision = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_chart_key(*stmt, workspace_id, name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, revision); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<OrgChartRevisionRow>{};
        }
        OrgChartRevisionRow out = read_revision_row(*stmt);
        out.raw = stmt->column_text(7);
        return std::optional<OrgChartRevisionRow>(std::move(out));
    }

    std::expected<std::optional<OrgChartRow>, Error> find_org_chart(Database& db, std::int64_t workspace_id, std::string_view name)
    {
        auto stmt = Statement::create(db, std::string(kChartRowSelect) + "AND c.name = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_chart_key(*stmt, workspace_id, name); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<OrgChartRow>{};
        }
        return std::optional<OrgChartRow>(read_chart_row(*stmt));
    }

    std::expected<std::vector<OrgChartRow>, Error> list_org_charts(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(db, std::string(kChartRowSelect) + "ORDER BY c.name");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<OrgChartRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            out.push_back(read_chart_row(*stmt));
        }
    }

    std::expected<std::string, Error> org_chart_unreadable_reason(Database& db, const OrgChartRow& chart)
    {
        auto raw = export_org_chart(db, chart.workspace_id, chart.name, chart.latest_revision);
        if (!raw)
        {
            return std::unexpected(raw.error());
        }
        if (!raw->has_value())
        {
            return std::string("the revision is not stored");
        }
        auto parsed = parse_org_chart(**raw);
        return parsed ? std::string{} : parsed.error().message;
    }

    std::expected<std::vector<UnreadableDefaultOrgChart>, Error> list_unreadable_default_org_charts(Database& db)
    {
        const auto workspaces = list_workspaces(db);
        if (!workspaces)
        {
            return std::unexpected(workspaces.error());
        }
        std::vector<UnreadableDefaultOrgChart> out;
        for (const auto& workspace : *workspaces)
        {
            const auto charts = list_org_charts(db, workspace.workspace_id);
            if (!charts)
            {
                return std::unexpected(charts.error());
            }
            for (const auto& chart : *charts)
            {
                if (!chart.workspace_default)
                {
                    continue;
                }
                const auto reason = org_chart_unreadable_reason(db, chart);
                if (!reason)
                {
                    return std::unexpected(reason.error());
                }
                if (!reason->empty())
                {
                    out.push_back({workspace.slug, chart, *reason});
                }
            }
        }
        return out;
    }

    std::expected<std::vector<OrgChartRevisionRow>, Error> list_org_chart_revisions(Database& db, std::int64_t workspace_id, std::string_view name)
    {
        auto stmt = Statement::create(db, std::string(kRevisionSelect) +
                                              "FROM org_chart_revision r JOIN org_chart c ON c.chart_id = r.chart_id "
                                              "WHERE c.workspace_id = ? AND c.name = ? ORDER BY r.revision");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_chart_key(*stmt, workspace_id, name); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<OrgChartRevisionRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            out.push_back(read_revision_row(*stmt));
        }
    }
    namespace
    {
        // The chart a stored id names, when it is this workspace's own.
        [[nodiscard]] std::expected<std::optional<OrgChartRow>, Error> chart_row_by_id(Database& db, std::int64_t workspace_id, std::int64_t chart_id)
        {
            auto stmt = Statement::create(db, std::string(kChartRowSelect) + "AND c.chart_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, workspace_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, chart_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return std::optional<OrgChartRow>{};
            }
            return std::optional<OrgChartRow>(read_chart_row(*stmt));
        }

        struct StoredOrganisation
        {
            std::optional<std::int64_t> chart_id;
            std::string plan_id; // a task's own plan; "" = none
        };

        [[nodiscard]] std::expected<StoredOrganisation, Error> stored_organisation(Database& db, bool is_task, std::string_view id)
        {
            auto stmt = Statement::create(db, is_task ? "SELECT org_chart_id, COALESCE(plan_id, '') FROM task WHERE task_id = ?"
                                                      : "SELECT org_chart_id, '' FROM plan WHERE plan_id = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            StoredOrganisation out;
            if (*row)
            {
                if (!stmt->column_is_null(0))
                {
                    out.chart_id = stmt->column_int64(0);
                }
                out.plan_id = stmt->column_text(1);
            }
            return out;
        }
    } // namespace

    std::expected<std::optional<ResolvedOrgChart>, Error> resolve_org_chart(
        Database& db, std::int64_t workspace_id, std::string_view task_id, std::string_view plan_id)
    {
        const auto resolved = [](OrgChartRow chart, std::string_view source) {
            return std::optional<ResolvedOrgChart>(ResolvedOrgChart{.chart = std::move(chart), .source = std::string(source)});
        };
        std::string plan(plan_id);
        if (!task_id.empty())
        {
            auto stored = stored_organisation(db, true, task_id);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            if (stored->chart_id)
            {
                auto chart = chart_row_by_id(db, workspace_id, *stored->chart_id);
                if (!chart)
                {
                    return std::unexpected(chart.error());
                }
                if (*chart)
                {
                    return resolved(std::move(**chart), kOrgChartSourceTask);
                }
            }
            if (plan.empty())
            {
                plan = stored->plan_id;
            }
        }
        if (!plan.empty())
        {
            auto stored = stored_organisation(db, false, plan);
            if (!stored)
            {
                return std::unexpected(stored.error());
            }
            if (stored->chart_id)
            {
                auto chart = chart_row_by_id(db, workspace_id, *stored->chart_id);
                if (!chart)
                {
                    return std::unexpected(chart.error());
                }
                if (*chart)
                {
                    return resolved(std::move(**chart), kOrgChartSourcePlan);
                }
            }
        }
        auto stmt = Statement::create(db, std::string(kChartRowSelect) + "AND c.workspace_default = 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<ResolvedOrgChart>{};
        }
        return resolved(read_chart_row(*stmt), kOrgChartSourceWorkspaceDefault);
    }

    std::expected<std::optional<OrgChartRow>, Error> set_default_org_chart(
        Database& db, std::int64_t workspace_id, std::string_view name, bool make_default)
    {
        auto own = own_transaction(db);
        if (!own)
        {
            return std::unexpected(own.error());
        }
        auto stored = find_org_chart(db, workspace_id, name);
        if (!stored)
        {
            return std::unexpected(stored.error());
        }
        if (!*stored)
        {
            return std::optional<OrgChartRow>{};
        }
        const auto run = [&](std::string_view sql) -> std::expected<void, Error> {
            auto stmt = Statement::create(db, std::string(sql));
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = bind_chart_key(*stmt, workspace_id, name); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            return {};
        };
        // The partial UNIQUE index allows one holder, so the old one is released first.
        if (make_default)
        {
            if (auto r = run("UPDATE org_chart SET workspace_default = 0 WHERE workspace_id = ? AND name <> ? AND workspace_default = 1"); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = run("UPDATE org_chart SET workspace_default = 1 WHERE workspace_id = ? AND name = ?"); !r)
            {
                return std::unexpected(r.error());
            }
        }
        else if (auto r = run("UPDATE org_chart SET workspace_default = 0 WHERE workspace_id = ? AND name = ?"); !r)
        {
            return std::unexpected(r.error());
        }
        if (*own)
        {
            if (auto r = (*own)->commit(); !r)
            {
                return std::unexpected(r.error());
            }
        }
        return find_org_chart(db, workspace_id, name);
    }

    std::expected<OrgChartRevisionRow, Error> dry_run_import_org_chart(Database& db, std::int64_t workspace_id, std::string_view raw)
    {
        if (db.in_transaction())
        {
            return std::unexpected(Error{.code = 0, .message = "dry_run_import_org_chart needs no open transaction (it rolls its own back)"});
        }
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        // Never committed: the destructor rolls the write back, whatever the outcome.
        return import_org_chart(db, workspace_id, raw, std::nullopt, "");
    }

    // ---- budgets ---------------------------------
    namespace
    {
        // What a bound session has beyond what is already accrued. Shared by the
        // "anything to do?" read and the write, so the two cannot disagree. An
        // `unassigned` row sits on no node and has no budget.
        constexpr std::string_view kUsageGrowthFrom =
            " FROM agent_session s LEFT JOIN (SELECT session_id, SUM(input_tokens) AS input_done, "
            "SUM(cache_creation_tokens) AS creation_done, SUM(cache_read_tokens) AS read_done, SUM(output_tokens) AS output_done "
            "FROM org_node_usage_day GROUP BY session_id) done ON done.session_id = s.session_id "
            "WHERE s.org_chart_id IS NOT NULL AND s.org_node IS NOT NULL AND s.org_node <> 'unassigned' "
            "AND (s.usage_input_tokens > COALESCE(done.input_done, 0) OR s.usage_cache_creation_tokens > COALESCE(done.creation_done, 0) "
            "OR s.usage_cache_read_tokens > COALESCE(done.read_done, 0) OR s.usage_output_tokens > COALESCE(done.output_done, 0))";
        // The growth itself, four columns over kUsageGrowthFrom.
        constexpr std::string_view kUsageGrowthColumns =
            "max(s.usage_input_tokens - COALESCE(done.input_done, 0), 0), max(s.usage_cache_creation_tokens - COALESCE(done.creation_done, 0), 0), "
            "max(s.usage_cache_read_tokens - COALESCE(done.read_done, 0), 0), max(s.usage_output_tokens - COALESCE(done.output_done, 0), 0)";
        // The kaarne_meta row every accrual writes first (see accrue_usage).
        constexpr std::string_view kUsageAccrualLockKey = "org_usage.accrual_lock";

        // Rule 1 (docs/org-chart.md, Budgets): more than one writer may accrue. The
        // INSERT computes growth from its statement's snapshot, so on Postgres a
        // second writer running at the same time would wait on the first one's day
        // row in ON CONFLICT and then add the same growth again. So the write is one
        // transaction that first upserts one meta row: a row lock on Postgres, the
        // write lock on SQLite. Whoever waited runs its INSERT on a new snapshot (READ
        // COMMITTED) and finds the growth already accrued.
        [[nodiscard]] std::expected<void, Error> accrue_usage(Database& db, std::string_view day, std::string_view only_session)
        {
            std::optional<Transaction> own_transaction;
            if (!db.in_transaction())
            {
                auto begun = Transaction::begin(db);
                if (!begun)
                {
                    return std::unexpected(begun.error());
                }
                own_transaction.emplace(std::move(*begun));
            }
            if (auto locked = set_meta(db, kUsageAccrualLockKey, day); !locked)
            {
                return locked;
            }
            auto stmt = Statement::create(db,
                "INSERT INTO org_node_usage_day (session_id, day, chart_id, node, lineage_id, input_tokens, cache_creation_tokens, cache_read_tokens, output_tokens) "
                "SELECT s.session_id, ?1, s.org_chart_id, s.org_node, COALESCE(s.lineage_id, s.session_id), " +
                    std::string(kUsageGrowthColumns) + std::string(kUsageGrowthFrom) + (only_session.empty() ? "" : " AND s.session_id = ?2") +
                    " ON CONFLICT(session_id, day) DO UPDATE SET input_tokens = org_node_usage_day.input_tokens + excluded.input_tokens, "
                    "cache_creation_tokens = org_node_usage_day.cache_creation_tokens + excluded.cache_creation_tokens, "
                    "cache_read_tokens = org_node_usage_day.cache_read_tokens + excluded.cache_read_tokens, "
                    "output_tokens = org_node_usage_day.output_tokens + excluded.output_tokens");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, day); !r)
            {
                return std::unexpected(r.error());
            }
            if (!only_session.empty())
            {
                if (auto r = stmt->bind(2, only_session); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            if (auto r = stmt->step(); !r)
            {
                return std::unexpected(r.error());
            }
            if (own_transaction)
            {
                return own_transaction->commit();
            }
            return {};
        }

        void add_session_usage(OrgNodeDayUsage& out, std::string lineage, const OrgNodeUsage& usage)
        {
            out.total.input += usage.input;
            out.total.cache_creation += usage.cache_creation;
            out.total.cache_read += usage.cache_read;
            out.total.output += usage.output;
            auto at = std::lower_bound(out.sessions.begin(), out.sessions.end(), lineage,
                [](const OrgSessionUsage& row, const std::string& id) { return row.session_id < id; });
            if (at == out.sessions.end() || at->session_id != lineage)
            {
                at = out.sessions.insert(at, OrgSessionUsage{.session_id = std::move(lineage)});
            }
            at->usage.input += usage.input;
            at->usage.cache_creation += usage.cache_creation;
            at->usage.cache_read += usage.cache_read;
            at->usage.output += usage.output;
        }

        void check_budget_tier(std::vector<std::string>& lines, const std::string& who, std::string_view tier, std::int64_t used,
            std::optional<std::int64_t> cap, std::optional<double> share, std::string_view share_name)
        {
            if (!cap || !share || static_cast<double>(used) < *share * static_cast<double>(*cap))
            {
                return;
            }
            std::string line = who + std::string(tier) + " " + format_org_token_count(used) + " of " + format_org_token_count(*cap) + "/day";
            if (*share < 1.0)
            {
                line += " (" + std::string(share_name) + " " + json(*share).dump() + ")";
            }
            lines.push_back(std::move(line));
        }

        void check_budget_share(std::vector<std::string>& lines, const OrgChartBudget& budget, const std::string& who, const OrgNodeUsage& usage,
            std::optional<double> share, std::string_view share_name)
        {
            check_budget_tier(lines, who, "tokens", usage.total(), budget.tokens_per_day, share, share_name);
            if (budget.per_day)
            {
                check_budget_tier(lines, who, "input", usage.input, budget.per_day->input, share, share_name);
                check_budget_tier(lines, who, "cacheCreation", usage.cache_creation, budget.per_day->cache_creation, share, share_name);
                check_budget_tier(lines, who, "cacheRead", usage.cache_read, budget.per_day->cache_read, share, share_name);
                check_budget_tier(lines, who, "output", usage.output, budget.per_day->output, share, share_name);
            }
        }
    } // namespace

    std::string org_usage_day(std::int64_t unix_seconds)
    {
        std::tm tm{};
        if (!Platform::utc_tm(static_cast<std::time_t>(unix_seconds), tm))
        {
            return "1970-01-01";
        }
        char buffer[16] = {};
        const auto n = std::strftime(buffer, sizeof buffer, "%Y-%m-%d", &tm);
        return std::string(buffer, n);
    }

    std::expected<bool, Error> org_node_usage_accrual_due(Database& db)
    {
        auto stmt = Statement::create(db, "SELECT 1" + std::string(kUsageGrowthFrom) + " LIMIT 1");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row;
    }

    std::expected<void, Error> accrue_org_node_usage(Database& db, std::string_view day)
    {
        return accrue_usage(db, day, {});
    }

    std::expected<void, Error> accrue_org_node_usage_of_session(Database& db, std::string_view session_id, std::string_view day)
    {
        return accrue_usage(db, day, session_id);
    }

    std::expected<OrgNodeDayUsage, Error> org_node_usage_for_day(Database& db, std::int64_t chart_id, std::string_view node, std::string_view day)
    {
        auto stmt = Statement::create(db,
            "SELECT COALESCE(lineage_id, session_id), SUM(input_tokens), SUM(cache_creation_tokens), SUM(cache_read_tokens), SUM(output_tokens) "
            "FROM org_node_usage_day WHERE chart_id = ?1 AND node = ?2 AND day = ?3 GROUP BY COALESCE(lineage_id, session_id)");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, chart_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, node); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, day); !r)
        {
            return std::unexpected(r.error());
        }
        OrgNodeDayUsage out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            add_session_usage(out, stmt->column_text(0),
                OrgNodeUsage{.input = stmt->column_int64(1), .cache_creation = stmt->column_int64(2), .cache_read = stmt->column_int64(3), .output = stmt->column_int64(4)});
        }
    }

    std::expected<OrgNodeDayUsage, Error> org_node_usage_live_for_day(Database& db, std::int64_t chart_id, std::string_view node, std::string_view day)
    {
        auto out = org_node_usage_for_day(db, chart_id, node, day);
        if (!out)
        {
            return out;
        }
        auto stmt = Statement::create(db, "SELECT COALESCE(s.lineage_id, s.session_id), " + std::string(kUsageGrowthColumns) + std::string(kUsageGrowthFrom) +
                " AND s.org_chart_id = ?1 AND s.org_node = ?2");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, chart_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, node); !r)
        {
            return std::unexpected(r.error());
        }
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            add_session_usage(*out, stmt->column_text(0),
                OrgNodeUsage{.input = stmt->column_int64(1), .cache_creation = stmt->column_int64(2), .cache_read = stmt->column_int64(3), .output = stmt->column_int64(4)});
        }
    }

    std::expected<std::vector<std::string>, Error> org_node_budget_launch_refusals(
        Database& db, std::int64_t chart_id, const OrgChartNode& node, std::string_view day, const std::vector<std::string>& proven_dead_session_ids)
    {
        if (!node.budget || !node.budget->refuse_at)
        {
            return std::vector<std::string>{};
        }
        auto used = org_node_usage_live_for_day(db, chart_id, node.id, day);
        if (!used)
        {
            return std::unexpected(used.error());
        }
        if (node.budget->per != "session")
        {
            return org_budget_crossings(node, *used).refuse;
        }
        auto lineages = list_live_org_node_lineages(db, chart_id, node.id, proven_dead_session_ids);
        if (!lineages)
        {
            return std::unexpected(lineages.error());
        }
        std::vector<std::string> refusals;
        for (const auto& lineage : *lineages)
        {
            auto crossed = org_budget_crossings(node, *used, lineage).refuse;
            refusals.insert(refusals.end(), crossed.begin(), crossed.end());
        }
        return refusals;
    }

    std::expected<std::vector<OrgUsageNode>, Error> list_org_usage_nodes_for_day(Database& db, std::string_view day)
    {
        auto stmt = Statement::create(db, "SELECT DISTINCT chart_id, node FROM org_node_usage_day WHERE day = ?1 ORDER BY chart_id, node");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, day); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<OrgUsageNode> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                return out;
            }
            out.push_back(OrgUsageNode{.chart_id = stmt->column_int64(0), .node = stmt->column_text(1)});
        }
    }

    std::string format_org_token_count(std::int64_t count)
    {
        const auto scaled = [count](double unit, const char* suffix) {
            char buffer[32] = {};
            const int n = std::snprintf(buffer, sizeof buffer, "%.1f %s", static_cast<double>(count) / unit, suffix);
            return std::string(buffer, static_cast<std::size_t>(n));
        };
        if (count < 1000)
        {
            return std::to_string(count);
        }
        if (count < 1000000)
        {
            return scaled(1e3, "K");
        }
        return count < 1000000000 ? scaled(1e6, "M") : scaled(1e9, "G");
    }

    OrgBudgetCrossings org_budget_crossings(const OrgChartNode& node, const OrgNodeDayUsage& usage, std::string_view lineage_id)
    {
        OrgBudgetCrossings out;
        if (!node.budget)
        {
            return out;
        }
        const auto& budget = *node.budget;
        const std::string name = "node " + node.id + ": ";
        const auto check = [&](const std::string& who, const OrgNodeUsage& counted) {
            check_budget_share(out.warn, budget, who, counted, budget.warn_at, "warnAt");
            check_budget_share(out.refuse, budget, who, counted, budget.refuse_at, "refuseAt");
        };
        if (budget.per != "session")
        {
            check(name, usage.total);
            return out;
        }
        for (const auto& session : usage.sessions)
        {
            if (lineage_id.empty() || session.session_id == lineage_id)
            {
                check(name + "session " + session.session_id.substr(0, 8) + " ", session.usage);
            }
        }
        return out;
    }

    std::string join_org_budget_lines(const std::vector<std::string>& lines)
    {
        std::string joined;
        for (const auto& line : lines)
        {
            joined += (joined.empty() ? "" : "; ") + line;
        }
        return joined;
    }

    std::string org_budget_notice_key(std::int64_t chart_id, std::string_view node, std::string_view day)
    {
        return std::to_string(chart_id) + "|" + std::string(node) + "|" + std::string(day);
    }

    std::string org_budget_warn_key(std::int64_t chart_id, std::string_view node, std::string_view day)
    {
        return "warn|" + org_budget_notice_key(chart_id, node, day);
    }

    namespace
    {
        // The chart's user as a reader of a thread they are told about. A problem with
        // the slug is not a reason to lose the notice: the admins read it either way.
        [[nodiscard]] std::expected<void, Error> add_chart_user_as_reader(
            Database& db, std::string_view thread_id, std::int64_t workspace_id, std::int64_t chart_id)
        {
            auto loaded = load_newest_org_chart(db, chart_id);
            if (!loaded)
            {
                return std::unexpected(loaded.error());
            }
            if (!loaded->has_value())
            {
                return {};
            }
            const std::string slug = (*loaded)->chart.user.principal;
            auto stmt = Statement::create(db, "SELECT principal_id FROM principal WHERE slug = ?1 AND revoked_at IS NULL");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, std::string_view(slug)); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                std::cerr << "Kaarne: chart user \"" << slug << "\" of chart " << chart_id << " is no active principal: thread " << thread_id << " reaches the admins only" << std::endl;
                return {};
            }
            const std::int64_t principal_id = stmt->column_int64(0);
            if (auto added = add_thread_participant(db, thread_id, principal_id, ThreadParticipantAddedBy::Origin); !added)
            {
                return std::unexpected(added.error());
            }
            auto member = workspace_visible_to(db, workspace_id, principal_id);
            if (!member)
            {
                return std::unexpected(member.error());
            }
            if (!*member)
            {
                std::cerr << "Kaarne: chart user \"" << slug << "\" is not a member of workspace " << workspace_id << ": it cannot read thread " << thread_id << std::endl;
            }
            return {};
        }
    } // namespace

    std::expected<bool, Error> tell_user_once(
        Database& db, std::int64_t workspace_id, std::int64_t chart_id, std::string_view once_key, std::string_view sender_title, std::string_view text)
    {
        std::optional<Transaction> own_transaction;
        if (!db.in_transaction())
        {
            auto begun = Transaction::begin(db);
            if (!begun)
            {
                return std::unexpected(begun.error());
            }
            own_transaction.emplace(std::move(*begun));
        }
        auto created = create_daemon_thread_once(db, workspace_id, once_key, sender_title, text);
        if (!created)
        {
            return std::unexpected(created.error());
        }
        if (created->has_value())
        {
            if (auto seeded = seed_thread_participants(db, (*created)->thread_id, ThreadSeedOrigin{}); !seeded)
            {
                return std::unexpected(seeded.error());
            }
            if (chart_id != 0)
            {
                if (auto reader = add_chart_user_as_reader(db, (*created)->thread_id, workspace_id, chart_id); !reader)
                {
                    return std::unexpected(reader.error());
                }
            }
        }
        if (own_transaction)
        {
            if (auto committed = own_transaction->commit(); !committed)
            {
                return std::unexpected(committed.error());
            }
        }
        return created->has_value();
    }

    std::expected<std::optional<LoadedOrgChart>, Error> load_newest_org_chart(Database& db, std::int64_t chart_id)
    {
        auto header = Statement::create(db, "SELECT workspace_id, name FROM org_chart WHERE chart_id = ?1");
        if (!header)
        {
            return std::unexpected(header.error());
        }
        if (auto r = header->bind(1, chart_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = header->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        if (!*row)
        {
            return std::optional<LoadedOrgChart>{};
        }
        const std::int64_t workspace_id = header->column_int64(0);
        const std::string name = header->column_text(1);
        auto found = find_org_chart(db, workspace_id, name);
        if (!found)
        {
            return std::unexpected(found.error());
        }
        auto raw = export_org_chart(db, workspace_id, name);
        if (!raw)
        {
            return std::unexpected(raw.error());
        }
        if (!found->has_value() || !raw->has_value())
        {
            return std::optional<LoadedOrgChart>{};
        }
        auto chart = parse_org_chart(**raw);
        if (!chart)
        {
            return std::optional<LoadedOrgChart>{};
        }
        return std::optional<LoadedOrgChart>(LoadedOrgChart{.row = std::move(**found), .chart = std::move(*chart)});
    }

    // ---- question tiers ---------------------------
    namespace
    {
        [[nodiscard]] std::string tier_text_normalised(std::string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (const char c : text)
            {
                out.push_back(c == '-' || c == '_' ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
            return out;
        }

        [[nodiscard]] int tier_of_rule(std::string_view rule)
        {
            if (rule == "tier1")
            {
                return 1;
            }
            if (rule == "tier2")
            {
                return 2;
            }
            return 0; // tier3 and anything else: not an agent's to rule
        }

        [[nodiscard]] const OrgChartNode* find_tier_node(const OrgChart& chart, std::string_view id)
        {
            const auto found = std::find_if(chart.nodes.begin(), chart.nodes.end(), [&](const OrgChartNode& n) { return n.id == id; });
            return found == chart.nodes.end() ? nullptr : &*found;
        }
    } // namespace

    const std::vector<OrgChartQuestionClass>& default_question_classes()
    {
        static const std::vector<OrgChartQuestionClass> classes{OrgChartQuestionClass{
            .tier = 3,
            .name = "high risk",
            .matches = {"deploy", "delete", "force-push", "migrate", "money", "external service", "credential", "org chart"},
            .ruled_by = "",
            .tell = {},
        }};
        return classes;
    }

    QuestionTierRuling decide_question_tier(
        const OrgChart* chart, int asker_tier, std::string_view title, std::string_view body, const std::vector<std::string>& link_texts)
    {
        QuestionTierRuling ruling;
        ruling.tier = std::clamp(asker_tier, 1, 3);
        std::string haystack = tier_text_normalised(title) + "\n" + tier_text_normalised(body);
        for (const auto& link : link_texts)
        {
            haystack += "\n" + tier_text_normalised(link);
        }
        const auto& classes = chart != nullptr ? chart->question_classes : default_question_classes();
        for (const auto& question_class : classes)
        {
            if (question_class.tier <= ruling.tier)
            {
                continue; // it could not raise anything
            }
            for (const auto& keyword : question_class.matches)
            {
                const std::string needle = tier_text_normalised(keyword);
                if (!needle.empty() && haystack.find(needle) != std::string::npos)
                {
                    ruling.tier = static_cast<int>(question_class.tier);
                    ruling.source = "rule";
                    ruling.rule_class = question_class.name;
                    ruling.rule_match = keyword;
                    break;
                }
            }
        }
        return ruling;
    }

    int org_node_rule_tier(const OrgChartNode& node)
    {
        int highest = 0;
        for (const auto& rule : node.rules)
        {
            highest = std::max(highest, tier_of_rule(rule));
        }
        return highest;
    }

    bool org_node_covers_tier(const OrgChartNode& node, int tier)
    {
        return tier >= 1 && tier <= 2 && org_node_rule_tier(node) >= tier;
    }

    std::string org_question_ruled_by(const OrgChart* chart, int tier)
    {
        if (chart == nullptr || tier >= 3)
        {
            return {};
        }
        const OrgChartNode* best = nullptr;
        for (const auto& node : chart->nodes)
        {
            if (org_node_covers_tier(node, tier) && (best == nullptr || org_node_rule_tier(node) < org_node_rule_tier(*best)))
            {
                best = &node;
            }
        }
        return best != nullptr ? best->id : std::string{};
    }

    QuestionRuler org_question_ruler(
        const OrgChart* chart, int tier, std::string_view title, std::string_view body, const std::vector<std::string>& link_texts)
    {
        QuestionRuler ruler;
        ruler.node = org_question_ruled_by(chart, tier);
        if (chart == nullptr)
        {
            return ruler;
        }
        std::string haystack = tier_text_normalised(title) + "\n" + tier_text_normalised(body);
        for (const auto& link : link_texts)
        {
            haystack += "\n" + tier_text_normalised(link);
        }
        for (const auto& question_class : chart->question_classes)
        {
            if (question_class.tier != tier)
            {
                continue;
            }
            const bool matched = std::any_of(question_class.matches.begin(), question_class.matches.end(), [&](const std::string& keyword) {
                const std::string needle = tier_text_normalised(keyword);
                return !needle.empty() && haystack.find(needle) != std::string::npos;
            });
            if (!matched)
            {
                continue;
            }
            ruler.class_name = question_class.name;
            if (tier < 3 && !question_class.ruled_by.empty())
            {
                if (question_class.ruled_by == chart->user.id)
                {
                    ruler.node.clear();
                }
                else if (const OrgChartNode* named = find_tier_node(*chart, question_class.ruled_by); named != nullptr && org_node_covers_tier(*named, tier))
                {
                    ruler.node = named->id;
                }
            }
            for (const auto& told : question_class.tell)
            {
                if (told == chart->user.id)
                {
                    ruler.tell_user = !ruler.node.empty();
                }
                else if (told != ruler.node && find_tier_node(*chart, told) != nullptr &&
                    std::find(ruler.tell_nodes.begin(), ruler.tell_nodes.end(), told) == ruler.tell_nodes.end())
                {
                    ruler.tell_nodes.push_back(told);
                }
            }
            break;
        }
        return ruler;
    }

    OrgAnswerCheck check_org_agent_answer(const OrgChart& chart, std::string_view org_node, int tier)
    {
        OrgAnswerCheck check;
        const std::string tier_word = "tier " + std::to_string(tier);
        if (tier >= 3)
        {
            check.reason = tier_word + " is ruled by the user node \"" + chart.user.id + "\" alone (its rules: tier3, chart \"" + chart.name +
                "\"); no agent may answer it";
            return check;
        }
        const OrgChartNode* node = org_node.empty() ? nullptr : find_tier_node(chart, org_node);
        if (node == nullptr)
        {
            check.reason = "this session is bound to no node of chart \"" + chart.name + "\" (" +
                (org_node.empty() ? std::string("unbound") : "node \"" + std::string(org_node) + "\"") + "), so no rules[] covers " + tier_word +
                "; the user rules it";
            return check;
        }
        if (!org_node_covers_tier(*node, tier))
        {
            std::string rules;
            for (const auto& rule : node->rules)
            {
                rules += (rules.empty() ? "" : ", ") + rule;
            }
            check.reason = "node \"" + node->id + "\" has rules [" + rules + "] in chart \"" + chart.name + "\", which do not cover " + tier_word +
                "; the user rules it";
            return check;
        }
        check.allowed = true;
        return check;
    }
} // namespace kaarne::Storage
