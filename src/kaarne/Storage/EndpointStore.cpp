// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/EndpointStore.hpp"

#include "kaarne/Storage/CredentialStore.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <nlohmann/json.hpp>

#include <cctype>

namespace kaarne::Storage
{
    namespace
    {
        // Same shape as WorkStore's generate_work_id/JournalStore's
        // generate_journal_id, for the same reason: an endpoint is
        // user-authored, not content-addressed, so SQLite's own random blob
        // is the id source rather than a UUID library.
        [[nodiscard]] std::expected<std::string, Error> generate_endpoint_id(Database& db)
        {
            auto stmt = Statement::create(db, "SELECT {NEWID()}");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return stmt->column_text(0);
        }

        [[nodiscard]] std::expected<void, Error> bind_int_or_null(Statement& stmt, int index, const std::optional<std::int64_t>& value)
        {
            if (!value)
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, *value);
        }

        [[nodiscard]] std::expected<void, Error> bind_text_or_null(Statement& stmt, int index, std::string_view value)
        {
            if (value.empty())
            {
                return stmt.bind_null(index);
            }
            return stmt.bind(index, value);
        }

        [[nodiscard]] std::expected<bool, Error> row_exists(Database& db, const char* sql, std::string_view id)
        {
            auto stmt = Statement::create(db, sql);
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
            return *row;
        }

        constexpr std::string_view kEndpointColumns =
            "endpoint_id, label, COALESCE(base_url, ''), "
            "COALESCE(default_model, ''), COALESCE(system_prompt, ''), COALESCE(extra_env, ''), can_agent, can_raw, "
            "dimensions, "
            "allow_remote, last_probe_at, last_probe_ok, COALESCE(last_probe_message, ''), last_probe_models, author_id, "
            "COALESCE(created_at, ''), COALESCE(updated_at, ''), server_kind, context_tokens, COALESCE(last_probe_detail, ''), "
            "COALESCE(model_host_runner_id, ''), COALESCE(model_host_server, ''), COALESCE(runtime_json, ''), daily_token_budget";

        // v39: protocols live in their own table (endpoint_protocol), not
        // a column -- one extra SELECT per row. The endpoint catalog is
        // small and admin-configured (not a hot path), so N+1 here is the
        // honest, simple choice over a GROUP_CONCAT/JOIN that would need
        // its own re-splitting logic for zero real benefit.
        [[nodiscard]] std::expected<std::vector<std::string>, Error> load_protocols(Database& db, std::string_view endpoint_id)
        {
            auto stmt = Statement::create(db, "SELECT protocol FROM endpoint_protocol WHERE endpoint_id = ? ORDER BY protocol");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, endpoint_id); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::string> out;
            while (true)
            {
                auto row = stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                out.push_back(stmt->column_text(0));
            }
            return out;
        }

        [[nodiscard]] std::expected<void, Error> replace_protocols(
            Database& db, std::string_view endpoint_id, const std::vector<std::string>& protocols)
        {
            auto del = Statement::create(db, "DELETE FROM endpoint_protocol WHERE endpoint_id = ?");
            if (!del)
            {
                return std::unexpected(del.error());
            }
            if (auto r = del->bind(1, endpoint_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = del->step(); !r)
            {
                return std::unexpected(r.error());
            }
            for (const auto& protocol : protocols)
            {
                auto insert = Statement::create(db, "INSERT INTO endpoint_protocol (endpoint_id, protocol) VALUES (?, ?)");
                if (!insert)
                {
                    return std::unexpected(insert.error());
                }
                if (auto r = insert->bind(1, endpoint_id); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = insert->bind(2, protocol); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = insert->step(); !r)
                {
                    return std::unexpected(r.error());
                }
            }
            return {};
        }

        [[nodiscard]] std::expected<EndpointRow, Error> read_endpoint_row(Database& db, Statement& stmt)
        {
            EndpointRow row;
            row.endpoint_id = stmt.column_text(0);
            row.label = stmt.column_text(1);
            row.base_url = stmt.column_text(2);
            row.default_model = stmt.column_text(3);
            row.system_prompt = stmt.column_text(4);
            row.extra_env = stmt.column_text(5);
            row.can_agent = stmt.column_int64(6) != 0;
            row.can_raw = stmt.column_int64(7) != 0;
            if (!stmt.column_is_null(8))
            {
                row.dimensions = stmt.column_int64(8);
            }
            row.allow_remote = stmt.column_int64(9) != 0;
            if (!stmt.column_is_null(10))
            {
                row.last_probe_at = stmt.column_text(10);
            }
            if (!stmt.column_is_null(11))
            {
                row.last_probe_ok = stmt.column_int64(11) != 0;
            }
            row.last_probe_message = stmt.column_text(12);
            if (!stmt.column_is_null(13))
            {
                try
                {
                    const auto parsed = nlohmann::json::parse(stmt.column_text(13));
                    if (parsed.is_array())
                    {
                        for (const auto& item : parsed)
                        {
                            if (item.is_string())
                            {
                                row.last_probe_models.push_back(item.get<std::string>());
                            }
                        }
                    }
                }
                catch (const nlohmann::json::exception&)
                {
                    // A hand-edited or pre-migration row with unparseable
                    // JSON here just reads as "no cached model list" --
                    // never a reason to fail the whole list/find call.
                }
            }
            if (!stmt.column_is_null(14))
            {
                row.author_id = stmt.column_int64(14);
            }
            row.created_at = stmt.column_text(15);
            row.updated_at = stmt.column_text(16);
            row.server_kind = stmt.column_text(17);
            if (!stmt.column_is_null(18))
            {
                row.context_tokens = stmt.column_int64(18);
            }
            row.last_probe_detail = stmt.column_text(19);
            row.model_host_runner_id = stmt.column_text(20);
            row.model_host_server = stmt.column_text(21);
            row.runtime_json = stmt.column_text(22);
            if (!stmt.column_is_null(23)) row.daily_token_budget = stmt.column_int64(23);
            auto protocols = load_protocols(db, row.endpoint_id);
            if (!protocols)
            {
                return std::unexpected(protocols.error());
            }
            row.protocols = std::move(*protocols);
            return row;
        }

        constexpr const char* kProtocolMessage =
            "endpoint protocol must be one of \"anthropic-messages\", \"openai-chat\", \"ollama-native\", "
            "\"openai-responses\"";
        constexpr const char* kServerKindMessage = "endpoint server_kind must be one of \"ollama\", \"llama_server\", \"generic\"";
    } // namespace

    bool is_valid_endpoint_protocol(std::string_view protocol)
    {
        return protocol == "anthropic-messages" || protocol == "openai-chat" || protocol == "ollama-native" ||
               protocol == "openai-responses";
    }

    bool is_valid_endpoint_server_kind(std::string_view server_kind)
    {
        return server_kind == "ollama" || server_kind == "llama_server" || server_kind == "generic";
    }

    std::optional<std::string> endpoint_base_url_error(std::string_view base_url)
    {
        std::string path(base_url);
        if (const auto cut = path.find_first_of("?#"); cut != std::string::npos)
        {
            path.erase(cut);
        }
        const auto scheme = path.find("://");
        const auto path_start = path.find('/', scheme == std::string::npos ? 0 : scheme + 3);
        if (path_start == std::string::npos)
        {
            return std::nullopt; // host only
        }
        path.erase(0, path_start);
        while (!path.empty() && path.back() == '/')
        {
            path.pop_back();
        }
        for (auto& c : path)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        for (const std::string_view suffix : {"/v1/chat/completions", "/v1/messages", "/v1", "/api"})
        {
            if (path.size() >= suffix.size() && std::string_view(path).substr(path.size() - suffix.size()) == suffix)
            {
                return "baseUrl must be the host only, without a path like " + std::string(suffix) +
                       " (the client appends its own): use e.g. \"https://api.anthropic.com\"";
            }
        }
        return std::nullopt;
    }

    bool endpoint_runs_without_secret(std::string_view server_kind, const std::vector<std::string>& protocols)
    {
        if (server_kind == "ollama" || server_kind == "llama_server")
        {
            return true;
        }
        for (const auto& protocol : protocols)
        {
            if (protocol == "ollama-native")
            {
                return true;
            }
        }
        return false;
    }

    bool endpoint_is_metered(std::string_view server_kind, const std::vector<std::string>& protocols, std::string_view base_url)
    {
        const auto first = base_url.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos)
        {
            return false; // no base URL: ambient, the machine's own login
        }
        return !endpoint_runs_without_secret(server_kind, protocols);
    }

    std::string endpoint_requires_secret_message(std::string_view endpoint_label)
    {
        return "endpoint \"" + std::string(endpoint_label) +
               "\" requires an API key or a pool-assigned credential: none is configured, and the session would "
               "otherwise start on the ambient login instead of the endpoint. Add a key to the endpoint or assign a "
               "credential (see docs/endpoints-and-credentials.md).";
    }

    namespace
    {
        std::string trim_endpoint_label(std::string_view label)
        {
            const auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
            while (!label.empty() && is_space(label.front()))
            {
                label.remove_prefix(1);
            }
            while (!label.empty() && is_space(label.back()))
            {
                label.remove_suffix(1);
            }
            return std::string(label);
        }

        // Refuses (Error, code kEndpointLabelTakenCode) a label another endpoint
        // already holds -- compared exactly as the endpoint_label_unique index
        // does (lower(trim(label))), so this message and the index never
        // disagree. `except_id` is the endpoint being renamed ("" on create).
        std::expected<void, Error> require_endpoint_label_free(Database& db, std::string_view label, std::string_view except_id)
        {
            auto stmt = Statement::create(
                db, "SELECT endpoint_id, label FROM endpoint WHERE lower(trim(label)) = lower(trim(?)) AND endpoint_id <> ? LIMIT 1");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, label); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, except_id); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (*row)
            {
                return std::unexpected(Error{
                    .code = kEndpointLabelTakenCode,
                    .message = "the endpoint label \"" + std::string(label) + "\" is already taken by endpoint \"" + stmt->column_text(1) +
                               "\" (" + stmt->column_text(0) + ") -- endpoint names are unique, case-insensitive; pick another"});
            }
            return {};
        }
    } // namespace

    std::expected<std::string, Error> create_endpoint(Database& db, const EndpointDraft& draft_in, const EndpointProvenance& provenance)
    {
        EndpointDraft draft = draft_in;
        draft.label = trim_endpoint_label(draft.label);
        if (draft.label.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "an endpoint needs a label"});
        }
        for (const auto& protocol : draft.protocols)
        {
            if (!is_valid_endpoint_protocol(protocol))
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = kProtocolMessage});
            }
        }
        if (draft.dimensions && *draft.dimensions <= 0)
        {
            return std::unexpected(Error{.code = 0, .message = "endpoint dimensions must be a positive integer"});
        }
        if (!is_valid_endpoint_server_kind(draft.server_kind))
        {
            return std::unexpected(Error{.code = 0, .message = kServerKindMessage});
        }
        if (draft.context_tokens && *draft.context_tokens <= 0)
        {
            return std::unexpected(Error{.code = 0, .message = "endpoint context_tokens must be a positive integer"});
        }
        if (draft.daily_token_budget && *draft.daily_token_budget <= 0)
            return std::unexpected(Error{.code = 0, .message = "endpoint daily_token_budget must be a positive integer"});

        auto endpoint_id = generate_endpoint_id(db);
        if (!endpoint_id)
        {
            return std::unexpected(endpoint_id.error());
        }

        // The endpoint row insert
        // and its N endpoint_protocol rows (via replace_protocols) used to
        // be separate autocommits — a crash/BUSY between them left an
        // endpoint that exists but has no protocols, unusable until an
        // admin notices and re-saves it. One Transaction for both.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        if (auto free = require_endpoint_label_free(db, draft.label, ""); !free)
        {
            return std::unexpected(free.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO endpoint (endpoint_id, label, base_url, default_model, system_prompt, "
            "extra_env, can_agent, can_raw, dimensions, allow_remote, author_id, server_kind, context_tokens, "
            "runtime_json, daily_token_budget, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {NOW}, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, draft.label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 3, draft.base_url); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 4, draft.default_model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 5, draft.system_prompt); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 6, draft.extra_env); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(7, static_cast<std::int64_t>(draft.can_agent ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(8, static_cast<std::int64_t>(draft.can_raw ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 9, draft.dimensions); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(10, static_cast<std::int64_t>(draft.allow_remote ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 11, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(12, draft.server_kind); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 13, draft.context_tokens); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 14, draft.runtime_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 15, draft.daily_token_budget); !r)
            return std::unexpected(r.error());
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (!draft.protocols.empty())
        {
            if (auto r = replace_protocols(db, *endpoint_id, draft.protocols); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto c = transaction->commit(); !c)
        {
            return std::unexpected(c.error());
        }
        return *endpoint_id;
    }

    std::expected<std::vector<EndpointRow>, Error> list_endpoints(Database& db)
    {
        const std::string sql = "SELECT " + std::string(kEndpointColumns) + " FROM endpoint ORDER BY label";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<EndpointRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            auto parsed = read_endpoint_row(db, *stmt);
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }
            out.push_back(std::move(*parsed));
        }
        return out;
    }

    std::string endpoint_display_label(Database& db, std::string_view endpoint_id)
    {
        if (endpoint_id.empty())
        {
            return std::string(kAmbientEndpointLabel);
        }
        auto stmt = Statement::create(db, "SELECT label FROM endpoint WHERE endpoint_id = ?");
        if (stmt && stmt->bind(1, endpoint_id))
        {
            auto row = stmt->step();
            if (row && *row)
            {
                if (auto label = stmt->column_text(0); !label.empty())
                {
                    return label;
                }
            }
        }
        return "unknown endpoint " + std::string(endpoint_id.substr(0, 8));
    }

    std::expected<std::optional<EndpointRow>, Error> find_endpoint(Database& db, std::string_view endpoint_id)
    {
        const std::string sql = "SELECT " + std::string(kEndpointColumns) + " FROM endpoint WHERE endpoint_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, endpoint_id); !r)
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
            return std::optional<EndpointRow>{std::nullopt};
        }
        auto parsed = read_endpoint_row(db, *stmt);
        if (!parsed)
        {
            return std::unexpected(parsed.error());
        }
        return std::optional<EndpointRow>{std::move(*parsed)};
    }

    std::expected<bool, Error> update_endpoint(Database& db, std::string_view endpoint_id, const EndpointUpdate& requested)
    {
        EndpointUpdate update = requested;
        if (update.label)
        {
            update.label = trim_endpoint_label(*update.label);
        }
        // Same torn-write risk as
        // create_endpoint — the endpoint UPDATE and replace_protocols'
        // DELETE+N INSERTs used to be separate autocommits, so a crash/BUSY
        // between them (or a protocol-validation failure discovered only
        // after the endpoint row already changed) could leave an endpoint
        // with stale or missing protocols. One Transaction for the whole
        // call — begun before the exists-check so that check also stops
        // being a TOCTOU against a concurrent delete_endpoint.
        auto transaction = Transaction::begin(db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }

        auto exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", endpoint_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return false;
        }
        if (update.dimensions && *update.dimensions < 0)
        {
            return std::unexpected(Error{.code = 0, .message = "endpoint dimensions must be a positive integer (0 clears it)"});
        }
        if (update.server_kind && !is_valid_endpoint_server_kind(*update.server_kind))
        {
            return std::unexpected(Error{.code = 0, .message = kServerKindMessage});
        }
        if (update.context_tokens && *update.context_tokens < 0)
        {
            return std::unexpected(Error{.code = 0, .message = "endpoint context_tokens must be a positive integer (0 clears it)"});
        }
        if (update.daily_token_budget && *update.daily_token_budget < 0)
            return std::unexpected(Error{.code = 0, .message = "endpoint daily_token_budget must be a positive integer (0 clears it)"});

        if (update.label)
        {
            if (update.label->empty())
            {
                return std::unexpected(Error{.code = 0, .message = "an endpoint needs a label"});
            }
            if (auto free = require_endpoint_label_free(db, *update.label, endpoint_id); !free)
            {
                return std::unexpected(free.error());
            }
        }

        std::string sql = "UPDATE endpoint SET updated_at = {NOW}";
        if (update.label)
        {
            sql += ", label = ?";
        }
        if (update.base_url)
        {
            sql += update.base_url->empty() ? ", base_url = NULL" : ", base_url = ?";
        }
        if (update.default_model)
        {
            sql += update.default_model->empty() ? ", default_model = NULL" : ", default_model = ?";
        }
        if (update.system_prompt)
        {
            sql += update.system_prompt->empty() ? ", system_prompt = NULL" : ", system_prompt = ?";
        }
        if (update.extra_env)
        {
            sql += update.extra_env->empty() ? ", extra_env = NULL" : ", extra_env = ?";
        }
        if (update.can_agent)
        {
            sql += ", can_agent = ?";
        }
        if (update.can_raw)
        {
            sql += ", can_raw = ?";
        }
        if (update.dimensions)
        {
            sql += *update.dimensions == 0 ? ", dimensions = NULL" : ", dimensions = ?";
        }
        if (update.allow_remote)
        {
            sql += ", allow_remote = ?";
        }
        if (update.server_kind)
        {
            sql += ", server_kind = ?";
        }
        if (update.context_tokens)
        {
            sql += *update.context_tokens == 0 ? ", context_tokens = NULL" : ", context_tokens = ?";
        }
        if (update.runtime_json)
        {
            sql += update.runtime_json->empty() ? ", runtime_json = NULL" : ", runtime_json = ?";
        }
        if (update.daily_token_budget)
            sql += *update.daily_token_budget == 0 ? ", daily_token_budget = NULL" : ", daily_token_budget = ?";
        sql += " WHERE endpoint_id = ?";

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int index = 1;
        if (update.label)
        {
            if (auto r = stmt->bind(index++, *update.label); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.base_url && !update.base_url->empty())
        {
            if (auto r = stmt->bind(index++, *update.base_url); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.default_model && !update.default_model->empty())
        {
            if (auto r = stmt->bind(index++, *update.default_model); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.system_prompt && !update.system_prompt->empty())
        {
            if (auto r = stmt->bind(index++, *update.system_prompt); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.extra_env && !update.extra_env->empty())
        {
            if (auto r = stmt->bind(index++, *update.extra_env); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.can_agent)
        {
            if (auto r = stmt->bind(index++, static_cast<std::int64_t>(*update.can_agent ? 1 : 0)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.can_raw)
        {
            if (auto r = stmt->bind(index++, static_cast<std::int64_t>(*update.can_raw ? 1 : 0)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.dimensions && *update.dimensions != 0)
        {
            if (auto r = stmt->bind(index++, *update.dimensions); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.allow_remote)
        {
            if (auto r = stmt->bind(index++, static_cast<std::int64_t>(*update.allow_remote ? 1 : 0)); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.server_kind)
        {
            if (auto r = stmt->bind(index++, *update.server_kind); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.context_tokens && *update.context_tokens != 0)
        {
            if (auto r = stmt->bind(index++, *update.context_tokens); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.runtime_json && !update.runtime_json->empty())
        {
            if (auto r = stmt->bind(index++, *update.runtime_json); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (update.daily_token_budget && *update.daily_token_budget != 0)
        {
            if (auto r = stmt->bind(index++, *update.daily_token_budget); !r)
                return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(index++, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        if (update.protocols)
        {
            for (const auto& protocol : *update.protocols)
            {
                if (!is_valid_endpoint_protocol(protocol))
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = kProtocolMessage});
                }
            }
            if (auto r = replace_protocols(db, endpoint_id, *update.protocols); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto c = transaction->commit(); !c)
        {
            return std::unexpected(c.error());
        }
        return true;
    }

    std::expected<bool, Error> delete_endpoint(Database& db, std::string_view endpoint_id)
    {
        auto exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", endpoint_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return false;
        }
        auto stmt = Statement::create(db, "DELETE FROM endpoint WHERE endpoint_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<bool, Error> record_probe_result(
        Database& db, std::string_view endpoint_id, bool ok, std::string_view message, const std::vector<std::string>& models,
        const std::optional<std::string>& detail_json)
    {
        if (detail_json && !detail_json->empty() && !nlohmann::json::accept(*detail_json))
        {
            return std::unexpected(Error{.code = 0, .message = "endpoint probe detail must be valid JSON"});
        }
        auto exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", endpoint_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return false;
        }

        std::optional<std::string> models_json;
        if (!models.empty())
        {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& model : models)
            {
                arr.push_back(model);
            }
            models_json = arr.dump();
        }

        std::string sql =
            "UPDATE endpoint SET last_probe_at = {NOW}, last_probe_ok = ?, last_probe_message = ?, "
            "last_probe_models = ?, updated_at = {NOW}";
        if (detail_json)
        {
            sql += ", last_probe_detail = ?";
        }
        sql += " WHERE endpoint_id = ?";
        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, static_cast<std::int64_t>(ok ? 1 : 0)); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 2, message); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = models_json ? stmt->bind(3, *models_json) : stmt->bind_null(3); !r)
        {
            return std::unexpected(r.error());
        }
        int next = 4;
        if (detail_json)
        {
            if (auto r = bind_text_or_null(*stmt, next++, *detail_json); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(next, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<bool, Error> record_probe_detail(Database& db, std::string_view endpoint_id, std::string_view detail_json)
    {
        if (!detail_json.empty() && nlohmann::json::accept(detail_json) == false)
        {
            return std::unexpected(Error{.code = 0, .message = "endpoint probe detail must be valid JSON"});
        }
        auto exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", endpoint_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return false;
        }
        auto stmt = Statement::create(
            db, "UPDATE endpoint SET last_probe_detail = ?, updated_at = {NOW} WHERE endpoint_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text_or_null(*stmt, 1, detail_json); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<bool, Error> set_endpoint_model_host(
        Database& db, std::string_view endpoint_id, std::string_view runner_id, std::string_view server_name)
    {
        if (runner_id.empty() != server_name.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a managed endpoint needs both a model host and a server name"});
        }
        if (server_name.size() > kMaxModelHostServerNameBytes)
        {
            return std::unexpected(Error{.code = 0,
                .message = "a model-host server name is at most " + std::to_string(kMaxModelHostServerNameBytes) + " bytes"});
        }
        auto exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", endpoint_id);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return false;
        }
        if (!runner_id.empty())
        {
            auto host = row_exists(db,
                "SELECT 1 FROM runner WHERE runner_id = ? AND kind = 'client' AND model_host = 1 AND revoked_at IS NULL", runner_id);
            if (!host)
            {
                return std::unexpected(host.error());
            }
            if (!*host)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "no active model host \"" + std::string(runner_id) + "\""});
            }
        }
        auto stmt = Statement::create(db,
            "UPDATE endpoint SET model_host_runner_id = ?, model_host_server = ?, updated_at = {NOW} WHERE endpoint_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_text_or_null(*stmt, 1, runner_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*stmt, 2, server_name); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::vector<RoleDefaultRow>, Error> list_role_defaults(Database& db, std::int64_t workspace_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT role, COALESCE(endpoint_id, ''), COALESCE(model, ''), COALESCE(effort, ''), "
            "COALESCE(permission_mode, ''), author_id, COALESCE(updated_at, '') FROM role_default "
            "WHERE workspace_id = ? ORDER BY role");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<RoleDefaultRow> out;
        while (true)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            RoleDefaultRow entry;
            entry.role = stmt->column_text(0);
            entry.endpoint_id = stmt->column_text(1);
            entry.model = stmt->column_text(2);
            entry.effort = stmt->column_text(3);
            entry.permission_mode = stmt->column_text(4);
            if (!stmt->column_is_null(5))
            {
                entry.author_id = stmt->column_int64(5);
            }
            entry.updated_at = stmt->column_text(6);
            out.push_back(std::move(entry));
        }
        return out;
    }

    std::expected<void, Error> set_role_default(
        Database& db, std::int64_t workspace_id, std::string_view role, const RoleDefaultDraft& draft,
        const EndpointProvenance& provenance)
    {
        if (role.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "a role default needs a role name"});
        }
        if (!draft.endpoint_id.empty())
        {
            auto endpoint = find_endpoint(db, draft.endpoint_id);
            if (!endpoint)
            {
                return std::unexpected(endpoint.error());
            }
            if (!endpoint->has_value())
            {
                return std::unexpected(Error{.code = 0, .message = "role_default: no endpoint \"" + draft.endpoint_id + "\""});
            }
        }

        auto upsert = Statement::create(
            db,
            "INSERT INTO role_default (workspace_id, role, endpoint_id, model, effort, permission_mode, author_id, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, {NOW}) "
            "ON CONFLICT(workspace_id, role) DO UPDATE SET "
            "endpoint_id = excluded.endpoint_id, model = excluded.model, effort = excluded.effort, "
            "permission_mode = excluded.permission_mode, author_id = excluded.author_id, updated_at = excluded.updated_at");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        if (auto r = upsert->bind(1, workspace_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->bind(2, role); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 3, draft.endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 4, draft.model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 5, draft.effort); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 6, draft.permission_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*upsert, 7, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<std::vector<EndpointPresetRow>, Error> list_endpoint_presets(Database& db, std::string_view endpoint_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT preset_id, endpoint_id, label, COALESCE(model, ''), COALESCE(effort, ''), "
            "COALESCE(permission_mode, ''), author_id, COALESCE(created_at, ''), COALESCE(updated_at, '') "
            "FROM endpoint_preset WHERE endpoint_id = ? ORDER BY label");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        std::vector<EndpointPresetRow> out;
        for (;;)
        {
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            if (!*row)
            {
                break;
            }
            EndpointPresetRow entry;
            entry.preset_id = stmt->column_text(0);
            entry.endpoint_id = stmt->column_text(1);
            entry.label = stmt->column_text(2);
            entry.model = stmt->column_text(3);
            entry.effort = stmt->column_text(4);
            entry.permission_mode = stmt->column_text(5);
            if (!stmt->column_is_null(6))
            {
                entry.author_id = stmt->column_int64(6);
            }
            entry.created_at = stmt->column_text(7);
            entry.updated_at = stmt->column_text(8);
            out.push_back(std::move(entry));
        }
        return out;
    }

    std::expected<std::string, Error> create_endpoint_preset(
        Database& db, std::string_view endpoint_id, const EndpointPresetDraft& draft, const EndpointProvenance& provenance)
    {
        if (draft.label.empty())
        {
            return std::unexpected(Error{.code = 0, .message = "an endpoint preset needs a label"});
        }
        auto endpoint_exists = row_exists(db, "SELECT 1 FROM endpoint WHERE endpoint_id = ?", endpoint_id);
        if (!endpoint_exists)
        {
            return std::unexpected(endpoint_exists.error());
        }
        if (!*endpoint_exists)
        {
            return std::unexpected(
                Error{.code = 0, .message = "create_endpoint_preset: no endpoint \"" + std::string(endpoint_id) + "\""});
        }

        auto dup = Statement::create(db, "SELECT 1 FROM endpoint_preset WHERE endpoint_id = ? AND label = ?");
        if (!dup)
        {
            return std::unexpected(dup.error());
        }
        if (auto r = dup->bind(1, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = dup->bind(2, draft.label); !r)
        {
            return std::unexpected(r.error());
        }
        auto dup_row = dup->step();
        if (!dup_row)
        {
            return std::unexpected(dup_row.error());
        }
        if (*dup_row)
        {
            return std::unexpected(Error{
                .code = 0, .message = "create_endpoint_preset: \"" + draft.label + "\" already exists on this endpoint"});
        }

        auto preset_id = generate_endpoint_id(db); // same {NEWID()} idiom, id shape is generic
        if (!preset_id)
        {
            return std::unexpected(preset_id.error());
        }

        auto insert = Statement::create(
            db,
            "INSERT INTO endpoint_preset (preset_id, endpoint_id, label, model, effort, permission_mode, author_id, "
            "created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, {NOW}, {NOW})");
        if (!insert)
        {
            return std::unexpected(insert.error());
        }
        if (auto r = insert->bind(1, *preset_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->bind(3, draft.label); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 4, draft.model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 5, draft.effort); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*insert, 6, draft.permission_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_int_or_null(*insert, 7, provenance.author_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = insert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return *preset_id;
    }

    std::expected<bool, Error> delete_endpoint_preset(Database& db, std::string_view preset_id, std::string_view endpoint_id)
    {
        auto exists = Statement::create(db, "SELECT 1 FROM endpoint_preset WHERE preset_id = ? AND endpoint_id = ?");
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (auto r = exists->bind(1, preset_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = exists->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        auto exists_row = exists->step();
        if (!exists_row)
        {
            return std::unexpected(exists_row.error());
        }
        if (!*exists_row)
        {
            return false;
        }

        auto del = Statement::create(db, "DELETE FROM endpoint_preset WHERE preset_id = ? AND endpoint_id = ?");
        if (!del)
        {
            return std::unexpected(del.error());
        }
        if (auto r = del->bind(1, preset_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->bind(2, endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = del->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return true;
    }

    std::expected<std::optional<PrincipalSessionDefaultRow>, Error> find_principal_session_default(
        Database& db, std::int64_t principal_id)
    {
        auto stmt = Statement::create(
            db,
            "SELECT COALESCE(endpoint_id, ''), COALESCE(credential_id, ''), COALESCE(model, ''), "
            "COALESCE(effort, ''), COALESCE(permission_mode, ''), COALESCE(updated_at, '') "
            "FROM principal_session_default WHERE principal_id = ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, principal_id); !r)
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
            return std::nullopt;
        }
        PrincipalSessionDefaultRow entry;
        entry.principal_id = principal_id;
        entry.endpoint_id = stmt->column_text(0);
        entry.credential_id = stmt->column_text(1);
        entry.model = stmt->column_text(2);
        entry.effort = stmt->column_text(3);
        entry.permission_mode = stmt->column_text(4);
        entry.updated_at = stmt->column_text(5);
        return entry;
    }

    std::expected<void, Error> set_principal_session_default(
        Database& db, std::int64_t principal_id, const PrincipalSessionDefaultDraft& draft)
    {
        if (!draft.endpoint_id.empty())
        {
            auto endpoint = find_endpoint(db, draft.endpoint_id);
            if (!endpoint)
            {
                return std::unexpected(endpoint.error());
            }
            if (!endpoint->has_value())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "principal_session_default: no endpoint \"" + draft.endpoint_id + "\""});
            }
        }
        if (!draft.credential_id.empty())
        {
            auto credential = find_credential(db, draft.credential_id);
            if (!credential)
            {
                return std::unexpected(credential.error());
            }
            if (!credential->has_value())
            {
                return std::unexpected(
                    Error{.code = 0, .message = "principal_session_default: no credential \"" + draft.credential_id + "\""});
            }
        }

        auto upsert = Statement::create(
            db,
            "INSERT INTO principal_session_default (principal_id, endpoint_id, credential_id, model, effort, "
            "permission_mode, updated_at) VALUES (?, ?, ?, ?, ?, ?, {NOW}) "
            "ON CONFLICT(principal_id) DO UPDATE SET "
            "endpoint_id = excluded.endpoint_id, credential_id = excluded.credential_id, model = excluded.model, "
            "effort = excluded.effort, permission_mode = excluded.permission_mode, updated_at = excluded.updated_at");
        if (!upsert)
        {
            return std::unexpected(upsert.error());
        }
        if (auto r = upsert->bind(1, principal_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 2, draft.endpoint_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 3, draft.credential_id); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 4, draft.model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 5, draft.effort); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = bind_text_or_null(*upsert, 6, draft.permission_mode); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = upsert->step(); !r)
        {
            return std::unexpected(r.error());
        }
        return {};
    }

    std::expected<ResolvedSessionDefault, Error> resolve_session_default(
        Database& db, std::int64_t workspace_id, std::int64_t principal_id)
    {
        auto personal = find_principal_session_default(db, principal_id);
        if (!personal)
        {
            return std::unexpected(personal.error());
        }

        auto workspace_roles = list_role_defaults(db, workspace_id);
        if (!workspace_roles)
        {
            return std::unexpected(workspace_roles.error());
        }
        RoleDefaultRow instance_default;
        for (auto& role : *workspace_roles)
        {
            if (role.role == "session_default")
            {
                instance_default = role;
                break;
            }
        }

        ResolvedSessionDefault resolved;
        resolved.endpoint_id = personal->has_value() && !(*personal)->endpoint_id.empty()
                                    ? (*personal)->endpoint_id
                                    : instance_default.endpoint_id;
        resolved.credential_id = personal->has_value() ? (*personal)->credential_id : std::string{};
        resolved.model = personal->has_value() && !(*personal)->model.empty() ? (*personal)->model : instance_default.model;
        resolved.effort =
            personal->has_value() && !(*personal)->effort.empty() ? (*personal)->effort : instance_default.effort;
        resolved.permission_mode = personal->has_value() && !(*personal)->permission_mode.empty()
                                        ? (*personal)->permission_mode
                                        : instance_default.permission_mode;
        return resolved;
    }
} // namespace kaarne::Storage
