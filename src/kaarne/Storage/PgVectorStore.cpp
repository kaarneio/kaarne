// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/PgVectorStore.hpp"

#include "kaarne/Storage/RemoteVectorStore.hpp"

#include "kaarne/Embedding/Vectors.hpp"
#include "kaarne/Storage/Statement.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <set>
#include <utility>

// The contract and the design are in
// PgVectorStore.hpp; the operator's note is docs/vector-store-pgvector.md.
// Every SQL text here is Postgres-only (the store never sends any of it on
// SQLite) and still goes through the driver's render(): function bodies are
// string literals (render never touches a literal), ORDER BY items carry an
// explicit NULLS LAST (render would add NULLS FIRST, which an index ordering
// operator cannot serve), and pgvector's type, operator and opclass are named
// with the extension's schema.
namespace kaarne::Storage
{
    namespace
    {
        constexpr std::string_view kSavepoint = "kaarne_vector_prepare";
        constexpr std::string_view kIndexSavepoint = "kaarne_vector_index";

        [[nodiscard]] Error pg_vector_error(std::string message)
        {
            return Error{.code = 1, .message = "pgvector: " + std::move(message)};
        }

        // An identifier spliced into DDL: the unquoted Postgres form only.
        [[nodiscard]] bool plain_identifier(std::string_view name)
        {
            if (name.empty() || name.size() > 63)
            {
                return false;
            }
            for (std::size_t i = 0; i < name.size(); ++i)
            {
                const char c = name[i];
                const bool lower = c >= 'a' && c <= 'z';
                const bool digit = c >= '0' && c <= '9';
                if (!(lower || c == '_' || (i > 0 && (digit || c == '$'))))
                {
                    return false;
                }
            }
            return true;
        }

        // "0.8.7" >= 0.8: hnsw.iterative_scan exists.
        [[nodiscard]] bool has_iterative_scan(std::string_view version)
        {
            int major = 0;
            int minor = 0;
            const char* p = version.data();
            const char* end = version.data() + version.size();
            auto r = std::from_chars(p, end, major);
            if (r.ec != std::errc{} || r.ptr == end || *r.ptr != '.')
            {
                return false;
            }
            r = std::from_chars(r.ptr + 1, end, minor);
            if (r.ec != std::errc{})
            {
                return false;
            }
            return major > 0 || minor >= 8;
        }

        // pgvector's text input: "[1,0.5,...]", each float in its shortest round-trip form.
        [[nodiscard]] std::string vector_literal(std::span<const float> v)
        {
            std::string out = "[";
            char buf[64];
            for (std::size_t i = 0; i < v.size(); ++i)
            {
                if (i > 0)
                {
                    out += ',';
                }
                const auto r = std::to_chars(buf, buf + sizeof(buf), v[i]);
                out.append(buf, r.ptr);
            }
            out += ']';
            return out;
        }

        // What MainDbVectorStore answers anyway, exactly: an empty, zero or non-finite query.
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

        [[nodiscard]] std::string repo_clause(std::string_view owner_kind)
        {
            if (owner_kind == "symbol")
            {
                return " AND v.owner_id IN (SELECT symbol_id FROM symbol_current JOIN file ON file.file_id = symbol_current.file_id WHERE file.repo_id = ?)";
            }
            if (owner_kind == "memory")
            {
                return " AND v.owner_id IN (SELECT memory_id FROM memory WHERE repo_id = ? OR repo_id IS NULL)";
            }
            if (owner_kind == "plan")
            {
                return " AND v.owner_id IN (SELECT plan_id FROM plan WHERE repo_id = ? OR repo_id IS NULL)";
            }
            if (owner_kind == "task")
            {
                return " AND v.owner_id IN (SELECT task_id FROM task WHERE repo_id = ? OR repo_id IS NULL)";
            }
            return {};
        }

        enum class Ranking
        {
            exact,
            ann,
        };

        // The ranking statement. Parameters, in order: owner_kind, representation,
        // model, [repo_id], query vector (text), row limit.
        [[nodiscard]] std::string ranking_sql(const PgVectorState& state, Ranking ranking, std::string_view owner_kind, bool with_repo, std::size_t dim)
        {
            const std::string& ext = state.extension_schema;
            const std::string n = std::to_string(dim);
            std::string sql =
                "SELECT v.owner_id, e.vec FROM kaarne_vector v JOIN embedding e ON e.owner_kind = v.owner_kind AND e.owner_id = v.owner_id "
                "AND e.representation = v.representation AND e.model = v.model WHERE ";
            if (ranking == Ranking::ann)
            {
                sql += "v.dim = " + n + " AND ";
            }
            sql += "v.owner_kind = ? AND v.representation = ? AND v.model = ?";
            if (with_repo)
            {
                sql += repo_clause(owner_kind);
            }
            if (ranking == Ranking::ann)
            {
                // The index expression of kaarne_vector_hnsw_<n>, verbatim, so the planner can use it.
                sql += " ORDER BY v.pgvec::" + ext + ".vector(" + n + ") OPERATOR(" + ext + ".<=>) CAST(? AS " + ext + ".vector(" + n +
                       ")) NULLS LAST LIMIT ?";
            }
            else
            {
                // Distance 1 = cosine 0: what a zero (NULL pgvec) or wrong-length vector scores in the contract.
                // Equal distances in owner_id order: the order the main store's statement returns them in on
                // Postgres (its plan walks embedding's primary key, owner_id after the fixed owner_kind), and
                // stable for one set of rows; seq only orders what owner_id cannot (never, it is in the key).
                sql += " ORDER BY CASE WHEN v.dim = " + n + " AND v.pgvec IS NOT NULL THEN v.pgvec OPERATOR(" + ext + ".<=>) CAST(? AS " + ext +
                       ".vector) ELSE 1 END NULLS LAST, v.owner_id NULLS LAST, v.seq NULLS LAST LIMIT ?";
            }
            return sql;
        }

        [[nodiscard]] std::expected<void, Error> bind_ranking(
            Statement& stmt,
            std::string_view owner_kind,
            std::string_view representation,
            std::string_view model,
            std::optional<std::int64_t> repo_id,
            const std::string& query_text,
            std::int64_t limit)
        {
            int at = 1;
            for (const std::string_view value : {owner_kind, representation, model})
            {
                if (auto r = stmt.bind(at++, value); !r)
                {
                    return r;
                }
            }
            if (repo_id && !repo_clause(owner_kind).empty())
            {
                if (auto r = stmt.bind(at++, *repo_id); !r)
                {
                    return r;
                }
            }
            if (auto r = stmt.bind(at++, std::string_view(query_text)); !r)
            {
                return r;
            }
            return stmt.bind(at, limit);
        }

        using Corpus = std::vector<std::pair<std::string, std::vector<float>>>;

        [[nodiscard]] std::expected<Corpus, Error> run_ranking(
            Database& db,
            const PgVectorState& state,
            Ranking ranking,
            std::string_view owner_kind,
            std::string_view representation,
            std::string_view model,
            std::span<const float> query,
            std::int64_t limit,
            std::optional<std::int64_t> repo_id)
        {
            const bool with_repo = repo_id.has_value() && !repo_clause(owner_kind).empty();
            auto stmt = Statement::create(db, ranking_sql(state, ranking, owner_kind, with_repo, query.size()));
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = bind_ranking(*stmt, owner_kind, representation, model, repo_id, vector_literal(query), limit); !r)
            {
                return std::unexpected(r.error());
            }
            Corpus corpus;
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
                corpus.emplace_back(stmt->column_text(0), Embedding::blob_to_vector(stmt->column_blob(1)));
            }
            return corpus;
        }

        // The session settings the ANN statement runs with: strict distance order
        // while the scan keeps going past filtered-out rows, and a candidate list
        // as long as what is asked (pgvector caps ef_search at 1000).
        [[nodiscard]] std::expected<void, Error> set_ann_session(Database& db, std::int64_t fetch)
        {
            const std::int64_t ef = std::clamp<std::int64_t>(fetch, 40, 1000);
            return db.execute("SET hnsw.iterative_scan = strict_order; SET hnsw.ef_search = " + std::to_string(ef));
        }

        // `work` inside SAVEPOINT `name`: its failure is rolled back and returned, the
        // caller's own transaction (if any) stays usable. Standing alone, the driver
        // opens and commits the transaction around it (SQLite's savepoint rule).
        template <typename Work>
        [[nodiscard]] std::expected<void, Error> in_savepoint(Database& db, std::string_view name, Work&& work)
        {
            const std::string sp(name);
            if (auto r = db.execute("SAVEPOINT " + sp + ";"); !r)
            {
                return r;
            }
            if (auto r = work(); !r)
            {
                (void)db.execute("ROLLBACK TO " + sp + "; RELEASE " + sp + ";");
                return r;
            }
            return db.execute("RELEASE " + sp + ";");
        }

        [[nodiscard]] std::string index_name(int dim)
        {
            return "kaarne_vector_hnsw_" + std::to_string(dim);
        }

        [[nodiscard]] std::string create_index_sql(const PgVectorState& state, int dim)
        {
            const std::string n = std::to_string(dim);
            return "CREATE INDEX IF NOT EXISTS " + index_name(dim) + " ON " + state.schema + ".kaarne_vector USING hnsw ((pgvec::" + state.extension_schema +
                   ".vector(" + n + ")) " + state.extension_schema + ".vector_cosine_ops) WHERE dim = " + n;
        }

        // The last failure of a lazy build, for the backend's reason (a write never fails because of it).
        std::mutex g_last_failure_mutex;
        std::string g_last_failure;

        void note_failure(const Error& error)
        {
            const std::lock_guard<std::mutex> lock(g_last_failure_mutex);
            g_last_failure = error.message;
        }

        [[nodiscard]] std::string last_failure()
        {
            const std::lock_guard<std::mutex> lock(g_last_failure_mutex);
            return g_last_failure;
        }
    } // namespace

    PgVectorStore::PgVectorStore(PgVectorOptions options)
        : options_(std::move(options))
    {
    }

    std::expected<PgVectorState, Error> PgVectorStore::probe(Database& db) const
    {
        PgVectorState state;
        if (db.dialect() != Dialect::Postgres)
        {
            state.reason = "the storage backend is " + std::string(dialect_name(db.dialect())) + "; pgvector needs Postgres";
            return state;
        }
        state.postgres = true;
        auto stmt = Statement::create(db,
            "SELECT current_schema(), "
            "(SELECT n.nspname FROM pg_extension x JOIN pg_namespace n ON n.oid = x.extnamespace WHERE x.extname = ?1), "
            "(SELECT x.extversion FROM pg_extension x WHERE x.extname = ?1), "
            "to_regclass(current_schema() || '.kaarne_vector') IS NOT NULL, "
            "COALESCE((SELECT CAST(c.reltuples AS float8) FROM pg_class c WHERE c.oid = to_regclass(current_schema() || '.kaarne_vector')), -1), "
            "EXISTS (SELECT 1 FROM pg_attribute a WHERE a.attrelid = to_regclass(current_schema() || '.kaarne_vector') AND a.attname = 'pgvec' "
            "AND a.attnum > 0 AND NOT a.attisdropped), "
            "to_regprocedure(current_schema() || '.kaarne_blob_vector(bytea)') IS NOT NULL, "
            "to_regprocedure(current_schema() || '.kaarne_vector_sync()') IS NOT NULL");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, std::string_view(options_.extension)); !r)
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
            return std::unexpected(pg_vector_error("the probe returned no row"));
        }
        state.schema = stmt->column_text(0);
        state.extension_installed = !stmt->column_is_null(1);
        if (state.extension_installed)
        {
            state.extension_schema = stmt->column_text(1);
            state.extension_version = stmt->column_text(2);
        }
        state.table_exists = stmt->column_int64(3) != 0;
        state.side_rows = stmt->column_double(4);
        state.table_has_vector = stmt->column_int64(5) != 0;
        state.decoder_exists = stmt->column_int64(6) != 0;
        state.sync_exists = stmt->column_int64(7) != 0;
        // A complete mirror: the table with its pgvec column, and the decoder the triggers call.
        state.table_ready = state.table_exists && state.table_has_vector && state.decoder_exists;

        if (!state.extension_installed)
        {
            state.table_ready = false;
            state.stale_mirror = state.table_exists || state.sync_exists;
            state.reason = "the `" + options_.extension + "` extension is not installed in this database (an administrator runs CREATE EXTENSION " +
                           options_.extension + ")";
            if (state.stale_mirror)
            {
                state.reason += "; schema " + state.schema +
                                " still has the kaarne_vector mirror of a dropped extension (trigger function and table), which the next vector write removes";
            }
        }
        else if (!plain_identifier(state.schema) || !plain_identifier(state.extension_schema))
        {
            state.table_ready = false;
            state.reason = "schema \"" + state.schema + "\" or extension schema \"" + state.extension_schema + "\" needs quoting, which this backend does not do";
        }
        else if (!state.table_ready && (state.table_exists || state.sync_exists))
        {
            state.reason = "extension " + options_.extension + " " + state.extension_version + " is installed but schema " + state.schema +
                           " has an incomplete kaarne_vector mirror (left by a dropped extension; the next vector write rebuilds it)";
            if (const std::string failed = last_failure(); !failed.empty())
            {
                state.reason += "; the last attempt failed: " + failed;
            }
        }
        else if (!state.table_ready)
        {
            state.reason = "extension " + options_.extension + " " + state.extension_version + " is installed but schema " + state.schema +
                           " has no kaarne_vector table yet (the next vector write builds it)";
            if (const std::string failed = last_failure(); !failed.empty())
            {
                state.reason += "; the last attempt failed: " + failed;
            }
        }
        return state;
    }

    std::expected<void, Error> PgVectorStore::prepare(Database& write_db) const
    {
        auto probed = probe(write_db);
        if (!probed)
        {
            return std::unexpected(probed.error());
        }
        const PgVectorState& state = *probed;
        if (!state.postgres || !state.extension_installed || !plain_identifier(state.schema) || !plain_identifier(state.extension_schema))
        {
            return std::unexpected(pg_vector_error(state.reason));
        }
        const std::string& s = state.schema;
        const std::string& ext = state.extension_schema;

        // bytea of little-endian float32 (Embedding::vector_to_blob) -> vector, decoded
        // bit for bit (sign, exponent, mantissa; subnormals included). NULL when there is
        // nothing to rank: no element, a NaN or infinity (pgvector refuses them), or all
        // zeros (cosine is 0 against anything; HNSW skips a NULL).
        const std::string decode =
            "CREATE OR REPLACE FUNCTION " + s + ".kaarne_blob_vector(b bytea) RETURNS " + ext +
            ".vector LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS '"
            "SELECT CASE WHEN count(*) = 0 OR bool_or(((w >> 23) & 255) = 255) OR bool_and((w & 2147483647) = 0) THEN NULL "
            "ELSE CAST(array_agg(CAST((1 - 2 * (w >> 31)) * CASE WHEN ((w >> 23) & 255) = 0 THEN (w & 8388607) * (2.0::float8 ^ (-149)) "
            "ELSE ((w & 8388607) + 8388608) * (2.0::float8 ^ (((w >> 23) & 255) - 150)) END AS float4) ORDER BY i) AS " + ext + ".vector) END "
            "FROM (SELECT i, get_byte(b, 4 * i)::bigint | (get_byte(b, 4 * i + 1)::bigint << 8) | (get_byte(b, 4 * i + 2)::bigint << 16) | "
            "(get_byte(b, 4 * i + 3)::bigint << 24) AS w FROM generate_series(0, length(b) / 4 - 1) AS i) AS words'";

        // The side table: embedding's key, its dim, the vector. Render gives it a `seq` identity column (the last tie-break).
        const std::string table = "CREATE TABLE IF NOT EXISTS " + s +
                                  ".kaarne_vector (owner_kind TEXT NOT NULL, owner_id TEXT NOT NULL, representation TEXT NOT NULL, model TEXT NOT NULL, "
                                  "dim BIGINT NOT NULL, pgvec " + ext + ".vector, PRIMARY KEY (owner_kind, owner_id, representation, model))";
        const std::string scope_index = "CREATE INDEX IF NOT EXISTS kaarne_vector_scope ON " + s + ".kaarne_vector (owner_kind, representation, model, dim)";

        // The mirror: every row change of embedding, in the same statement and transaction.
        const std::string sync =
            "CREATE OR REPLACE FUNCTION " + s + ".kaarne_vector_sync() RETURNS trigger LANGUAGE plpgsql AS '"
            "BEGIN "
            // The extension was dropped (CASCADE removes the decoder, not this function): the mirror is dead,
            // and a writer that never goes through the store (Embeddings.cpp's INSERT) must not fail for it.
            "IF to_regprocedure(''" + s + ".kaarne_blob_vector(bytea)'') IS NULL THEN RETURN NULL; END IF; "
            "IF TG_OP <> ''INSERT'' THEN DELETE FROM " + s + ".kaarne_vector WHERE owner_kind = OLD.owner_kind AND owner_id = OLD.owner_id "
            "AND representation = OLD.representation AND model = OLD.model; END IF; "
            "IF TG_OP <> ''DELETE'' THEN INSERT INTO " + s + ".kaarne_vector (owner_kind, owner_id, representation, model, dim, pgvec) "
            "VALUES (NEW.owner_kind, NEW.owner_id, NEW.representation, NEW.model, NEW.dim, " + s + ".kaarne_blob_vector(NEW.vec)); END IF; "
            "RETURN NULL; "
            "END'";

        // Rows embedding gained while the mirror was not there (written before the
        // extension, or by a process that had not built it), oldest first; and none left over.
        const std::string match = "v.owner_kind = e.owner_kind AND v.owner_id = e.owner_id AND v.representation = e.representation AND v.model = e.model";
        const std::string orphans = "DELETE FROM " + s + ".kaarne_vector v WHERE NOT EXISTS (SELECT 1 FROM " + s + ".embedding e WHERE " + match + ")";
        const std::string backfill = "INSERT INTO " + s + ".kaarne_vector (owner_kind, owner_id, representation, model, dim, pgvec) "
                                     "SELECT e.owner_kind, e.owner_id, e.representation, e.model, e.dim, " + s + ".kaarne_blob_vector(e.vec) FROM " + s +
                                     ".embedding e WHERE NOT EXISTS (SELECT 1 FROM " + s + ".kaarne_vector v WHERE " + match + ") ORDER BY e.seq NULLS LAST";

        auto built = in_savepoint(write_db, kSavepoint, [&]() -> std::expected<void, Error> {
            // A table that lost its pgvec column (the extension was dropped with CASCADE and came back) is
            // derived data: drop it, the build below recreates it and backfills from `embedding`.
            if (state.table_exists && !state.table_has_vector)
            {
                if (auto r = write_db.execute("DROP TABLE " + s + ".kaarne_vector"); !r)
                {
                    return r;
                }
            }
            for (const std::string* ddl : {&decode, &table, &scope_index, &sync})
            {
                if (auto r = write_db.execute(*ddl); !r)
                {
                    return r;
                }
            }
            // One trigger per event: render reads "INSERT OR ..." as SQLite's conflict clause.
            for (const char* event : {"INSERT", "UPDATE", "DELETE"})
            {
                const std::string name = std::string("kaarne_vector_sync_") + (event[0] == 'I' ? "ins" : event[0] == 'U' ? "upd" : "del");
                if (auto r = write_db.execute("CREATE OR REPLACE TRIGGER " + name + " AFTER " + event + " ON " + s + ".embedding FOR EACH ROW EXECUTE FUNCTION " +
                                              s + ".kaarne_vector_sync()");
                    !r)
                {
                    return r;
                }
            }
            for (const std::string* dml : {&orphans, &backfill})
            {
                if (auto r = write_db.execute(*dml); !r)
                {
                    return r;
                }
            }
            auto dims = Statement::create(write_db, "SELECT DISTINCT dim FROM kaarne_vector WHERE dim >= 1 AND dim <= ? ORDER BY dim NULLS LAST");
            if (!dims)
            {
                return std::unexpected(dims.error());
            }
            if (auto r = dims->bind(1, static_cast<std::int64_t>(kPgVectorMaxIndexedDim)); !r)
            {
                return r;
            }
            std::vector<int> present;
            while (true)
            {
                auto row = dims->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                if (!*row)
                {
                    break;
                }
                present.push_back(static_cast<int>(dims->column_int64(0)));
            }
            PgVectorState ready = state;
            ready.table_ready = true;
            for (const int dim : present)
            {
                if (auto r = write_db.execute(create_index_sql(ready, dim)); !r)
                {
                    return r;
                }
            }
            return {};
        });
        if (!built)
        {
            return std::unexpected(pg_vector_error("building the kaarne_vector table failed: " + built.error().message));
        }
        return {};
    }

    std::expected<void, Error> PgVectorStore::prepare_if_needed(Database& write_db) const
    {
        auto state = probe(write_db);
        if (!state)
        {
            return std::unexpected(state.error());
        }
        if (!state->postgres)
        {
            return {};
        }
        if (!state->extension_installed)
        {
            return state->stale_mirror ? drop_stale_mirror(write_db, *state) : std::expected<void, Error>{};
        }
        if (state->table_ready)
        {
            return {};
        }
        return prepare(write_db);
    }

    std::expected<void, Error> PgVectorStore::drop_stale_mirror(Database& write_db, const PgVectorState& state) const
    {
        if (!state.postgres || state.extension_installed || !plain_identifier(state.schema))
        {
            return {};
        }
        const std::string& s = state.schema;
        auto dropped = in_savepoint(write_db, kSavepoint, [&]() -> std::expected<void, Error> {
            // The triggers first (they call the function); the table last. All IF EXISTS: a partial leftover is the norm.
            for (const char* suffix : {"ins", "upd", "del"})
            {
                if (auto r = write_db.execute(std::string("DROP TRIGGER IF EXISTS kaarne_vector_sync_") + suffix + " ON " + s + ".embedding"); !r)
                {
                    return r;
                }
            }
            for (const std::string& ddl : {"DROP FUNCTION IF EXISTS " + s + ".kaarne_vector_sync()",
                                           "DROP FUNCTION IF EXISTS " + s + ".kaarne_blob_vector(bytea)",
                                           "DROP TABLE IF EXISTS " + s + ".kaarne_vector"})
            {
                if (auto r = write_db.execute(ddl); !r)
                {
                    return r;
                }
            }
            return {};
        });
        if (!dropped)
        {
            return std::unexpected(pg_vector_error("removing the stale kaarne_vector mirror failed: " + dropped.error().message));
        }
        return {};
    }

    void PgVectorStore::repair_if_stale(Database& write_db) const
    {
        if (write_db.dialect() != Dialect::Postgres)
        {
            return;
        }
        // Only the removal of a dead mirror: a delete never builds one (that is a vector write's job).
        // A failure here never fails the write: it would fail on its own, with the trigger's own message.
        auto state = probe(write_db);
        if (!state || !state->postgres || state->extension_installed || !state->stale_mirror)
        {
            return;
        }
        if (auto dropped = drop_stale_mirror(write_db, *state); !dropped)
        {
            note_failure(dropped.error());
        }
    }

    std::expected<std::vector<Vector::Hit>, Error> PgVectorStore::top_k_ready(
        Database& db,
        const PgVectorState& state,
        std::string_view owner_kind,
        std::string_view representation,
        std::string_view model,
        std::span<const float> query,
        int k,
        std::span<const std::string> candidate_owner_ids,
        std::optional<std::int64_t> repo_id) const
    {
        if (k <= 0)
        {
            return std::vector<Vector::Hit>{};
        }
        // A candidate list is bounded by itself: rank it exactly, as the main store does.
        // So is a query nothing can rank (empty, zero, non-finite): every row scores the same.
        if (!candidate_owner_ids.empty() || !rankable_query(query))
        {
            return main_.top_k(db, owner_kind, representation, model, query, k, candidate_owner_ids, repo_id);
        }
        const std::int64_t fetch = static_cast<std::int64_t>(k) + kPgVectorRescoreMargin;

        Corpus corpus;
        bool answered = false;
        const bool ann = query.size() <= static_cast<std::size_t>(kPgVectorMaxIndexedDim) && has_iterative_scan(state.extension_version) &&
                         (options_.ann_min_rows <= 0 || state.side_rows >= static_cast<double>(options_.ann_min_rows));
        if (ann)
        {
            if (auto set = set_ann_session(db, fetch); !set)
            {
                return std::unexpected(set.error());
            }
            auto rows = run_ranking(db, state, Ranking::ann, owner_kind, representation, model, query, fetch, repo_id);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            // Fewer than k: the index may have stopped short (filtered rows, zero or
            // other-length vectors it does not hold). The exact scan has the full answer.
            if (rows->size() >= static_cast<std::size_t>(k))
            {
                corpus = std::move(*rows);
                answered = true;
            }
        }
        if (!answered)
        {
            auto rows = run_ranking(db, state, Ranking::exact, owner_kind, representation, model, query, fetch, repo_id);
            if (!rows)
            {
                return std::unexpected(rows.error());
            }
            corpus = std::move(*rows);
        }

        // The returned scores are Embedding::cosine over the stored blob, exactly the main
        // store's; the stable sort keeps the statement's order for equal scores.
        const auto top = Embedding::top_k(query, corpus, static_cast<std::size_t>(k));
        std::vector<Vector::Hit> hits;
        hits.reserve(top.size());
        for (const auto& hit : top)
        {
            hits.push_back(Vector::Hit{.owner_id = hit.owner_id, .cosine = hit.score});
        }
        return hits;
    }

    std::expected<std::string, Error> PgVectorStore::explain_ann(
        Database& db, std::string_view owner_kind, std::string_view representation, std::string_view model, std::span<const float> query, int k) const
    {
        auto state = probe(db);
        if (!state)
        {
            return std::unexpected(state.error());
        }
        if (!state->ready())
        {
            return std::unexpected(pg_vector_error(state->reason));
        }
        const std::int64_t fetch = static_cast<std::int64_t>(k) + kPgVectorRescoreMargin;
        if (auto set = set_ann_session(db, fetch); !set)
        {
            return std::unexpected(set.error());
        }
        auto stmt = Statement::create(db, "EXPLAIN " + ranking_sql(*state, Ranking::ann, owner_kind, false, query.size()));
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = bind_ranking(*stmt, owner_kind, representation, model, std::nullopt, vector_literal(query), fetch); !r)
        {
            return std::unexpected(r.error());
        }
        std::string plan;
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
            plan += stmt->column_text(0);
            plan += '\n';
        }
        return plan;
    }

    std::expected<int, Error> PgVectorStore::upsert(Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors)
    {
        if (write_db.dialect() == Dialect::Postgres && !keys.empty())
        {
            // A failed build never fails the write: the vectors land in `embedding` and the
            // backend stays "main" until a later write builds the mirror (and backfills it).
            if (auto prepared = prepare_if_needed(write_db); !prepared)
            {
                note_failure(prepared.error());
            }
        }
        auto written = main_.upsert(write_db, keys, vectors);
        if (!written || write_db.dialect() != Dialect::Postgres || keys.empty())
        {
            return written;
        }
        // A dimension the mirror has not seen yet gets its HNSW index.
        auto state = probe(write_db);
        if (!state || !state->ready())
        {
            return written;
        }
        std::set<int> dims;
        for (const auto& v : vectors)
        {
            if (!v.empty() && v.size() <= static_cast<std::size_t>(kPgVectorMaxIndexedDim))
            {
                dims.insert(static_cast<int>(v.size()));
            }
        }
        for (const int dim : dims)
        {
            auto exists = Statement::create(write_db, "SELECT to_regclass(current_schema() || '." + index_name(dim) + "') IS NOT NULL");
            if (!exists)
            {
                note_failure(exists.error());
                continue;
            }
            auto row = exists->step();
            if (!row || !*row || exists->column_int64(0) != 0)
            {
                continue;
            }
            const std::string ddl = create_index_sql(*state, dim);
            if (auto made = in_savepoint(write_db, kIndexSavepoint, [&]() { return write_db.execute(ddl); }); !made)
            {
                note_failure(made.error());
            }
        }
        return written;
    }

    std::expected<std::int64_t, Error> PgVectorStore::remove_owner(Database& write_db, std::string_view owner_kind, std::string_view owner_id)
    {
        repair_if_stale(write_db); // a stale trigger would fail the DELETE below
        return main_.remove_owner(write_db, owner_kind, owner_id); // the trigger removes the mirror rows
    }

    std::expected<std::int64_t, Error> PgVectorStore::purge_model(
        Database& write_db, const std::vector<std::string>& models, std::string_view keep_model, std::optional<std::int64_t> expected_count)
    {
        repair_if_stale(write_db); // a stale trigger would fail the DELETE below
        return main_.purge_model(write_db, models, keep_model, expected_count); // the trigger removes the mirror rows
    }

    std::expected<std::vector<Vector::Hit>, Error> PgVectorStore::top_k(
        Database& db,
        std::string_view owner_kind,
        std::string_view representation,
        std::string_view model,
        std::span<const float> query,
        int k,
        std::span<const std::string> candidate_owner_ids,
        std::optional<std::int64_t> repo_id)
    {
        auto state = probe(db);
        if (!state)
        {
            return std::unexpected(state.error());
        }
        if (!state->ready())
        {
            return std::unexpected(pg_vector_error("unavailable: " + state->reason));
        }
        return top_k_ready(db, *state, owner_kind, representation, model, query, k, candidate_owner_ids, repo_id);
    }

    std::expected<Vector::PendingCounts, Error> PgVectorStore::count_pending(Database& db, std::string_view representation, std::string_view model)
    {
        return main_.count_pending(db, representation, model);
    }

    std::expected<EmbeddingChunk, Error> PgVectorStore::collect_pending(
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

    std::expected<std::vector<Vector::ModelRows>, Error> PgVectorStore::list_models(Database& db)
    {
        return main_.list_models(db);
    }

    VectorBackendChoice choose_vector_backend(Database& db, const PgVectorStore& pg)
    {
        auto state = pg.probe(db);
        if (!state)
        {
            return VectorBackendChoice{.backend = "main", .reason = "pgvector probe failed: " + state.error().message};
        }
        if (!state->ready())
        {
            return VectorBackendChoice{.backend = "main", .reason = "pgvector unavailable: " + state->reason};
        }
        return VectorBackendChoice{
            .backend = "pgvector",
            .reason = "pgvector " + state->extension_version + " (extension schema " + state->extension_schema + "): kaarne_vector in " + state->schema +
                      ", cosine <=>, an HNSW index per dimension",
        };
    }

    VectorBackendChoice choose_vector_backend(Database& db)
    {
        // The instance's vector_store setting first. remote, when
        // configured, is the search path's backend; anything short of that names
        // why and continues with the default-store choice below.
        std::string prefix;
        auto setting = get_instance_vector_store(db);
        if (!setting)
        {
            prefix = "the vector_store setting could not be read (" + setting.error().message + "); ";
        }
        else if (setting->mode == kVectorStoreRemote)
        {
            auto remote = resolve_remote_vector_store(db);
            if (remote.config)
            {
                return VectorBackendChoice{.backend = "remote", .reason = remote.reason};
            }
            prefix = "vector_store=remote but " + remote.reason + "; ";
        }
        auto choice = [&]() -> VectorBackendChoice {
            const auto* selecting = dynamic_cast<const SelectingVectorStore*>(&Vector::default_store());
            if (selecting == nullptr)
            {
                return VectorBackendChoice{.backend = "main", .reason = "the default store is not the selecting store"};
            }
            if (db.dialect() != Dialect::Postgres)
            {
                return VectorBackendChoice{
                    .backend = "main", .reason = "the storage backend is " + std::string(dialect_name(db.dialect())) + "; pgvector needs Postgres"};
            }
            return choose_vector_backend(db, selecting->pgvector());
        }();
        if (setting && setting->mode == kVectorStorePgVector && choice.backend != "pgvector")
        {
            prefix = "vector_store=pgvector but ";
        }
        choice.reason = prefix + choice.reason;
        return choice;
    }

    SelectingVectorStore::SelectingVectorStore(PgVectorOptions options)
        : pg_(std::move(options))
    {
    }

    std::expected<int, Error> SelectingVectorStore::upsert(Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors)
    {
        if (write_db.dialect() != Dialect::Postgres)
        {
            return main_.upsert(write_db, keys, vectors);
        }
        return pg_.upsert(write_db, keys, vectors);
    }

    std::expected<std::int64_t, Error> SelectingVectorStore::remove_owner(Database& write_db, std::string_view owner_kind, std::string_view owner_id)
    {
        if (write_db.dialect() == Dialect::Postgres)
        {
            return pg_.remove_owner(write_db, owner_kind, owner_id); // repairs a stale mirror first, then the main store's DELETE
        }
        return main_.remove_owner(write_db, owner_kind, owner_id);
    }

    std::expected<std::int64_t, Error> SelectingVectorStore::purge_model(
        Database& write_db, const std::vector<std::string>& models, std::string_view keep_model, std::optional<std::int64_t> expected_count)
    {
        if (write_db.dialect() == Dialect::Postgres)
        {
            return pg_.purge_model(write_db, models, keep_model, expected_count);
        }
        return main_.purge_model(write_db, models, keep_model, expected_count);
    }

    std::expected<std::vector<Vector::Hit>, Error> SelectingVectorStore::top_k(
        Database& db,
        std::string_view owner_kind,
        std::string_view representation,
        std::string_view model,
        std::span<const float> query,
        int k,
        std::span<const std::string> candidate_owner_ids,
        std::optional<std::int64_t> repo_id)
    {
        if (db.dialect() == Dialect::Postgres)
        {
            auto state = pg_.probe(db);
            if (!state)
            {
                return std::unexpected(state.error());
            }
            if (state->ready())
            {
                return pg_.top_k_ready(db, *state, owner_kind, representation, model, query, k, candidate_owner_ids, repo_id);
            }
        }
        return main_.top_k(db, owner_kind, representation, model, query, k, candidate_owner_ids, repo_id);
    }

    std::expected<Vector::PendingCounts, Error> SelectingVectorStore::count_pending(Database& db, std::string_view representation, std::string_view model)
    {
        return main_.count_pending(db, representation, model);
    }

    std::expected<EmbeddingChunk, Error> SelectingVectorStore::collect_pending(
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

    std::expected<std::vector<Vector::ModelRows>, Error> SelectingVectorStore::list_models(Database& db)
    {
        return main_.list_models(db);
    }
} // namespace kaarne::Storage

namespace kaarne::Vector
{
    Store& default_store()
    {
        static Storage::SelectingVectorStore store;
        return store;
    }
} // namespace kaarne::Vector
