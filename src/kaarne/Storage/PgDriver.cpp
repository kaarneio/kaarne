// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PgDriver.hpp"

#include "kaarne/Platform/DynamicLibrary.hpp"
#include "kaarne/Storage/PgError.hpp"
#include "kaarne/Storage/PgSchema.hpp"
#include "kaarne/Utf8Path.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <mutex>
#include <optional>
#include <thread>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The OFFICIAL PostgreSQL headers (include directories of this one source file only, from
// KAARNE_PG_ROOT -- Cmake/Deps/Postgres.cmake). libpq is never linked: the table below is bound at
// runtime through Platform::DynamicLibrary.
#include <catalog/pg_type_d.h>
#include <libpq-fe.h>

// See PgDriver.hpp.
// Compiled ONLY when the libpq headers were found at configure time; otherwise
// PgDriverUnavailable.cpp provides the same functions (CMake source selection, no #ifdef).

namespace kaarne::Storage
{
    namespace
    {
        // The libpq entry points Kaarne calls, typed by the official header itself.
        struct LibPq
        {
            decltype(&PQconnectdbParams) connectdbParams = nullptr;
            decltype(&PQstatus) status = nullptr;
            decltype(&PQerrorMessage) errorMessage = nullptr;
            decltype(&PQfinish) finish = nullptr;
            decltype(&PQexec) exec = nullptr;
            decltype(&PQexecParams) execParams = nullptr;
            decltype(&PQresultStatus) resultStatus = nullptr;
            decltype(&PQresultErrorMessage) resultErrorMessage = nullptr;
            decltype(&PQresultErrorField) resultErrorField = nullptr;
            decltype(&PQclear) clear = nullptr;
            decltype(&PQntuples) ntuples = nullptr;
            decltype(&PQnfields) nfields = nullptr;
            decltype(&PQgetvalue) getvalue = nullptr;
            decltype(&PQgetlength) getlength = nullptr;
            decltype(&PQgetisnull) getisnull = nullptr;
            decltype(&PQftype) ftype = nullptr;
            decltype(&PQcmdTuples) cmdTuples = nullptr;
            decltype(&PQcmdStatus) cmdStatus = nullptr;
            decltype(&PQtransactionStatus) transactionStatus = nullptr;
            decltype(&PQunescapeBytea) unescapeBytea = nullptr;
            decltype(&PQfreemem) freemem = nullptr;
            decltype(&PQsetNoticeProcessor) setNoticeProcessor = nullptr;
            decltype(&PQserverVersion) serverVersion = nullptr;
            decltype(&PQlibVersion) libVersion = nullptr;
            std::string loaded_from; // client_library_key() of the library file the table came from
        };

        template <typename Fn>
        void bind_symbol(Platform::LibraryHandle h, Fn& slot, const char* name, std::string& missing)
        {
            void* p = Platform::library_symbol(h, name);
            if (p == nullptr)
            {
                missing += (missing.empty() ? "" : ", ") + std::string(name);
                return;
            }
            slot = reinterpret_cast<Fn>(p);
        }

        // The process-wide libpq. LIFETIME: the table is heap-allocated once
        // and deliberately never freed, and the library is never unloaded
        // (Platform/DynamicLibrary.hpp), so every PgConnection's `const LibPq&`
        // and every function pointer in it stay valid until the process exits,
        // static destructors included.
        std::mutex g_libpq_mutex;          // guards g_libpq only; never held across a libpq call
        const LibPq* g_libpq = nullptr;    // set once by the first successful load, never reset

        // Binds libpq from the first candidate of `client_root` that loads and
        // exports every entry point. Caller holds g_libpq_mutex.
        [[nodiscard]] std::expected<const LibPq*, std::string> load_libpq_locked(const std::filesystem::path& client_root)
        {
            const std::vector<std::filesystem::path> candidates = postgres_client_candidates(client_root);
            if (g_libpq != nullptr)
            {
                // The first load wins for the process (PgDriver.hpp, LIFETIME): nothing new is loaded here.
                if (std::string conflict = postgres_client_conflict(g_libpq->loaded_from, client_root); !conflict.empty())
                {
                    return std::unexpected(std::move(conflict));
                }
                return g_libpq;
            }
            std::string errors;
            for (const auto& path : candidates)
            {
                auto loaded = Platform::load_library(path, !client_root.empty());
                if (!loaded)
                {
                    errors += (errors.empty() ? "" : "; ") + loaded.error();
                    continue;
                }
                const Platform::LibraryHandle h = *loaded;
                auto api = std::make_unique<LibPq>();
                std::string missing;
                bind_symbol(h, api->connectdbParams, "PQconnectdbParams", missing);
                bind_symbol(h, api->status, "PQstatus", missing);
                bind_symbol(h, api->errorMessage, "PQerrorMessage", missing);
                bind_symbol(h, api->finish, "PQfinish", missing);
                bind_symbol(h, api->exec, "PQexec", missing);
                bind_symbol(h, api->execParams, "PQexecParams", missing);
                bind_symbol(h, api->resultStatus, "PQresultStatus", missing);
                bind_symbol(h, api->resultErrorMessage, "PQresultErrorMessage", missing);
                bind_symbol(h, api->resultErrorField, "PQresultErrorField", missing);
                bind_symbol(h, api->clear, "PQclear", missing);
                bind_symbol(h, api->ntuples, "PQntuples", missing);
                bind_symbol(h, api->nfields, "PQnfields", missing);
                bind_symbol(h, api->getvalue, "PQgetvalue", missing);
                bind_symbol(h, api->getlength, "PQgetlength", missing);
                bind_symbol(h, api->getisnull, "PQgetisnull", missing);
                bind_symbol(h, api->ftype, "PQftype", missing);
                bind_symbol(h, api->cmdTuples, "PQcmdTuples", missing);
                bind_symbol(h, api->cmdStatus, "PQcmdStatus", missing);
                bind_symbol(h, api->transactionStatus, "PQtransactionStatus", missing);
                bind_symbol(h, api->unescapeBytea, "PQunescapeBytea", missing);
                bind_symbol(h, api->freemem, "PQfreemem", missing);
                bind_symbol(h, api->setNoticeProcessor, "PQsetNoticeProcessor", missing);
                bind_symbol(h, api->serverVersion, "PQserverVersion", missing);
                bind_symbol(h, api->libVersion, "PQlibVersion", missing);
                if (!missing.empty())
                {
                    // The handle stays loaded (never unloaded, see above) but is never used.
                    errors += (errors.empty() ? "" : "; ") + utf8_string(path) + ": not a usable libpq (missing " + missing + ")";
                    continue;
                }
                api->loaded_from = client_library_key(path);
                g_libpq = api.release(); // intentionally leaked: process lifetime
                return g_libpq;
            }
            return std::unexpected("libpq could not be loaded (client root \"" + utf8_string(client_root) + "\"): " + errors);
        }

        [[nodiscard]] std::expected<const LibPq*, std::string> load_libpq(const std::filesystem::path& client_root)
        {
            const std::lock_guard lock(g_libpq_mutex);
            return load_libpq_locked(client_root);
        }

        void quiet_notices(void*, const char*)
        {
            // NOTICEs (e.g. "relation already exists, skipping") are not errors
            // and must not reach a test's stderr; warnings come back as results.
        }

        [[nodiscard]] std::string result_field(const LibPq& pq, const PGresult* res, int field)
        {
            const char* v = res != nullptr ? pq.resultErrorField(res, field) : nullptr;
            return v != nullptr ? std::string(v) : std::string();
        }

        [[nodiscard]] std::string trimmed(const char* text, std::string_view fallback)
        {
            std::string s = text != nullptr ? std::string(text) : std::string(fallback);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
            {
                s.pop_back();
            }
            return s;
        }

        // SQLSTATEs Kaarne names for failures the server never reported (class 08, connection exception).
        inline constexpr std::string_view kSqlstateConnectionFailure = "08006"; // a session lost mid-flight
        inline constexpr std::string_view kSqlstateCannotConnect = "08001";     // no session could be established

        // An Error for a failed result (or a dead connection when res is null). `fallback_sqlstate`
        // names the failure when the server sent no SQLSTATE (libpq's own client-side errors).
        [[nodiscard]] Error result_error(const LibPq& pq, PGconn* conn, const PGresult* res, std::string_view sql,
                                         std::string_view fallback_sqlstate = {})
        {
            std::string sqlstate = result_field(pq, res, PG_DIAG_SQLSTATE);
            if (sqlstate.empty())
            {
                sqlstate = std::string(fallback_sqlstate);
            }
            std::string primary = result_field(pq, res, PG_DIAG_MESSAGE_PRIMARY);
            if (primary.empty())
            {
                primary = trimmed(res != nullptr ? pq.resultErrorMessage(res) : (conn != nullptr ? pq.errorMessage(conn) : nullptr), "unknown error");
            }
            return Error{.code = Pg::error_code(sqlstate),
                         .message = Pg::error_message(sqlstate, primary, result_field(pq, res, PG_DIAG_MESSAGE_DETAIL),
                                                      result_field(pq, res, PG_DIAG_TABLE_NAME), result_field(pq, res, PG_DIAG_COLUMN_NAME),
                                                      result_field(pq, res, PG_DIAG_CONSTRAINT_NAME), sql)};
        }

        // One owned PGresult.
        class Result
        {
        public:
            Result() = default;
            Result(const LibPq* pq, PGresult* res) : pq_(pq), res_(res) {}
            ~Result()
            {
                reset();
            }
            Result(const Result&) = delete;
            Result& operator=(const Result&) = delete;
            Result(Result&& o) noexcept : pq_(o.pq_), res_(std::exchange(o.res_, nullptr)) {}
            Result& operator=(Result&& o) noexcept
            {
                if (this != &o)
                {
                    reset();
                    pq_ = o.pq_;
                    res_ = std::exchange(o.res_, nullptr);
                }
                return *this;
            }
            void reset()
            {
                if (res_ != nullptr && pq_ != nullptr)
                {
                    pq_->clear(res_);
                }
                res_ = nullptr;
            }
            [[nodiscard]] PGresult* get() const
            {
                return res_;
            }

        private:
            const LibPq* pq_ = nullptr;
            PGresult* res_ = nullptr;
        };

        [[nodiscard]] bool command_ok(const LibPq& pq, const PGresult* res)
        {
            if (res == nullptr)
            {
                return false;
            }
            const ExecStatusType st = pq.resultStatus(res);
            return st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK || st == PGRES_EMPTY_QUERY;
        }

        // ONE libpq connect, used by PgDriver::open and by PgConnection's bounded reconnect. The
        // target is a libpq conninfo (key=value or postgresql:// URI), expanded from dbname; the
        // session settings ride `options`: UTC (SQLite's 'now' is UTC), no NOTICE chatter, ISO dates.
        // `timeout_seconds` is libpq's connect_timeout (per address). Code 14 on failure, with
        // libpq's message (host/port/reason, never the password; the target itself is never echoed).
        [[nodiscard]] std::expected<PGconn*, Error> connect_pg(const LibPq& pq, const std::string& target, int timeout_seconds)
        {
            const std::string options = "-c TimeZone=UTC -c client_min_messages=warning -c DateStyle=ISO";
            const std::string timeout = std::to_string(timeout_seconds);
            const char* keywords[] = {"dbname", "options", "connect_timeout", "application_name", nullptr};
            const char* values[] = {target.c_str(), options.c_str(), timeout.c_str(), "kaarne", nullptr};
            PGconn* conn = pq.connectdbParams(keywords, values, 1);
            if (conn == nullptr)
            {
                return std::unexpected(Error{.code = Pg::kCodeCantOpen, .message = "postgres: out of memory allocating a connection"});
            }
            if (pq.status(conn) != CONNECTION_OK)
            {
                const std::string why = trimmed(pq.errorMessage(conn), "connection failed");
                pq.finish(conn);
                return std::unexpected(Error{.code = Pg::kCodeCantOpen, .message = "postgres " + std::string(kSqlstateCannotConnect) + ": could not connect: " + why});
            }
            pq.setNoticeProcessor(conn, &quiet_notices, nullptr);
            return conn;
        }

        [[nodiscard]] bool open_transaction_status(PGTransactionStatusType st)
        {
            return st == PQTRANS_INTRANS || st == PQTRANS_INERROR || st == PQTRANS_ACTIVE;
        }

        // ROLLBACK / ABORT (the whole transaction, not ROLLBACK TO).
        [[nodiscard]] bool is_whole_rollback(std::string_view sql)
        {
            while (!sql.empty() && (sql.front() == ' ' || sql.front() == '\t' || sql.front() == '\r' || sql.front() == '\n'))
            {
                sql.remove_prefix(1);
            }
            auto starts_with_word = [&](std::string_view word) {
                if (sql.size() < word.size())
                {
                    return false;
                }
                for (std::size_t i = 0; i < word.size(); ++i)
                {
                    if (std::tolower(static_cast<unsigned char>(sql[i])) != word[i])
                    {
                        return false;
                    }
                }
                return sql.size() == word.size() || !std::isalnum(static_cast<unsigned char>(sql[word.size()]));
            };
            return starts_with_word("rollback") || starts_with_word("abort");
        }

        [[nodiscard]] bool valid_schema_name(std::string_view schema)
        {
            return !schema.empty() && schema.size() <= 63 &&
                   std::all_of(schema.begin(), schema.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }) &&
                   !(schema.front() >= '0' && schema.front() <= '9');
        }

        // The transaction-control statements PgConnection
        // intercepts to give Postgres SQLite's SAVEPOINT semantics (see execute_one).
        enum class TxControl
        {
            None,
            Savepoint,  // SAVEPOINT name
            Release,    // RELEASE [SAVEPOINT] name
            RollbackTo, // ROLLBACK [TRANSACTION|WORK] TO [SAVEPOINT] name
            Boundary,   // BEGIN / START / COMMIT / END / ROLLBACK / ABORT (the whole transaction)
        };
        struct TxStatement
        {
            TxControl kind = TxControl::None;
            std::string name; // the savepoint, folded the way Postgres folds it (unquoted -> lower case)
        };

        [[nodiscard]] bool tx_separator(char c)
        {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ';';
        }

        [[nodiscard]] TxStatement classify_tx_statement(std::string_view sql)
        {
            // Words, lower-cased; a "quoted" identifier is kept verbatim behind a leading '"' marker.
            std::vector<std::string> words;
            std::size_t i = 0;
            while (i < sql.size())
            {
                if (tx_separator(sql[i]))
                {
                    ++i;
                    continue;
                }
                std::string word;
                if (sql[i] == '"')
                {
                    word += '"';
                    ++i;
                    while (i < sql.size())
                    {
                        if (sql[i] == '"' && i + 1 < sql.size() && sql[i + 1] == '"')
                        {
                            word += '"';
                            i += 2;
                            continue;
                        }
                        if (sql[i] == '"')
                        {
                            ++i;
                            break;
                        }
                        word += sql[i++];
                    }
                }
                else
                {
                    while (i < sql.size() && !tx_separator(sql[i]))
                    {
                        word += static_cast<char>(std::tolower(static_cast<unsigned char>(sql[i++])));
                    }
                }
                words.push_back(std::move(word));
                if (words.size() > 6)
                {
                    return {}; // no transaction-control statement is this long
                }
            }
            auto keyword = [&](std::size_t k, std::string_view kw) { return k < words.size() && !words[k].starts_with('"') && words[k] == kw; };
            auto name_at = [&](std::size_t k) { return words[k].starts_with('"') ? words[k].substr(1) : words[k]; };
            if (words.empty())
            {
                return {};
            }
            if (keyword(0, "savepoint"))
            {
                return words.size() == 2 ? TxStatement{TxControl::Savepoint, name_at(1)} : TxStatement{};
            }
            if (keyword(0, "release"))
            {
                const std::size_t k = keyword(1, "savepoint") ? 2 : 1;
                return k + 1 == words.size() ? TxStatement{TxControl::Release, name_at(k)} : TxStatement{};
            }
            if (keyword(0, "rollback") || keyword(0, "abort"))
            {
                std::size_t k = (keyword(1, "transaction") || keyword(1, "work")) ? 2 : 1;
                if (!keyword(k, "to"))
                {
                    return {TxControl::Boundary, {}};
                }
                ++k;
                if (keyword(k, "savepoint"))
                {
                    ++k;
                }
                return k + 1 == words.size() ? TxStatement{TxControl::RollbackTo, name_at(k)} : TxStatement{};
            }
            if (keyword(0, "begin") || keyword(0, "start") || keyword(0, "commit") || keyword(0, "end"))
            {
                return {TxControl::Boundary, {}};
            }
            return {};
        }

        class PgConnection;

        class PgStatement final : public StatementImpl
        {
        public:
            PgStatement(PgConnection& conn, const LibPq& pq, std::string original, Pg::RenderedSql rendered)
                : conn_(conn), pq_(pq), original_(std::move(original)), rendered_(std::move(rendered))
            {
                const auto n = static_cast<std::size_t>(std::max(0, rendered_.param_count));
                values_.resize(n);
                lengths_.resize(n, 0);
                formats_.resize(n, 0);
                types_.resize(n, 0);
            }

            std::expected<void, Error> bind_text(int index, std::string_view value) override
            {
                return set(index, std::string(value), 0, 0);
            }

            std::expected<void, Error> bind_int64(int index, std::int64_t value) override
            {
                return set(index, std::to_string(value), INT8OID, 0);
            }

            std::expected<void, Error> bind_double(int index, double value) override
            {
                char buf[64];
                const int n = std::snprintf(buf, sizeof(buf), "%.17g", value);
                return set(index, std::string(buf, static_cast<std::size_t>(std::max(0, n))), FLOAT8OID, 0);
            }

            std::expected<void, Error> bind_blob(int index, std::string_view bytes) override
            {
                return set(index, std::string(bytes), BYTEAOID, 1);
            }

            std::expected<void, Error> bind_null(int index) override
            {
                if (auto r = check_index(index); !r)
                {
                    return r;
                }
                const auto i = static_cast<std::size_t>(index - 1);
                values_[i].reset();
                types_[i] = 0;
                formats_[i] = 0;
                lengths_[i] = 0;
                return {};
            }

            std::expected<bool, Error> step() override;

            std::string column_text(int index) const override
            {
                if (column_is_null(index))
                {
                    return {};
                }
                const Oid type = pq_.ftype(result_.get(), index);
                const char* v = pq_.getvalue(result_.get(), row_, index);
                const int len = pq_.getlength(result_.get(), row_, index);
                if (type == BOOLOID)
                {
                    return (v != nullptr && v[0] == 't') ? "1" : "0";
                }
                if (type == BYTEAOID)
                {
                    return unescape(v);
                }
                return std::string(v, static_cast<std::size_t>(std::max(0, len)));
            }

            std::int64_t column_int64(int index) const override
            {
                if (column_is_null(index))
                {
                    return 0;
                }
                const char* v = pq_.getvalue(result_.get(), row_, index);
                if (pq_.ftype(result_.get(), index) == BOOLOID)
                {
                    return v[0] == 't' ? 1 : 0;
                }
                const std::string_view text(v);
                if (text.find_first_of(".eE") != std::string_view::npos)
                {
                    return static_cast<std::int64_t>(std::strtod(v, nullptr)); // numeric / float text, truncated like SQLite's CAST
                }
                return std::strtoll(v, nullptr, 10);
            }

            double column_double(int index) const override
            {
                if (column_is_null(index))
                {
                    return 0.0;
                }
                const char* v = pq_.getvalue(result_.get(), row_, index);
                if (pq_.ftype(result_.get(), index) == BOOLOID)
                {
                    return v[0] == 't' ? 1.0 : 0.0;
                }
                return std::strtod(v, nullptr);
            }

            std::string column_blob(int index) const override
            {
                return column_text(index);
            }

            bool column_is_null(int index) const override
            {
                if (result_.get() == nullptr || row_ < 0 || row_ >= rows_ || index < 0 || index >= columns_)
                {
                    return true;
                }
                return pq_.getisnull(result_.get(), row_, index) != 0;
            }

            std::expected<void, Error> reset() override
            {
                result_.reset();
                row_ = -1;
                rows_ = 0;
                columns_ = 0;
                executed_ = false;
                for (std::size_t i = 0; i < values_.size(); ++i)
                {
                    values_[i].reset();
                    types_[i] = 0;
                    formats_[i] = 0;
                    lengths_[i] = 0;
                }
                return {};
            }

        private:
            [[nodiscard]] std::expected<void, Error> check_index(int index) const
            {
                if (index < 1 || static_cast<std::size_t>(index) > values_.size())
                {
                    return std::unexpected(Error{.code = Pg::kCodeRange,
                                                 .message = "bind index " + std::to_string(index) + " out of range (statement has " +
                                                            std::to_string(values_.size()) + " parameters) [sql: " + Pg::sql_head(original_) + "]"});
                }
                return {};
            }

            [[nodiscard]] std::expected<void, Error> set(int index, std::string value, Oid type, int format)
            {
                if (auto r = check_index(index); !r)
                {
                    return r;
                }
                const auto i = static_cast<std::size_t>(index - 1);
                lengths_[i] = static_cast<int>(value.size());
                values_[i] = std::move(value);
                types_[i] = type;
                formats_[i] = format;
                return {};
            }

            [[nodiscard]] std::string unescape(const char* v) const
            {
                if (v == nullptr)
                {
                    return {};
                }
                std::size_t n = 0;
                unsigned char* bytes = pq_.unescapeBytea(reinterpret_cast<const unsigned char*>(v), &n);
                if (bytes == nullptr)
                {
                    return {};
                }
                std::string out(reinterpret_cast<const char*>(bytes), n);
                pq_.freemem(bytes);
                return out;
            }

            PgConnection& conn_;
            const LibPq& pq_;
            std::string original_;
            Pg::RenderedSql rendered_;
            std::vector<std::optional<std::string>> values_;
            std::vector<int> lengths_;
            std::vector<int> formats_;
            std::vector<Oid> types_;
            Result result_;
            int row_ = -1;
            int rows_ = 0;
            int columns_ = 0;
            bool executed_ = false;
        };

        class PgConnection final : public Connection
        {
        public:
            // `target`, `schema` and `role` are what open() was given: the bounded reconnect (see
            // PgDriver.hpp) connects to the same target and restores the same schema.
            PgConnection(const LibPq& pq, PGconn* conn, std::string target, std::string schema, ConnectionRole role)
                : pq_(pq), conn_(conn), target_(std::move(target)), schema_(std::move(schema)), role_(role)
            {
            }

            ~PgConnection() override
            {
                close_now();
            }

            PgConnection(const PgConnection&) = delete;
            PgConnection& operator=(const PgConnection&) = delete;

            Dialect dialect() const override
            {
                return Dialect::Postgres;
            }

            DriverFeatures features() const override
            {
                // fts: search_index() dispatches Postgres to PgSearchIndex.
                return DriverFeatures{.fts = true, .returning = true, .online_backup = false, .read_pool = true, .file_backed = false};
            }

            std::expected<std::unique_ptr<StatementImpl>, Error> prepare(std::string_view sql) override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (conn_ == nullptr)
                {
                    return std::unexpected(closed("prepare"));
                }
                auto rendered = Pg::render_cached(sql); // Memoised (render is pure, ~0.5 ms a statement)
                if (!rendered)
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres render: " + rendered.error()});
                }
                const std::size_t sent = static_cast<std::size_t>(std::max(0, rendered->param_count)) + rendered->null_probes.size();
                if (sent > static_cast<std::size_t>(PQ_QUERY_PARAM_MAX_LIMIT))
                {
                    return std::unexpected(Error{.code = Pg::kCodeRange, .message = "postgres: " + std::to_string(sent) +
                                                                                       " parameters exceed libpq's limit of 65535 [sql: " +
                                                                                       Pg::sql_head(sql) + "]"});
                }
                if (rendered->statements.empty())
                {
                    rendered->statements.push_back(std::string());
                }
                return std::make_unique<PgStatement>(*this, pq_, std::string(sql), std::move(*rendered));
            }

            std::expected<void, Error> execute(std::string_view sql) override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (conn_ == nullptr)
                {
                    return std::unexpected(closed("execute"));
                }
                auto rendered = Pg::render_cached(sql); // Memoised (render is pure, ~0.5 ms a statement)
                if (!rendered)
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres render: " + rendered.error()});
                }
                return run_rendered(*rendered);
            }

            // Runs an already-rendered statement list (no parameters), then adds
            // every foreign key whose referenced table exists by now.
            [[nodiscard]] std::expected<void, Error> run_rendered(const Pg::RenderedSql& rendered)
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                for (const std::string& statement : rendered.statements)
                {
                    if (auto r = execute_one(statement); !r)
                    {
                        return r;
                    }
                }
                for (const Pg::ForeignKey& fk : rendered.foreign_keys)
                {
                    pending_fks_.push_back(fk);
                }
                return add_ready_foreign_keys();
            }

            // A Postgres-native script (never rendered): PgSchema's kCompatibilityDdl, BEGIN/COMMIT, SET.
            [[nodiscard]] std::expected<void, Error> exec_native(std::string_view sql)
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (auto live = ensure_live("execute"); !live)
                {
                    return live;
                }
                const std::string text(sql);
                const PGTransactionStatusType before = pq_.transactionStatus(conn_);
                Result res(&pq_, pq_.exec(conn_, text.c_str()));
                if (!command_ok(pq_, res.get()))
                {
                    return std::unexpected(round_trip_error(before, res.get(), sql));
                }
                note_changes(res.get());
                return {};
            }

            // True when `sql` is a statement execute_one() handles itself (PgStatement::step
            // routes such a statement through run_rendered rather than run()).
            [[nodiscard]] static bool is_transaction_control(std::string_view sql)
            {
                return classify_tx_statement(sql).kind != TxControl::None;
            }

            // SQLITE'S SAVEPOINT SEMANTICS ON POSTGRES. SQLite lets a
            // SAVEPOINT stand alone: issued in autocommit mode it STARTS a transaction, and RELEASE of
            // that outermost savepoint COMMITS it (ROLLBACK TO keeps it open). Postgres refuses a
            // SAVEPOINT outside a transaction block (25P01). The stores rely on the SQLite rule (a
            // write scope that "nests inside a caller's own transaction or stands alone":
            // AgentProfileStore's ProfileWriteScope, RolePolicyStore's Savepoint), so the driver gives
            // it to them:
            //   SAVEPOINT n, no transaction open  -> BEGIN, then SAVEPOINT n: n is the outermost
            //                                        savepoint of an IMPLICIT transaction.
            //   SAVEPOINT n, inside a transaction -> as is (tracked when the transaction is implicit).
            //   RELEASE n                         -> as is; when it releases the implicit transaction's
            //                                        outermost savepoint, COMMIT (through commit():
            //                                        pending foreign keys, a COMMIT that reports
            //                                        ROLLBACK). A transaction begin() opened is never
            //                                        committed by a RELEASE.
            //   ROLLBACK TO n                     -> as is; the savepoint and the transaction stay open.
            //   BEGIN/COMMIT/END/ROLLBACK         -> as is; the implicit bookkeeping is dropped.
            // ONE DELIBERATE DIFFERENCE: a failing statement aborts a Postgres transaction (SQLite
            // keeps it), so when the RELEASE that would close the implicit transaction fails (or the
            // COMMIT after it does), the transaction is ROLLED BACK and the error reported. The write
            // scopes forget themselves on commit(); a connection left in an aborted transaction would
            // fail every later statement with 25P02.
            [[nodiscard]] std::expected<void, Error> execute_one(std::string_view sql)
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                const TxStatement tx = classify_tx_statement(sql);
                if (tx.kind == TxControl::None || conn_ == nullptr)
                {
                    return exec_native(sql);
                }
                if (tx.kind == TxControl::Boundary && is_whole_rollback(sql) && pq_.status(conn_) != CONNECTION_OK)
                {
                    return rollback(); // the session (and any transaction in it) is gone: nothing to roll back
                }
                if (lost_in_transaction_ && pq_.status(conn_) != CONNECTION_OK && (tx.kind == TxControl::Release || tx.kind == TxControl::RollbackTo))
                {
                    // Lost inside an IMPLICIT transaction (one a SAVEPOINT started -- the write scopes'
                    // "ROLLBACK TO n; RELEASE n;" / "RELEASE n;"): ROLLBACK TO one of its savepoints
                    // holds (that work is gone, as asked); RELEASE never commits, and releasing the
                    // outermost one ends the lost transaction -- the scope is over, so the next statement
                    // may reconnect. A savepoint this driver did not track stays refused below.
                    for (std::size_t k = implicit_savepoints_.size(); k > 0; --k)
                    {
                        if (implicit_savepoints_[k - 1] != tx.name)
                        {
                            continue;
                        }
                        if (tx.kind == TxControl::RollbackTo)
                        {
                            implicit_savepoints_.resize(k);
                            return {};
                        }
                        implicit_savepoints_.resize(k - 1);
                        if (implicit_savepoints_.empty())
                        {
                            lost_in_transaction_ = false;
                        }
                        return std::unexpected(Error{.code = Pg::kCodeCantOpen,
                                                     .message = "postgres " + std::string(kSqlstateConnectionFailure) + ": RELEASE " + tx.name +
                                                                ": the connection was lost inside this transaction, which ended with it uncommitted"});
                    }
                }
                if (auto live = ensure_live("execute"); !live)
                {
                    return live; // the status below must be the live session's, never PQTRANS_UNKNOWN
                }
                const bool idle = pq_.transactionStatus(conn_) == PQTRANS_IDLE;
                if (idle)
                {
                    implicit_savepoints_.clear(); // whatever ended the last transaction, nothing implicit is open now
                }
                switch (tx.kind)
                {
                case TxControl::Savepoint:
                {
                    if (idle)
                    {
                        if (auto r = exec_native("BEGIN"); !r)
                        {
                            return r;
                        }
                        if (auto r = exec_native(sql); !r)
                        {
                            abandon_transaction();
                            return r;
                        }
                        implicit_savepoints_.push_back(tx.name);
                        return {};
                    }
                    auto r = exec_native(sql);
                    if (r && !implicit_savepoints_.empty())
                    {
                        implicit_savepoints_.push_back(tx.name);
                    }
                    return r;
                }
                case TxControl::Release:
                case TxControl::RollbackTo:
                {
                    std::optional<std::size_t> depth; // the newest tracked savepoint of that name
                    for (std::size_t k = implicit_savepoints_.size(); k > 0; --k)
                    {
                        if (implicit_savepoints_[k - 1] == tx.name)
                        {
                            depth = k - 1;
                            break;
                        }
                    }
                    auto r = exec_native(sql);
                    if (tx.kind == TxControl::RollbackTo)
                    {
                        if (r && depth)
                        {
                            implicit_savepoints_.resize(*depth + 1);
                        }
                        return r;
                    }
                    if (!depth)
                    {
                        return r; // a savepoint of a begin() transaction (or none at all): Postgres's own answer
                    }
                    if (!r)
                    {
                        if (*depth == 0)
                        {
                            implicit_savepoints_.clear();
                            abandon_transaction();
                        }
                        return r;
                    }
                    implicit_savepoints_.resize(*depth);
                    if (!implicit_savepoints_.empty())
                    {
                        return {};
                    }
                    auto committed = commit();
                    if (!committed && conn_ != nullptr && pq_.transactionStatus(conn_) != PQTRANS_IDLE)
                    {
                        (void)rollback();
                    }
                    return committed;
                }
                case TxControl::Boundary:
                    implicit_savepoints_.clear();
                    return exec_native(sql);
                case TxControl::None:
                    break;
                }
                return exec_native(sql);
            }

            std::expected<void, Error> begin(TxMode) override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                // SQLite refuses a BEGIN inside an open transaction (begin()'s own or one a SAVEPOINT
                // started); Postgres only warns and carries on in the same one, so the later COMMIT
                // would end an outer scope's transaction underneath it. Same refusal as SQLite.
                if (auto live = ensure_live("begin"); !live)
                {
                    return live;
                }
                if (pq_.transactionStatus(conn_) != PQTRANS_IDLE)
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres: cannot start a transaction within a transaction"});
                }
                implicit_savepoints_.clear();
                return exec_native("BEGIN");
            }

            // See Driver.hpp. pg_advisory_xact_lock is per database, so the schema is part
            // of the key: two instances (or two test schemas) in one database do not wait for each other.
            // A hash collision only makes two unrelated names wait for each other. The session stays READ
            // COMMITTED on purpose: REPEATABLE READ would take its snapshot before this wait.
            std::expected<void, Error> lock_in_transaction(std::string_view name) override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (auto live = ensure_live("lock_in_transaction"); !live)
                {
                    return live;
                }
                if (pq_.transactionStatus(conn_) != PQTRANS_INTRANS)
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres: lock_in_transaction(" + std::string(name) + ") outside an open transaction"});
                }
                auto locked = exists("SELECT pg_advisory_xact_lock(hashtextextended(current_schema() || ':' || $1, 0))", name, {});
                if (!locked)
                {
                    return std::unexpected(locked.error());
                }
                return {};
            }

            std::expected<void, Error> commit() override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (!pending_fks_.empty())
                {
                    if (auto r = add_ready_foreign_keys(); !r)
                    {
                        return r;
                    }
                }
                if (!pending_fks_.empty())
                {
                    std::string names;
                    for (const auto& fk : pending_fks_)
                    {
                        names += (names.empty() ? "" : "; ") + fk.table + " -> " + fk.referenced_table;
                    }
                    return std::unexpected(
                        Error{.code = Pg::kCodeError, .message = "postgres: commit refused, foreign keys still waiting for their referenced tables: " + names});
                }
                if (auto live = ensure_live("commit"); !live)
                {
                    return live; // a transaction lost with its session is never reported committed
                }
                const PGTransactionStatusType before = pq_.transactionStatus(conn_);
                Result res(&pq_, pq_.exec(conn_, "COMMIT"));
                if (!command_ok(pq_, res.get()))
                {
                    return std::unexpected(round_trip_error(before, res.get(), "COMMIT"));
                }
                // COMMIT of a transaction an earlier statement aborted reports "ROLLBACK".
                const char* status = pq_.cmdStatus(res.get());
                if (status != nullptr && std::string_view(status) == "ROLLBACK")
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres: COMMIT rolled back -- an earlier statement in this transaction failed"});
                }
                implicit_savepoints_.clear();
                return {};
            }

            std::expected<void, Error> rollback() override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                pending_fks_.clear();
                implicit_savepoints_.clear();
                if (conn_ != nullptr && pq_.status(conn_) != CONNECTION_OK)
                {
                    // The server ended the session and its transaction with it: rolled back already.
                    // No reconnect here (a destructor path: Transaction's rollback must never wait).
                    lost_in_transaction_ = false;
                    return {};
                }
                return exec_native("ROLLBACK");
            }

            int changes() const override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                return changes_;
            }

            bool in_transaction() const override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (conn_ == nullptr)
                {
                    return false;
                }
                if (lost_in_transaction_)
                {
                    return true; // lost with its session, still to be ended by the caller's rollback
                }
                return open_transaction_status(pq_.transactionStatus(conn_));
            }

            bool is_transient(const Error& error) const override
            {
                return error.code == Pg::kCodeBusy;
            }

            const void* id() const override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                return conn_;
            }

            std::expected<void, Error> set_busy_timeout(int milliseconds) override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                // SQLite's busy timeout = how long to wait for a lock; Postgres's
                // lock_timeout is the same knob (55P03 when it expires -> kCodeBusy).
                const int ms = std::max(1, milliseconds);
                lock_timeout_ms_ = ms; // restored by a reconnect
                return exec_native("SET lock_timeout = " + std::to_string(ms));
            }

            void close_now() override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (conn_ != nullptr)
                {
                    pq_.finish(conn_);
                    conn_ = nullptr;
                }
            }

            // ensure_schema's first call: the SQLite catalog shapes the stores read
            // (kaarne_glob, sqlite_master, pragma_table_info -- PgSchema.hpp) exist
            // in this connection's schema before anything else runs.
            std::expected<void, Error> apply_session_settings() override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                auto present = exists("SELECT 1 FROM pg_proc p JOIN pg_namespace n ON n.oid = p.pronamespace "
                                      "WHERE n.nspname = current_schema() AND p.proname = $1",
                                      "pragma_table_info", {});
                if (!present)
                {
                    return std::unexpected(present.error());
                }
                if (*present)
                {
                    return {};
                }
                return exec_native(Pg::kCompatibilityDdl);
            }

            std::expected<bool, Error> table_exists(std::string_view table) override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                return exists("SELECT 1 FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
                              "WHERE n.nspname = current_schema() AND c.relname = $1 AND c.relkind IN ('r', 'p')",
                              table, {});
            }

            std::expected<bool, Error> column_exists(std::string_view table, std::string_view column) override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                return exists("SELECT 1 FROM pg_attribute a JOIN pg_class c ON c.oid = a.attrelid JOIN pg_namespace n ON n.oid = c.relnamespace "
                              "WHERE n.nspname = current_schema() AND c.relname = $1 AND a.attname = $2 AND a.attnum > 0 AND NOT a.attisdropped",
                              table, column);
            }

            // The engine's own facts for /api/status, read with NATIVE catalog SQL (never Pg::render:
            // these are Postgres texts, not the SQLite dialect the stores write). The probes:
            //   core      (fatal)     server_version, server_version_num, block_size, current_schema()
            //   settings  (non-fatal) wal_level, synchronous_commit, pg_is_in_recovery(), max_connections
            //   db size   (non-fatal) pg_database_size(current_database())
            //   activity  (non-fatal) pg_stat_database's row for this database
            //   footprint (fatal)     size_bytes = sum(pg_total_relation_size) over current_schema()'s
            //                         tables and materialized views
            // A non-fatal probe the server REFUSES (a privilege error) leaves its fields empty; a
            // lost or closed connection is still the call's error, never an empty field. Inside a
            // transaction each non-fatal probe runs under its own SAVEPOINT, so a refusal never
            // aborts the caller's transaction (Postgres aborts it on any failed statement).
            std::expected<StorageFacts, Error> storage_facts() override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (auto live = ensure_live("storage_facts"); !live)
                {
                    return std::unexpected(live.error());
                }

                auto core = native_row("SELECT current_setting('server_version'), current_setting('server_version_num'), "
                                       "current_setting('block_size'), current_schema()");
                if (!core)
                {
                    return std::unexpected(core.error());
                }
                PostgresStatus pg;
                {
                    const auto version_num = core->has_value() ? parse_int(core->value()[1]) : std::nullopt;
                    const auto block_size = core->has_value() ? parse_int(core->value()[2]) : std::nullopt;
                    if (!core->has_value() || !core->value()[0] || !version_num || !block_size || !core->value()[3])
                    {
                        return std::unexpected(Error{.code = Pg::kCodeError,
                                                     .message = "postgres storage_facts: the core probe (server_version, server_version_num, "
                                                                "block_size, current_schema) returned no row or an unreadable value"});
                    }
                    pg.server_version = *core->value()[0];
                    pg.server_version_num = static_cast<int>(*version_num);
                    pg.block_size = static_cast<int>(*block_size);
                    pg.schema = *core->value()[3];
                }

                auto settings = optional_probe("SELECT current_setting('wal_level'), current_setting('synchronous_commit'), "
                                               "pg_is_in_recovery(), current_setting('max_connections')");
                if (!settings)
                {
                    return std::unexpected(settings.error());
                }
                if (settings->has_value())
                {
                    const Row& row = settings->value();
                    pg.wal_level = row[0];
                    pg.synchronous_commit = row[1];
                    pg.in_recovery = parse_bool(row[2]);
                    if (auto n = parse_int(row[3]))
                    {
                        pg.max_connections = static_cast<int>(*n);
                    }
                }

                auto database_size = optional_probe("SELECT pg_database_size(current_database())");
                if (!database_size)
                {
                    return std::unexpected(database_size.error());
                }
                if (database_size->has_value())
                {
                    pg.database_size_bytes = parse_int(database_size->value()[0]);
                }

                auto activity = optional_probe("SELECT numbackends, xact_commit, xact_rollback, blks_hit, blks_read, deadlocks, "
                                               "to_char(stats_reset AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') "
                                               "FROM pg_stat_database WHERE datname = current_database()");
                if (!activity)
                {
                    return std::unexpected(activity.error());
                }
                if (activity->has_value())
                {
                    const Row& row = activity->value();
                    if (auto n = parse_int(row[0]))
                    {
                        pg.num_backends = static_cast<int>(*n);
                    }
                    pg.xact_commit = parse_int(row[1]);
                    pg.xact_rollback = parse_int(row[2]);
                    pg.blks_hit = parse_int(row[3]);
                    pg.blks_read = parse_int(row[4]);
                    pg.deadlocks = parse_int(row[5]);
                    pg.stats_reset = row[6];
                }

                auto footprint = native_row("SELECT COALESCE(SUM(pg_total_relation_size(c.oid)), 0)::int8 FROM pg_class c "
                                            "JOIN pg_namespace n ON n.oid = c.relnamespace "
                                            "WHERE n.nspname = current_schema() AND c.relkind IN ('r', 'm')");
                if (!footprint)
                {
                    return std::unexpected(footprint.error());
                }
                const auto size_bytes = footprint->has_value() ? parse_int(footprint->value()[0]) : std::nullopt;
                if (!size_bytes)
                {
                    return std::unexpected(Error{.code = Pg::kCodeError,
                                                 .message = "postgres storage_facts: the schema footprint probe returned no row or an unreadable value"});
                }

                StorageFacts facts;
                facts.size_bytes = *size_bytes;
                facts.server_version = pg.server_version;
                facts.postgres = std::move(pg);
                return facts;
            }

            // The storage check's
            // schema-independent read -- version, standby, and whether the configured schema exists.
            // storage_facts() cannot answer while current_schema() is NULL (storage.schema not created
            // yet, the search_path then names nothing); this one tolerates exactly that. Native catalog SQL,
            // one round trip; a closed or lost connection is the call's error.
            std::expected<ServerProbe, Error> server_probe() override
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (auto live = ensure_live("server_probe"); !live)
                {
                    return std::unexpected(live.error());
                }
                auto row = native_row("SELECT current_setting('server_version'), pg_is_in_recovery(), current_schema() IS NOT NULL");
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!row->has_value())
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres server_probe: the probe returned no row"});
                }
                const Row& values = row->value();
                const auto standby = parse_bool(values[1]);
                const auto schema = parse_bool(values[2]);
                if (!values[0] || !standby || !schema)
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres server_probe: the probe returned an unreadable value"});
                }
                ServerProbe probe;
                probe.server_version = *values[0];
                probe.in_recovery = *standby;
                probe.schema_exists = *schema;
                return probe;
            }

            // Executes one rendered statement with parameters (PgStatement::step).
            [[nodiscard]] std::expected<Result, Error> run(const std::string& sql, int nparams, const std::vector<Oid>& types,
                                                           const std::vector<const char*>& values, const std::vector<int>& lengths,
                                                           const std::vector<int>& formats)
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (auto live = ensure_live("step"); !live)
                {
                    return std::unexpected(live.error());
                }
                const PGTransactionStatusType before = pq_.transactionStatus(conn_);
                Result res(&pq_, pq_.execParams(conn_, sql.c_str(), nparams, nparams > 0 ? types.data() : nullptr, nparams > 0 ? values.data() : nullptr,
                                                nparams > 0 ? lengths.data() : nullptr, nparams > 0 ? formats.data() : nullptr, 0));
                if (!command_ok(pq_, res.get()))
                {
                    return std::unexpected(round_trip_error(before, res.get(), sql));
                }
                note_changes(res.get());
                return res;
            }

            // A Writer creates its schema; every role then resolves names through it only.
            [[nodiscard]] std::expected<void, Error> ensure_schema_and_path(const std::string& schema, ConnectionRole role)
            {
                const std::lock_guard<std::recursive_mutex> lock(mu_); // one libpq round trip at a time (see mu_)
                if (schema.empty())
                {
                    return {};
                }
                if (role == ConnectionRole::Writer)
                {
                    if (auto r = exec_native("CREATE SCHEMA IF NOT EXISTS " + schema); !r)
                    {
                        return r;
                    }
                }
                return exec_native("SET search_path TO " + schema);
            }

        private:
            [[nodiscard]] Error closed(std::string_view what) const
            {
                return Error{.code = Pg::kCodeMisuse, .message = "postgres " + std::string(what) + ": the connection is closed"};
            }

            // The driver's own ROLLBACK after a failed step of a transaction it manages (execute_one):
            // on a lost session there is nothing left to roll back, and the lost state must not
            // outlive the transaction the caller already saw fail.
            void abandon_transaction()
            {
                if (conn_ != nullptr && pq_.status(conn_) != CONNECTION_OK)
                {
                    implicit_savepoints_.clear();
                    lost_in_transaction_ = false;
                    return;
                }
                (void)exec_native("ROLLBACK");
            }

            // Before every round trip (see PgDriver.hpp, A LOST CONNECTION): a closed connection is
            // refused (close_now() is never undone), a live one passes, a lost one is reconnected
            // within the bound -- unless it was lost inside a transaction.
            [[nodiscard]] std::expected<void, Error> ensure_live(std::string_view what)
            {
                if (conn_ == nullptr)
                {
                    return std::unexpected(closed(what));
                }
                if (pq_.status(conn_) == CONNECTION_OK)
                {
                    return {};
                }
                if (lost_in_transaction_)
                {
                    return std::unexpected(Error{.code = Pg::kCodeCantOpen,
                                                 .message = "postgres " + std::string(kSqlstateConnectionFailure) + ": " + std::string(what) +
                                                            ": the connection was lost inside a transaction, which ended with it; roll back before "
                                                            "the next statement"});
                }
                if (reconnecting_)
                {
                    // Lost again while reconnect() restores the session: that reconnect reports it; never nested.
                    return std::unexpected(Error{.code = Pg::kCodeCantOpen, .message = "postgres " + std::string(kSqlstateConnectionFailure) + ": " + std::string(what) +
                                                            ": connection lost again while reconnecting"});
                }
                return reconnect(what);
            }

            // The error of a failed round trip. When it left the connection gone, it is classified
            // (code 14, "connection lost") and, when a transaction was open, remembered: the next
            // statement must not reconnect into autocommit.
            [[nodiscard]] Error round_trip_error(PGTransactionStatusType before, const PGresult* res, std::string_view sql)
            {
                const bool lost = conn_ != nullptr && pq_.status(conn_) != CONNECTION_OK;
                Error error = result_error(pq_, conn_, res, sql, lost ? kSqlstateConnectionFailure : std::string_view());
                if (lost)
                {
                    if (open_transaction_status(before))
                    {
                        lost_in_transaction_ = true;
                    }
                    error.code = Pg::kCodeCantOpen;
                    error.message = "connection lost: " + error.message;
                }
                return error;
            }

            // The bounded reconnect (PgDriver.hpp): at most kPgReconnectMaxAttempts attempts within
            // kPgReconnectDeadline, none after a refused one. Runs under mu_ like any round trip
            // (bounded by the deadline, as a round trip is by connect_timeout/lock_timeout).
            [[nodiscard]] std::expected<void, Error> reconnect(std::string_view what)
            {
                reconnecting_ = true;
                struct Clear
                {
                    bool& flag;
                    ~Clear() { flag = false; }
                } clear{reconnecting_};
                const auto t0 = std::chrono::steady_clock::now();
                auto elapsed = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0); };
                int attempts = 0;
                bool refused = false;
                std::string last;
                PgReconnectStep step = PgReconnectStep::attempt;
                while ((step = pg_reconnect_next(attempts, elapsed(), refused)) == PgReconnectStep::attempt)
                {
                    if (attempts > 0)
                    {
                        std::this_thread::sleep_for(kPgReconnectBackoff * attempts);
                    }
                    ++attempts;
                    auto fresh = connect_pg(pq_, target_, pg_reconnect_timeout_seconds(kPgReconnectDeadline - elapsed()));
                    if (!fresh)
                    {
                        last = fresh.error().message;
                        refused = pg_connect_refused(last);
                        continue;
                    }
                    pq_.finish(conn_);
                    conn_ = *fresh;
                    implicit_savepoints_.clear();
                    if (auto r = ensure_schema_and_path(schema_, role_); !r)
                    {
                        return r;
                    }
                    if (lock_timeout_ms_)
                    {
                        if (auto r = exec_native("SET lock_timeout = " + std::to_string(*lock_timeout_ms_)); !r)
                        {
                            return r;
                        }
                    }
                    return {};
                }
                const char* why = step == PgReconnectStep::give_up_refused    ? "refused: the server is not running"
                                  : step == PgReconnectStep::give_up_attempts ? "attempt limit"
                                                                              : "deadline";
                return std::unexpected(Error{.code = Pg::kCodeCantOpen,
                                             .message = "postgres " + std::string(kSqlstateConnectionFailure) + ": " + std::string(what) +
                                                        ": connection lost; reconnect gave up after " +
                                                        std::to_string(attempts) + " attempt(s) in " + std::to_string(elapsed().count()) + " ms (" +
                                                        why + "): " + last});
            }

            void note_changes(PGresult* res)
            {
                const char* status = pq_.cmdStatus(res);
                const std::string_view s = status != nullptr ? std::string_view(status) : std::string_view();
                if (s.starts_with("INSERT") || s.starts_with("UPDATE") || s.starts_with("DELETE") || s.starts_with("MERGE"))
                {
                    const char* n = pq_.cmdTuples(res);
                    changes_ = n != nullptr && n[0] != '\0' ? std::atoi(n) : 0;
                }
            }

            // storage_facts' row reader: the first row of a native, parameterless query, each
            // column's text (libpq text format) or nullopt for NULL; an empty optional = no row.
            using Row = std::vector<std::optional<std::string>>;
            [[nodiscard]] std::expected<std::optional<Row>, Error> native_row(const char* sql)
            {
                auto res = run(sql, 0, {}, {}, {}, {});
                if (!res)
                {
                    return std::unexpected(res.error());
                }
                if (pq_.ntuples(res->get()) < 1)
                {
                    return std::optional<Row>{};
                }
                const int columns = pq_.nfields(res->get());
                Row row;
                row.reserve(static_cast<std::size_t>(std::max(0, columns)));
                for (int c = 0; c < columns; ++c)
                {
                    if (pq_.getisnull(res->get(), 0, c) != 0)
                    {
                        row.emplace_back(std::nullopt);
                        continue;
                    }
                    const char* v = pq_.getvalue(res->get(), 0, c);
                    const int len = pq_.getlength(res->get(), 0, c);
                    row.emplace_back(std::string(v, static_cast<std::size_t>(std::max(0, len))));
                }
                return std::optional<Row>(std::move(row));
            }

            // A non-fatal storage_facts probe (see there): the row, or an empty optional when the
            // server refused the statement. A lost/closed connection stays an error.
            [[nodiscard]] std::expected<std::optional<Row>, Error> optional_probe(const char* sql)
            {
                const bool in_transaction = pq_.transactionStatus(conn_) == PQTRANS_INTRANS;
                if (in_transaction)
                {
                    if (auto r = exec_native("SAVEPOINT kaarne_storage_facts"); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                auto row = native_row(sql);
                if (row)
                {
                    if (in_transaction)
                    {
                        if (auto r = exec_native("RELEASE SAVEPOINT kaarne_storage_facts"); !r)
                        {
                            return std::unexpected(r.error());
                        }
                    }
                    return row;
                }
                if (row.error().code == Pg::kCodeCantOpen || row.error().code == Pg::kCodeMisuse)
                {
                    return std::unexpected(row.error());
                }
                if (in_transaction)
                {
                    if (auto r = exec_native("ROLLBACK TO SAVEPOINT kaarne_storage_facts"); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    if (auto r = exec_native("RELEASE SAVEPOINT kaarne_storage_facts"); !r)
                    {
                        return std::unexpected(r.error());
                    }
                }
                return std::optional<Row>{};
            }

            // Whole-text integer parse; nullopt for NULL or anything that is not exactly an integer.
            [[nodiscard]] static std::optional<std::int64_t> parse_int(const std::optional<std::string>& text)
            {
                if (!text || text->empty())
                {
                    return std::nullopt;
                }
                std::int64_t value = 0;
                const char* begin = text->data();
                const char* end = begin + text->size();
                const auto [ptr, ec] = std::from_chars(begin, end, value);
                if (ec != std::errc() || ptr != end)
                {
                    return std::nullopt;
                }
                return value;
            }

            // libpq's text form of a boolean: "t" / "f".
            [[nodiscard]] static std::optional<bool> parse_bool(const std::optional<std::string>& text)
            {
                if (text && *text == "t")
                {
                    return true;
                }
                if (text && *text == "f")
                {
                    return false;
                }
                return std::nullopt;
            }

            [[nodiscard]] std::expected<bool, Error> exists(const char* sql, std::string_view a, std::string_view b)
            {
                const std::string sa(a);
                const std::string sb(b);
                const int n = b.empty() ? 1 : 2;
                const std::vector<Oid> types(2, 0);
                const std::vector<const char*> values{sa.c_str(), sb.c_str()};
                const std::vector<int> lengths{static_cast<int>(sa.size()), static_cast<int>(sb.size())};
                const std::vector<int> formats(2, 0);
                auto res = run(sql, n, types, values, lengths, formats);
                if (!res)
                {
                    return std::unexpected(res.error());
                }
                return pq_.ntuples(res->get()) > 0;
            }

            // Adds every pending foreign key whose referenced table exists now.
            [[nodiscard]] std::expected<void, Error> add_ready_foreign_keys()
            {
                std::vector<Pg::ForeignKey> still;
                for (const Pg::ForeignKey& fk : pending_fks_)
                {
                    auto ready = fk.referenced_table == fk.table ? std::expected<bool, Error>(true) : table_exists(fk.referenced_table);
                    if (!ready)
                    {
                        return std::unexpected(ready.error());
                    }
                    if (!*ready)
                    {
                        still.push_back(fk);
                        continue;
                    }
                    if (auto r = exec_native(Pg::foreign_key_ddl(fk)); !r)
                    {
                        return r;
                    }
                }
                pending_fks_ = std::move(still);
                return {};
            }

            const LibPq& pq_;
            PGconn* conn_ = nullptr;
            // What a reconnect needs (see PgDriver.hpp): open()'s target, schema and role, the
            // lock_timeout set_busy_timeout() last set, and whether the connection was lost while a
            // transaction was open (then nothing reconnects until the caller rolls back).
            std::string target_;
            std::string schema_;
            ConnectionRole role_ = ConnectionRole::Writer;
            std::optional<int> lock_timeout_ms_;
            bool lost_in_transaction_ = false;
            bool reconnecting_ = false; // reconnect() is restoring the session: no nested reconnect
            int changes_ = 0;
            std::vector<Pg::ForeignKey> pending_fks_;
            // The savepoints of a transaction a SAVEPOINT started, outermost first; empty when no
            // transaction is open or begin() opened it. See execute_one.
            std::vector<std::string> implicit_savepoints_;
            // SQLITE'S SERIALIZED CONNECTION ON POSTGRES. Kaarne shares one
            // Database between threads (the WriteQueue's writer job and an HTTP handler can be on the
            // same Database at once, e.g. touch_device_token beside find_channel). SQLite (THREADSAFE=1, the
            // serialized mode) holds the connection's mutex across every call; a PGconn must never be
            // used by two threads at once, and when it was, both sat in PQgetResult forever while the
            // server idled in ClientRead. Every operation on conn_ and the bookkeeping beside it
            // (implicit_savepoints_, pending_fks_, changes_) holds this lock. Recursive: execute_one
            // reaches commit()/rollback(), commit() reaches table_exists(). A LEAF lock: nothing runs
            // under it but libpq (the notice processor is a no-op), so it closes no cycle with a
            // caller's mutex; a server-side lock wait under it is bounded by lock_timeout, as SQLite's
            // busy wait under its mutex is bounded by busy_timeout.
            mutable std::recursive_mutex mu_;
        };

        std::expected<bool, Error> PgStatement::step()
        {
            if (!executed_)
            {
                executed_ = true;
                // A DDL script (several statements or lifted foreign keys) has no
                // parameters and no rows: the connection's own script path.
                if (rendered_.statements.size() != 1 || !rendered_.foreign_keys.empty() ||
                    PgConnection::is_transaction_control(rendered_.statements.front()))
                {
                    if (rendered_.param_count > 0)
                    {
                        return std::unexpected(
                            Error{.code = Pg::kCodeError, .message = "postgres: a multi-statement text cannot take parameters [sql: " + Pg::sql_head(original_) + "]"});
                    }
                    if (auto r = conn_.run_rendered(rendered_); !r)
                    {
                        return std::unexpected(r.error());
                    }
                    return false;
                }
                const std::size_t bound = values_.size();
                const std::size_t total = bound + rendered_.null_probes.size();
                std::vector<const char*> values(total, nullptr);
                for (std::size_t i = 0; i < bound; ++i)
                {
                    values[i] = values_[i] ? values_[i]->c_str() : nullptr;
                }
                // A parameter number the statement never names (a fixed ?N numbering with a filter
                // left out) has no context to infer a type from: declare it text (42P18 otherwise).
                std::vector<Oid> types = types_;
                for (const int n : rendered_.unused_params)
                {
                    if (n >= 1 && static_cast<std::size_t>(n) <= types.size() && types[static_cast<std::size_t>(n - 1)] == 0)
                    {
                        types[static_cast<std::size_t>(n - 1)] = TEXTOID;
                    }
                }
                // Each IS [NOT] NULL probe carries only its store parameter's
                // nullness -- NULL or '' as text, whatever that parameter's own value and type.
                types.resize(total, TEXTOID);
                std::vector<int> lengths = lengths_;
                std::vector<int> formats = formats_;
                lengths.resize(total, 0);
                formats.resize(total, 0);
                for (std::size_t k = 0; k < rendered_.null_probes.size(); ++k)
                {
                    const int n = rendered_.null_probes[k];
                    const bool is_null = n < 1 || static_cast<std::size_t>(n) > bound || !values_[static_cast<std::size_t>(n - 1)];
                    values[bound + k] = is_null ? nullptr : "";
                }
                auto res = conn_.run(rendered_.statements.front(), static_cast<int>(total), types, values, lengths, formats);
                if (!res)
                {
                    return std::unexpected(res.error());
                }
                result_ = std::move(*res);
                const bool tuples = pq_.resultStatus(result_.get()) == PGRES_TUPLES_OK;
                rows_ = tuples ? pq_.ntuples(result_.get()) : 0;
                columns_ = tuples ? pq_.nfields(result_.get()) : 0;
                row_ = -1;
            }
            if (row_ + 1 < rows_)
            {
                ++row_;
                return true;
            }
            row_ = rows_; // past the end: every column reads as NULL
            return false;
        }

        class PgDriver final : public Driver
        {
        public:
            explicit PgDriver(std::filesystem::path client_root) : client_root_(std::move(client_root)) {}

            std::string_view name() const override
            {
                return "postgres";
            }

            Dialect dialect() const override
            {
                return Dialect::Postgres;
            }

            std::expected<std::unique_ptr<Connection>, Error> open(const ConnectionSpec& spec, ConnectionRole role) override
            {
                auto loaded = load_libpq(client_root_);
                if (!loaded)
                {
                    return std::unexpected(Error{.code = Pg::kCodeCantOpen, .message = loaded.error()});
                }
                const LibPq& pq = **loaded;
                if (!spec.schema.empty() && !valid_schema_name(spec.schema))
                {
                    return std::unexpected(Error{.code = Pg::kCodeError, .message = "postgres: schema name \"" + spec.schema + "\" must be [a-z_][a-z0-9_]{0,62}"});
                }
                auto conn = connect_pg(pq, spec.target, kPgConnectTimeoutSeconds);
                if (!conn)
                {
                    return std::unexpected(conn.error());
                }
                const ConnectionRole effective = spec.read_only ? ConnectionRole::Reader : role;
                auto connection = std::make_unique<PgConnection>(pq, *conn, spec.target, spec.schema, effective);
                if (auto r = connection->ensure_schema_and_path(spec.schema, effective); !r)
                {
                    return std::unexpected(r.error());
                }
                return std::unique_ptr<Connection>(std::move(connection));
            }

        private:
            std::filesystem::path client_root_;
        };
    } // namespace

    bool postgres_driver_built()
    {
        return true;
    }

    std::shared_ptr<Driver> make_postgres_driver(std::filesystem::path client_root)
    {
        return std::make_shared<PgDriver>(std::move(client_root));
    }

    std::expected<std::string, Error> postgres_client_library(const std::filesystem::path& client_root)
    {
        auto loaded = load_libpq(client_root);
        if (!loaded)
        {
            return std::unexpected(Error{.code = Pg::kCodeCantOpen, .message = loaded.error()});
        }
        return (*loaded)->loaded_from + " (libpq " + std::to_string((*loaded)->libVersion()) + ")";
    }
} // namespace kaarne::Storage
