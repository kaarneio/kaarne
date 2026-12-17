# Build test scopes — `build action=test scope=quick|touched|cases`

The Implementer's light self-check. The lane-branch workflow adds
`base` and the `scope='lane'` attestation (§1a). `scope=cases` is a third scope that runs exactly the cases a doctest `-tc`
pattern names (§1c).

**What it is not:** a gate for main. Nothing leaves the full merge gate. The Verifier's full `build action=test` (web + concurrent +
exclusive) stays mandatory before main, and it is still the only job that
records `scope='full'`. A scoped job never does; with an explicit `base` it
records a `scope='lane'` row, which admits a merge into a lane branch only.

Reproducing a load-dependent failure by generating CPU load? Use at most 8 BELOW_NORMAL,
self-expiring burners, only on a quiet machine, never under the gate lock.

## 1. The job

| | `scope="quick"` | `scope="touched"` |
|---|---|---|
| doctest cases | the reviewed quick set Q (cases tagged `KAARNE_QUICK`) | Q + the **concurrent** cases of every impacted test file (§3) |
| exclusive cases | never | only the exclusive cases of a test file the change touched **directly**: one `-sf` run, alone, under the gate lock |
| web | the gate's full web phase, only when a `webTest.paths` file changed | same |
| desktop | the `desktop` cargo phase, only when a `desktopTest.paths` file changed (§9) | same |
| gate lock | never (a concurrent-phase slot, FIFO against the gate queue -- §1b) | only for the exclusive step above (a priority ticket -- §1b) |
| attestation | never `scope='full'`; `scope='lane'` only with `base` (§1a) | same |

**Parameters.** `build action="test" scope="quick"|"touched" [base=<sha|ref>]` (and
`scope="cases" cases=<pattern> [repeat=1..3]`, which is its own job: §1c). Invalid params
(no row): `scope` on `configure`/`build`/`all`; any other value (`"full"`
included — the full gate is a plain `test` with no `scope`); `targets` together
with a scope; a plain `test` with a target starting `scope=` (reserved); a
profile without a phased gate (`.kaarne/build.json` `gate.phases` with
`concurrentArgs` and `exclusiveArgs` — the scoped job reuses them); `base`
without a scope or on another action; a `base` the worktree cannot resolve to a
commit (§1a).

**Encoding (no schema change).** The row is `action="test"` with
`targets_json` `["scope=quick"]` or `["scope=touched"]` — the pattern
`webtest scope=browser` set. Every reader derives the scope from the row
(`TestScope::kind_from_targets_json`, `test_scope_of_row` in ToolsBuild.cpp):
status, cancel, the queue reason, the restart re-enqueue. With a `base` the
array is `["scope=touched","base=<40-hex>"]` (`TestScope::base_from_targets_json`).

**Scheduling.** Class Test, but its own per-worktree bucket
`w:<normalized worktree>|scoped` with capacity 1: a scoped job never waits
behind (nor holds up) the repo's full `test` jobs, and one self-check runs per
worktree at a time. It has no machine-wide gate position
(`row_takes_gate_lock` is false for a scoped row). Machine-wide it is bounded
by the concurrent-phase slots (`test_concurrency_concurrent`, default 4),
which never run while the gate lock is held; how its two steps queue against
the full gates' tickets is §1b.

**Steps (one row, one log).**

0. *Selection* — bounded git reads, nothing spawned: the changed paths (§3),
   the include-impact map of the worktree's own `tests/*.cpp`, the selection.
   The log carries one `Kaarne: SCOPE ...` line per changed path with its rule.
1. `web` — `run_gate_web_phase` (Node probe, `webTest.command`, verdict),
   only when a web path changed; else a `skipped` record ("no web file
   changed"). A red web phase ends the job red before any slot is taken.
   *Choice:* the full web phase (≈ 60 s), not "touched files + importers":
   it is correct by construction and cheap enough (findings §4.3).
2. `quick` — waits for a concurrent-phase slot (a FIFO reader with its own
   ticket, §1b), then runs the launcher's test
   step with `KAARNE_TEST_ARGS=<concurrentArgs> --kaarne-quick
   [--kaarne-files=a_test.cpp,b_test.cpp] -tse=known_flaky`. Banner: `Kaarne:
   GATE-SLICES phase 1/N "quick" (KAARNE_TEST_ARGS=...) -- scope=...: no gate
   lock, no exclusive phase, no full attestation`.
3. `touched-exclusive` — `scope=touched` only, only when a directly changed
   `tests/*.cpp` names an exclusive description, and only when `quick` is
   green: GATE-FIFO *priority* ticket (§1b) → gate lock (`owner.txt ... phase=exclusive`) →
   drain → `KAARNE_TEST_ARGS=<exclusiveArgs> -sf=*\a_test.cpp,*/a_test.cpp
   -tse=known_flaky` → release. Skipped (with the reason in the log and the
   record) otherwise.

### 1a. `base` and the lane attestation (LANE-BRANCH L3)

* **`base`** — a sha or ref the worktree resolves to a commit (`git rev-parse
  <base>^{commit}`; refused with no row otherwise, and a value starting `-` is
  refused). A lane Verifier passes the lane tip. It replaces the merge-base
  with the primary tip as the diff base of the touched set (§3): the change is
  `base` → the working tree (committed + staged + unstaged + untracked), and
  the primary checkout is not consulted (`selection.diff.baseRef` =
  `lane base <sha>`). Without `base` nothing changes from T7.
* **The row.** A scoped job that ends `green` (every step green, `status`
  `succeeded`) **and** carries a `base` records ONE `gate_attestation` row
  through the same `judge_and_record_gate_attestation` a full job uses:
  `scope='lane'`, `source='build_job'`, `base_sha` = the resolved base,
  `commit_sha` = the worktree HEAD, `build_job_id` set, `cases_total` = the
  light job's count (the quick step, plus the touched-exclusive step's when it
  ran — the sum). Skipped, with the reason in `summary.attestation`: no owning
  session; the worktree HEAD moved during the job; no 0-failed summary; **no
  base** (`skipped: no base -- a lane row needs the lane tip`). A red or
  inconclusive job records nothing. A lane row never touches the full
  watermark (`latest_gate_attestation_case_count` filters `scope='full'`) and never
  admits a merge into main (L1).
* **Filter detector.** The judgement refuses a doctest filter option on the
  job's command lines (`-tc=`, `-ts=`, `-sf=` and their excludes). For a lane
  row it ignores exactly the job's OWN selection tokens
  (`TestScope::selection_flag_tokens`: the `-tse=known_flaky` marker and the
  exclusive step's `-sf=...` token) — compared token for token, so any other
  filter option (a real `-tc=`) still refuses the lane row. A would-be
  `scope='full'` row gets no allowance: any filter option still refuses it.
* **Manual attest.** `build action=attest gateLog=<a light job's log>` is still
  refused — as a filtered run (the marker is not allowed there), and
  independently `GateAttestationStore` refuses a manual lane row (L1). A
  manual lane row does not exist.
* **Change row (GOALS-AS-VERSIONS) — decision.** A lane attestation writes the
  same best-effort `gated` `change` row as a full one
  (`record_gated_change_best_effort`), with `base_sha` = the lane tip (not the
  primary tip), `attestation_id` = the lane row, and a Verifier's `approve`
  review on the task. Why: the lane Verifier's light gate IS its approval of
  the task for the lane merge (the Verifier's own-job rule applies), and the
  change row is the "this sha was gated against that base" version history. The
  row stays `gated` until a landing flips it; a lane row never lands on main
  by itself.

**Verdict.** The steps' own, no single-red rerun chain: `red` on a watchdog
line, a crash/hang reason, or any failed case; `inconclusive` when `quick`
printed no summary, the exclusive step was wanted but did not run, or the job
failed/was cancelled while the cases passed (e.g. the canary); else `green`.

**Status / summary fields** (`build action=status|wait`):

* every test row: `scope` = `"full"` | `"quick"` | `"touched"` (webtest rows:
  `"web"` | `"browser"`; others null) — only `"full"` is an attestation
  candidate;
* `targets`: `["scope=quick"]` | `["scope=touched"]`;
* `summary.scope`, `summary.attestation` = `"attested scope=lane <id>"`, or
  `"skipped: <reason>"` (a lane attempt that did not record), or, with no
  `base`, `"skipped: no base -- a lane row needs the lane tip ..."` after a
  green run (`"not applicable: ..."` before it / on a red one),
  `summary.gateLockTaken`, `phases[]` (`web`, `quick`,
  `touched-exclusive`; a step that ran carries `queueWaitSec` + `runSec`,
  §1b; in the default compact `status`/`wait` shape `phases[]` is TOP-LEVEL and
  `summary.phases` is dropped -- `summary.phases[]` exists only with `tail: true`), `summary.queueWaitSec`, `summary.runSec`, `summary.doctestLines`,
  `summary.selection`:
  `diff` {`tip`, `base`, `baseRef`, `against`, `paths`, `error`?},
  `changes[]` {`path`, `kind`, `rule`, `tests`}, `touchedTestFiles`,
  `impactedTestFiles`, `exclusiveTestFiles`, `webTouched`, `webFiles`, `hubs`,
  `maxImpactedTestFilesPerChange`, `impactMapTestFiles` (touched only);
* the "finished" notification and the origin-task note read
  `action=test scope=quick` (never just `test`).

**Never `scope='full'` — how.** (1) `run_scoped_test_job` calls
`record_build_job_attestation` only with a `LightJobEvidence`, which makes the
row `scope='lane'` (and records nothing without a base). (2) Every scoped doctest step's args end with
`TestScope::kFilteredRunMarker` = `-tse=known_flaky`. It changes nothing about
which cases run (known_flaky is excluded from every default run already), but
it makes the step's GATE-SLICES banner a *filtered run* in the vocabulary the
unchanged attest judgement already speaks (`find_gate_filter_option`), so
`build action=attest gateLog=<a scoped job's log>` is refused —
`filtered run: ... -tse=known_flaky` — even where no count watermark exists
yet. The attest path, `GateAttestationStore`, `MergeAdmission` and the
ff-only guard are untouched by L3. Do not drop the marker.

**Restart.** A queued scoped row survives a daemon restart as scoped (its
targets carry the scope). A row whose profile lost its phased gate meanwhile
fails at run time with `summary.reason` `no-phased-gate`.

### 1b. Queueing against the full gates

A dry run measured light jobs waiting 684 s, 610 s and
~840 s behind other lanes' full gates for steps that then ran 1.7–43 s. Two
waits caused it: the quick step's reader yielded to *every* queued gate ticket,
so back-to-back full gates kept it out; and the touched-exclusive step's ticket
(keyed by the row's `queued_at`) sorted behind every full gate queued before
the light job, each holding the lock for its ~490 s exclusive phase.

**What cannot change (and why).** A full gate's exclusive phase must stay the
only `kaarne_tests.exe` on the machine: its cases spawn processes, bound wall
clock and touch machine-global state, which is why it drains every
concurrent-phase slot and every foreign `kaarne_tests.exe` before it starts.
The light job's quick step runs ~3–5 min of concurrent cases and its
touched-exclusive step runs exclusive cases, so neither may overlap a full
gate's exclusive phase, and neither can run on a separate lock or "isolated"
beside it. Both still wait for the **current holder** of the lock. What
changed is only who goes **first** among the waiters. The lock-then-drain and
slot-then-recheck order that makes the exclusive phase exclusive is untouched.

* **Quick step: a FIFO reader.** While it waits for its slot, the job holds a
  ticket in `<gate dir>.queue/` keyed by its row's `queued_at`, owner
  `... phase=quick`. It yields to the gate lock and to tickets **older** than
  its own, never to younger ones
  (`gate_reader_block_reason(gate_dir, own_key, own_ticket)`). While its
  ticket is older, a full gate queued after the light job is not the head and
  cannot take the lock. Once the reader holds its slot it drops the ticket, the
  writer becomes the head, takes the lock and drains the light job's slot as
  usual. Bound: a full gate waits for at most the light jobs queued before it
  (one per worktree, bucket capacity 1).
* **A full gate's concurrent phase: the same FIFO reader**.
  Before, it waited without a ticket and yielded to *every* live ticket, a
  younger light job's reader ticket included, so a ticket queue that never
  emptied kept it out for hours (~5 h on one lane). Now it holds a ticket keyed by its row's `queued_at`, owner
  `... phase=concurrent`, from the moment it starts waiting for its slot (also
  after a web/desktop phase, when the row is already `running`) until it holds
  the slot, and yields to the lock and to older tickets only. The ticket is
  gone before the phase runs, so its own exclusive ticket (same key) is never
  behind it. Status: `phase` `concurrent-queued` and a `queueReason` "waiting to
  start the CONCURRENT-SAFE phase" from any kaarne.exe (another process reads the
  ticket), and the job is listed in `build status`'s `machine.queued[]`;
  `phaseDetail` ends with the wait's age ("(waiting N s)") and the wait line
  also goes to server.log (on every change, else every 10 min).
* **No test binary, no queue**. A `build action=test` job
  (any scope) whose profile's test line names this product's test binary
  (`build/kaarne_tests.exe`) and whose worktree does
  not have it fails at once, before any scheduler slot, ticket, slot or lock:
  `status` `failed`, `summary.reason` `test-binary-missing`, a log line that
  says "build first", no verdict, no rerun.
* **Touched-exclusive step: a priority ticket.** Its key is `"0" + <row key>`
  (`gate_priority_ticket_key`). Every timestamp key starts with a year digit,
  so the step sorts ahead of every waiting full gate (string order, which is
  what every kaarne.exe, older binaries included, compares), and among priority
  tickets in `queued_at` order. It waits for the current holder, then
  **drains first and takes the lock last**: as the head of the
  queue it waits on its ticket alone while a concurrent-phase slot or a foreign
  `kaarne_tests.exe` remains, owning no lock (`phase` `exclusive-draining`,
  `queueReason` "head of the machine-wide gate queue, owns no gate lock yet").
  The ticket already keeps every new reader out and every younger waiter
  behind it. Once the drain is clear it takes the lock, counts once more under
  it (lock, then count), gives the lock back (ticket kept) if a reader slipped
  in, and otherwise runs alone. A full gate's own exclusive phase still takes
  the lock first and drains while holding it. Cost to a full gate: the step's own
  run plus its drain, once per light job that reaches the step (the measured
  steps took 1.7–43 s, against ~490 s for a full exclusive phase). Bound and
  gap: there is no cap on how many priority steps a waiting full gate can
  yield to in a row. In practice there is at most one per worktree, each only
  after its 3–5 min quick step. A stream of light jobs touching big exclusive
  files could still delay a full gate by minutes; nothing measures that yet.
* **What a light job still waits for.** The current lock holder's remaining
  exclusive phase (≤ ~500 s), for both steps. Older waiters, for the quick
  step only. The concurrent-phase slots. `queueReason` names each:
  `... AHEAD of this job (head: ...)` for an older ticket,
  `the machine-wide gate lock is held by ...` for the holder.
* **Visible, not folded in.** Every scoped step's phase record (the
  top-level `phases[]` of `build action=status|wait`; `summary.phases[]`
  holds the same records only with `tail: true` -- the default compact
  shape drops it) carries `queueWaitSec` (slot wait for `quick`; ticket + lock + drain for
  `touched-exclusive`) next to `runSec` (= `durationSec`). The summary has the
  totals `summary.queueWaitSec` / `summary.runSec`, and the log ends with
  `Kaarne: SCOPE timing (queue wait vs run): quick queued X s, ran Y s;
  touched-exclusive queued A s, ran B s; total queued Q s, ran R s`. Not
  counted: the per-worktree scheduler bucket wait before the job thread starts
  (`queuedAt` → the first phase), and a web phase's web-slot wait. A full
  gate's phase records are unchanged (no `queueWaitSec` key).

### 1c. `scope=cases`: run exactly the named cases, 1..3 rounds

`build action="test" scope="cases" cases="<doctest -tc pattern list>" [repeat=1..3]`

The build tool had no test-case selection, so "these cases N times alone" only worked through the manual gate route
(`kaarne.exe gate take`, §11.1). `scope=cases` is that route as a job. It selects nothing from the diff: no web or
desktop phase, no impact map, no concurrent-phase slot.

| | `scope="cases"` |
|---|---|
| doctest cases | exactly the cases `-tc=<cases>` matches, **quick and exclusive alike** (`KAARNE_TEST_ARGS` carries no `--kaarne-phase`) |
| gate lock | always: a matching case may be exclusive. GATE-FIFO *priority* ticket (as `touched-exclusive`, §1b) → drain (on the ticket, no lock held, row still `queued`) → lock → the rounds → release |
| rounds | `repeat` (default 1, at most 3) steps in ONE row and ONE log; the first round that is not green stops the job |
| attestation | never (`scope != full`, no `base`): `summary.attestation` says "not applicable" |

**Parameters and refusals** (all `InvalidParams`, no row is created): `cases` is required with `scope=cases` and
refused with any other scope or action; it must be a non-empty string of at most 512 bytes, not start with `-`, hold
no control character (CR, LF, TAB, NUL ...) and no `"`, and not be wildcards only: every comma-separated element made
of `*`, `?` and spaces alone (`*`, `**`, `*,*`, `*?*`, `* *` select the whole suite: an unattested full run). `repeat` must be an integer 1..3 for `scope=cases` (the browser `repeat` of
`webtest` is unchanged; on any other `test` it is refused). `targets` and `base` are refused with `scope=cases`. The
profile needs the phased gate, as for the other scopes.

**Encoding (no schema change).** `targets_json` is `["scope=cases","cases=<pattern>"]`, plus `"repeat=<n>"` when
`n != 1` (and the usual `storage=<backend>` under an override). `TestScope::cases_target_for`,
`cases_from_targets_json`, `cases_repeat_from_targets_json`; every reader that derives the scope from the row (status,
cancel, the scheduler key, the queue reason, the restart re-enqueue) works because `scope != full`. Scheduling is the
scoped bucket: `w:<worktree>|scoped`, capacity 1.

**The pattern on the wire.** `KAARNE_TEST_ARGS` is split on whitespace by `tests/main.cpp` with no quoting, so the step
sends `-tc=<pattern> -tse=known_flaky` with every space of the pattern turned into `?` (doctest's one-character
wildcard: the same cases) and every non-ASCII byte into `*`. `"pg driver*,pg cluster*"` becomes
`-tc=pg?driver*,pg?cluster* -tse=known_flaky`. The comma stays the list separator, so a case name that itself holds a
comma needs a `*` in its place. `-tse=known_flaky` is the filtered-run marker (§1): it keeps the log a filtered run for
`build action=attest`.

**Verdict.** `green` only when EVERY round ran, printed a parseable `[doctest] test cases:` summary, has `failed == 0`
and `total > 0`. A pattern that matches no case prints `test cases: 0 | ...` and is `inconclusive`, never green; so is a
round without a summary. A watchdog line (`summary.watchdog`, G3) or a crash is `red`, a failed case is `red` and the
job `failed`. Under a storage override (`test_storage=postgres`) every round must print the backend banner or a green
becomes `inconclusive` (§11). Summary keys: `cases`, `repeat`, `rounds` (rounds actually run), `phases[]`
(`cases`, or `cases-1..cases-N`), `gateLockTaken`, `queueWaitSec` (ticket + lock + drain, on round 1) and `runSec`.

**Example** (the Postgres driver/cluster cases, three rounds, on a Postgres-configured tree):
`build action=test scope=cases cases="pg driver*,pg cluster*" repeat=3`. For "N times alone" evidence keep one row per attempt, every red kept.

## 2. The quick set Q — a reviewed tag

```cpp
#include "support/quick_tag.hpp"
TEST_CASE("name" * KAARNE_QUICK)
TEST_CASE("name" * doctest::description("concurrent: ...") * KAARNE_QUICK)
```

* **Mechanism.** `KAARNE_QUICK` is a doctest decorator
  (`tests/support/quick_tag.hpp/.cpp`): doctest calls its `fill(TestCase&)`
  at registration, which records the case's (file, line, description) in a
  registry. It touches neither the case's suite (`unit`/`integration`) nor
  its description (the phase marker). Per case only — a `TEST_SUITE` cannot
  carry it.
* **Selection.** `kaarne_tests.exe --kaarne-quick [--kaarne-files=a.cpp,b.cpp]`
  (tests/main.cpp) keeps the tagged cases OR every case of the named files,
  and only concurrent-phase cases — an exclusive case is dropped even from a
  named file. Refused (exit 2) with `--kaarne-phase=exclusive` or
  `--kaarne-list-exclusive`. `--count` and `-tc=` combine as usual.
* **Membership is an edit, never a computation.** Seeded once, on
  2026-10-20, from the audit's measured data
  with the audit's own rule (`tools/a9.mjs`):
  concurrent-phase AND (≤ 0.25 s OR an audit/lint case — name matches
  `audit|lint`, or the file is `*lint_test.cpp` / `gate_slices_test.cpp`),
  plus `cli_help_test.cpp` (a finding of the audit). Matched to the tree at that time
  by (file, name): **2522 cases, 126.9 s summed, 199 files**. 110 cases newer
  than the audit were not seeded; they were measured alone and
  the 89 that qualify were tagged (Q 2537 -> 2626; 13 were
  over 0.25 s, 1 exclusive, 7 deferred to their file's lane; those 7 were then measured alone: the 4 `daemon_control_test.cpp` RESTART cases (0.0003-0.015 s) were tagged, the guard-git `L1 (g)` case (~1.0 s) and the two real-node `webtest` cases (~0.28 s) stayed untagged, and `worktree_scan_cache_test.cpp` "a stage or commit" was untagged (0.256-0.276 s in 10 of 10 runs, over the bar), so Q is +3 against the 2626 above). From now
  on Q drifts only by reviewed edits; nothing recomputes it from timings.
* **Adding a case to Q.** It must be a concurrent-phase case (no exclusive
  description on the case or its suite, not matched by
  `gate.exclusiveOverride`), fast (the seeding bar was ≤ 0.25 s alone), or an
  audit/lint. Append `* KAARNE_QUICK` as the LAST decorator of its header and
  include `support/quick_tag.hpp`. Removing: delete the decorator. The
  reviewer of the change reviews the membership.
* **The lint.** `tests/quick_tag_test.cpp`: every quick-tagged case is
  concurrent (case, suite and `gate.exclusiveOverride` checked), the binary's
  registered quick set equals the source audit's, Q keeps a floor of 2000;
  `kaarne_tests.exe --kaarne-audit-exclusive` prints `QUICK-EXCLUSIVE` lines and
  fails on any (the source audit's `AuditCase::quick`).

### 2a. Declaring a new case — quick or not-quick (Q-DECLARE)

**Every concurrent-phase case declares its Q membership.**
A *concurrent* case is one that is not tagged `exclusive` (on the case or its
suite) and not matched by `gate.exclusiveOverride`. It must be exactly one of:

1. **in Q** — its header carries `* KAARNE_QUICK` (§2), or
2. **declared not-quick** — a line in `tests/not-quick-baseline.json`.

An exclusive case declares nothing (it is outside Q by construction).

* **The rule.** The case `Q-DECLARE audit: ...` in
  `tests/gate_slices_test.cpp` runs `gs::lint_not_quick`
  (`tests/support/gate_slices.hpp`) over the whole `tests/*.cpp` tree. It
  fails on (a) a concurrent case that is neither quick-tagged nor listed, and
  (b) a *stale* entry — a listed case that is gone, renamed, now quick-tagged
  or now exclusive — and (c) a duplicate entry or an unreadable file. (b) makes
  the baseline a ratchet like `tests/hermetic-baseline.json`: moving a case
  into Q (or deleting it) deletes its line, and the list only shrinks unless a
  reviewer accepts a new line. The engine, the pass half and the fail half are
  proven on snippets by `Q-DECLARE audit engine: ...`. The error message names
  the file, line and case. `kaarne_tests.exe --kaarne-audit-exclusive` is
  unchanged (it still prints only the exclusive and `QUICK-EXCLUSIVE` findings);
  Q-DECLARE is enforced by the doctest case, which the quick scope itself runs.
* **Shape.** A name-keyed baseline file, not a decorator: a `KAARNE_NOT_QUICK`
  decorator would have to touch 789 case headers across 82 files (a
  bad-merge surface for every other lane) for a *negative* marker nobody
  reads at run time, while a list is one reviewed file whose diff shows
  exactly which cases are being waved past Q. The file is
  `{"comment","reason","entries":[{"file","name"[,"reason"]}, ...]}`, one entry
  per line, `file` is the file name only (as in `AuditCase::file`) and `name`
  is the case's literal name, JSON-escaped. Seeded 2026-10-21 with all **789** concurrent cases that were not quick-tagged; the
  seeded lines share the file's top-level `reason` and carry none of their own.
* **Adding a case.** Default: tag it quick if it is concurrent, fast
  (≤ 0.25 s alone) and pure (§2). Otherwise append one line to
  `tests/not-quick-baseline.json` — `{"file":"x_test.cpp","name":"<exact case
  name>","reason":"<why it is not in Q: how slow, what it touches>"}` — a
  reason is expected for every new line and the reviewer reviews it. Do not
  regenerate the file from the audit: `gs::draft_not_quick_entries` prints draft lines
  for the *undeclared* cases only, to paste in deliberately. Renaming a case
  means changing its line too (both the missing case and the stale entry fail
  until you do).

## 3. The include-impact map and the selection

**The diff.** The worktree's working tree (committed + staged + unstaged)
plus untracked files (`git ls-files --others --exclude-standard`), against
`merge-base(HEAD, <primary checkout HEAD>)` — the primary is
`KAARNE_PROJECT_ROOT`, read-only (`rev-parse HEAD`). A commit the primary
gained after the lane branched is never "ours". When the tip cannot be read
(no primary, not a git checkout, no common history) the base falls back to
`HEAD` (uncommitted + untracked only) and `selection.diff.error` says why.
Git runs bounded (`run_git_bounded`, 15 s each) with `-c core.safecrlf=false
-c core.quotepath=false`.

**Stray conninfo files.** A Server-backed fixture on Postgres leaves a 0-byte file at the repo root
whose name is the libpq conninfo (`host=127.0.0.1 port=54329 user=<name> dbname=postgres`, K10/D1). Among the UNTRACKED
paths only (never a tracked or diffed one), `TestScope::is_stray_conninfo_path` drops a name with no `/`, a space and
at least two `key=value` tokens whose keys are libpq connection keywords (`host hostaddr port dbname user password
sslmode connect_timeout application_name options`). The drop is never silent: `selection.diff.ignoredStray` lists the
names and the `Kaarne: SCOPE` log gets one `ignored stray conninfo-named untracked file` line each. The files are not
deleted (their producer is the storage lane's to fix).

**The map** is generated by the build tool at job time from the worktree's own
`tests/*.cpp` (`TestScope::build_impact_map_from_tree`; deterministic, no node,
no cache, so it can never be stale against the tree under test): each test
file's quoted `#include "x"` resolved against `src/` and `tests/` (the test
target's two include roots) when the file exists; the reverse index
include → test files; the test files whose source names an exclusive
description (`description("exclusive`).

**Per changed path** (`TestScope::select`; `scope=quick` applies only the web
rule):

| path | rule | adds |
|---|---|---|
| under `webTest.paths` (minus `exclude`) | `web-phase` | the web phase |
| under `desktopTest.paths` (both scopes, and the full gate) | `desktop-phase` | the desktop phase (§9) |
| `tests/<x>.cpp` (not `main*.cpp`) | `direct` | `<x>.cpp`; and the exclusive step when it names an exclusive description |
| `src/**/<Stem>.cpp|.hpp`, stem a **hub** | `hub` | the hub's own test file only |
| `src/**/<Stem>.cpp|.hpp`, `tests/support/**.hpp` | `include-map` | the test files including `<Stem>.hpp` (a `.cpp` maps to the `.hpp` beside it) + `<snake_stem>_test.cpp` when it exists |
| … whose selection is over 25 files | `fan-out-cap` | the own test file only |
| … with no includer and no own test file | `no-test-include` | nothing (Q only) |
| anything else (docs, CMake, scripts, fixtures, `tests/main.cpp`) | `q-only` | nothing |

**Hubs** (findings §4.2; reviewed — edit `TestScope::hubs()`): Server →
`server_test.cpp`, AgentSessionStore → `agent_session_store_test.cpp`,
Worktree → `worktree_test.cpp`, Database → `transaction_test.cpp`, Schema →
`schema_migration_test.cpp`, GateAttestationStore →
`gate_attestation_store_test.cpp`. Each selects 481–658 s of concurrent cases
through its fan-out; the Verifier's full gate covers that.

**The fan-out cap** (`kMaxImpactedTestFilesPerChange` = 25) is the ~p92 of the
fan-out on the tree at T7 (median 2 files, p90 17). Measured on that tree
(non-Q concurrent seconds a change selects, the audit's per-case timings):
median 3.5 s, p75 131 s, p90 253 s (the audit's e1: 5 / 145 / 228 s).

**Not covered** (Q + the Verifier cover them): transitive includes (only
direct includes count), a `src/` change whose module has no header, a change
to `tests/support/*.cpp` or `tests/main.cpp`, header-only changes outside
`src/` and `tests/support/`.

## 4. Measured (2026-10-20)

The job's own steps, timed on the real tree from a worktree's build. The
doctest steps ran as manual targeted runs under the gate lock (a quiet machine;
the live daemon could not run the new scope before this lands). A real job runs
them under a concurrent-phase slot, possibly beside up to 3 other concurrent
phases, so expect somewhat more under load.

| what | cases | wall |
|---|---|---|
| selection on the real tree (diff of 211 paths + map of 244 test files + select) | — | ≈ 0.4 s (131–146 ms + 211–258 ms + 3 ms) |
| `scope=quick` step (Q) | 2534 | 94.9 s |
| `scope=touched`, **median change** `src/kaarne/Storage/BlobStore.cpp` (p50 of the selected seconds; 4 test files) | 2535 | 93.4 s |
| `scope=touched`, hub change `src/kaarne/Mcp/Server.cpp` (→ `server_test.cpp`) | 2539 | 96.9 s |
| web phase, only when a web file changed (reference gate; before the WEB-PHASE-CAP cap of 4 workers, see section 5b) | 2894 node tests | 60.5 s |
| **full gate, same tree** (one Verifier run): web + concurrent + exclusive | 2894 + 3285 + 539 | 60.5 + 620 + 413 = **1094 s (18.2 min)**, plus the gate-lock queue |

A median C++ change self-checks in ≈ 95 s instead of ≈ 18 min plus the queue
(about 11×), and never waits for the gate lock. The three timed runs each
showed one red case: a throwaway timing file this measurement had added,
flagged by the gate-slices audit, which Q includes. The file was deleted before
commit.

## 5. LANE-BRANCH L3 (as landed)

* the scope is `ctx.test_scope` (`TestScope::Kind`), the base `ctx.lane_base`,
  both from the row's targets (restart-safe);
* `run_scoped_test_job` records the lane row via
  `record_build_job_attestation(..., &LightJobEvidence)` just before it
  finishes the row (so a reader that sees the verdict sees the attestation);
* the named case "build test scope=quick job cannot attest" became "build test
  scope=quick never records scope='full'"; the lane cases live beside it in
  `tests/tools_build_test.cpp`.

## 5b. The web phase is capped: `--test-concurrency` and web slots

`node --test` defaults to CPUs-1 workers (31 here), so each web run used the
whole box. Two caps now bound it:

* **Workers per run.** `.kaarne/build.json` `webTest.command` passes
  `--test-concurrency=4`. Measured on a quiet box (3019 node tests; CPU 2-10 %,
  no kaarne_tests/ninja running):
  n=4 80.6 s (twice: 80.8, 80.6), n=8 62.6 s, n=16 61.1 s, n=31 60.6 s. The
  curve is flat from n=8: the longest test file is about 60 s. n=4 is the
  smallest value under the 120 s target; n=8 buys 18 s for twice the workers.
* **Web slots, machine-wide.** Every web run (the `webtest` action, scope
  browser included, and the `web` phase of a `test`/`all`/scoped job) holds one
  of `web-slot-0 .. web-slot-(N-1)` while node runs: files in
  `<gate lock dir>.web-slots/` (for example
  `<workspace>/build/.gate-lock.web-slots/`), created
  exclusive like the concurrent-phase slots, N = `KAARNE_WEB_TEST_CONCURRENCY` >
  config.json `web_test_concurrency` > 2. They are a separate directory, so the
  exclusive phase never drains them and a web run never waits for the gate
  lock. A run that finds all N held stays `queued`; its `queueReason` reads
  `WEB SLOT: waiting for a machine-wide web-test slot (web-slot-N) -- all N ...`.
  Inside one daemon the `webtest` scheduler bucket is the constant key `web`
  (browser: `web|browser`, capacity 1), so a third `webtest` from any worktree
  queues in the scheduler (`waiting for a web slot (machine-wide web-test cap`).
  `build action=status` lists held slots under `machine.webSlots` (with
  `webSlotCapacity`). Worst case on the machine: N x 4 = 8 node workers.

**Build-root litter (TEST-SCRATCH-LITTER).** `build action=status` (no `jobId`)
also carries `machine.buildRootLitter` = `{root, entries, count, bytes,
truncated, sample[]}`: a read-only, capped scan (20000 entries, 20000 walked
nodes, symlinks never followed) of the immediate children of `build_root()` that
no kaarne code path provisions as a build dir -- the test-fixture folders, `kr_<pid>`
(a test run's private TEMP root), `scratch`, `session-<id>-env|-scratch`. The text
line `buildRootLitter: N scratch entries ...` appears only when N > 0. It deletes
nothing; clearing is the owner's act. A test must scope every root it provisions
under (`ScopedWorktreesRootEnv` + `ScopedBuildRootEnv`): a launch with
`worktree=true` mints `build_root()/<repo dir name>` on whatever root is in effect.

**`repo_id` on job rows is null, so the other caps are per WORKTREE.** The row's
`repo_id` is copied from the calling session's `agent_session.repo_id`, which a
worktree session never has; `scheduler_key_for` then falls back to
`w:<normalized working dir>`. So `test_concurrency` (1), `build_concurrency` (2)
and every scoped-job bucket are per worktree, not per repo. Machine-wide
serialisation comes from the gate lock, the concurrent-phase slots and the web
slots, not from those caps. This is deliberate: filling `repo_id` would fold
every worktree of the repo into one test/build bucket.

## 6. `webtest scope=browser`: touched-only by default 

The profile's `webTest.browser.command` is `node web/tools/browserTouched.mjs`.
It diffs the worktree (committed, uncommitted and untracked) against the
merge-base with the primary checkout's tip and runs only the
`web/browser/*.browser.mjs` files that changed; the job log names each chosen
file (`browserTouched: run web/browser/<x>.browser.mjs`). Any other web change
(a shared helper such as `_themes.mjs` / `_railSeed.mjs`, `web/*.js`,
`web/ui/**`, css/html, the harness) selects ALL scenarios; so does a git
failure (never a silent empty run). A changed `web/views/**.js` selects the
scenarios that draw its page (below), not all. A branch with no web-relevant change runs
nothing (the job has no totals, so it is `inconclusive`, not green).

`build action=webtest scope=browser all=true` (boolean, browser scope only —
refused otherwise) exports `KAARNE_BROWSER_ALL=1` to the child, which runs the
whole set; the row records `all=1` in `targets_json` and `summary.all` echoes
it. `node web/tools/browserTouched.mjs --all` does the same by hand. The
browser scope stays advisory: no attestation, the merge gate is untouched.

**A changed view selects the scenarios that draw its page** (`web/tools/browserPages.mjs`). The scenario that tests a page is often
not the file named after it: the Overview rebuild was drawn by
`cardsV3Depth`, `instanceV2` (S6) and `notifyOpenInTab` (S17) as well as
`overviewNeedsYou`, and only an all-sweep found their reds. For a changed
`web/views/x.js` the selector (1) reads the routed page(s) of `x.js` from
`web/app.js`'s route table (`{ re: /^#\/overview$/, view: overview }` gives
`#/overview`), following the reverse import closure through `web/views/**` for a
view that is not routed itself (`overviewNeeds.js`, `overviewParts.js` ->
`overview.js`), and (2) selects every `web/browser/*.browser.mjs` whose text names
that hash (not followed by a name character). No file list is kept by hand. A view
that the rail, `web/ui/**` or a store also imports (`needsYouCard.js`,
`workTasks.js`), one nobody imports, or a page no scenario names selects ALL, as
before. It over-selects on purpose (a scenario that only opens `#/overview` as its
entry page is included: 22 of 110 files for the Overview); a scenario that reaches a
page only by clicking and never names its hash is the one gap. See which files a
change selects, without a browser: `git diff --name-only $(git merge-base HEAD main)
| node web/tools/browserTouched.mjs --list --stdin`.

**Verifier rule (per-task browser step).** Before a task that changes web is
approved, run the browser scope on the files the selector names for the task's
diff, never on a hand-picked set: `build action=webtest scope=browser` does this by
default (the default command is the selector) and its log lists every
`browserTouched: run <file>`. Quote that list in the note. A hand-picked file may be
ADDED to the list, never substituted for it. A selection of `all` is a sweep: ask
for it in the lane's quiet window, not per task.

## 7. Concurrent-phase sharding: measured in the real gate

The sharded concurrent phase (`[kaarne-shards]` lines, default N=4, map
`tests/shard-map.json`) re-measured from the daemon's own gate logs of
2026-10-20/21 (17 sharded full-gate jobs, 28 unsharded ones for contrast; job
windows from `build action=status` `phases[]`; no gate was started for it).

| concurrent phase, N=4 | jobs | wall (mean / min / max) | actual max shard / predicted max shard |
|---|---|---|---|
| alone (no other gate's concurrent phase) | 4 | 296 / 266 / 338 s | 1.94x |
| 2 gates overlapped (one other concurrent phase) | 10 | 299 / 271 / 342 s | 1.97x |
| 3 gates overlapped (two others, 12 shard processes) | 3 | 316 / 307 / 321 s | 2.08x |
| unsharded (serial) concurrent phase, same days | 28 | 771 / 677 / 917 s | - |

* Overlap costs about +5 % on top of an N=4 run (alone 296 s, 3-way 316 s). The
  prediction miss (map said 150-152 s, every run took 266-342 s) is **not** an
  overlap effect: it is present alone (1.94x). Two causes: the map held serial
  seconds from a quiet box (sum 599 s) while a case inside a 4-shard run costs
  more (same files, sum 858 s; `tools_git_test.cpp` 44 -> 126 s, `worktree_test.cpp`
  36 -> 78 s: git/process-spawning files slow ~3x under parallel load), and the
  bin-packing was unbalanced (shard 4 slowest and shard 2 fastest in all 17 runs,
  max/min 1.65-2.4).
* Four overlapping gates were never observed (max 3), N=6 and N=8 appear in no
  gate log (only the step-1 alone runs: 117 s / 96.5 s on a quiet box) - both are
  unmeasured under overlap. Keep the default N=4: sharded wall is 2.6x shorter than
  serial at every overlap level seen.
* `tests/shard-map.json` was regenerated from four alone sharded runs
  (`bj_d557d4c2`, `bj_56d5071b`, `bj_e858081d`, `bj_2becfd6f`) and now maps the two
  `test_case_history*_test.cpp` files (the second is exclusive-only: 0.0 s / 0 cases
  concurrent). Held out per alone log, the new map's max shard is 217-276 s
  against 265-338 s for the old map on the same truth (-9 to -21 %).
* Refresh: `scripts/measure-tests.sh --phase concurrent --from-log <gate log>,<gate
  log>,... <label>` (comma list averages; a full gate log is cut at its exclusive
  phase; the `[sK]` prefix is stripped). Use runs with no overlapping concurrent
  phase.
* The exclusive phase did not grow because of sharding: unsharded jobs of the same
  day measure 475-509 s (mean 492) against 483-568 s (mean 499) sharded, both up
  from ~405 s on 2026-10-20 morning as the exclusive set grew (518 -> 543 cases). A
  sharded job's wait for the gate lock is its predecessors' exclusive phases plus a
  drain of OTHER jobs' concurrent phases; 6 of the 9 drain-bound waits measured were
  held up by an unsharded straggler (472 s mean, upper bound), only 3 by a sharded
  one (143 s mean). Launchers that predate the template (see the evidence file
  `launcher-staleness.tsv`) keep producing those stragglers until re-rendered.

## 8. BUILD ETIQUETTE foreign-CPU rule: fail-safe and the accepted gap

The CPU condition (`ToolsBuild.cpp` `refresh_foreign_load`) queues a `build`/`test`/`all` while machine CPU stays above the threshold for the 30 s hysteresis.

- **Fail-safe.** When `Platform::machine_cpu_times()` fails, or its total did not advance since the previous sample, there is no reading: `cpu_pct` becomes nullopt and the tracker is fed "not high". A sampler fault right after a high reading therefore cannot leave `cpu_sustained` true (which would have queued every job until a daemon restart). Pinned by `ETIQUETTE-FOREIGN-CPU: a failed or non-advancing CPU read ...` (scripted read via `set_machine_cpu_times_for_test`).
- **Accepted gap.** A sample taken while any `ninja` / `kaarne_tests.exe` runs anywhere on the machine (foreign ones too) is not counted and resets the window, because that CPU is the build tool's own load. Foreign CPU that overlaps a running test is therefore invisible to the CPU rule for that test's lifetime; the node.exe count rule still sees it. Accepted: counting it would serialise the lane's own builds behind its own gate phases.

## 9. The conditional `desktop` phase: the desktop shell's cargo tests

**The gap it closes.** `desktop/src-tauri` (restart.rs, daemon_watch.rs, daemon_start.rs, ...) has Rust unit tests, but the default `kaarne-build.bat test` runs only `kaarne_tests.exe` and `kaarne-build --system cargo test` was never passed by any build job; `.kaarne/build.json`'s `secondary` entry was declared and never executed. A desktop change was guarded only by a manual `cargo test`.

**Rule (Chief ruling: no unconditional gate time).** `.kaarne/build.json` carries

```json
"desktopTest": { "paths": ["desktop/"], "timeoutSec": 1800 }
```

(`paths` use the `webTest.paths` grammar: `desktop/` = anything below it.) The `desktop` phase runs **only when a changed path lies under `desktopTest.paths`** -- in the full gate (`build action=test|all`) AND in `scope=quick|touched`. Every other change spawns nothing: the phase is recorded `skipped` ("no changed path under desktopTest.paths ...") and the C++ gate's time is unchanged. A profile without `desktopTest` has no desktop phase and no record at all.

**Selection.** Scoped jobs use their own diff (merge-base(HEAD, primary tip) or `base`, working tree included). The full gate reads the same merge-base diff (`collect_changed_paths`, bounded git reads, nothing spawned). If that diff cannot be read at all (no primary checkout, git error) the full gate cannot prove "no desktop change" and **runs the phase** (fail safe; the log says why). A lane Verifier's full gate diffs against main's tip, so a lane that already carries a verified desktop change re-runs the phase (over-selection, never under-).

**The phase.** After the `web` phase (when it ran) and before any concurrent slot, gate lock or scoped `quick` step: `<launcher> --system cargo test` in the job's worktree, bare environment (the web phase's removals), with its own `CARGO_TARGET_DIR` = `<cache root>/cargo-target-desktop/<repo>` passed as `KAARNE_CARGO_TARGET_DIR` (the generated launcher's cargo branch sets its shared `cargo-target-<repo>` default first, then lets `KAARNE_CARGO_TARGET_DIR` override it; a launcher that predates this change ignores the variable and uses the shared dir -- same functionality, no isolation). Cold first run compiles tauri (minutes); later runs reuse the warm dir (cargo's own build-dir lock serialises two jobs). `desktopTest.timeoutSec` bounds the run (`summary.reason` `timeout`).

**Verdict.** Green = exit 0 and no failed test. Anything else ends the job `red` (cancelled: `inconclusive`) before any slot or the gate lock is taken, the remaining phases recorded `skipped`, no attestation -- the web phase's shape. `summary.desktopSummary` {passed, failed, ignored, resultLines, cargoTargetDir} and, on a red, `desktopFailingTests`; `summary.phases[]` has a `desktop` record (`succeeded` | `failed` | `skipped`). A scoped job's `selection` carries `desktopTouched` / `desktopFiles`.

**Pinned by** `TestScope select (GATE-CARGO)` and `BuildProfile: the desktopTest block ...` (both quick) and the launcher assertions in the `provision_worktree: cargo secondary` case.

## 9b. The desktop shell as a build target: `desktop` block, one artifact place, sha stamp

**The gap it closes.** The Tauri shell (`desktop/src-tauri`) was built only by hand, so a fix could sit unbuilt for days and a debug exe from months ago could be run without anyone knowing. The build is now config-driven, runs through the same launcher and `build` tool as the C++ build, lands in one place, and says which commit it came from.

**Config.** `.kaarne/build.json` (OVERRIDE-ONLY, like `webTest`; the block is absent unless a repo writes it):

```json
"desktop": {
  "dir": "desktop/src-tauri",
  "command": "cargo build --release",
  "artifact": "target/release/kaarne-desktop.exe",
  "output": "{buildRoot}/desktop",
  "inAll": false
}
```

Every field has the value above as its default, so `"desktop": {}` is the kaarne shell. `artifact` is relative to `dir`; `output` takes the token `{buildRoot}` (the resolved kaarne build root; a relative path is under the worktree). `output` is one directory for every worktree, beside (never inside) the per-repo build tree the stray-reconcile sweep owns, so the newest build wins. `inAll` is the opt-in to `build action=all` and defaults to false.

**Run it.**

* `build action=build targets=["desktop"]` (the launcher: `kaarne-build.bat desktop` / `kaarne-build.sh desktop`). `desktop` must be the only target and `config` does not apply; in a repo WITHOUT the block `desktop` stays an ordinary ninja target. It is a normal `build` job: job row, log, exit code, and it never takes the gate lock or a test slot. It is **never part of the test gate** (`action=test`, scoped runs).
* `build action=all` runs it as a fourth step (`configure && build && test && desktop optional`) only when `desktop.inAll` is true.

**Behaviour.** `cargo` and `rustc` are probed first (`where` / `command -v`); when either is missing, or `dir` does not exist, nothing is built or touched and the log says `[kaarne-build] desktop: SKIPPED -- <reason>`: **exit 3** for the explicit target (the job is `failed` with that reason on its log's last line), **exit 0** in the `all` chain (`optional`). Otherwise: the MSVC toolchain is initialised as for the cargo secondary, `KAARNE_BUILD_SHA` (the worktree's `git rev-parse HEAD`) is exported, `command` runs in `dir` (`CARGO_TARGET_DIR` unset: the artifact path is relative to `dir`, so the shell builds into `<dir>\target`), the artifact is copied to `<output>\<artifact name>` and a stamp file `<output>\<artifact stem>.stamp.txt` (`sha=`, `size=`, `worktree=`) is written. The last log line is `[kaarne-build] desktop: ARTIFACT <path> size=<bytes> sha=<sha>`: that line plus the job's exit code is what a Verifier attests. A failed command exits with its own code; a missing artifact or a failed copy (the shell is running from the output place) exits 1.

**The sha stamp.** `desktop/src-tauri/build.rs` bakes `KAARNE_BUILD_SHA` (the launcher's value; a hand `cargo build` falls back to `git rev-parse HEAD`, then `unknown`) into the exe. The window title reads `kaarne -- host:port . <sha7>` and `shell_guard_js` sets `window.__kaarneShellBuild` to the full sha, so a stale shell is visible from the taskbar and the page.

**Launching it.** `scripts/dev/run-live-server.bat` runs `KAARNE_DESKTOP_EXE`, else `<build root>\desktop\kaarne-desktop.exe` (build root = `KAARNE_BUILD_ROOT`, else `build_root` in `%USERPROFILE%\.kaarne\config.json`, else `%USERPROFILE%\.kaarne\build`) and prints the stamp file beside it. A missing artifact prints how to build it and opens the browser instead; it never falls back to `desktop\src-tauri\target\debug`.

**Release wrapping (hook only, no installer work here).** The packaging step under the Install Arc picks up `<build root>\desktop\kaarne-desktop.exe` and its `.stamp.txt` (the stamp's `sha=` must equal the release commit) the same way `docs/install.md` says the shell sits next to `kaarne.exe`; a release build runs `build action=build targets=["desktop"]` (or sets `inAll`) on the release commit first.

**Pinned by** `BuildProfile: the desktop block ...` (quick), `CommandSpec: the desktop step ...` (quick), the three `kaarne-build launcher` generator cases and the exclusive cmd-level `kaarne-build.bat desktop` case, which runs the generated launcher with no cargo on PATH (SKIPPED, exit 3 / 0) and with renamed system exes standing in for cargo and rustc (the real toolchain is never invoked by the suite).

## 10. Priority classes: shards ABOVE_NORMAL, ninja BELOW_NORMAL

Four of four `WATCHDOG: aborting` clusters came within
~20 s of another lane's ninja start (68+ cl.exe from two ninjas on 32 logical CPUs
starving up to 16 kaarne_tests shards), so the throughput job is lowered and the
latency-sensitive one raised (Windows only):

* gate shards (`scripts/run-tests.sh`/`.ps1`, `shard_creationflags()` on the shard
  `Popen`) start `ABOVE_NORMAL_PRIORITY_CLASS`; 0 (a no-op) elsewhere;
* the generated `kaarne-build.bat` runs `start /BELOWNORMAL /B /WAIT ninja -C ...`
  for `build` and `all` (every cl.exe/link.exe inherits BELOW_NORMAL). `/B` keeps
  the launcher's console and redirected stdout/stderr, `/WAIT` makes `%errorlevel%`
  ninja's exit code. `kaarne-build.sh` is unchanged.
* Existing worktrees pick the new `.bat` up on their next provision, or at once with
  `kaarne.exe --write-build-launchers <worktree>` (`--check` only reports STALE).
* Read the classes: `Get-Process ninja,cl,kaarne_tests | Select Id,ProcessName,PriorityClass`
  while a build and a gate run (shard pids are in the `[kaarne-shards] shard k/n: pid`
  lines). Automated: `python scripts/run-tests-gate-selftest.py -k priority` and the
  `kaarne-build.bat launches ninja BELOW_NORMAL` case in `tests/worktree_test.cpp`.
* Not measured by the change itself: idle-box gate wall before/after and the
  `WATCHDOG: aborting` count over later gates are observed separately.

## 11. Test storage: the debug override `test_storage`

The override replaces an earlier `storage=` argument: **backend-agnostic MCP tools**. No
MCP tool schema mentions a storage backend, and `build` takes no storage argument. An unknown `storage` key is
ignored like any other unknown argument. The pure seam is `Mcp/Tools/ToolsBuildStorage.{hpp,cpp}`; the debug tool
is `Mcp/Tools/ToolsDebug.{hpp,cpp}`. The vocabulary is the storage.* config's own (`Orchestrator::StorageBackend`).

* **The debug tool (debug builds only).**
  * **The action.** `debug action=set key=test_storage value=sqlite|postgres` is the one public action.
  * **Allowlist.** Keys come from a generic allowlist registry (`Debug::debug_keys()`). A later test hook is a
    new allowlisted key; no other tool changes. Any other key or value is invalid params and stores nothing.
  * **Schema.** The tool's schema and description name no key or value. An unknown key's refusal lists the
    allowlist.
  * **Lifetime.** The override is per calling agent session and per RUN of it (the run = the session row's
    `os_pid`). A Server-owned store (`ToolDeps::debug_overrides`) is the in-process cache. `set` also persists it as the
    `kaarne_meta` row `debug.override.<sessionId>.<key>` = `{"v":<value>,"os_pid":<row os_pid or null>}`, through
    the write queue (no schema change; accessor `Storage/MetaStore.hpp`). On a cache miss `Debug::live_override`
    reads that row and uses it only while the session row is `running` with the SAME `os_pid` and the allowlist
    still accepts the value. So a restarted kaarne server of the same run (a new nested kaarne.exe under the same
    harness process) reads the override back. A caller without a running agent session (the bare operator, or a
    session whose launch row is not written yet) is refused.
  * **Survives a daemon restart (startup-resume re-key); a user resume clears it.** The default agent launch
    (`agent_host_backend=off`) dies with the daemon, and the startup resume respawns it under the same id with a NEW
    `os_pid` (the resume route persists the new pid): after a successful daemon-initiated resume, `Server::run_startup_resumes` re-keys that
    session's persisted rows from the dead run's pid (the reconcile's `old_pid`) to the respawned process's pid, in
    the same write job as its transcript note (`Storage::rekey_debug_override_pid`, `Storage/MetaStore.hpp`; debug
    builds only). Only rows tagged with exactly `old_pid` move; nothing moves when either pid is unknown (a row with
    no recorded `os_pid` before the restart, or a stand-in harness with no pid). A USER resume or restart
    (`POST /api/agent-sessions/:id/resume`) never re-keys: the route records the new pid, so the override is not
    read back and `debug set` must be run again.
* **Cleared when the session ends or is resumed.** A spawned session's tool calls, its build jobs included, run in
  its own nested kaarne.exe. Server::create sets `own_agent_session_id_` only from `KAARNE_AGENT_SESSION_ID`, and the
  job thread starts in that process. The override is cleared on these paths:
  * `Server::~Server` clears the process's own session from the CACHE only. The persisted row stays for the run.
  * Every read (`Debug::live_override`) and every set checks the session's `agent_session` row. If the row is
    gone or not `running`, all of the session's cached overrides are erased and its persisted rows are ignored.
  * The same happens when the row's `os_pid` differs from the one recorded at set: a resumed session reuses its
    id with a new process. This covers any Server that outlives a session, and an ended id reused while the
    Server stays alive.
  * Persisted rows are DELETED by `set`: a refused set of a session that is not running deletes that session's
    rows, and every successful set (by any session) purges each row whose session is not running or is in another
    run. Until then a dead session's rows stay behind, unread (a few bytes each).
* **Which jobs.** The dispatcher reads the override ONCE, when a job is created, and the job keeps that snapshot.
  A later `debug set` never changes a job already created.
  * **Covered:** every job the ENV RULE environment covers: configure, build, test (full, `quick` and
    `touched`) and all. A scoped test never silently runs another backend.
  * **Not covered:** `webtest` (plain and `scope=browser`), by decision. It runs node with a bare env (no
    `KAARNE_TEST_STORAGE` consumer, no doctest, no banner), so an override could neither change what it runs nor be
    proven by it; recording `storage=` provenance on it would claim a backend nothing used. It is also not a gate
    for any storage-backed code. Its row, log, summary and verdict stay legacy whether or not an override is set.
    The web/desktop pre-phases INSIDE a covered test/all job keep their bare env too; only the job's log line names
    the backend.
* **Profile.** `.kaarne/build.json` `"storageBackends": ["sqlite", "postgres"]` lists backends only, never a path.
  Without the list, an override of postgres is refused for that repo. sqlite is always allowed.
* **Root.** The Postgres root is never an argument and never in the tree. It is the owner's instance setting
  `test_pg_root` (kaarne_meta `instance.test_pg_root`, `Storage::get/set_instance_test_pg_root`, Settings ->
  Instance, `GET/PUT /api/instance/test-pg-root`). It is read for every job, so an edit needs no restart.
* **Release builds.** CMake option `KAARNE_ENABLE_DEBUG_TOOLS` is ON by default for dev and CI builds and OFF when
  `KAARNE_RELEASE_BUILD=ON`. release.yml and scripts/package-release.* also pass OFF explicitly, and a release
  configured with it ON fails at configure time. OFF means:
  * ToolsDebug.cpp is not compiled.
  * The Debug tool group is not registered, so `debug` is not in tools/list.
  * Every override lookup in ToolsBuild.cpp is compiled out (`#if KAARNE_ENABLE_DEBUG_TOOLS`), so every job is the
    default sqlite one.

  The definition is always present (0 or 1) and PUBLIC on kaarne_mcp; ToolsBuild.cpp, Server.cpp and
  tests/debug_tool_test.cpp `#error` when it is undefined, so a missing definition never reads as a silent OFF.

  **The release-OFF proof** (three layers, nothing outside the repo, no hardcoded path):
  1. **Release suite.** Two cases in tests/debug_tool_test.cpp compile in BOTH configurations and take their `#else`
     branch in an OFF build: `debug tool: ...registered only in a KAARNE_ENABLE_DEBUG_TOOLS build`
     (quick; `debug` absent from `Server::tool_registry()`, which is exactly what tools/list serves) and
     `debug tool: a release build ... wires no override store` (`tool_deps().debug_overrides` is
     null). The `Server::tool_registry` pin in tests/server_test.cpp lists the 15 release tools, `debug` only
     under `#if`. release.yml's test-windows job runs the whole suite on the Release, `KAARNE_RELEASE_BUILD=ON`,
     `KAARNE_ENABLE_DEBUG_TOOLS=OFF` kaarne_tests (build-linux records it too), so every release executes the OFF
     branch.
  2. **Shipped binary.** release.yml's package smoke posts `tools/list` to the packaged kaarne.exe's `/mcp` (scratch
     daemon, throwaway principal) and fails when a `debug` tool is listed, or when `build` is missing (so an empty
     or failed list cannot pass).
  3. **Configure guard.** `KAARNE_RELEASE_BUILD=ON` defaults the option OFF; release+ON is a configure-time
     `FATAL_ERROR`, including a stale ON in an existing cache.

**Building and proving the OFF variant through the build tool.** The build tool runs the generated
`kaarne-build.*` launcher, whose configure line is fixed (`cmake --preset kaarne-central-build -DENABLE_TESTING=ON`) and
takes no `-D`, so the OFF configuration is selected by a CMake **build variant** the configure step reads itself. No raw
`cmake` is needed and no daemon change or `.kaarne/build.json` edit is involved:

1. In the session's own build directory (`<build root>/<repo>/session-<id>`, the directory the launcher passes to
   `ninja -C`; create it if the first configure has not run) write the one-word file `kaarne-build-variant` (the
   command shows the owner's configured build root and this repo):
   `echo debug-tools-off > <build dir>/kaarne-build-variant`.
   Or set the environment variable `KAARNE_BUILD_VARIANT=debug-tools-off` for the process that runs the build (the
   file is the route for an agent session, whose build jobs inherit an environment it cannot change). If both are
   set they must agree. The only variant is `debug-tools-off`; any other value is a configure error.
2. `build(action="configure")`, then `build(action="build")`, then `build(action="test")` (or `scope=quick`/`touched`).
   The configure log carries `-- kaarne build variant: debug-tools-off (KAARNE_ENABLE_DEBUG_TOOLS=OFF)`; that line is
   the proof that the variant was applied. The variant forces `KAARNE_ENABLE_DEBUG_TOOLS` OFF on every configure that
   sees it, so `ToolsDebug.cpp` is not compiled, `debug` is absent from `tools/list` and the debug-override texts
   (`test_storage=...` refusals, `BuildStorage::profile_refusal` / `pg_root_refusal`) are not in the binary. The two OFF
   cases of tests/debug_tool_test.cpp run their `#else` branch in this build.
3. The shipped-binary check is a strings-style scan: `grep -a -c test_storage <build>/kaarne.exe` must print 0
   (the ON build prints more than 0). `KAARNE_RELEASE_BUILD` stays OFF in this variant, so the version string is the
   `-dev` one; the variant proves the compiled-out debug concept, not the release packaging (release.yml does that).
4. To return to the default ON build, delete the file (and unset the variable) and `build(action="configure")`
   again: the cache entry that the variant forced is reset to its default. Reconfiguring a directory switches the
   whole tree between the two configurations, so a Verifier that wants both side by side uses two worktrees.

**RELEASE-PACKAGE CONFIGURATION**. `.kaarne/build.json` `configurations.release-package` (and the
`linux` platform block's copy) is the sanctioned way to get a packageable tree through the build tool: the same
configure line as `release` plus `-DKAARNE_RELEASE_BUILD=ON -DKAARNE_ENABLE_DEBUG_TOOLS=OFF`. Configure it with
`build(action="configure", config="release-package")` and build with `build(action="build", config="release-package",
targets=[...])`; it configures into the sibling dir `<central build dir>-release-package`, and the configure log shows
`KAARNE_RELEASE_BUILD=ON`. The tree reports `<x.y.z>-beta` (no `-dev`), so `scripts/package-release.ps1 -SkipBuild
-BuildDir <dir>` accepts it. Test/all/webtest
never take `config`, and the default Debug configuration is unchanged. Names are free-form `[a-z0-9-]{1,24}`, so no
C++ enum changes; the parser test is `BuildProfile configurations: a release-package entry ...` in
tests/build_profile_test.cpp.

**LAUNCHER REFRESH**. Each generated `kaarne-build.bat`/`.sh` records the sha256 of the
`.kaarne/build.json` it was rendered from (as a comment line, or `none` without that file). Right before a
job records its canary baseline, the build tool compares that value with the current file and regenerates both
launchers when they differ, so a configuration added to the profile (or brought in by a rebase) works in an existing
worktree without deleting anything; the job's log says `LAUNCHER-REFRESH ... regenerated both before this job`. This
happens at spawn, not at submit, so a job that queued for a while still gets the current profile, and the canary is
unchanged: a launcher that changes while the job runs still fails it with `reason=canary`. It only applies to a job
with an owning session in a kaarne-provisioned linked worktree, never the primary checkout. The launchers stay as they
are, with a log line saying why, when another job is running in that worktree (the new job runs the old launcher, so
a new `config` name still reports `not offered by this profile` until you run it again after that job ends), when
`build.json` does not parse (rendering it would silently fall back to the detected default), and for a launcher
without the generated-launcher marker line, which is treated as hand-written. A generated launcher from
before this change has no fingerprint and is regenerated once. A template-only change still needs
`kaarne.exe --write-build-launchers <worktree>`.

**PRODUCER -> CONSUMER CONTRACT** (build tool -> `Cmake/Deps/Postgres.cmake`, the test fixture). The names are the
T6 handoff's. The only knob is the debug override.

1. **Marker.** ONLY a `configure` or `all` job created under an active override SETS
   `KAARNE_BUILD_STORAGE=<backend>` (`postgres` or `sqlite`) in its env.

   Every other job REMOVES it, so an inherited value never reaches cmake and the CMake cache stays exactly as the
   last overridden configure wrote it. That covers:
   * a configure/all without an override, whose legacy output is unchanged;
   * `build`, whose own `cmake --preset` keeps the cache;
   * `test`, scoped tests and gate reruns.

   An `all` job is one `configure && build && test` chain with one env, so the marker is visible to all three
   steps. ONE seam: `BuildStorage::emits_configure_marker(selection, action)`.
2. **Env.**
   * Every job spawned through the ENV RULE SETS `KAARNE_TEST_STORAGE=<backend>`: sqlite when there is no override,
     so an inherited value never leaks in.
   * `KAARNE_PG_ROOT=<root>` is SET for postgres only and REMOVED otherwise.
   * Gate reruns reuse the parent job's snapshot unchanged.
   * The web/desktop pre-phases and webtest keep their bare env (no cmake, no doctest).
3. **Root refusal list.** An override of postgres is refused (invalid params, no row) when the owner's
   `test_pg_root` is unset, or any of these is missing, in this order:
   * `<root>/bin/initdb[.exe]`
   * `<root>/bin/pg_ctl[.exe]` (the test fixture's cluster control)
   * `<root>/bin/postgres[.exe]`
   * `libpq-fe.h` under `<root>/include` or `<root>/include/postgresql`
   * `catalog/pg_type_d.h` under `<root>/include/server` or `<root>/include/postgresql/server`

   The two header entries mirror Cmake/Deps/Postgres.cmake: each header is found independently, first match wins.
   Seam: `BuildStorage::consumer_header_probes()`. The refusal names the configured root and every missing file:
   `build: debug override test_storage=postgres: the instance setting test_pg_root "<root>" is missing <a>, <b> (Settings -> Instance)`.
4. **Banner.** Checked in TEST phases only:
   * the unphased test suite;
   * each GATE-SLICES doctest phase;
   * each rerun child;
   * a scoped job's `quick` and `touched-exclusive` steps.

   It applies only to a job created under an override (switch `BuildStorage::records_provenance`). Each such phase
   must print `[kaarne-test-storage] backend=<b> source=env` naming the job's backend; a missing line or another
   backend turns a green into `inconclusive`. A configure, a build, a step that never reached doctest output, and
   the web/desktop pre-phases are never banner-checked and never record a `bannerMismatch`.

* **No override = legacy, byte for byte (ONE switch, `BuildStorage::records_provenance`).** A job created without an
  active override keeps its row targets, log, summary and verdict exactly as before; only the ENV RULE above
  applies to it.
* **Provenance (override only; no schema change).**
  * `"storage=<backend>"` is added to the row's targets, after any ninja targets and scope entries. A user target
    starting with `storage=` is reserved and refused.
  * When a queued row survives a restart, the entry is stripped back out of the ninja targets; the reconcile
    restores the snapshot and re-reads the root.
  * The log opens with `[kaarne-build] storage backend=<b> source=job-config`.
  * `summary.storage` = `{backend, pgRoot, banner}`, plus `bannerMismatch` when the check failed. A failing check is
    logged as `Kaarne: STORAGE PROVENANCE: ...`.
  * The banner print itself is a test-fixture change (tests/main.cpp or tests/support/TestDatabase.hpp, owned by
    the storage lane). Until it lands, every test job created under an override is inconclusive by construction.
* **Attestation.** A postgres job never records a gate attestation in v1, neither `scope=full` nor `scope=lane`, so
  it can never stand in for the SQLite merge gate. Its evidence is the job row and its log. The shared judgement
  (`judge_and_record_gate_attestation`) also refuses any gate log that opens with the postgres provenance line or
  carries a `[kaarne-test-storage] backend=postgres` banner (`BuildStorage::postgres_gate_log_refusal`), so a manual
  `build action=attest` of such a log is refused as well. A log without those lines is untouched. A recorded PG
  attestation would need a `full-postgres` scope (a CHECK widening, i.e. a schema version) and an explicit ruling.
* **Scheduling.** Unchanged: the same gate lock, FIFO ticket and etiquette as any job of its kind.

**Pinned by:**
* `BuildStorage` (quick) and `instance setting test_pg_root`.
* The five `build tool storage` cases and `build test scope=quick under the debug override
  test_storage=postgres` in `tests/tools_build_test.cpp`.
* The `debug tool` cases in `tests/debug_tool_test.cpp`.
* `build action=attest: the log of a postgres run ...` in `tests/tools_build_test.cpp`.
* `BuildProfile storageBackends` in `tests/build_profile_test.cpp`.

### 11.1 Recipe: running tests on Postgres, and writing a test that runs on both

**Build a Postgres-configured tree (your own session and build dir).**

1. `debug action=set key=test_storage value=postgres`. The owner's `test_pg_root` must be set (e.g.
   `<cache root>/postgres/18`, read-only).
2. `build action=configure`, explicitly. Its log must say `postgres driver BUILT -- libpq headers <root>/include`.
   Then `build action=build`. A `build` alone in a fresh dir reconfigures through the preset without
   `KAARNE_PG_ROOT` and builds the driver as unavailable (gap G7).
3. A `build action=test` (full, `quick`, `touched` or `cases`) now runs on Postgres. It never records an attestation (see
   **Attestation** above).
4. Before a SQLite gate, flip back: `debug action=set key=test_storage value=sqlite`, then `configure` and `build`.

**A red Postgres job still reaches the exclusive phase (G2).** On a job with a non-default storage override
(`BuildStorage::records_provenance`), a watchdog line, a failed-count at `maxRedsBeforeStop`, a missing summary or
(scoped) a red/unparsed quick step does NOT skip the exclusive phase / `touched-exclusive` step, so the pg
driver/cluster cases are reached. Cancel, an unavailable gate lock and a crashed/hung step (non-empty `reason`) still
skip it. The verdict stays `red` and a Postgres job never attests. Without an override nothing changes: a SQLite job
skips the exclusive phase on those conditions, and the skip text now names the watchdog line.

**Watchdog line (G3).** The first line matching `gate.watchdogRegex` in a step is recorded: `phases[].watchdog`,
`summary.watchdog = {step, line}`, and the compact status prints `watchdog: <step>: <line>` (structured key
`watchdog`). `reason` is untouched.

**Leaked clusters (tools side).** On Windows the test cluster's postmaster is bound to a
kill-on-close job (the fixture logs `owner_bound=yes|NO`), so a crashed or watchdog-aborted shard takes it down. The
build tool adds a DEFENCE IN DEPTH for the cases where that binding failed, on POSIX, or a job was lost to a daemon stop:
for a postgres job, `scratch_cleanup` first calls `BuildStorage::reap_pg_clusters(scratch_root, pg_root)`. For each
`<scratch>/pg/p*/cluster.identity` (`owner_pid owner_token data port server_pid server_token server_image`; a consumed
contract, pinned by tests/tools_build_reap_test.cpp against the fixture's own `format_cluster_record`) it acts by
IDENTITY only: the owner (pid + start token) still alive -> `owner-alive`, left, dir kept; no server identity ->
`unidentified`, left; the server's pid + token not alive -> `gone`; an image basename other than the recorded one ->
`image-mismatch`, left, dir kept; a `data` outside the scratch root -> `foreign-data`, left, dir kept; otherwise
`pg_ctl -D <data> stop -m fast -w` (argv, 30 s) then `wait_process_gone` 5 s -> `stopped`, else `signal_process(kill)`
(identity proven on the object) -> `killed`, else `LEAKED`. A LEAKED cluster's directory is NOT removed
(`remove_scratch_tree` keeps it). Every record writes `Kaarne: PG CLUSTER <outcome> pid=<n> data=<path>` to the job log
and `summary.pgClusters` = `[{outcome, pid, data}]`. Not covered: a daemon crash mid-job (a startup sweep over
`build_root()/tmp/*/pg/p*`, next to `reconcile_build_jobs_at_startup`, is a separate task).

**Triage: select the cases, or one test FILE per process.** A watchdog abort or crash in a shard still ends that
shard's process, so a full Postgres job's red count is not comparable between runs. To run chosen cases (and repeat
them) use the build tool, no manual gate route needed: `build action=test scope=cases cases="pg driver*,pg cluster*"
repeat=3` (§1c; it takes the gate lock itself, one row and one log, the first red stops). For a whole test FILE, or when
you need the per-file scratch roots and the cluster logs below, run it alone from your build dir, in a scratch
working directory, with the daemon variables unset (old-spelled ones too: the program refuses to start on some of them):

```
env $(env | cut -d= -f1 | grep -E '^KAARNE_' | grep -v '_CONTAINMENT_' | sed 's/^/-u /') \
  KAARNE_TEST_STORAGE=postgres KAARNE_PG_ROOT=<root> KAARNE_TEST_ROOT=<scratch> \
  KAARNE_HOME=<scratch>/home KAARNE_PROJECT_ROOT=<scratch>/proj KAARNE_REPO_ROOT=<scratch>/repo \
  KAARNE_WORKTREES_ROOT=<scratch>/wt KAARNE_BUILD_ROOT=<scratch>/build KAARNE_CACHE_ROOT=<scratch>/cache \
  <build dir>/kaarne_tests.exe "-sf=*tests?<name>_test.cpp" --kaarne-phase=concurrent
```

* The run prints `[kaarne-test-storage] backend=postgres source=env driver=built pg_root=<root>`.
* Each process starts its own throwaway cluster under `<scratch>/pg/p<pid>` and stops it at exit. A crashed or
  aborted process may leave its cluster behind (the build tool's job reaper above handles a job's clusters; a manual
  run does not). Stop it by its own data dir, never by name: `<root>/bin/pg_ctl -D <scratch>/pg/p<pid>/data stop -m fast`.
* A scratch working directory matters: a Server-backed fixture still takes the Postgres conninfo as a SQLite file
  name and leaves that file in the cwd (K10).
* The server-side error of a red is in `<scratch>/pg/p<pid>/postgresql.log`. Copy it while the process runs: the
  fixture deletes the cluster at exit.
* Scripts that do all of this: `run_file.sh` (with `CAPTURE_PGLOG=1`) under
  `<build root>/evidence/ccaa31cd57e298b20730b039be3cbedd/item7c-testport/<session>/scripts/`, and item 7a's
  `sweep_one.sh`.
* The exclusive cases need the gate lock. Take it first, or run `--kaarne-phase=concurrent` only. (`scope=cases`
  takes it for you.)
* Repeating ONE case alone N times (a "3× alone" or "30/30" claim) needs
  a new attempt dir every time, every failed
  attempt kept, exactly one case checked before a round counts. By default the first red stops the
  attempt (validation of a fixed, new or changed case). Counting reds and going on is only for an
  authorized fail-before rate on the unfixed tree (`FAIL_BEFORE_STAT=1` plus the authorization and
  the unfixed tree). Neither mode overrides the gate verdict, the flake policy or the crash rule.

**Writing a test that runs on both backends** (tests/support/TestDatabase.hpp):

* **A SQLite-idiom case** starts with `KAARNE_SKIP_UNLESS_SQLITE("<why>; the Postgres side is <case>")`. On a
  postgres run it prints `MESSAGE: SKIPPED under KAARNE_TEST_STORAGE=postgres: ...` and returns. It is never a
  silent skip, and never a way around a product defect. Examples of SQLite-idiom cases:
  * a migration from a hand-built pre-v120 fixture. Postgres starts at the v120 baseline and never runs a step
    at or below it. The Postgres side is schema_migration_test.cpp's
    `ensure_schema (both backends): a fresh database holds the baseline objects ...`.
  * an EXPLAIN program comparison;
  * SQLite rowid reuse.
* **Failure injection:** `kaarne::Testing::create_failure_trigger(db, {.name, .table, .event, .when, .message})` and
  `drop_failure_trigger`. On SQLite this is a `RAISE(ABORT|FAIL)` trigger (`.sqlite_temp` makes it `TEMP`). On
  Postgres it is a plpgsql function plus a `FOR EACH ROW` trigger.
* **Portable spellings:**

  | SQLite idiom | Portable form |
  |---|---|
  | `rowid` | `{SEQ}` (Statement and execute expand it; on SQLite it is still `rowid`) |
  | a `BEGIN IMMEDIATE`/`ROLLBACK` probe | `db.in_transaction()` |
  | a raw `BEGIN IMMEDIATE` for the caller's unit | `Transaction::begin` |
  | an `x'..'` literal | `bind_blob` |
  | `CAST(bytea AS TEXT) LIKE` | `encode(content, 'escape') LIKE` on Postgres |
  | `strftime('%s', x)` | `{EPOCH(x)}` |

* **Dialect-guard (`db.dialect() == Dialect::Sqlite`) only the lines that are SQLite's:** `PRAGMA`, `typeof()`,
  `sqlite_master.sql` text, FTS5 `MATCH`, `SELECT changes()`, `INSERT/UPDATE OR ...`, `last_insert_rowid()`.
  Postgres has a `sqlite_master` view (names only, `sql` is NULL) and a `pragma_table_info()` function, so a
  name/column probe already runs on both.
