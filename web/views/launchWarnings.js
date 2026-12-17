// SPDX-License-Identifier: AGPL-3.0-or-later
// The launch route answers 201 with a
// `warnings` array when the launch succeeded but something the user should see
// first is off (a Codex launch outside a Kaarne-provisioned worktree / quick-chat
// dir has no Kaarne MCP server or AGENTS.md; a config.toml policy value was
// rejected). A warning is NEVER a refusal: the session is running. The launch
// form therefore holds its modal open on warnings and offers "Open session"
// instead of navigating away before they are read.

import { el, notice } from '../dom.js';

// The launch response's warnings as a clean list of non-empty strings.
export function launchWarnings(result) {
  const raw = result && Array.isArray(result.warnings) ? result.warnings : [];
  return raw.filter((w) => typeof w === 'string' && w.trim()).map((w) => w.trim());
}

// null when there is nothing to show; else a node: one warning notice per
// message plus an "Open session" button that calls onOpen().
export function launchWarningPanel(result, onOpen) {
  const warnings = launchWarnings(result);
  if (!warnings.length) return null;
  const open = el('button', { type: 'button', class: 'btn btn-primary launch-open-session' }, 'Open session');
  open.addEventListener('click', () => onOpen());
  return el('div', { class: 'launch-warnings' },
    ...warnings.map((w) => notice('warning', w)),
    el('div', { class: 'launch-warnings-actions' }, 'The session was launched. ', open));
}
