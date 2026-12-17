# Default role profiles

This folder is the starter roster for a kaarne install: nine working roles, each as one
`<name>.json` file, plus `roster.json` (the role policies they belong to) and
`suggested-models.txt` (a plain-text sidecar, see below). The files are the format written by
`kaarne --export-profiles` and read by `kaarne --import-profiles`; nothing in them is specific to
one machine, project or person.

## The roles

| Role | What it is for | Brief it expects |
| --- | --- | --- |
| Chief | Runs one ruled, active plan end to end by directing Overseers; never edits code, builds or merges; answers to the user. | none (it launches the others and writes their briefs) |
| Overseer | Leads one lane (a plan or a bounded task set): launches and checks Implementers, Verifiers and Investigators, keeps the board honest, gives the merge clearance. | none |
| Planner | Turns a goal into a draft plan record (tasks, execution order, open questions) through the `work` tool; read-only otherwise. | none |
| Implementer | Does ONE task in its own worktree and build directory, reports with evidence, never merges. | `worker-rules@v2` |
| Senior Implementer | Same as Implementer, for tasks marked HARD (locks, lifecycles, concurrency, a prior failed attempt). | `worker-rules@v2` |
| Investigator | Read-only root-cause researcher for one "why is X happening" question. | `worker-rules@v2` |
| Senior Investigator | Read-only researcher for the hard, intermittent or cross-layer cases; keeps a timeline and a hypothesis ledger. | `worker-rules@v2` |
| pre-Legal | Read-only legal first-look researcher for one question: primary sources only, every claim a sourced row with a status, a deadline table, what speaks against the user, questions for a lawyer. Contacts nobody, files nothing, pays nothing; not legal advice. | `worker-rules@v2` |
| Verifier | The independent gate for one piece of work: rebuilds, runs the full gate itself, and is the only role that merges. | `verifier-rules@v2` (and the worker rules it points to) |

The profiles carry no default brief: a lead names the brief when it launches a worker
(`briefRef`: `worker-rules@v2` or `verifier-rules@v2`). The two briefs ship in `../briefs/` and are
copied to `<project>/.kaarne/briefs/` by `kaarne setup --seed-briefs`.

## Models: shipped blank, suggestions in a table

Every profile ships with `model` and `effort` **blank**, so a seeded profile runs on whatever your
endpoint's ambient default is. Set a model per profile in the dashboard (or with
`kaarne --edit-agent-profile`) once you know what your endpoint offers.

The models the project's author runs each role on are listed here as a suggestion only. Each
profile file carries its suggested model in an optional top-level `suggestedModel` key, beside the
blank `model`. Kaarne **ignores** it on import (the stored `model` stays blank, so the profile runs on
your endpoint's default); it is there for you to read, and `kaarne --export-profiles` writes it back
when you export into the folder the profile was seeded from. Every other unknown key is still
refused. `suggested-models.txt` (one line per profile: `name<TAB>model<TAB>effort`) stays as the
plain-text list; it also carries the suggested effort, which has no JSON key.

| Role | Suggested model | Suggested effort |
| --- | --- | --- |
| Chief | claude-fable-5-1[1M] | high |
| Overseer | claude-sonnet-5-5[1M] | high |
| Planner | claude-fable-5-1[1M] | high |
| Implementer | claude-sonnet-5-5[1M] | high |
| Senior Implementer | claude-opus-5-5[1M] | high |
| Investigator | claude-sonnet-5-5[1M] | high |
| Senior Investigator | claude-opus-5-5[1M] | high |
| pre-Legal | claude-sonnet-5-5[1M] | high |
| Verifier | claude-sonnet-5-5 | high |

## Seeding and re-seeding

- With the setup wizard (local or server role): `kaarne setup --seed-profiles --workspace <workspace>`
  (add `--seed-briefs` for the briefs). It shows a dry-run diff and asks before writing; under `--yes`
  it seeds only when you pass the flag explicitly. The workspace must already exist (index a repo
  into it first).
- Directly: `kaarne --import-profiles <workspace> <this folder> --dry-run` to look, then without
  `--dry-run` to apply. The default is `--skip-existing`: a profile whose name already exists in the
  workspace is left alone, so seeding twice changes nothing. `--overwrite` replaces an existing
  profile with the file's fields (the dry-run shows exactly which).
- Endpoints travel by name and these files name none (`endpoint_id` is blank), so a seeded profile
  uses the ambient default endpoint until you pick one.
- To publish your own tuned roster the other way: `kaarne --export-profiles <workspace> <folder>`.

The prompt texts in the files are written without machine-specific paths. The places where a project
supplies its own values (its primary checkout, evidence folder, gate lock, budget limits, ...) read as
neutral wording here; the briefs in `../briefs/` spell the path-shaped ones with prompt macros
(repo_root, evidence_dir, ...) that kaarne expands at launch.
