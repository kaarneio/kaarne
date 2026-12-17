// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/RemoteVectorStore.hpp"

#include "kaarne/Embedding/Vectors.hpp"
#include "kaarne/Env.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/LogPath.hpp"
#include "kaarne/Net.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

// Same MSVC /W4 accommodation as every other httplib.h includer (HttpProvider.cpp).
#pragma warning(push)
#pragma warning(disable : 4127)
#include <httplib.h>
#pragma warning(pop)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <random>
#include <set>
#include <tuple>

// The design is in RemoteVectorStore.hpp;
// the operator's note is docs/vector-store-remote.md.
namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kModeKey = "instance.vector_store";
        constexpr std::string_view kUrlKey = "instance.vector_store.remote_url";
        constexpr std::string_view kKeyEnvKey = "instance.vector_store.remote_key_env";
        constexpr std::string_view kInstanceKey = "instance.vector_store.instance_key";

        constexpr std::string_view kOutboxTable = "kaarne_vector_outbox";
        constexpr std::string_view kTriggerInsert = "kaarne_vector_outbox_insert";
        constexpr std::string_view kTriggerUpdate = "kaarne_vector_outbox_update";
        constexpr std::string_view kTriggerDelete = "kaarne_vector_outbox_delete";
        constexpr std::string_view kSavepoint = "kaarne_vector_store_setting";

        constexpr std::size_t kMaxUrlLength = 512;
        constexpr std::size_t kMaxEnvNameLength = 128;
        constexpr std::size_t kMaxRemoteIdLength = 64;
        constexpr std::size_t kUpsertsPerRequest = 256;
        constexpr std::size_t kDeletesPerRequest = 1000;
        constexpr std::size_t kMaxErrorBodyChars = 300;

        [[nodiscard]] Error remote_error(std::string message, int code = 0)
        {
            return Error{.code = code, .message = "remote vector store: " + std::move(message)};
        }

        [[nodiscard]] std::expected<std::optional<std::string>, Error> read_meta(Database& db, std::string_view key)
        {
            auto stmt = Statement::create(db, "SELECT value FROM kaarne_meta WHERE key = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, key); !r)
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
            return std::optional<std::string>{stmt->column_text(0)};
        }

        [[nodiscard]] std::expected<void, Error> write_meta(Database& db, std::string_view key, std::string_view value)
        {
            auto stmt = Statement::create(
                db, "INSERT INTO kaarne_meta (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, key); !r)
            {
                return r;
            }
            if (auto r = stmt->bind(2, value); !r)
            {
                return r;
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return {};
        }

        [[nodiscard]] std::string lower(std::string_view s)
        {
            std::string out(s);
            for (auto& c : out)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return out;
        }

        // Parsed http(s)://host[:port][/]. No path, query, user info or fragment.
        struct ParsedUrl
        {
            bool https = false;
            std::string host;
        };

        [[nodiscard]] std::expected<ParsedUrl, std::string> parse_url(std::string_view url)
        {
            if (url.size() > kMaxUrlLength)
            {
                return std::unexpected("remote_url must be at most " + std::to_string(kMaxUrlLength) + " characters");
            }
            for (const char c : url)
            {
                if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f)
                {
                    return std::unexpected(std::string("remote_url must not contain spaces or control characters"));
                }
            }
            ParsedUrl parsed;
            std::string_view rest;
            const std::string scheme_lower = lower(url.substr(0, std::min<std::size_t>(url.size(), 8)));
            if (scheme_lower.starts_with("https://"))
            {
                parsed.https = true;
                rest = url.substr(8);
            }
            else if (scheme_lower.starts_with("http://"))
            {
                rest = url.substr(7);
            }
            else
            {
                return std::unexpected(std::string("remote_url must start with http:// or https://"));
            }
            if (rest.ends_with('/'))
            {
                rest.remove_suffix(1);
            }
            if (rest.empty())
            {
                return std::unexpected(std::string("remote_url has no host"));
            }
            for (const char c : rest)
            {
                const bool ok = std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '-' || c == ':' || c == '[' || c == ']';
                if (!ok)
                {
                    return std::unexpected(std::string("remote_url must be scheme://host[:port] with no path, query or user info"));
                }
            }
            parsed.host = extract_host_from_base_url(std::string(url));
            if (parsed.host.empty())
            {
                return std::unexpected(std::string("remote_url has no host"));
            }
            return parsed;
        }

        // Validation shared by the setter and the resolver.
        [[nodiscard]] std::optional<std::string> url_refusal(std::string_view url)
        {
            auto parsed = parse_url(url);
            if (!parsed)
            {
                return parsed.error();
            }
            if (!parsed->https && !is_loopback_address(lower(parsed->host)))
            {
                return std::string("remote_url over plain http must be a loopback address (127.0.0.1, localhost, ::1): the key and the vectors "
                                   "would cross the network unencrypted; use https");
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<std::string> key_env_refusal(std::string_view name)
        {
            if (name.empty() || name.size() > kMaxEnvNameLength)
            {
                return std::string("remote_key_env must be an environment variable NAME of 1 to ") + std::to_string(kMaxEnvNameLength) +
                       " characters";
            }
            for (std::size_t i = 0; i < name.size(); ++i)
            {
                const char c = name[i];
                const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
                const bool digit = c >= '0' && c <= '9';
                if (!(letter || (i > 0 && digit)))
                {
                    return std::string("remote_key_env must be an environment variable NAME ([A-Za-z_][A-Za-z0-9_]*), never the key itself");
                }
            }
            const std::string upper_name = [&] {
                std::string out(name);
                for (auto& c : out)
                {
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                }
                return out;
            }();
            if (upper_name.starts_with("KAARNE_"))
            {
                return std::string("remote_key_env must not name one of Kaarne's own variables (KAARNE_*): their values would be sent to "
                                   "the remote service");
            }
            return std::nullopt;
        }

        [[nodiscard]] bool tls_available()
        {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            return true;
#else
            return false;
#endif
        }

        // A unit of work on a write connection: a transaction, or a savepoint inside the caller's.
        template <typename Fn>
        [[nodiscard]] std::expected<void, Error> in_unit(Database& db, Fn&& fn)
        {
            if (db.in_transaction())
            {
                if (auto r = db.execute("SAVEPOINT " + std::string(kSavepoint)); !r)
                {
                    return r;
                }
                auto result = fn();
                if (!result)
                {
                    (void)db.execute("ROLLBACK TO " + std::string(kSavepoint));
                    (void)db.execute("RELEASE " + std::string(kSavepoint));
                    return result;
                }
                return db.execute("RELEASE " + std::string(kSavepoint));
            }
            auto transaction = Transaction::begin(db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }
            auto result = fn();
            if (!result)
            {
                return result;
            }
            return transaction->commit();
        }

        [[nodiscard]] std::string outbox_insert_values(std::string_view row)
        {
            const std::string r(row);
            return "INSERT INTO kaarne_vector_outbox (owner_kind, owner_id, representation, model, dim) VALUES (" + r + ".owner_kind, " + r +
                   ".owner_id, " + r + ".representation, " + r + ".model, " + r + ".dim);";
        }

        [[nodiscard]] std::expected<void, Error> build_outbox(Database& write_db)
        {
            std::string ddl =
                "CREATE TABLE IF NOT EXISTS kaarne_vector_outbox ("
                "seq INTEGER PRIMARY KEY AUTOINCREMENT, owner_kind TEXT NOT NULL, owner_id TEXT NOT NULL, "
                "representation TEXT NOT NULL, model TEXT NOT NULL, dim INTEGER NOT NULL);\n";
            ddl += "CREATE TRIGGER IF NOT EXISTS " + std::string(kTriggerInsert) + " AFTER INSERT ON embedding BEGIN " + outbox_insert_values("NEW") +
                   " END;\n";
            ddl += "CREATE TRIGGER IF NOT EXISTS " + std::string(kTriggerUpdate) + " AFTER UPDATE ON embedding BEGIN " + outbox_insert_values("OLD") +
                   " " + outbox_insert_values("NEW") + " END;\n";
            ddl += "CREATE TRIGGER IF NOT EXISTS " + std::string(kTriggerDelete) + " AFTER DELETE ON embedding BEGIN " + outbox_insert_values("OLD") +
                   " END;\n";
            // A fresh namespace family starts empty: every vector there is now is queued once.
            ddl += "DELETE FROM kaarne_vector_outbox;\n"
                   "INSERT INTO kaarne_vector_outbox (owner_kind, owner_id, representation, model, dim) "
                   "SELECT owner_kind, owner_id, representation, model, dim FROM embedding ORDER BY owner_kind, owner_id, representation, model;\n";
            return write_db.execute(ddl);
        }

        [[nodiscard]] std::expected<void, Error> drop_outbox(Database& write_db)
        {
            return write_db.execute("DROP TRIGGER IF EXISTS " + std::string(kTriggerInsert) + ";\nDROP TRIGGER IF EXISTS " + std::string(kTriggerUpdate) +
                                    ";\nDROP TRIGGER IF EXISTS " + std::string(kTriggerDelete) + ";\nDROP TABLE IF EXISTS kaarne_vector_outbox;\n");
        }

        [[nodiscard]] std::expected<bool, Error> outbox_table_exists(Database& db)
        {
            if (db.dialect() != Dialect::Sqlite)
            {
                return false;
            }
            auto stmt = Statement::create(db, "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, kOutboxTable); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row && stmt->column_int64(0) == 1;
        }

        // 16 hex digits naming this instance's namespaces. Unique, not secret.
        [[nodiscard]] std::string new_instance_key()
        {
            std::random_device device;
            const std::uint64_t value = (static_cast<std::uint64_t>(device()) << 32U) ^ static_cast<std::uint64_t>(device()) ^
                                        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
            constexpr char kHex[] = "0123456789abcdef";
            std::string out(16, '0');
            for (std::size_t i = 0; i < out.size(); ++i)
            {
                out[out.size() - 1 - i] = kHex[(value >> (4U * i)) & 0xFU];
            }
            return out;
        }

        [[nodiscard]] std::string slug(std::string_view s, std::size_t max_chars)
        {
            std::string out;
            for (const char c : s)
            {
                if (out.size() >= max_chars)
                {
                    break;
                }
                const auto u = static_cast<unsigned char>(c);
                out += (std::isalnum(u) != 0 || c == '-' || c == '_' || c == '.') ? static_cast<char>(std::tolower(u)) : '_';
            }
            return out.empty() ? std::string("_") : out;
        }

        [[nodiscard]] bool valid_remote_id(std::string_view id)
        {
            if (id.empty() || id.size() > kMaxRemoteIdLength)
            {
                return false;
            }
            return std::all_of(id.begin(), id.end(), [](char c) { return c > 0x20 && c < 0x7f; });
        }

        [[nodiscard]] bool rankable_query(std::span<const float> query)
        {
            bool nonzero = false;
            for (const float f : query)
            {
                if (!std::isfinite(f))
                {
                    return false;
                }
                nonzero = nonzero || f != 0.0F;
            }
            return nonzero;
        }

        [[nodiscard]] std::string redact(std::string text, std::string_view key)
        {
            if (!key.empty())
            {
                for (std::size_t at = text.find(key); at != std::string::npos; at = text.find(key, at))
                {
                    text.replace(at, key.size(), "<redacted>");
                    at += 10;
                }
            }
            if (text.size() > kMaxErrorBodyChars)
            {
                text.resize(kMaxErrorBodyChars);
                text += "...";
            }
            return text;
        }

        [[nodiscard]] std::expected<std::string, Error> read_key(std::string_view env_name)
        {
            const std::string name(env_name);
            auto value = kaarne::getenv_string(name.c_str());
            if (!value)
            {
                return std::unexpected(remote_error("the env var " + name + " (remote_key_env) is not set"));
            }
            if (value->empty())
            {
                return std::unexpected(remote_error("the env var " + name + " (remote_key_env) is empty"));
            }
            return *value;
        }

        [[nodiscard]] nlohmann::json vector_json(std::span<const float> v)
        {
            nlohmann::json out = nlohmann::json::array();
            for (const float f : v)
            {
                out.push_back(static_cast<double>(f));
            }
            return out;
        }

        // One request. The key is attached here and redacted from every error.
        [[nodiscard]] std::expected<httplib::Result, Error> send_request(
            const RemoteVectorConfig& config, std::string_view method, const std::string& path, const std::string& body, std::string& key_out)
        {
            auto key = read_key(config.key_env);
            if (!key)
            {
                return std::unexpected(key.error());
            }
            key_out = *key;
            try
            {
                httplib::Client client(config.base_url);
                client.set_connection_timeout(std::chrono::milliseconds(config.connect_timeout_ms));
                client.set_read_timeout(std::chrono::milliseconds(config.read_timeout_ms));
                client.set_write_timeout(std::chrono::milliseconds(config.read_timeout_ms));
                const httplib::Headers headers{{"Authorization", "Bearer " + *key}};
                httplib::Result result = method == "POST" ? client.Post(path, headers, body, "application/json") : client.Delete(path, headers);
                if (!result)
                {
                    return std::unexpected(
                        remote_error(redact("unreachable at " + config.base_url + " (" + httplib::to_string(result.error()) + ")", *key)));
                }
                return std::expected<httplib::Result, Error>(std::move(result));
            }
            catch (const std::exception& e)
            {
                return std::unexpected(remote_error(redact(std::string("request threw: ") + e.what(), *key)));
            }
        }

        [[nodiscard]] std::expected<std::vector<std::string>, Error> pending_owner_ids(
            Database& db, std::string_view owner_kind, std::string_view representation, std::string_view model)
        {
            auto exists = outbox_table_exists(db);
            if (!exists)
            {
                return std::unexpected(exists.error());
            }
            if (!*exists)
            {
                return std::vector<std::string>{};
            }
            auto stmt = Statement::create(
                db, "SELECT DISTINCT owner_id FROM kaarne_vector_outbox WHERE owner_kind = ? AND representation = ? AND model = ?");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, owner_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, model); !r)
            {
                return std::unexpected(r.error());
            }
            std::vector<std::string> ids;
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
                ids.push_back(stmt->column_text(0));
            }
            return ids;
        }
    } // namespace

    // ---- setting -----------------------------------------------------------------

    std::expected<VectorStoreSetting, Error> get_instance_vector_store(Database& db)
    {
        VectorStoreSetting setting;
        auto mode = read_meta(db, kModeKey);
        if (!mode)
        {
            return std::unexpected(mode.error());
        }
        if (*mode && (**mode == kVectorStorePgVector || **mode == kVectorStoreRemote))
        {
            setting.mode = **mode;
        }
        auto url = read_meta(db, kUrlKey);
        if (!url)
        {
            return std::unexpected(url.error());
        }
        setting.remote_url = url->value_or(std::string{});
        auto key_env = read_meta(db, kKeyEnvKey);
        if (!key_env)
        {
            return std::unexpected(key_env.error());
        }
        setting.remote_key_env = key_env->value_or(std::string{});
        return setting;
    }

    std::expected<VectorStoreSetting, Error> set_instance_vector_store(Database& write_db, const VectorStoreSettingUpdate& update)
    {
        auto current = get_instance_vector_store(write_db);
        if (!current)
        {
            return std::unexpected(current.error());
        }
        VectorStoreSetting next = *current;
        if (update.mode)
        {
            if (*update.mode != kVectorStoreMain && *update.mode != kVectorStorePgVector && *update.mode != kVectorStoreRemote)
            {
                return std::unexpected(Error{.code = 0, .message = "vector_store must be main, pgvector or remote, got \"" + *update.mode + "\""});
            }
            next.mode = *update.mode;
        }
        if (update.remote_url)
        {
            next.remote_url = *update.remote_url;
            if (!next.remote_url.empty())
            {
                if (auto refused = url_refusal(next.remote_url))
                {
                    return std::unexpected(Error{.code = 0, .message = *refused});
                }
            }
        }
        if (update.remote_key_env)
        {
            next.remote_key_env = *update.remote_key_env;
            if (!next.remote_key_env.empty())
            {
                if (auto refused = key_env_refusal(next.remote_key_env))
                {
                    return std::unexpected(Error{.code = 0, .message = *refused});
                }
            }
        }
        const bool to_remote = next.mode == kVectorStoreRemote;
        if (to_remote && (next.remote_url.empty() || next.remote_key_env.empty()))
        {
            return std::unexpected(Error{.code = 0, .message = "vector_store=remote needs both remote_url and remote_key_env"});
        }
        if (to_remote && write_db.dialect() != Dialect::Sqlite)
        {
            return std::unexpected(Error{.code = 0,
                .message = "vector_store=remote needs the SQLite storage backend in this release (its outbox is SQLite-only); this instance runs " +
                           std::string(dialect_name(write_db.dialect()))});
        }

        auto applied = in_unit(write_db, [&]() -> std::expected<void, Error> {
            if (auto r = write_meta(write_db, kModeKey, next.mode); !r)
            {
                return r;
            }
            if (auto r = write_meta(write_db, kUrlKey, next.remote_url); !r)
            {
                return r;
            }
            if (auto r = write_meta(write_db, kKeyEnvKey, next.remote_key_env); !r)
            {
                return r;
            }
            if (to_remote)
            {
                auto ready = remote_outbox_ready(write_db);
                if (!ready)
                {
                    return std::unexpected(ready.error());
                }
                const bool rebuild = current->mode != kVectorStoreRemote || current->remote_url != next.remote_url || !*ready;
                if (rebuild)
                {
                    if (auto r = write_meta(write_db, kInstanceKey, new_instance_key()); !r)
                    {
                        return r;
                    }
                    return build_outbox(write_db);
                }
                return {};
            }
            if (write_db.dialect() == Dialect::Sqlite)
            {
                return drop_outbox(write_db);
            }
            return {};
        });
        if (!applied)
        {
            return std::unexpected(applied.error());
        }
        return get_instance_vector_store(write_db);
    }

    RemoteVectorResolution resolve_remote_vector_store(Database& db)
    {
        RemoteVectorResolution out;
        auto setting = get_instance_vector_store(db);
        if (!setting)
        {
            out.reason = "the vector_store setting could not be read: " + setting.error().message;
            return out;
        }
        if (setting->mode != kVectorStoreRemote)
        {
            out.reason = "vector_store is " + setting->mode;
            return out;
        }
        out.requested = true;
        if (setting->remote_url.empty())
        {
            out.reason = "no remote_url is set";
            return out;
        }
        if (setting->remote_key_env.empty())
        {
            out.reason = "no remote_key_env is set";
            return out;
        }
        if (auto refused = url_refusal(setting->remote_url))
        {
            out.reason = *refused;
            return out;
        }
        if (auto refused = key_env_refusal(setting->remote_key_env))
        {
            out.reason = *refused;
            return out;
        }
        if (auto parsed = parse_url(setting->remote_url); parsed && parsed->https && !tls_available())
        {
            out.reason = "remote_url is https, and this build's HTTP client has no TLS support (cpp-httplib without OpenSSL); point remote_url at a "
                         "loopback http endpoint, e.g. a local TLS proxy";
            return out;
        }
        if (db.dialect() != Dialect::Sqlite)
        {
            out.reason = "the remote backend needs the SQLite storage backend in this release; this instance runs " + std::string(dialect_name(db.dialect()));
            return out;
        }
        if (auto key = read_key(setting->remote_key_env); !key)
        {
            out.reason = key.error().message;
            return out;
        }
        auto instance_key = read_meta(db, kInstanceKey);
        if (!instance_key || !*instance_key || (*instance_key)->empty())
        {
            out.reason = "no instance key is recorded (save vector_store=remote again)";
            return out;
        }
        auto ready = remote_outbox_ready(db);
        if (!ready || !*ready)
        {
            out.reason = ready ? "the outbox is not built (save vector_store=remote again)" : "the outbox could not be read: " + ready.error().message;
            return out;
        }
        out.config = RemoteVectorConfig{.base_url = setting->remote_url, .key_env = setting->remote_key_env, .instance_key = **instance_key};
        out.reason = "remote " + setting->remote_url + " (key from the env var " + setting->remote_key_env + "), namespaces kaarne-" + **instance_key +
                     "-*, candidates rescored on the main database";
        return out;
    }

    // ---- naming --------------------------------------------------------------------

    std::string remote_vector_namespace(
        std::string_view instance_key, std::string_view model, std::string_view owner_kind, std::string_view representation, std::size_t dim)
    {
        return "kaarne-" + slug(instance_key, 16) + "-" + slug(model, 40) + "-" + sha256_hex(model).substr(0, 8) + "-" + slug(owner_kind, 8) + "-" +
               slug(representation, 16) + "-d" + std::to_string(dim);
    }

    bool remote_vector_sendable(std::string_view owner_id, std::span<const float> vector)
    {
        return valid_remote_id(owner_id) && rankable_query(vector);
    }

    // ---- client --------------------------------------------------------------------

    RemoteVectorClient::RemoteVectorClient(RemoteVectorConfig config)
        : config_(std::move(config))
    {
    }

    std::expected<void, Error> RemoteVectorClient::write(
        std::string_view ns, std::span<const std::pair<std::string, std::vector<float>>> upserts, std::span<const std::string> deletes) const
    {
        if (upserts.empty() && deletes.empty())
        {
            return {};
        }
        nlohmann::json body{{"distance_metric", "cosine_distance"}};
        if (!upserts.empty())
        {
            nlohmann::json rows = nlohmann::json::array();
            for (const auto& [id, vector] : upserts)
            {
                rows.push_back(nlohmann::json{{"id", id}, {"vector", vector_json(vector)}});
            }
            body["upsert_rows"] = std::move(rows);
        }
        if (!deletes.empty())
        {
            body["deletes"] = nlohmann::json(std::vector<std::string>(deletes.begin(), deletes.end()));
        }
        std::string key;
        auto result = send_request(config_, "POST", "/v2/namespaces/" + std::string(ns), body.dump(), key);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        const auto& response = *result;
        if (response->status < 200 || response->status >= 300)
        {
            return std::unexpected(remote_error(
                redact("HTTP " + std::to_string(response->status) + " on write to " + std::string(ns) + ": " + response->body, key), response->status));
        }
        return {};
    }

    std::expected<std::vector<RemoteRow>, Error> RemoteVectorClient::query(std::string_view ns, std::span<const float> query, int top_k) const
    {
        const nlohmann::json body{{"rank_by", nlohmann::json::array({"vector", "ANN", vector_json(query)})}, {"top_k", std::max(top_k, 1)}};
        std::string key;
        auto result = send_request(config_, "POST", "/v2/namespaces/" + std::string(ns) + "/query", body.dump(), key);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        const auto& response = *result;
        if (response->status == 404)
        {
            return std::vector<RemoteRow>{};
        }
        if (response->status < 200 || response->status >= 300)
        {
            return std::unexpected(remote_error(
                redact("HTTP " + std::to_string(response->status) + " on query of " + std::string(ns) + ": " + response->body, key), response->status));
        }
        std::vector<RemoteRow> rows;
        try
        {
            const auto parsed = nlohmann::json::parse(response->body);
            if (!parsed.contains("rows") || !parsed["rows"].is_array())
            {
                return std::unexpected(remote_error("query answer of " + std::string(ns) + " has no rows array"));
            }
            for (const auto& row : parsed["rows"])
            {
                RemoteRow out;
                const auto& id = row.at("id");
                out.id = id.is_string() ? id.get<std::string>() : id.dump();
                out.dist = row.contains("$dist") && row["$dist"].is_number() ? row["$dist"].get<double>() : 0.0;
                rows.push_back(std::move(out));
            }
        }
        catch (const std::exception& e)
        {
            return std::unexpected(remote_error(redact(std::string("query answer of ") + std::string(ns) + " is not valid: " + e.what(), key)));
        }
        return rows;
    }

    // ---- outbox --------------------------------------------------------------------

    std::expected<bool, Error> remote_outbox_ready(Database& db)
    {
        if (db.dialect() != Dialect::Sqlite)
        {
            return false;
        }
        auto stmt = Statement::create(db, "SELECT COUNT(*) FROM sqlite_master WHERE (type = 'table' AND name = ?) OR (type = 'trigger' AND name IN (?, ?, ?))");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        int at = 1;
        for (const auto name : {kOutboxTable, kTriggerInsert, kTriggerUpdate, kTriggerDelete})
        {
            if (auto r = stmt->bind(at++, name); !r)
            {
                return std::unexpected(r.error());
            }
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row && stmt->column_int64(0) == 4;
    }

    std::expected<std::int64_t, Error> count_remote_outbox(Database& db)
    {
        auto exists = outbox_table_exists(db);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return 0;
        }
        auto stmt = Statement::create(db, "SELECT COUNT(*) FROM kaarne_vector_outbox");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return *row ? stmt->column_int64(0) : 0;
    }

    std::expected<RemoteOutboxBatch, Error> collect_remote_outbox(Database& db, std::string_view instance_key, int max_rows)
    {
        RemoteOutboxBatch batch;
        auto exists = outbox_table_exists(db);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists)
        {
            return batch;
        }
        auto stmt = Statement::create(
            db, "SELECT seq, owner_kind, owner_id, representation, model, dim FROM kaarne_vector_outbox ORDER BY seq LIMIT ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, static_cast<std::int64_t>(std::max(max_rows, 1))); !r)
        {
            return std::unexpected(r.error());
        }
        using KeyTuple = std::tuple<std::string, std::string, std::string, std::string>; // kind, id, representation, model
        std::map<KeyTuple, std::set<std::int64_t>> old_dims;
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
            batch.max_seq = std::max(batch.max_seq, stmt->column_int64(0));
            ++batch.outbox_rows;
            old_dims[KeyTuple{stmt->column_text(1), stmt->column_text(2), stmt->column_text(3), stmt->column_text(4)}].insert(stmt->column_int64(5));
        }

        auto current = Statement::create(db, "SELECT dim, vec FROM embedding WHERE owner_kind = ? AND owner_id = ? AND representation = ? AND model = ?");
        if (!current)
        {
            return std::unexpected(current.error());
        }
        for (const auto& [key, dims] : old_dims)
        {
            const auto& [kind, id, representation, model] = key;
            if (auto r = current->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = current->bind(1, kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = current->bind(2, id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = current->bind(3, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = current->bind(4, model); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = current->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            std::optional<std::int64_t> live_dim;
            if (*row)
            {
                live_dim = current->column_int64(0);
                auto vector = Embedding::blob_to_vector(current->column_blob(1));
                const std::string ns = remote_vector_namespace(instance_key, model, kind, representation, vector.size());
                if (remote_vector_sendable(id, vector))
                {
                    batch.upserts[ns].emplace_back(id, std::move(vector));
                }
                else
                {
                    ++batch.skipped;
                    if (valid_remote_id(id))
                    {
                        batch.deletes[ns].push_back(id); // it may have been sendable before
                    }
                }
            }
            if (!valid_remote_id(id))
            {
                continue;
            }
            for (const auto dim : dims)
            {
                if (live_dim && *live_dim == dim)
                {
                    continue;
                }
                batch.deletes[remote_vector_namespace(instance_key, model, kind, representation, static_cast<std::size_t>(dim))].push_back(id);
            }
        }
        return batch;
    }

    std::expected<void, Error> send_remote_outbox(const RemoteVectorClient& client, const RemoteOutboxBatch& batch)
    {
        std::set<std::string> namespaces;
        for (const auto& [ns, rows] : batch.upserts)
        {
            namespaces.insert(ns);
        }
        for (const auto& [ns, ids] : batch.deletes)
        {
            namespaces.insert(ns);
        }
        for (const auto& ns : namespaces)
        {
            const auto up = batch.upserts.find(ns);
            const auto del = batch.deletes.find(ns);
            const std::span<const std::pair<std::string, std::vector<float>>> upserts =
                up != batch.upserts.end() ? std::span<const std::pair<std::string, std::vector<float>>>(up->second)
                                          : std::span<const std::pair<std::string, std::vector<float>>>{};
            const std::span<const std::string> deletes = del != batch.deletes.end() ? std::span<const std::string>(del->second) : std::span<const std::string>{};
            for (std::size_t at = 0; at < deletes.size(); at += kDeletesPerRequest)
            {
                if (auto r = client.write(ns, {}, deletes.subspan(at, std::min(kDeletesPerRequest, deletes.size() - at))); !r)
                {
                    return r;
                }
            }
            for (std::size_t at = 0; at < upserts.size(); at += kUpsertsPerRequest)
            {
                if (auto r = client.write(ns, upserts.subspan(at, std::min(kUpsertsPerRequest, upserts.size() - at)), {}); !r)
                {
                    return r;
                }
            }
        }
        return {};
    }

    std::expected<std::int64_t, Error> ack_remote_outbox(Database& write_db, std::int64_t max_seq)
    {
        auto exists = outbox_table_exists(write_db);
        if (!exists)
        {
            return std::unexpected(exists.error());
        }
        if (!*exists || max_seq <= 0)
        {
            return 0;
        }
        auto stmt = Statement::create(write_db, "DELETE FROM kaarne_vector_outbox WHERE seq <= ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, max_seq); !r)
        {
            return std::unexpected(r.error());
        }
        auto row = stmt->step();
        if (!row)
        {
            return std::unexpected(row.error());
        }
        return static_cast<std::int64_t>(write_db.changes());
    }

    std::expected<RemoteSyncReport, Error> sync_remote_vectors_once(Database& db, const RemoteVectorClient& client, int max_rows)
    {
        RemoteSyncReport report;
        while (true)
        {
            auto batch = collect_remote_outbox(db, client.config().instance_key, max_rows);
            if (!batch)
            {
                return std::unexpected(batch.error());
            }
            if (batch->outbox_rows == 0)
            {
                return report;
            }
            if (auto sent = send_remote_outbox(client, *batch); !sent)
            {
                return std::unexpected(sent.error());
            }
            if (auto acked = ack_remote_outbox(db, batch->max_seq); !acked)
            {
                return std::unexpected(acked.error());
            }
            ++report.batches;
            report.outbox_rows += batch->outbox_rows;
            report.skipped += batch->skipped;
            for (const auto& [ns, rows] : batch->upserts)
            {
                report.upserted += static_cast<std::int64_t>(rows.size());
            }
            for (const auto& [ns, ids] : batch->deletes)
            {
                report.deleted += static_cast<std::int64_t>(ids.size());
            }
        }
    }

    void run_remote_vector_sync(std::stop_token stop_token, WriteQueue* write_queue, std::chrono::milliseconds idle)
    {
        const std::chrono::milliseconds kIdle = std::max(idle, std::chrono::milliseconds(1));
        constexpr auto kMaxBackoff = std::chrono::seconds(300);
        constexpr int kBatchRows = 256;
        std::chrono::milliseconds wait = kIdle;
        std::string last_logged;
        std::mutex mutex;
        std::condition_variable_any cv;

        const auto log_once = [&](const std::string& line) {
            if (line != last_logged)
            {
                kaarne::append_server_log_line(line);
                last_logged = line;
            }
        };

        while (!stop_token.stop_requested())
        {
            {
                std::unique_lock lock(mutex);
                (void)cv.wait_for(lock, stop_token, wait, [] { return false; });
            }
            if (stop_token.stop_requested())
            {
                break;
            }

            struct Step
            {
                RemoteVectorResolution resolution;
                RemoteOutboxBatch batch;
            };
            std::expected<Step, Error> step = std::unexpected(Error{});
            try
            {
                step = write_queue
                           ->submit([&](Database& db) -> std::expected<Step, Error> {
                               Step out;
                               out.resolution = resolve_remote_vector_store(db);
                               if (!out.resolution.config)
                               {
                                   return out;
                               }
                               auto batch = collect_remote_outbox(db, out.resolution.config->instance_key, kBatchRows);
                               if (!batch)
                               {
                                   return std::unexpected(batch.error());
                               }
                               out.batch = std::move(*batch);
                               return out;
                           })
                           .get();
            }
            catch (const std::exception& e)
            {
                step = std::unexpected(Error{.code = 0, .message = e.what()});
            }
            if (!step)
            {
                log_once("remote vector sync: collecting failed, retrying: " + step.error().message);
                wait = std::min<std::chrono::milliseconds>(wait * 2, kMaxBackoff);
                continue;
            }
            if (!step->resolution.config)
            {
                if (step->resolution.requested)
                {
                    log_once("remote vector sync: vector_store=remote but " + step->resolution.reason + "; search ranks on the main database");
                }
                wait = kIdle;
                continue;
            }
            if (step->batch.outbox_rows == 0)
            {
                wait = kIdle;
                continue;
            }

            const RemoteVectorClient client(*step->resolution.config);
            if (auto sent = send_remote_outbox(client, step->batch); !sent)
            {
                wait = std::min<std::chrono::milliseconds>(std::max<std::chrono::milliseconds>(wait * 2, kIdle), kMaxBackoff);
                log_once("remote vector sync: sending " + std::to_string(step->batch.outbox_rows) + " outbox row(s) failed, retrying with back-off: " +
                         sent.error().message);
                continue;
            }
            const std::int64_t max_seq = step->batch.max_seq;
            try
            {
                auto acked = write_queue->submit([max_seq](Database& db) { return ack_remote_outbox(db, max_seq); }).get();
                if (!acked)
                {
                    log_once("remote vector sync: clearing the sent outbox rows failed (they will be sent again): " + acked.error().message);
                }
            }
            catch (const std::exception& e)
            {
                log_once(std::string("remote vector sync: clearing the sent outbox rows threw: ") + e.what());
            }
            last_logged.clear();
            wait = step->batch.outbox_rows >= kBatchRows ? std::min(kIdle, std::chrono::milliseconds(50)) : kIdle;
        }
    }

    // ---- search --------------------------------------------------------------------

    std::shared_ptr<const RemotePrefetch> prefetch_remote_candidates(const RemoteVectorClient& client,
        std::string_view model,
        std::string_view representation,
        std::span<const float> query,
        std::span<const std::string_view> owner_kinds,
        int top_k)
    {
        auto prefetch = std::make_shared<RemotePrefetch>();
        prefetch->model = std::string(model);
        prefetch->representation = std::string(representation);
        prefetch->query.assign(query.begin(), query.end());
        prefetch->top_k = std::max(top_k, 1);
        if (!rankable_query(query))
        {
            return prefetch; // top_k answers such a query from main without asking
        }
        for (const auto kind : owner_kinds)
        {
            const std::string ns = remote_vector_namespace(client.config().instance_key, model, kind, representation, query.size());
            auto rows = client.query(ns, query, prefetch->top_k);
            if (!rows)
            {
                prefetch->failure = rows.error().message;
                break;
            }
            RemoteCandidates candidates;
            candidates.full_page = rows->size() >= static_cast<std::size_t>(prefetch->top_k);
            candidates.floor_cosine = rows->empty() ? 0.0 : 1.0 - rows->back().dist;
            for (auto& row : *rows)
            {
                candidates.ids.push_back(std::move(row.id));
            }
            prefetch->by_kind.emplace(std::string(kind), std::move(candidates));
        }
        return prefetch;
    }

    std::vector<std::string_view> remote_owner_kinds_for_scope(SearchScope scope)
    {
        switch (scope)
        {
        case SearchScope::Symbols:
            return {"symbol"};
        case SearchScope::Memories:
            return {"memory"};
        case SearchScope::Work:
            return {"plan", "task"};
        case SearchScope::All:
            return {"symbol", "memory", "plan", "task"};
        case SearchScope::Files:
            break;
        }
        return {};
    }

    RemoteVectorStore::RemoteVectorStore(RemoteVectorConfig config, RemoteVectorOptions options, std::shared_ptr<const RemotePrefetch> prefetch)
        : client_(std::move(config))
        , options_(options)
        , prefetch_(std::move(prefetch))
    {
    }

    std::string RemoteVectorStore::fallback_reason() const
    {
        const std::scoped_lock lock(mutex_);
        return fallback_reason_;
    }

    int RemoteVectorStore::remote_answers() const
    {
        const std::scoped_lock lock(mutex_);
        return remote_answers_;
    }

    void RemoteVectorStore::note_fallback(std::string reason) const
    {
        const std::scoped_lock lock(mutex_);
        fallback_reason_ = std::move(reason);
    }

    std::expected<int, Error> RemoteVectorStore::upsert(Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors)
    {
        return main_.upsert(write_db, keys, vectors); // the outbox trigger queues the rows
    }

    std::expected<std::int64_t, Error> RemoteVectorStore::remove_owner(Database& write_db, std::string_view owner_kind, std::string_view owner_id)
    {
        return main_.remove_owner(write_db, owner_kind, owner_id); // the outbox trigger queues the deletes
    }

    std::expected<std::int64_t, Error> RemoteVectorStore::purge_model(
        Database& write_db, const std::vector<std::string>& models, std::string_view keep_model, std::optional<std::int64_t> expected_count)
    {
        return main_.purge_model(write_db, models, keep_model, expected_count); // the outbox trigger queues the deletes
    }

    std::expected<RemoteCandidates, Error> RemoteVectorStore::candidates_for(
        std::string_view owner_kind, std::string_view representation, std::string_view model, std::span<const float> query, int fetch) const
    {
        if (prefetch_)
        {
            if (!prefetch_->failure.empty())
            {
                return std::unexpected(Error{.code = 0, .message = prefetch_->failure});
            }
            if (prefetch_->model != model || prefetch_->representation != representation ||
                !std::equal(prefetch_->query.begin(), prefetch_->query.end(), query.begin(), query.end()))
            {
                return std::unexpected(remote_error("the prefetched candidates were for another query"));
            }
            const auto found = prefetch_->by_kind.find(owner_kind);
            if (found == prefetch_->by_kind.end())
            {
                return std::unexpected(remote_error("no candidates were prefetched for " + std::string(owner_kind)));
            }
            return found->second;
        }
        if (!options_.network_in_top_k)
        {
            return std::unexpected(remote_error("no prefetched candidates, and this store sends no query itself"));
        }
        const std::string ns = remote_vector_namespace(client_.config().instance_key, model, owner_kind, representation, query.size());
        auto rows = client_.query(ns, query, fetch);
        if (!rows)
        {
            return std::unexpected(rows.error());
        }
        RemoteCandidates out;
        out.full_page = rows->size() >= static_cast<std::size_t>(fetch);
        out.floor_cosine = rows->empty() ? 0.0 : 1.0 - rows->back().dist;
        for (auto& row : *rows)
        {
            out.ids.push_back(std::move(row.id));
        }
        return out;
    }

    std::expected<std::vector<Vector::Hit>, Error> RemoteVectorStore::top_k(
        Database& db,
        std::string_view owner_kind,
        std::string_view representation,
        std::string_view model,
        std::span<const float> query,
        int k,
        std::span<const std::string> candidate_owner_ids,
        std::optional<std::int64_t> repo_id)
    {
        if (k <= 0)
        {
            return std::vector<Vector::Hit>{};
        }
        if (!candidate_owner_ids.empty() || !rankable_query(query))
        {
            return main_.top_k(db, owner_kind, representation, model, query, k, candidate_owner_ids, repo_id);
        }

        const int margin = std::max(options_.fetch_margin, 0);
        const int wanted = repo_id ? std::max(4 * k, k + margin) : k + margin;
        const int fetch = std::clamp(wanted, 1, std::max(options_.max_fetch, 1));
        auto remote = candidates_for(owner_kind, representation, model, query, fetch);
        if (!remote)
        {
            note_fallback(remote.error().message);
            return main_.top_k(db, owner_kind, representation, model, query, k, {}, repo_id);
        }

        std::set<std::string> unique(remote->ids.begin(), remote->ids.end());
        if (options_.merge_pending)
        {
            auto pending = pending_owner_ids(db, owner_kind, representation, model);
            if (!pending)
            {
                note_fallback("the outbox could not be read: " + pending.error().message);
                return main_.top_k(db, owner_kind, representation, model, query, k, {}, repo_id);
            }
            // The pump is still catching up (e.g. right after enabling remote): the
            // exact scan is cheaper than ranking that many candidates one statement
            // at a time, and is not a failure.
            if (pending->size() > kRemoteMaxPendingMerge)
            {
                return main_.top_k(db, owner_kind, representation, model, query, k, {}, repo_id);
            }
            unique.insert(pending->begin(), pending->end());
        }
        if (unique.empty())
        {
            return main_.top_k(db, owner_kind, representation, model, query, k, {}, repo_id);
        }

        // Sorted ids: one candidate statement after another reads them in one order.
        const std::vector<std::string> ids(unique.begin(), unique.end());
        auto scored = main_.top_k(db, owner_kind, representation, model, query, static_cast<int>(ids.size()), ids, repo_id);
        if (!scored)
        {
            return std::unexpected(scored.error());
        }
        const auto kk = static_cast<std::size_t>(k);
        bool settled = scored->size() >= kk && (*scored)[kk - 1].cosine > 0.0F;
        if (settled && remote->full_page)
        {
            settled = static_cast<double>((*scored)[kk - 1].cosine) > remote->floor_cosine + kRemoteFloorEpsilon;
        }
        // A tie is ordered by the main scan's row order, which only the main scan knows.
        for (std::size_t i = 0; settled && i + 1 < scored->size() && i < kk; ++i)
        {
            settled = (*scored)[i].cosine != (*scored)[i + 1].cosine;
        }
        if (!settled)
        {
            return main_.top_k(db, owner_kind, representation, model, query, k, {}, repo_id);
        }
        scored->resize(kk);
        {
            const std::scoped_lock lock(mutex_);
            ++remote_answers_;
        }
        return scored;
    }

    std::expected<Vector::PendingCounts, Error> RemoteVectorStore::count_pending(Database& db, std::string_view representation, std::string_view model)
    {
        return main_.count_pending(db, representation, model);
    }

    std::expected<EmbeddingChunk, Error> RemoteVectorStore::collect_pending(
        Database& db,
        EmbedOwnerFamily family,
        std::string_view representation,
        std::string_view model,
        int max_rows,
        std::string_view after_owner_kind,
        std::string_view after_owner_id)
    {
        return main_.collect_pending(db, family, representation, model, max_rows, after_owner_kind, after_owner_id);
    }

    std::expected<std::vector<Vector::ModelRows>, Error> RemoteVectorStore::list_models(Database& db)
    {
        return main_.list_models(db);
    }
} // namespace kaarne::Storage
