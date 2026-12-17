// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Storage/Embeddings.hpp"

#include "kaarne/Embedding/Vectors.hpp"
#include "kaarne/Hash.hpp"
#include "kaarne/Storage/MainDbVectorStore.hpp"
#include "kaarne/Storage/Retry.hpp"
#include "kaarne/Storage/Statement.hpp"
#include "kaarne/Storage/WriteQueue.hpp"

#ifdef KAARNE_ENABLE_THREADING
#include <Threadix/Core/Threadpool.h>

#include <future>
#endif


#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kaarne::Storage
{
    namespace
    {
        struct PendingSymbol
        {
            std::string symbol_id;
            std::string qualified_name;
            std::string kind;
            std::string blob_id;
            std::int64_t start_byte{};
            std::int64_t end_byte{};
        };

        [[nodiscard]] std::expected<std::vector<PendingSymbol>, Error> find_pending_symbols(
            Database& db,
            std::string_view representation,
            std::string_view model,
            std::optional<std::int64_t> file_id)
        {
            const std::string sql = std::string(
                                         "SELECT sc.symbol_id, sc.qualified_name, sc.kind, sc.blob_id, sc.start_byte, sc.end_byte "
                                         "FROM symbol_current sc "
                                         "LEFT JOIN embedding e ON e.owner_kind = 'symbol' AND e.owner_id = sc.symbol_id "
                                         "  AND e.representation = ? AND e.model = ? "
                                         // A declarations-only (partial) file has no stored
                                         // bytes to embed from — never pending. LEFT JOIN so a
                                         // symbol row without file_state stays pending as before.
                                         "LEFT JOIN file_state fs ON fs.file_id = sc.file_id "
                                         "WHERE e.owner_id IS NULL AND COALESCE(fs.analysis_mode, '') <> 'declarations'") +
                                     (file_id ? " AND sc.file_id = ?" : "");

            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, model); !r)
            {
                return std::unexpected(r.error());
            }
            if (file_id)
            {
                if (auto r = stmt->bind(3, static_cast<std::int64_t>(*file_id)); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            std::vector<PendingSymbol> out;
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
                out.push_back(PendingSymbol{
                    .symbol_id = stmt->column_text(0),
                    .qualified_name = stmt->column_text(1),
                    .kind = stmt->column_text(2),
                    .blob_id = stmt->column_text(3),
                    .start_byte = stmt->column_int64(4),
                    .end_byte = stmt->column_int64(5),
                });
            }
            return out;
        }

        // representation "code" slices the symbol's own bytes out of its
        // blob via [start_byte, end_byte) — the same bytes Symbol::text held
        // before step 1 stopped persisting it. "identity" embeds a short
        // synthetic string instead of any stored text at all.
        [[nodiscard]] std::expected<std::string, Error> source_text_for(
            Database& db,
            const PendingSymbol& sym,
            std::string_view representation,
            std::unordered_map<std::string, std::string>& blob_cache)
        {
            if (representation == "identity")
            {
                return sym.qualified_name + " (" + sym.kind + ")";
            }

            auto cached = blob_cache.find(sym.blob_id);
            if (cached == blob_cache.end())
            {
                auto stmt = Statement::create(db, "SELECT content FROM blob WHERE blob_id = ?");
                if (!stmt)
                {
                    return std::unexpected(stmt.error());
                }
                if (auto r = stmt->bind(1, sym.blob_id); !r)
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
                    return std::unexpected(Error{.code = 0, .message = "embed_symbols: blob " + sym.blob_id + " not found"});
                }
                if (stmt->column_is_null(0))
                {
                    return std::unexpected(Error{
                        .code = 0,
                        .message = "embed_symbols: blob " + sym.blob_id + " has no stored content (partial / declarations-only file)"});
                }
                cached = blob_cache.emplace(sym.blob_id, stmt->column_text(0)).first;
            }

            const std::string& content = cached->second;
            const auto start = static_cast<std::size_t>(sym.start_byte);
            const auto end = static_cast<std::size_t>(sym.end_byte);
            if (start > content.size() || end > content.size() || start > end)
            {
                return std::unexpected(
                    Error{.code = 0, .message = "embed_symbols: byte range out of bounds for blob " + sym.blob_id});
            }
            return content.substr(start, end - start);
        }

        [[nodiscard]] std::expected<void, Error> insert_embedding(
            Database& db,
            std::string_view owner_kind,
            std::string_view owner_id,
            std::string_view representation,
            std::string_view model,
            int dim,
            std::string_view vec_blob,
            std::string_view source_hash)
        {
            auto stmt = Statement::create(
                db,
                "INSERT INTO embedding (owner_kind, owner_id, representation, model, dim, vec, source_hash, created_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, {NOW})");
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, owner_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, owner_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, model); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(5, static_cast<std::int64_t>(dim)); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind_blob(6, vec_blob); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(7, source_hash); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return {};
        }

        // Runs
        // `fn` (the write-only tail of embed_memories/embed_work/
        // embed_symbols, never their network phase) through the caller's
        // own shared WriteQueue when one was given, or a direct
        // Storage::retry_on_busy call over `db` otherwise (queue == nullptr
        // -- every direct-call test today). The WriteQueue owns its
        // Database outright and runs a real writer thread -- it can no
        // longer be constructed as a temporary wrapper over an externally-
        // owned `db` (same reasoning as DirectoryIndexJob.cpp/
        // RemoteIngestJob.cpp's own submit_write); retry_on_busy is the
        // right-sized fallback for a caller with no shared queue to use.
        template <typename Fn>
        [[nodiscard]] std::expected<int, Error> submit_embed_write(Database& db, WriteQueue* queue, Fn fn)
        {
            if (queue != nullptr)
            {
                return queue->submit(std::move(fn)).get();
            }
            return retry_on_busy([&]() { return fn(db); });
        }
    } // namespace

    namespace
    {
        struct Batch
        {
            std::size_t pending_offset{}; // index into `pending` of this batch's first symbol
            std::vector<std::string> texts;
        };

        // Splits `pending` into batch_size-sized groups and resolves each
        // symbol's source text up front — sequential (blob reads are cheap,
        // cached per blob_id), so only the slow part (the network call)
        // needs to be handed to a thread pool.
        [[nodiscard]] std::expected<std::vector<Batch>, Error> build_batches(
            Database& db,
            const std::vector<PendingSymbol>& pending,
            std::string_view representation,
            int batch_size)
        {
            std::unordered_map<std::string, std::string> blob_cache;
            std::vector<Batch> batches;

            for (std::size_t offset = 0; offset < pending.size(); offset += static_cast<std::size_t>(batch_size))
            {
                const std::size_t batch_end = std::min(pending.size(), offset + static_cast<std::size_t>(batch_size));

                Batch batch;
                batch.pending_offset = offset;
                batch.texts.reserve(batch_end - offset);
                for (std::size_t i = offset; i < batch_end; ++i)
                {
                    auto text = source_text_for(db, pending[i], representation, blob_cache);
                    if (!text)
                    {
                        return std::unexpected(text.error());
                    }
                    batch.texts.push_back(std::move(*text));
                }
                batches.push_back(std::move(batch));
            }
            return batches;
        }

        using BatchResult = std::expected<std::vector<std::vector<float>>, Error>;

        // Runs provider.embed() for every batch and returns one result per
        // batch, in the same order as `batches`. Concurrent when threading
        // is enabled: each batch is one independent HTTP request (Provider's
        // own contract — see Embedding/Provider.hpp), so this is the classic
        // I/O-bound, embarrassingly-parallel case. Verified against the
        // local Ollama install: a
        // 895-file real-corpus benchmark measured indexing-with-embeddings
        // at 35.7x the wall-clock of indexing alone, entirely blocking,
        // serial network I/O — this is what removes that multiplier.
        //
        // Each task writes to its OWN index of a pre-sized vector — no
        // shared mutable state between tasks, so no mutex is needed.
        // Provider::embed() is safe to call concurrently: HttpProvider
        // constructs a fresh httplib::Client per call and only reads its own
        // immutable Config.
        //
        // `pool`: when given, batches are enqueued on it directly at
        // `high_priority`'s affinity, sharing it with whatever else is using
        // the same pool (e.g. a background bulk-index job's Low-priority
        // batches queued alongside this call's High-priority one). When
        // null, an ephemeral pool is constructed and torn down for just this
        // call — the original behavior, still used by any standalone caller
        // (tests, a future CLI) that has no shared pool to hand in.
        //
        // Waits on one std::future per batch, NOT Threadpool::drain() —
        // drain() blocks until the WHOLE pool goes idle, which on a shared
        // pool means a High-priority interactive call would wait for a
        // Low-priority background backlog to finish too, exactly defeating
        // the point of priority. Each task signals its own promise on
        // completion; waiting on just this call's own futures is correct
        // regardless of what else the shared pool is doing concurrently.
        [[nodiscard]] std::vector<BatchResult> run_batches(
            const Embedding::Provider& provider,
            const std::vector<Batch>& batches,
            Threadix::Threadpool* pool,
            bool high_priority)
        {
            std::vector<BatchResult> results(batches.size());

#ifdef KAARNE_ENABLE_THREADING
            constexpr std::uint32_t kConcurrency = 8; // picked empirically, not a universal constant
            if (batches.size() > 1)
            {
                const auto affinity = high_priority ? Threadix::ETaskAffinity::High : Threadix::ETaskAffinity::Low;

                Threadix::Threadpool ephemeral(Threadix::TaskWorkerSpecs(
                    Threadix::EThreadType::Async, std::min<std::uint32_t>(kConcurrency, static_cast<std::uint32_t>(batches.size()))));
                if (pool == nullptr)
                {
                    ephemeral.start();
                }
                Threadix::Threadpool& target = pool != nullptr ? *pool : ephemeral;

                std::vector<std::future<void>> futures;
                futures.reserve(batches.size());
                for (std::size_t b = 0; b < batches.size(); ++b)
                {
                    std::promise<void> promise;
                    futures.push_back(promise.get_future());
                    target.enqueue(
                        [&provider, &batches, &results, b, promise = std::move(promise)]() mutable {
                            std::vector<std::string_view> text_views(batches[b].texts.begin(), batches[b].texts.end());
                            results[b] = provider.embed(text_views);
                            promise.set_value();
                        },
                        Threadix::ETaskType::Main, affinity);
                }
                for (auto& future : futures)
                {
                    future.wait();
                }
                return results;
            }
#else
            (void)pool;
            (void)high_priority;
#endif
            // KAARNE_ENABLE_THREADING off, or only one batch (not worth pool
            // setup/teardown cost for a single request) — plain serial loop,
            // identical result shape either way.
            for (std::size_t b = 0; b < batches.size(); ++b)
            {
                std::vector<std::string_view> text_views(batches[b].texts.begin(), batches[b].texts.end());
                results[b] = provider.embed(text_views);
            }
            return results;
        }
    } // namespace

    namespace
    {
        struct PendingMemory
        {
            std::string memory_id;
            std::string title;
            std::string body;
        };

        [[nodiscard]] std::expected<std::vector<PendingMemory>, Error> find_pending_memories(
            Database& db,
            std::string_view representation,
            std::string_view model,
            std::optional<std::string_view> memory_id)
        {
            const std::string sql = std::string(
                                         "SELECT m.memory_id, m.title, m.body "
                                         "FROM memory m "
                                         "LEFT JOIN embedding e ON e.owner_kind = 'memory' AND e.owner_id = m.memory_id "
                                         "  AND e.representation = ? AND e.model = ? "
                                         "WHERE e.owner_id IS NULL AND m.superseded_by IS NULL") +
                                     (memory_id ? " AND m.memory_id = ?" : "");

            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, model); !r)
            {
                return std::unexpected(r.error());
            }
            if (memory_id)
            {
                if (auto r = stmt->bind(3, *memory_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            std::vector<PendingMemory> out;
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
                out.push_back(PendingMemory{
                    .memory_id = stmt->column_text(0),
                    .title = stmt->column_text(1),
                    .body = stmt->column_text(2),
                });
            }
            return out;
        }

        // No blob/byte-range lookup needed, unlike source_text_for above —
        // a memory's own row already holds its full text, the same
        // "title + body" combination memory_fts indexes lexically.
        [[nodiscard]] std::vector<Batch> build_memory_batches(const std::vector<PendingMemory>& pending, int batch_size)
        {
            std::vector<Batch> batches;
            for (std::size_t offset = 0; offset < pending.size(); offset += static_cast<std::size_t>(batch_size))
            {
                const std::size_t batch_end = std::min(pending.size(), offset + static_cast<std::size_t>(batch_size));

                Batch batch;
                batch.pending_offset = offset;
                batch.texts.reserve(batch_end - offset);
                for (std::size_t i = offset; i < batch_end; ++i)
                {
                    batch.texts.push_back(pending[i].title + "\n\n" + pending[i].body);
                }
                batches.push_back(std::move(batch));
            }
            return batches;
        }
    } // namespace

    std::expected<int, Error> embed_memories(
        Database& db,
        const Embedding::Provider& provider,
        std::string_view representation,
        int batch_size,
        std::optional<std::string_view> memory_id,
        Threadix::Threadpool* pool,
        bool high_priority,
        WriteQueue* queue)
    {
        auto pending = find_pending_memories(db, representation, provider.model(), memory_id);
        if (!pending)
        {
            return std::unexpected(pending.error());
        }

        auto batches = build_memory_batches(*pending, batch_size);
        auto results = run_batches(provider, batches, pool, high_priority);

        // The HTTP round-trips in run_batches just above are
        // already complete by the time this runs, so ONLY the DB-write
        // tail below -- never the network I/O -- goes through the queue's
        // submit(). embed_memories "submits
        // only its write half," the N HTTP calls stay outside the queue
        // entirely (in inline mode this call runs synchronously on the
        // caller's own thread either way; the split matters once the
        // real writer thread is in use, so an embed pass's HTTP round-trips
        // never occupy that thread).
        return submit_embed_write(db, queue, [&](Database& write_db) -> std::expected<int, Error> {
            auto transaction = Transaction::begin(write_db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }

            int embedded_count = 0;
            for (std::size_t b = 0; b < batches.size(); ++b)
            {
                const auto& batch = batches[b];
                const auto& vectors = results[b];
                if (!vectors)
                {
                    return std::unexpected(vectors.error());
                }
                if (vectors->size() != batch.texts.size())
                {
                    return std::unexpected(
                        Error{.code = 0, .message = "embed_memories: provider returned a different vector count than requested"});
                }

                for (std::size_t i = 0; i < batch.texts.size(); ++i)
                {
                    const auto& mem = (*pending)[batch.pending_offset + i];
                    const auto& vec = (*vectors)[i];
                    const auto vec_blob = Embedding::vector_to_blob(vec);
                    const auto source_hash = kaarne::sha256_hex(batch.texts[i]);

                    if (auto r = insert_embedding(
                            write_db, "memory", mem.memory_id, representation, provider.model(), static_cast<int>(vec.size()), vec_blob,
                            source_hash);
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                    ++embedded_count;
                }
            }

            if (auto c = transaction->commit(); !c)
            {
                return std::unexpected(c.error());
            }
            return embedded_count;
        });
    }

    namespace
    {
        struct PendingWork
        {
            std::string owner_kind; // "plan" | "task"
            std::string owner_id;
            std::string title;
            std::string body;
        };

        // One scan over both work entities — they share a search corpus
        // (work_fts), so they share an embed pass. Mirrors
        // find_pending_memories' LEFT JOIN shape per arm.
        [[nodiscard]] std::expected<std::vector<PendingWork>, Error> find_pending_work(
            Database& db,
            std::string_view representation,
            std::string_view model,
            std::optional<std::string_view> owner_id)
        {
            const std::string sql = std::string(
                                         "SELECT 'plan', p.plan_id, p.title, COALESCE(p.summary, '') "
                                         "FROM plan p "
                                         "LEFT JOIN embedding e ON e.owner_kind = 'plan' AND e.owner_id = p.plan_id "
                                         "  AND e.representation = ?1 AND e.model = ?2 "
                                         "WHERE e.owner_id IS NULL AND p.superseded_by IS NULL") +
                (owner_id ? " AND p.plan_id = ?3" : "") +
                " UNION ALL "
                "SELECT 'task', t.task_id, t.title, COALESCE(t.body, '') "
                "FROM task t "
                "LEFT JOIN embedding e ON e.owner_kind = 'task' AND e.owner_id = t.task_id "
                "  AND e.representation = ?1 AND e.model = ?2 "
                "WHERE e.owner_id IS NULL" +
                (owner_id ? " AND t.task_id = ?3" : "");

            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, model); !r)
            {
                return std::unexpected(r.error());
            }
            if (owner_id)
            {
                if (auto r = stmt->bind(3, *owner_id); !r)
                {
                    return std::unexpected(r.error());
                }
            }

            std::vector<PendingWork> out;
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
                out.push_back(PendingWork{
                    .owner_kind = stmt->column_text(0),
                    .owner_id = stmt->column_text(1),
                    .title = stmt->column_text(2),
                    .body = stmt->column_text(3),
                });
            }
            return out;
        }

        [[nodiscard]] std::vector<Batch> build_work_batches(const std::vector<PendingWork>& pending, int batch_size)
        {
            std::vector<Batch> batches;
            for (std::size_t offset = 0; offset < pending.size(); offset += static_cast<std::size_t>(batch_size))
            {
                const std::size_t batch_end = std::min(pending.size(), offset + static_cast<std::size_t>(batch_size));

                Batch batch;
                batch.pending_offset = offset;
                batch.texts.reserve(batch_end - offset);
                for (std::size_t i = offset; i < batch_end; ++i)
                {
                    batch.texts.push_back(pending[i].title + "\n\n" + pending[i].body);
                }
                batches.push_back(std::move(batch));
            }
            return batches;
        }
    } // namespace

    std::expected<int, Error> embed_work(
        Database& db,
        const Embedding::Provider& provider,
        std::string_view representation,
        int batch_size,
        std::optional<std::string_view> owner_id,
        Threadix::Threadpool* pool,
        bool high_priority,
        WriteQueue* queue)
    {
        auto pending = find_pending_work(db, representation, provider.model(), owner_id);
        if (!pending)
        {
            return std::unexpected(pending.error());
        }

        auto batches = build_work_batches(*pending, batch_size);
        auto results = run_batches(provider, batches, pool, high_priority);

        // Same shape as embed_symbols/embed_memories -- only the
        // DB-write tail goes through the queue's submit(), the HTTP
        // round-trips above stay outside it entirely.
        return submit_embed_write(db, queue, [&](Database& write_db) -> std::expected<int, Error> {
            auto transaction = Transaction::begin(write_db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }

            int embedded_count = 0;
            for (std::size_t b = 0; b < batches.size(); ++b)
            {
                const auto& batch = batches[b];
                const auto& vectors = results[b];
                if (!vectors)
                {
                    return std::unexpected(vectors.error());
                }
                if (vectors->size() != batch.texts.size())
                {
                    return std::unexpected(
                        Error{.code = 0, .message = "embed_work: provider returned a different vector count than requested"});
                }

                for (std::size_t i = 0; i < batch.texts.size(); ++i)
                {
                    const auto& item = (*pending)[batch.pending_offset + i];
                    const auto& vec = (*vectors)[i];
                    const auto vec_blob = Embedding::vector_to_blob(vec);
                    const auto source_hash = kaarne::sha256_hex(batch.texts[i]);

                    if (auto r = insert_embedding(
                            write_db, item.owner_kind, item.owner_id, representation, provider.model(), static_cast<int>(vec.size()),
                            vec_blob, source_hash);
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                    ++embedded_count;
                }
            }

            if (auto c = transaction->commit(); !c)
            {
                return std::unexpected(c.error());
            }
            return embedded_count;
        });
    }

    std::expected<int, Error> embed_symbols(
        Database& db,
        const Embedding::Provider& provider,
        std::string_view representation,
        int batch_size,
        std::optional<std::int64_t> file_id,
        Threadix::Threadpool* pool,
        bool high_priority,
        std::mutex* unlock_during_network_io,
        std::function<void(std::chrono::milliseconds)> note_unlocked_ms,
        WriteQueue* queue)
    {
        auto pending = find_pending_symbols(db, representation, provider.model(), file_id);
        if (!pending)
        {
            return std::unexpected(pending.error());
        }

        auto batches = build_batches(db, *pending, representation, batch_size);
        if (!batches)
        {
            return std::unexpected(batches.error());
        }

        // run_batches
        // below is the network phase — see this function's own header
        // comment (Embeddings.hpp) for the full reasoning. `db` is not
        // touched again until the write loop after this, so there's
        // nothing left for `unlock_during_network_io` to protect while
        // it's released. RAII (not a bare unlock()/lock() pair) so an
        // exception escaping run_batches (std::bad_alloc from one of its
        // std::future/std::vector allocations, in principle — this
        // codebase's own error-handling discipline doesn't reach
        // into the standard library) still relocks before propagating,
        // rather than leaving the caller's own db_guard (DirectoryIndexJob.cpp)
        // -- which still believes it holds the lock -- heading toward a
        // double-unlock the next time IT unwinds.
        struct ScopedNetworkUnlock
        {
            std::mutex* mutex;
            std::function<void(std::chrono::milliseconds)>* note;
            std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
            explicit ScopedNetworkUnlock(std::mutex* m, std::function<void(std::chrono::milliseconds)>* n) : mutex(m), note(n)
            {
                if (mutex != nullptr)
                {
                    mutex->unlock();
                }
            }
            ScopedNetworkUnlock(const ScopedNetworkUnlock&) = delete;
            ScopedNetworkUnlock& operator=(const ScopedNetworkUnlock&) = delete;
            ~ScopedNetworkUnlock()
            {
                if (mutex != nullptr)
                {
                    mutex->lock();
                    if (*note)
                    {
                        (*note)(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started));
                    }
                }
            }
        };
        std::vector<BatchResult> results;
        {
            ScopedNetworkUnlock unlocked(unlock_during_network_io, &note_unlocked_ms);
            results = run_batches(provider, *batches, pool, high_priority);
        }

        // Writes stay strictly on the calling thread — every embed() call
        // may have run concurrently, but nothing touches the database until
        // every result is back, so Database/Statement never see concurrent
        // access.
        //
        // The write loop below is one Transaction, not N independent autocommit
        // INSERTs — a crash/BUSY partway through would leave some symbols embedded
        // and others not, with no way to tell short of a full re-scan. The
        // Transaction covers just the writes, begun strictly AFTER
        // run_batches (and after ScopedNetworkUnlock has already relocked
        // unlock_during_network_io above) and submitted through the queue —
        // so the HTTP round-trips stay fully outside both the transaction
        // and the queue's own job, exactly the "submit only the write half"
        // shape.
        return submit_embed_write(db, queue, [&](Database& write_db) -> std::expected<int, Error> {
            auto transaction = Transaction::begin(write_db);
            if (!transaction)
            {
                return std::unexpected(transaction.error());
            }

            int embedded_count = 0;
            for (std::size_t b = 0; b < batches->size(); ++b)
            {
                const auto& batch = (*batches)[b];
                const auto& vectors = results[b];
                if (!vectors)
                {
                    return std::unexpected(vectors.error());
                }
                if (vectors->size() != batch.texts.size())
                {
                    return std::unexpected(
                        Error{.code = 0, .message = "embed_symbols: provider returned a different vector count than requested"});
                }

                for (std::size_t i = 0; i < batch.texts.size(); ++i)
                {
                    const auto& sym = (*pending)[batch.pending_offset + i];
                    const auto& vec = (*vectors)[i];
                    const auto vec_blob = Embedding::vector_to_blob(vec);
                    const auto source_hash = kaarne::sha256_hex(batch.texts[i]);

                    if (auto r = insert_embedding(
                            write_db, "symbol", sym.symbol_id, representation, provider.model(), static_cast<int>(vec.size()), vec_blob,
                            source_hash);
                        !r)
                    {
                        return std::unexpected(r.error());
                    }
                    ++embedded_count;
                }
            }

            if (auto c = transaction->commit(); !c)
            {
                return std::unexpected(c.error());
            }
            return embedded_count;
        });
    }

    // ------------------------------------------------------------------
    // See the header.
    // The pending predicates below are the SAME ones find_pending_symbols/
    // find_pending_memories/find_pending_work use (LEFT JOIN on the
    // embedding PK; superseded memories and plans excluded), so the
    // backfill's "pending" is exactly what embed_* would embed.
    // ------------------------------------------------------------------
    namespace
    {
        // Same declarations exclusion as find_pending_symbols — a
        // partial file's symbols are never "pending forever" in embed_status
        // and the backfill never reads their (absent) bytes.
        constexpr std::string_view kPendingSymbolsFrom =
            "FROM symbol_current sc "
            "LEFT JOIN embedding e ON e.owner_kind = 'symbol' AND e.owner_id = sc.symbol_id "
            "  AND e.representation = ?1 AND e.model = ?2 "
            "LEFT JOIN file_state fs ON fs.file_id = sc.file_id "
            "WHERE e.owner_id IS NULL AND COALESCE(fs.analysis_mode, '') <> 'declarations'";

        constexpr std::string_view kPendingMemoriesFrom =
            "FROM memory m "
            "LEFT JOIN embedding e ON e.owner_kind = 'memory' AND e.owner_id = m.memory_id "
            "  AND e.representation = ?1 AND e.model = ?2 "
            "WHERE e.owner_id IS NULL AND m.superseded_by IS NULL";

        // Both work arms as one derived table w(k, id, title, body).
        constexpr std::string_view kPendingWorkTable =
            "(SELECT 'plan' AS k, p.plan_id AS id, p.title AS title, COALESCE(p.summary, '') AS body "
            " FROM plan p "
            " LEFT JOIN embedding e ON e.owner_kind = 'plan' AND e.owner_id = p.plan_id "
            "   AND e.representation = ?1 AND e.model = ?2 "
            " WHERE e.owner_id IS NULL AND p.superseded_by IS NULL "
            " UNION ALL "
            " SELECT 'task' AS k, t.task_id AS id, t.title AS title, COALESCE(t.body, '') AS body "
            " FROM task t "
            " LEFT JOIN embedding e ON e.owner_kind = 'task' AND e.owner_id = t.task_id "
            "   AND e.representation = ?1 AND e.model = ?2 "
            " WHERE e.owner_id IS NULL) w";

        [[nodiscard]] std::expected<std::int64_t, Error> count_with(
            Database& db, const std::string& sql, std::string_view representation, std::string_view model)
        {
            auto stmt = Statement::create(db, sql);
            if (!stmt)
            {
                return std::unexpected(stmt.error());
            }
            if (auto r = stmt->bind(1, representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, model); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            return *row ? stmt->column_int64(0) : 0;
        }
    } // namespace

    std::string_view embed_owner_family_name(EmbedOwnerFamily family) noexcept
    {
        switch (family)
        {
        case EmbedOwnerFamily::Symbol:
            return "symbol";
        case EmbedOwnerFamily::Memory:
            return "memory";
        case EmbedOwnerFamily::Work:
            return "work";
        }
        return "symbol"; // unreachable — every enumerator handled above
    }

    std::expected<PendingEmbeddingCounts, Error> count_pending_embeddings(Database& db, std::string_view representation, std::string_view model)
    {
        PendingEmbeddingCounts counts;
        auto symbols = count_with(db, "SELECT COUNT(*) " + std::string(kPendingSymbolsFrom), representation, model);
        if (!symbols)
        {
            return std::unexpected(symbols.error());
        }
        auto memories = count_with(db, "SELECT COUNT(*) " + std::string(kPendingMemoriesFrom), representation, model);
        if (!memories)
        {
            return std::unexpected(memories.error());
        }
        auto work = count_with(db, "SELECT COUNT(*) FROM " + std::string(kPendingWorkTable), representation, model);
        if (!work)
        {
            return std::unexpected(work.error());
        }
        counts.symbol = *symbols;
        counts.memory = *memories;
        counts.work = *work;
        return counts;
    }

    std::expected<std::vector<EmbeddingModelRows>, Error> list_embedding_models(Database& db)
    {
        auto stmt = Statement::create(
            db,
            "SELECT model, representation, owner_kind, COUNT(*) FROM embedding "
            "GROUP BY model, representation, owner_kind ORDER BY model, representation, owner_kind");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::vector<EmbeddingModelRows> out;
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
            out.push_back(EmbeddingModelRows{
                .model = stmt->column_text(0),
                .representation = stmt->column_text(1),
                .owner_kind = stmt->column_text(2),
                .count = stmt->column_int64(3),
            });
        }
        return out;
    }

    std::expected<EmbeddingChunk, Error> collect_pending_embedding_chunk(
        Database& db,
        EmbedOwnerFamily family,
        std::string_view representation,
        std::string_view model,
        int max_rows,
        std::string_view after_owner_kind,
        std::string_view after_owner_id)
    {
        if (max_rows < 1)
        {
            return std::unexpected(Error{.code = 0, .message = "collect_pending_embedding_chunk: max_rows must be >= 1"});
        }

        // Ordered by owner id so the chunk is deterministic; LIMIT keeps it
        // bounded. The LEFT JOIN alone is what makes a repeat call (a
        // resumed backfill) skip everything already written. The keyset
        // cursor (?4/?5: strictly after the previous chunk's last row) keeps
        // each call O(max_rows) on the owner table's primary key instead of
        // re-walking every already-embedded row before it — the read runs
        // under the caller's db lock (dispatch_mutex_), so this is what
        // keeps the lock hold short late in a large backfill. Empty cursor =
        // from the start ('' sorts before every id).
        std::string sql;
        switch (family)
        {
        case EmbedOwnerFamily::Symbol:
            sql = "SELECT 'symbol', sc.symbol_id, sc.qualified_name, sc.kind, sc.blob_id, sc.start_byte, sc.end_byte " +
                std::string(kPendingSymbolsFrom) + " AND sc.symbol_id > ?5 ORDER BY sc.symbol_id LIMIT ?3";
            break;
        case EmbedOwnerFamily::Memory:
            sql = "SELECT 'memory', m.memory_id, m.title, m.body " + std::string(kPendingMemoriesFrom) +
                " AND m.memory_id > ?5 ORDER BY m.memory_id LIMIT ?3";
            break;
        case EmbedOwnerFamily::Work:
            sql = "SELECT w.k, w.id, w.title, w.body FROM " + std::string(kPendingWorkTable) +
                " WHERE (w.k > ?4 OR (w.k = ?4 AND w.id > ?5)) ORDER BY w.k, w.id LIMIT ?3";
            break;
        }

        auto stmt = Statement::create(db, sql);
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        if (auto r = stmt->bind(1, representation); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(2, model); !r)
        {
            return std::unexpected(r.error());
        }
        if (auto r = stmt->bind(3, static_cast<std::int64_t>(max_rows)); !r)
        {
            return std::unexpected(r.error());
        }
        // Bound from owned strings: a default-constructed string_view has a
        // null data() and would bind SQL NULL — `id > NULL` matches nothing,
        // so "no cursor" must bind '' (sorts before every id), not NULL.
        const std::string cursor_kind(after_owner_kind);
        const std::string cursor_id(after_owner_id);
        if (family == EmbedOwnerFamily::Work)
        {
            if (auto r = stmt->bind(4, cursor_kind); !r)
            {
                return std::unexpected(r.error());
            }
        }
        if (auto r = stmt->bind(5, cursor_id); !r)
        {
            return std::unexpected(r.error());
        }

        EmbeddingChunk chunk;
        chunk.family = family;
        std::vector<PendingSymbol> symbols;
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
            chunk.owner_kinds.push_back(stmt->column_text(0));
            chunk.owner_ids.push_back(stmt->column_text(1));
            if (family == EmbedOwnerFamily::Symbol)
            {
                symbols.push_back(PendingSymbol{
                    .symbol_id = chunk.owner_ids.back(),
                    .qualified_name = stmt->column_text(2),
                    .kind = stmt->column_text(3),
                    .blob_id = stmt->column_text(4),
                    .start_byte = stmt->column_int64(5),
                    .end_byte = stmt->column_int64(6),
                });
            }
            else
            {
                // Same "title + \n\n + body" text embed_memories/embed_work
                // embed, so a backfilled vector equals a write-time one.
                chunk.texts.push_back(stmt->column_text(2) + "\n\n" + stmt->column_text(3));
            }
        }

        if (family == EmbedOwnerFamily::Symbol)
        {
            // Same source text embed_symbols uses (build_batches ->
            // source_text_for), one blob cache for the chunk.
            std::unordered_map<std::string, std::string> blob_cache;
            chunk.texts.reserve(symbols.size());
            for (const auto& sym : symbols)
            {
                auto text = source_text_for(db, sym, representation, blob_cache);
                if (!text)
                {
                    return std::unexpected(text.error());
                }
                chunk.texts.push_back(std::move(*text));
            }
        }
        return chunk;
    }

    std::expected<int, Error> write_embedding_rows(
        Database& write_db, std::span<const Vector::Key> keys, std::span<const std::vector<float>> vectors)
    {
        // Validate everything BEFORE the transaction: a short or empty answer
        // from the provider writes nothing at all.
        if (vectors.size() != keys.size())
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "vector store upsert: provider returned " + std::to_string(vectors.size()) + " vector(s) for " +
                    std::to_string(keys.size()) + " text(s); nothing written"});
        }
        for (const auto& vec : vectors)
        {
            if (vec.empty())
            {
                return std::unexpected(Error{.code = 0, .message = "vector store upsert: provider returned an empty vector; nothing written"});
            }
        }
        if (keys.empty())
        {
            return 0;
        }

        auto transaction = Transaction::begin(write_db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        auto stmt = Statement::create(
            write_db,
            "INSERT INTO embedding (owner_kind, owner_id, representation, model, dim, vec, source_hash, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, {NOW}) "
            "ON CONFLICT(owner_kind, owner_id, representation, model) DO NOTHING");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }

        int inserted = 0;
        for (std::size_t i = 0; i < keys.size(); ++i)
        {
            const auto vec_blob = Embedding::vector_to_blob(vectors[i]);
            if (auto r = stmt->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(1, keys[i].owner_kind); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, keys[i].owner_id); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(3, keys[i].representation); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(4, keys[i].model); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(5, static_cast<std::int64_t>(vectors[i].size())); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind_blob(6, vec_blob); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(7, keys[i].source_hash); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error()); // Transaction's destructor rolls the whole batch back
            }
            inserted += write_db.changes() > 0 ? 1 : 0;
        }

        if (auto c = transaction->commit(); !c)
        {
            return std::unexpected(c.error());
        }
        return inserted;
    }

    std::expected<int, Error> write_embedding_chunk(
        Database& write_db,
        const EmbeddingChunk& chunk,
        const std::vector<std::vector<float>>& vectors,
        std::string_view representation,
        std::string_view model)
    {
        // Validate everything BEFORE the transaction: a short or empty
        // answer from the provider writes nothing at all.
        if (vectors.size() != chunk.texts.size() || chunk.owner_ids.size() != chunk.texts.size() ||
            chunk.owner_kinds.size() != chunk.texts.size())
        {
            return std::unexpected(Error{
                .code = 0,
                .message = "write_embedding_chunk: provider returned " + std::to_string(vectors.size()) + " vector(s) for " +
                    std::to_string(chunk.texts.size()) + " text(s); nothing written"});
        }
        for (const auto& vec : vectors)
        {
            if (vec.empty())
            {
                return std::unexpected(Error{.code = 0, .message = "write_embedding_chunk: provider returned an empty vector; nothing written"});
            }
        }
        return write_embedding_rows(write_db, Vector::keys_for_chunk(chunk, representation, model), vectors);
    }

    std::expected<std::int64_t, Error> purge_embeddings_for_models(
        Database& write_db, const std::vector<std::string>& models, std::string_view keep_model, std::optional<std::int64_t> expected_count)
    {
        for (const auto& model : models)
        {
            if (model == keep_model)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "purge_embeddings_for_models: refusing to delete rows of the current model \"" + model + "\"; nothing deleted"});
            }
        }
        if (models.empty())
        {
            return 0;
        }

        auto transaction = Transaction::begin(write_db);
        if (!transaction)
        {
            return std::unexpected(transaction.error());
        }
        if (expected_count.has_value())
        {
            auto count_stmt = Statement::create(write_db, "SELECT COUNT(*) FROM embedding WHERE model = ? AND model <> ?");
            if (!count_stmt)
            {
                return std::unexpected(count_stmt.error());
            }
            std::int64_t present = 0;
            for (const auto& model : models)
            {
                if (auto r = count_stmt->reset(); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = count_stmt->bind(1, model); !r)
                {
                    return std::unexpected(r.error());
                }
                if (auto r = count_stmt->bind(2, keep_model); !r)
                {
                    return std::unexpected(r.error());
                }
                auto row = count_stmt->step();
                if (!row)
                {
                    return std::unexpected(row.error());
                }
                present += *row ? count_stmt->column_int64(0) : 0;
            }
            if (present != *expected_count)
            {
                return std::unexpected(Error{
                    .code = 0,
                    .message = "purge_embeddings_for_models: the named model(s) hold " + std::to_string(present) + " row(s) now, not the confirmed " +
                        std::to_string(*expected_count) + "; nothing deleted"});
            }
        }
        auto stmt = Statement::create(write_db, "DELETE FROM embedding WHERE model = ? AND model <> ?");
        if (!stmt)
        {
            return std::unexpected(stmt.error());
        }
        std::int64_t deleted = 0;
        for (const auto& model : models)
        {
            if (auto r = stmt->reset(); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(1, model); !r)
            {
                return std::unexpected(r.error());
            }
            if (auto r = stmt->bind(2, keep_model); !r)
            {
                return std::unexpected(r.error());
            }
            auto row = stmt->step();
            if (!row)
            {
                return std::unexpected(row.error());
            }
            deleted += write_db.changes();
        }
        if (auto c = transaction->commit(); !c)
        {
            return std::unexpected(c.error());
        }
        return deleted;
    }
} // namespace kaarne::Storage
