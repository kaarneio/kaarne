# Kaarne configuration (`config.json`)

Kaarne's machine-level settings live in `config.json` under the kaarne home
(`%USERPROFILE%\.kaarne\config.json` on Windows, `~/.kaarne/config.json`
elsewhere; a private `KAARNE_HOME` has its own). Almost every key can also be
set by an environment variable, which wins over the file. A present but
unparseable value at one tier is treated as unset and falls through to the next
tier. The code is the reference: `src/kaarne/Orchestrator/RootsConfig.hpp`
documents each key next to its resolver.

This page starts with the memory settings. Other keys are documented in
`RootsConfig.hpp` for now.

## Memory

### `memory.superseded_retention_days`

How many days a **superseded** memory is kept after it was superseded and after
it last surfaced, before it is purged. A purged memory leaves a tombstone.
Current (non-superseded) memories are never purged.

| | |
|---|---|
| config.json | `{"memory": {"superseded_retention_days": 28}}` (a nested object) |
| environment | `KAARNE_MEMORY_SUPERSEDED_RETENTION_DAYS=28` (wins over the file) |
| default | `28` |
| `0` | keep forever: the sweep does nothing |
| range | a whole number `>= 0`; anything above `36500` is clamped to `36500` |
| applies | on the next hourly tick, no restart |

**Who runs it.** The dashboard (HTTP) daemon checks once an hour, on the same
thread as the periodic backup (`Storage/PeriodicBackup.hpp`). The check runs
right after the tick's backup step, and only when that step left a snapshot
that still holds the rows (a backup was taken, or skipped because nothing had
changed). After a failed backup, nothing is purged. Each tick writes one line to
`.kaarne/server.log`:

```
memory-retention pruned=3 retention_days=28 cutoff="2026-09-27 10:00:00" superseded=41 stamped=0 unstamped=0 kept_young=30 kept_surfaced=6 kept_referenced=2 deferred=0 ids=1a2b3c4d,...
```

**The rule.** The cutoff is now minus N days. A memory is purged only when all
of these hold (`Storage/MemoryRetention.hpp`):

1. It is superseded.
2. It was created on or before the cutoff.
3. It was superseded on or before the cutoff. The retention clock starts when
   `remember(supersedes=…)`, `memory(action="update", supersededBy=…)` or
   `distill` supersedes it. If a superseded memory has no clock yet, the first
   real pass starts the clock and does not purge that memory.
4. It has not surfaced since the cutoff. Surfacing means a digest or recall
   (`memory_served`) or a `memory(action="get")` of it, which records the
   read with `record_memory_access`.
5. No memory that is kept points at it through `superseded_by`.

At most 500 memories are purged per pass. Any others wait for the next tick.

**Upgrading.** Schema v115 starts the clock of every memory that is already
superseded at upgrade time. So nothing can be purged until N days after the
upgrade. Run the dry run before then to see what will go.

**What is kept.** A tombstone `{memory_id, kind, title, superseded_by,
visibility, author, workspace, repo, created_at, pruned_at}` stays in
`memory_tombstone`. Ids that point at a purged memory still resolve: a
`work_link` from a question or plan, or an older tombstone's `superseded_by`.
`memory(action="get")` on a purged id, or on its 8-character prefix, returns
`{pruned: true, tombstone, currentSuccessor}`. Visibility works as it does for
a live memory: another principal's private tombstone reads as "no memory with
id". `currentSuccessor` is named only when you can see it. A tombstone has no
body. Search, digest and recall never show it.
The row, its links, its search entry, its embeddings and its served-ledger
rows are removed. `memory(action="export")` is unchanged: a superseded memory
is exported in full until the pass that purges it. Tombstones are not exported.
To restore a purged memory, import a backup or an export that holds it; the
tombstone is then dropped.

**By hand.**

```
kaarne memory prune --dry-run [--retention-days N]         # list what would go; writes nothing
kaarne memory prune --confirm-delete [--retention-days N]  # purge now
```

Without `--retention-days`, the command uses the setting above.
