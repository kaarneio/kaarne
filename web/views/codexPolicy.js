// SPDX-License-Identifier: AGPL-3.0-or-later
// The effective Codex policy on the board
// row. GET /api/agent-sessions carries `codexPolicy` {approvalPolicy, sandbox,
// cliVersion} (persisted at schema v93) on codex-harness rows ONLY
// (null on a pre-v93 codex row; the key is absent on every Claude row), so a
// row without it renders exactly as before. Pure and DOM-free so it is
// unit-testable (web/codexPolicy.test.mjs); the board turns the result into a
// titled badge next to the F1 "codex turn failed" hint. Every value is plain
// text -- the caller hands it to el()/badge(), which create text nodes, never
// HTML.

function text(v) {
  return typeof v === 'string' && v.trim() ? v.trim() : null;
}

// null when the row has nothing to show; else {label, title}:
//   label  "codex: on-request · workspace-write · v0.43.0" (known parts only)
//   title  the full sentence, with "unknown" for a part the row never recorded.
export function codexPolicyHint(row) {
  const policy = row && row.codexPolicy;
  if (!policy || typeof policy !== 'object') return null;
  // Defensive: the daemon only emits it for codex rows; never decorate another harness.
  const harness = text(row.harness);
  if (harness && harness.toLowerCase() !== 'codex') return null;
  const approval = text(policy.approvalPolicy);
  const sandbox = text(policy.sandbox);
  const version = text(policy.cliVersion);
  if (!approval && !sandbox && !version) return null;
  const parts = [approval, sandbox, version ? `v${version.replace(/^v/i, '')}` : null].filter(Boolean);
  return {
    label: `codex: ${parts.join(' · ')}`,
    title: `Codex approval policy: ${approval ?? 'unknown'}; sandbox: ${sandbox ?? 'unknown'}; CLI version: ${version ?? 'unknown'}`,
  };
}
