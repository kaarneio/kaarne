# Role policy prompts and launch macros

A role is a prompt plus capabilities. The role policy prompts name the machine's paths (the primary
checkout, the build, cache and worktree roots, the kaarne home and the live daemon's port) through
launch macros instead of spelling them out, so one prompt serves every machine and the text the
auto-mode classifier reads carries the real values. The packaged documents are in `packaging/policies/`
(see its README). Applying them is an owner action (Maintainer or above); agents never apply.

## 1. What the launch does with role text

The bound policy revision's prompt (`system_prompt_append`) already goes through the shared launch
expander, in the system channel, at every launch site:

- `orchestrator(action="launch")`: `src/kaarne/Mcp/Tools/ToolsOrchestrator.cpp`, where
  `macro_raw_text.role_text = bound_profile.system_prompt_append` (pre-worktree lint) and
  `macro_raw_text.role_text = profile->system_prompt_append` (the real expansion, then
  `expand_launch_text(..., LaunchTextScope::system)`).
- `POST /api/agent-sessions`, respawn and resume preflight, and the launch-payload preview:
  `src/kaarne/Mcp/ApiRoutes.cpp`, the `.role_text = ...system_prompt_append` sites that feed
  `Orchestrator::expand_launch_text`.

There is one expander and one syntax (`Orchestrator/PromptMacros.hpp`, `Orchestrator/MacroContext.hpp`).
The stored text stays raw, and only the spawned harness sees the expanded bytes.

The offline lint, `kaarne --lint-macros`, lints a role-policy document's `prompt` as system-channel
role text, the same text the import route lints at save time (`src/kaarne/AdminCli.cpp`, `lint_one_file`).

## 2. Which macros, and why not plain worktree / build_dir / evidence_dir

A plain macro with no value refuses the launch (`lint_launch_text`, fail closed). A role prompt binds
every launch of that role: dashboard launches, launches without a worktree or an origin task, respawns.
A brief is named only by a lead that is launching a task in a worktree. The role texts therefore use
the canonical macro names, but a name that can lack a value is always written in its **fallback form**
(`{{name|words}}`). On a task launch in a worktree it expands to the exact value. On a launch that has
no value it expands to the words, and the launch is never refused.

| Macro (form) | Value at launch | Used for |
|---|---|---|
| `{{repo_root}}` | the canonical primary root (the launch falls back to the working dir, so it is never empty) | the primary checkout, `.kaarne/**`, `build/**`, `git -C`, `workingDir=` |
| `{{evidence_dir\|<build root>/evidence/<taskId>}}` | `<roots.build>/evidence/<task_id>` on a task launch; the words otherwise | a worker's OWN evidence dir (Implementer, Senior Implementer, Verifier; Senior Investigator + `/senior/`) |
| `{{worktree\|your session worktree}}` | the session's worktree; the words without one | a worker's own worktree (Implementer, Senior Implementer, Verifier) |
| `{{daemon_url\|the live daemon address}}` | the URL handed to the child; the words when none was handed | "the live kaarne at ...", the scratch-daemon port check |
| `{{roots.build}}`, `{{roots.worktrees}}`, `{{roots.cache}}` | RootsConfig (env > config > default), always set | gate lock, scratch roots, census, cache, other directories; a lead's reference to ANOTHER task's evidence (`{{roots.build}}/evidence/<taskId>`) |
| `{{repo}}` | the primary directory's name | the session build dir pattern |
| `{{kaarne_home}}` | always set | `config.json` |
| `{{mcp_tool_prefix}}` | `mcp__<key>__` from the brand seam, always set | every Kaarne tool name, `{{mcp_tool_prefix}}search` |

One name is left out on purpose:

- **`build_dir`** always has a value, so a fallback form would never apply. Without a worktree its value
  is `<working_dir>/build`. On a launch in the primary checkout, that is the primary's own build
  directory, which the same prompt lists as hands-off. The prompts keep the pattern
  `{{roots.build}}/{{repo}}/session-<id>`, which is the text they had.

The briefs (worker-rules@v6, verifier-rules@v4) use the plain `worktree` / `build_dir` / `evidence_dir`.
They are only ever named on task launches in a worktree, where each of those has its exact value.

## 3. Applying it (owner, Maintainer+; agents never apply)

What a prompt-only document (for example the shipped `verifier.role-policy.json`) does on import, against
a role that has grants and two variants:

- The preview names `prompt` alone, with `variantChanges: []` and both variants in `untouchedVariants`.
- The export after the apply carries grants and variants byte-equal to the export before, variant
  revisions included.
- The document's own `revision` is the revision of the shipped text (1 for this release). It is informational: the
  import never compares it, and an apply uses the `currentRevision` the preview shows, not the number in the document.
  `expectRevision` is the pin, and a stale pin gets 409 `stale_revision` with nothing written.
- The apply writes one revision with `source:"import"`.
- The replaced text still reads back from `GET .../roles/:key/revisions/<N>`.

Run the steps below per policy, in any order. Each key stands alone. `K` is the key, `N` the revision
the policy has now and `S` the sha256 you recorded for its current text. `KAARNE_URL` is the daemon, `T` is a human principal token
(never the daemon token). Run from the repo root.

**0. Precondition.** The deployed daemon serves the role-policy import routes: step 1 returns 200,
not 404. If it does not, use the fallback at the end of this section.

**1. Fresh export and pin check.** Stop for this key if either check fails.

```sh
K=implementer N=<current revision> S=<sha256 of the current text>
curl -sS -D "$K.hdr" -o "$K.current.prompt" -H "Authorization: Bearer $T" \
  "$KAARNE_URL/api/workspaces/kaarne/role-policies/$K/prompt?format=raw"
grep -i '^X-Kaarne-Policy-Revision' "$K.hdr"      # must print N
sha256sum "$K.current.prompt"                     # must print S
curl -sS -o "$K.before.role-policy.json" -H "Authorization: Bearer $T" \
  "$KAARNE_URL/api/workspaces/kaarne/role-policies/$K/export"   # the full pre-image, grants and variants included
```

A different revision or sha means the policy changed after the packaged document was written. Do not apply the document,
because it would undo that change. Port the macro wording onto `$K.current.prompt` by hand and import the result instead.

**2. Preview** (read-only):

```sh
printf '{"document":%s}' "$(cat packaging/policies/$K.role-policy.json)" > "$K.preview.json"
curl -sS -X POST -H "Authorization: Bearer $T" -H "Content-Type: application/json" \
  --data-binary @"$K.preview.json" "$KAARNE_URL/api/workspaces/kaarne/role-policies/import"
```

Expect `exists:true`, `currentRevision:N`, `changed:true`, `policyChanges` with exactly one entry
(`prompt`), `variantChanges: []`, every live variant listed in `untouchedVariants`, and no `warnings`.
Read `promptDiff`: it should show only macro and wording lines.

**3. Apply**, pinned to the previewed revision:

```sh
printf '{"document":%s,"apply":true,"expectRevision":%s}' "$(cat packaging/policies/$K.role-policy.json)" "$N" > "$K.apply.json"
curl -sS -X POST -H "Authorization: Bearer $T" -H "Content-Type: application/json" \
  --data-binary @"$K.apply.json" "$KAARNE_URL/api/workspaces/kaarne/role-policies/import"
```

Expect `applied:true` and `policyRevision: N+1`. A 409 `stale_revision` means the policy moved between
the preview and the apply: go back to step 1.

**4. History.** One save writes one revision, and the old text stays retrievable:

```sh
curl -sS -H "Authorization: Bearer $T" "$KAARNE_URL/api/workspaces/kaarne/roles/$K/revisions"
```

The newest row is `N+1` with `source:"import"`. Row `N` still holds the old prompt. Running step 1
again now prints `N+1` and the sha of the new text.

**Fallback (a daemon without the import routes).** `PATCH /api/workspaces/kaarne/role-policies/K` with
`{"systemPromptAppend": <the text of K.prompt>}`. It also writes one revision and its history row, and it
lints the macros at save time. It has no stale guard, so check by hand first that the role's
`policyRevision` in `GET /api/workspaces/kaarne/role-policies` is still `N`:

```sh
node -e 'process.stdout.write(JSON.stringify({systemPromptAppend: require("fs").readFileSync(process.argv[1], "utf8")}))' \
  "packaging/policies/$K.prompt" > "$K.patch.json"
curl -sS -X PATCH -H "Authorization: Bearer $T" -H "Content-Type: application/json" \
  --data-binary @"$K.patch.json" "$KAARNE_URL/api/workspaces/kaarne/role-policies/$K"
```
