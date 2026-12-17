# Vector store backend: remote, a hosted vector API

Code: `src/kaarne/Storage/RemoteVectorStore.{hpp,cpp}`. Seam: `src/kaarne/Vector/Store.hpp`.

The remote backend is **off by default** and opt-in per instance. Local-only stays the default. It targets a Turbopuffer-shaped API: namespaces, rows upserted and deleted by id, and an ANN query by
vector.

## Privacy

A request carries **vectors and opaque owner ids only**:

```
POST /v2/namespaces/<ns>        {"upsert_rows": [{"id": "<owner id>", "vector": [...]}], "deletes": ["<owner id>"], "distance_metric": "cosine_distance"}
POST /v2/namespaces/<ns>/query  {"rank_by": ["vector", "ANN", [...]], "top_k": n}
```

* There is no text, no attribute, no filter, and no server-side embedding. The text still goes only to the configured
  embedding endpoint, as before.
* The owner kind and representation are not sent as attributes. They are part of the namespace name, so a query
  needs no filter: `kaarne-<instance key>-<model slug>-<sha8 of model>-<owner kind>-<representation>-d<dim>`. The
  instance key is 16 random hex digits, minted each time the instance moves to remote or its URL changes. Owner ids
  are Kaarne's content hashes or random hex ids. A row whose id is longer than 64 characters or not printable ASCII is
  never sent.
* **The API key is never stored.** The setting holds the **name** of an environment variable (`remote_key_env`). The
  key is read from the daemon's environment when a request is sent, goes only into the `Authorization: Bearer` header,
  and is replaced by `<redacted>` in every error text, including a server's echo of the header. A name starting with
  the product's own environment-variable prefix is refused, because it could point the remote at Kaarne's own token.
* Plain `http://` is accepted only for a loopback host (127.0.0.1, localhost, ::1). Anything else must be `https://`.

## Setting (owner-only)

Three `kaarne_meta` rows. There is no schema step and the schema version is unchanged:

| Row | Values | Default |
|---|---|---|
| `instance.vector_store` | `main` \| `pgvector` \| `remote` | `main` |
| `instance.vector_store.remote_url` | `http(s)://host[:port]`, no path | empty |
| `instance.vector_store.remote_key_env` | an env var NAME, `[A-Za-z_][A-Za-z0-9_]*` | empty |

`GET/PUT /api/instance/vector-store` are admin-only for both read and write, like `test-pg-root`. The body uses
`vectorStore`, `remoteUrl` and `remoteKeyEnv`. GET also answers `backend` and `reason` (`choose_vector_backend`) and
`remoteKeyEnvSet` (whether the named variable is set in the daemon's environment; its value is never returned).
Agents never choose the backend. A refused PUT is a 400 and writes nothing.

`main` keeps the pgvector behaviour: the main database, ranked by pgvector when the Postgres extension and its mirror are
there. `pgvector` behaves the same way, and `choose_vector_backend` prefixes its reason with `vector_store=pgvector but`
when pgvector is not in use.

## Writes: the outbox

`embedding` stays the **source of truth**. Every write is `MainDbVectorStore`'s. Moving the setting to `remote`
(`set_instance_vector_store`, one transaction) creates, lazily:

* `kaarne_vector_outbox` (seq, owner_kind, owner_id, representation, model, dim);
* three triggers `kaarne_vector_outbox_{insert,update,delete}` (AFTER INSERT/UPDATE/DELETE ON embedding). These
  capture every writer in its own statement: the store's upsert, `Embeddings.cpp`'s direct embed INSERT,
  `remove_owner`, the purge of other models' vectors, and the code-index reset. This is the pgvector approach, and no writer changed;
* one outbox row per vector already in `embedding`, so the new namespace family starts complete.

Moving away from `remote` drops the table and the triggers. A URL change starts a new namespace family and queues
everything again. A key-env change keeps both.

**The pump** (`run_remote_vector_sync`, one thread in the dashboard daemon, `Server::remote_vector_sync_thread_`) runs
every 5 s. A WriteQueue job resolves the setting and collects up to 256 outbox rows against `embedding` *as it is
now*: a key whose row exists is an upsert of its current vector, and a key whose row is gone (or changed dimension)
is a delete in the namespace it was in. The HTTP send runs with **no lock and no job held**. A second job then clears
the rows it covered (`seq <= max`). A failed send keeps the batch and backs off, doubling up to 5 minutes, logging one
line per distinct reason, with the key redacted. Upserts and deletes are idempotent, so a batch that half-landed is
simply sent again. The thread joins in `~Server()` before the write queue drains. A send in flight is bounded by its
HTTP timeouts (2 s connect, 5 s read).

A vector never outlives its row silently. The delete waits in the outbox until it is sent, and
until then the stale remote row cannot surface (see below).

## Reads: candidates from the remote, scores from `embedding`

**No network under a lock.** `Vector::default_store()` never sends a request. The search tool and `GET /api/search`
read the setting under `dispatch_mutex_`, release it to embed the query, and in that same unlocked window fetch the
remote's top 256 per owner kind the scope ranks (`prefetch_remote_candidates`). Then they search through a
`RemoteVectorStore` that holds the prefetch and sends nothing. Every other caller (recall, the backfill job) ranks on
the main database, which still holds every vector.

`RemoteVectorStore::top_k` with no candidate list:

1. takes the remote's candidate ids, plus the ids still in the outbox (written but not yet sent), so a fresh vector
   ranks at once;
2. rescores every candidate on its `embedding` blob through `MainDbVectorStore` (repo scope included). A candidate
   with no local row (deleted, not yet sent) drops out here. The cosines are therefore exactly the main store's;
3. **uses that answer only when it settles the top k**: at least k hits, the k-th above 0 (a row the remote does not
   hold, such as a zero or other-dimension vector, scores 0), strictly above the page floor (1 − the last row's
   distance, with a 1e-4 margin for float rounding) when the remote returned a full page, and no tie among the first
   k + 1. Only the main scan knows the row order that breaks a tie;
4. otherwise answers with the exact main scan.

A candidate list ranks by brute force over the list, as on every backend. An empty, zero or non-finite query goes to
the main store.

**Fallback.** A misconfiguration (setting not remote, no URL or key-env name, env var unset or empty,
https without TLS, a storage backend other than SQLite, outbox missing), a failed prefetch (server down, any HTTP
4xx/5xx, a malformed answer) or a prefetch for another query all mean the **main backend answers**, with a named
reason. Because the main database holds every vector, search stays semantic. The tool's summary says
`(vector store: remote unavailable, ranked on the main database — <reason>)`. The tool payload and `GET /api/search`
carry `vectorStore: {backend: "main", reason}`, or `{backend: "remote", remoteAnswers: n}` when the remote was used.
`choose_vector_backend(db)` answers `remote` only when `resolve_remote_vector_store` finds it usable. Otherwise its
reason starts with `vector_store=remote but <why>; `.

## Gaps and costs

* **TLS:** this build's cpp-httplib has no OpenSSL (`CPPHTTPLIB_OPENSSL_SUPPORT` is not defined), so an `https://` URL
  resolves to `main` with that reason. Today the remote is reachable only through a loopback `http://` endpoint, such
  as a local TLS-terminating proxy. Building httplib with OpenSSL lifts this with no code change.
* **SQLite only:** the outbox DDL is SQLite's. On Postgres the setter refuses `remote`, and the resolver says why.
  A Postgres outbox (plpgsql triggers as in the pgvector backend) is a follow-up.
* **Old namespaces are not deleted.** A new namespace family (re-enabling remote, or a URL change) leaves the previous
  one at the provider, and moving away from remote leaves the current one. Delete those at the provider. Queries never
  read them.
* Search pays up to four remote queries (one per owner kind) per semantic search, in the unlocked window. Each has a
  2 s connect and 5 s read timeout, and the prefetch stops at the first failure.
* Remote recall is the provider's ANN. With the exactness rule, an approximate miss can only make the answer fall back
  to the exact scan, or miss a row that the provider ranked below the page floor. The contract tests run against an
  exact fake.
* The outbox holds one row per changed vector until it is sent. A model purge queues one delete per row.
* No Settings page yet: the owner sets it through `PUT /api/instance/vector-store`.
* **Export/import:** `kaarne_vector_outbox` is a base table, so an export taken while `vector_store=remote` carries it.
  A fresh target does not have the table, and the import refuses with "kaarne_vector_outbox (not in the target)". Set
  `vector_store=main` before exporting, which drops the table. The pgvector backend's `kaarne_vector` mirror has the same gap on Postgres.
  `StorageExport` was left unchanged here.
