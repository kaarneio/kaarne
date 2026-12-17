# Macro-ised role policy prompts (POLICY-PROMPTS-MACRO-ISED)

This folder holds the role policy prompts of this project's own roster, rewritten with the prompt
macros. These macros always have a value: repo_root, repo, roots.build, roots.worktrees,
roots.cache, kaarne_home and mcp_tool_prefix. These may have none: evidence_dir, worktree and daemon_url, so they are
written in their fallback form, which never refuses a launch. Kaarne expands them at launch with the
same expander it runs over briefRef briefs. The stored text stays raw.

Per policy there are two files:

- `<key>.prompt` is the new prompt text, raw, for reading and review.
- `<key>.role-policy.json` is the same text as a `kaarne.role-policy/1` document for the import
  route. It carries `format`, `key`, `displayName`, `revision` and `prompt`, and nothing else.
  `revision` is the revision of the shipped text: 1 for this release. It is informational and the import never
  compares it. An apply uses the `currentRevision` the preview shows, not the number in the document. Without
  `grants` and `variants`, an import changes the prompt only: grants keep their stored values and every variant is left untouched.

A test keeps the two files byte-identical and checks that the macro lint reports no error and no
warning for any of them. The `.gitattributes` here keeps both kinds of file LF in every checkout, so
a `core.autocrlf=true` checkout does not change their bytes, the sha256 pins, or what the PATCH
fallback stores. `kaarne --lint-macros packaging/policies` reads the documents too.

The folder holds nine policies: chief, overseer, planner, implementer, senior-implementer, investigator,
senior-investigator, verifier and `pre-legal` (display name "pre-Legal"). pre-legal is the ninth: a read-only
legal first-look researcher (no delegation, no merge capability) that works from primary sources only and writes
down every claim with its source, quote and status. A role that does not exist yet is created by the profile import
(`packaging/profiles/pre-Legal.json`, see its README), not by this folder's import route, which refuses to create a role
from a document that names no variant. After it exists, this folder's document replaces its prompt like any other. Codex
is a user step (a variant added in Settings, Roles); no model or variant is pinned in the document.

The full inventory (every literal site per policy and revision), the macro choices and the exact
calls to preview and apply each document are in `docs/role-policy-prompts-macroised.md`.

`{{mcp_tool_prefix}}` is the tool-name prefix the brand seam resolves: write
`{{mcp_tool_prefix}}search`, never a spelled-out `mcp__<key>__search`, so a change of the MCP key needs no
prompt edit. An older daemon that does not know the macro refuses it as unknown at import, so apply these documents
only after that daemon's redeploy.

Only a human Maintainer applies these, through the import route. Preview the document first: the preview shows the
`currentRevision` of the stored policy, and the apply sets `expectRevision` to that number, not to the `revision` in the
document. Export the policy again before you apply: if its revision or text has moved since the preview, preview again.
Applying an old document would undo that newer edit.
