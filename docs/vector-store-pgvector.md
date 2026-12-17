# Vector store backend: pgvector

Code: `src/kaarne/Storage/PgVectorStore.{hpp,cpp}`. Seam: `src/kaarne/Vector/Store.hpp`.

## When it is selected

`Vector::default_store()` is a selecting store (`Storage::SelectingVectorStore`). It decides on every call, from
the connection it is handed:

| Storage | `vector` extension in the database | This schema's `kaarne_vector` table | Ranking (`top_k`) |
|---|---|---|---|
| SQLite | (not applicable) | (not applicable) | main: `embedding` blob, brute-force cosine |
| Postgres | not installed | (never built) | main |
| Postgres | installed | not built yet | main. The next vector write through the store builds it. |
| Postgres | installed | built | pgvector |

`Storage::choose_vector_backend(db)` returns the backend (`main` or `pgvector`) and the reason, for example
``pgvector unavailable: the `vector` extension is not installed in this database (an administrator runs CREATE
EXTENSION vector)``. No setting chooses the backend. Search, the backfill job and the delete paths do not know which
backend answered.

The extension is **never required**. Kaarne does not run `CREATE EXTENSION`: the extension is database-wide and needs
privileges, so installing it is the administrator's job. A daemon starts, writes and searches without the extension.
If the side table cannot be built, every write still lands in `embedding` and the backend stays `main`. The reason
from `choose_vector_backend` names the failure.

## Schema: no migration, no schema version

`embedding` keeps its shape. Its blob stays the **source of truth** on every backend. `PgVectorStore::prepare` builds
the following lazily, inside a SAVEPOINT in the caller's write job, using `IF NOT EXISTS` / `OR REPLACE`. Nothing is
added to `Schema.cpp` or `PgSchema.cpp`.

* `kaarne_vector`: one row per `embedding` row, with the same primary key (owner_kind, owner_id, representation,
  model), plus `dim`, `pgvec <ext>.vector` and the identity column `seq` that render adds. `kaarne_vector_scope` is an
  index on (owner_kind, representation, model, dim).
* `kaarne_blob_vector(bytea)`: an IMMUTABLE SQL function that decodes the little-endian float32 blob bit for bit
  (subnormals and -0 included). It returns NULL when there is nothing to rank: an empty vector, a NaN or infinity
  (pgvector rejects them), or all zeros.
* `kaarne_vector_sync()` and three row triggers `kaarne_vector_sync_{ins,upd,del}` (AFTER INSERT/UPDATE/DELETE ON
  embedding). They mirror every writer in the writer's own statement and transaction: the store's upsert,
  `Embeddings.cpp`'s direct embed INSERT, the code-index reset DELETE, `remove_owner` and the purge of other models' vectors. So a mirror
  row never outlives its `embedding` row, and no writer had to change.
* The first build also backfills the rows `embedding` already holds, oldest first, and drops any stray mirror rows.

**Why a side table rather than a column on `embedding`:** adding a column would change a core table's shape on one
backend only. That is a schema step. A pg-only table plus triggers keeps `embedding` identical on both backends. The
trigger is the price: without it, the two writers that bypass the store would leave stale vectors in the mirror.

**Dimensions:** `vector(n)` needs a fixed `n`, but two models of different dimensions coexist during a model
switch. So `pgvec` is an untyped `vector` with one **partial expression index per dimension**:
`CREATE INDEX kaarne_vector_hnsw_<n> ON kaarne_vector USING hnsw ((pgvec::vector(n)) vector_cosine_ops) WHERE dim = n`.
This is pgvector's own recipe for mixed dimensions. A write builds the index the first time it writes a vector of a
new dimension n. Dimensions above 2000 (pgvector's HNSW limit for `vector`) get no index and use the exact scan.

All pgvector names are qualified with the extension's own schema, taken from `pg_extension`. A Kaarne connection's
`search_path` contains only its own schema.

## When the extension is dropped

An administrator's `DROP EXTENSION vector CASCADE` removes what depends on the `vector` type: the `kaarne_blob_vector`
function and the `pgvec` column (and with it the HNSW indexes). It does not remove `kaarne_vector_sync()` or the three
triggers ON `embedding`, so without a repair every INSERT/UPDATE of `embedding` would fail with
`column "pgvec" ... does not exist` or `function kaarne_blob_vector ... does not exist`.

* **Detection.** `probe()` reports `stale_mirror` when the extension is not installed but the schema still has
  `kaarne_vector_sync()` or the `kaarne_vector` table. `choose_vector_backend` then answers `main` and the reason says
  so: ``the `vector` extension is not installed ... ; schema S still has the kaarne_vector mirror of a dropped
  extension (trigger function and table), which the next vector write removes``.
* **Repair.** The next write through the store (`upsert`, `remove_owner`, `purge_model`; on Postgres the selecting store
  routes all three through `PgVectorStore`) drops the three triggers, both functions and the side table in a savepoint,
  so it works inside the caller's transaction and its failure is only noted. The side table is derived data; nothing in
  `embedding` is touched. A delete never builds a mirror, it only removes a dead one.
* **Writers that bypass the store** (`Embeddings.cpp`'s direct INSERT, the code-index reset) are covered by a guard at
  the top of the sync function: it returns at once when `kaarne_blob_vector(bytea)` no longer exists. Functions built
  before this fix have no guard, so those writers keep failing until the first store write has repaired the schema.
* **The extension comes back** before any store write: the leftover table has no `pgvec` column, so the probe reports
  the mirror as incomplete (backend `main`, reason named), and the next vector write drops that table and rebuilds
  the whole mirror, backfilled from `embedding`.
* **Cost.** On Postgres a `remove_owner`/`purge_model` through the selecting store now runs one probe query first
  (as an `upsert` already did).

`hnsw.iterative_scan` and `hnsw.ef_search` are session settings (`SET`, not `SET LOCAL`), set immediately before each ANN
statement from that call's own k. A value from an earlier call therefore never decides a later ranking, and no other
statement on a Kaarne connection uses an HNSW index. The settings are not reset afterwards; they stay on the pooled
connection with no effect on any other query.

## Index choice: HNSW, not IVFFlat

* HNSW needs no training data. IVFFlat's lists are fixed when the index is built from the rows present at that time,
  but Kaarne builds the index when the first vectors of a dimension arrive, at which point there are almost no rows.
* pgvector 0.8's iterative index scans (`hnsw.iterative_scan = strict_order`) keep reading past rows that a filter
  rejects. Every Kaarne query filters on owner kind, representation and model.
* HNSW has the better recall/speed trade-off at the sizes the design names (100k rows and up). The cost is a slower
  build and more memory. Neither matters at one index per dimension.

## How `top_k` ranks

* **Exact (the default).** The query orders `kaarne_vector` by
  `CASE WHEN dim = n AND pgvec IS NOT NULL THEN pgvec <=> q ELSE 1 END, owner_id, seq` and fetches k + 16 rows, joined to
  `embedding` for the blob. Each fetched row is then rescored with `Embedding::cosine` on that blob, with a stable
  sort. The cosine values are therefore exactly the main store's, and so is the contract's behaviour:
  * equal scores come back in owner_id order. That is the order the main store's statement returns on Postgres,
    where its plan walks `embedding`'s primary key, so the two stores agree on ties. Measured: the first Postgres run,
    which broke ties by insertion order, failed the tie case of the brute-force contract test;
  * a zero or wrong-length vector scores 0 (distance 1);
  * a negative cosine ranks below those rows.

  The 16-row margin exists because pgvector computes the distance in float and Kaarne in double: a near-tie can only
  swap order inside the fetched window.
* **HNSW (approximate)** is used when the call passes no candidate list, the side table holds at least `ann_min_rows`
  rows (default 20000, from `pg_class.reltuples`), pgvector is 0.8 or newer, and n ≤ 2000. It runs with `hnsw.ef_search`
  set to clamp(k + 16, 40, 1000). Hits are rescored the same way. If the index returns fewer than k rows, the exact
  scan answers instead. That happens with filtered rows, or with zero and wrong-length vectors, which the index does
  not hold.
* **A candidate list** (`candidate_owner_ids`, the "accurate cosine for a lexical hit outside the top-K" call) is
  ranked by the main store's brute force. The list bounds the work, so an index buys nothing there.
* An empty, all-zero or non-finite query goes to the main store, which gives every row the same score.

`PgVectorStore::top_k` on a database where the backend is not ready returns `pgvector: unavailable: <reason>`. Search
handed that store answers lexically and says `semantic unavailable`. The selecting store never routes a
call to pgvector unless the backend is ready.

## Costs and gaps

* On Postgres, every `top_k` and every upsert through the selecting store first runs one probe query (pg_extension,
  `to_regclass`, reltuples). The result is not cached per connection, because connections are reused. SQLite runs no
  probe.
* The first build and each new-dimension index run inside a write job. On a large existing `embedding` table, the
  backfill and the HNSW build can take seconds to minutes, and writes wait for them.
* A failed build is retried on every later vector write. That costs one failing DDL in a savepoint each time; the most
  recent failure is reported in the reason.
* Only the HNSW path is approximate. Its recall is pgvector's, and the contract tests pin the exact path. The HNSW test
  forces the index with `enable_seqscan = off` and checks that it agrees with the exact scan on a 200-row corpus.
