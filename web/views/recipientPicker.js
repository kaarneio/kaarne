// SPDX-License-Identifier: AGPL-3.0-or-later
// Composer trigger split: `@` = people and agents, `#` = Kaarne content.
//
// The ADDRESS half of `@`: in a composer that can start a conversation (the
// quick-chat idle composer, the Inbox "New message" composer) picking an agent
// makes it the message's RECIPIENT — a chip above the text, not a token in it.
// Sending posts POST /api/agent-sessions/:id/messages {text, newThread:true}:
// the server births a thread (origin = that agent, first row the human's), the
// agent's wait channel gets from:"user" + threadId, and its answer
// (session(action="message", to="user", thread=...)) lands in the same Inbox
// thread, which the caller then opens.
//
// Pure helpers (ordering, labels) are exported for node --test; nothing here
// renders HTML from a string — el() builds text nodes, so a session title is
// never markup.

import { el } from '../dom.js';
import { api } from '../api.js';

export const SHORT_ID_LEN = 8;
export const ADDRESS_MAX_AGENTS = 8;
export const ADDRESS_MAX_MEMBERS = 4;

// running (working) -> idle (waiting for input) -> anything else (exited / killed).
export function agentStatusRank(row) {
  if (row?.status !== 'running') return 2;
  return row.needsInput ? 1 : 0;
}

// The word shown on a row: what the agent is doing right now.
export function agentStatusWord(row) {
  if (row?.status !== 'running') return row?.status || 'unknown';
  return row.needsInput ? 'idle' : 'running';
}

export function canReceive(row) {
  return row?.status === 'running';
}

export function shortSessionId(id) {
  return String(id ?? '').slice(0, SHORT_ID_LEN);
}

// "<Role> · <title>", or whichever of the two exists; "Agent <short id>" for an
// untitled ad-hoc session.
export function recipientLabel(row) {
  const role = row?.role || '';
  const title = row?.title || '';
  if (role && title && role !== title) return `${role} · ${title}`;
  return role || title || `Agent ${shortSessionId(row?.sessionId)}`;
}

// Chief first, then Overseer, then everyone else (a long-lived
// Chief has the OLDEST updatedAt, so recency alone buried it below the fold / past
// the row cap).
export function agentRolePriority(row) {
  const role = String(row?.role ?? '').trim().toLowerCase();
  if (role === 'chief') return 0;
  if (role === 'overseer') return 1;
  return 2;
}

// The picker's agent rows: rotated predecessors dropped (the lineage head speaks
// for them, and a message to one goes to the head anyway), filtered by `query`
// (title, role or id), ordered running -> idle -> exited, inside each group by
// role priority (Chief, Overseer, rest), then newest activity first. Exited rows
// stay listed (so a familiar agent is not just missing) but are disabled.
export function orderAgentRecipients(rows, query = '') {
  const q = String(query ?? '').toLowerCase();
  return (rows ?? [])
    .filter((r) => r && r.sessionId && !r.rotatedToSessionId)
    .filter((r) => !q
      || (r.title ?? '').toLowerCase().includes(q)
      || (r.role ?? '').toLowerCase().includes(q)
      || r.sessionId.toLowerCase().includes(q))
    .map((r, i) => ({ r, i }))
    .sort((a, b) => (agentStatusRank(a.r) - agentStatusRank(b.r))
      || (agentRolePriority(a.r) - agentRolePriority(b.r))
      || String(b.r.updatedAt ?? '').localeCompare(String(a.r.updatedAt ?? ''))
      || (a.i - b.i))
    .map(({ r }) => r);
}

// One dropdown hit per agent row (mentionDropdown.js renders resultType
// 'address_agent' with these title/subtitle strings).
export function agentHit(row) {
  return {
    resultType: 'address_agent',
    sessionId: row.sessionId,
    title: row.title ?? null,
    role: row.role ?? null,
    status: row.status,
    needsInput: Boolean(row.needsInput),
    workspaceSlug: row.workspaceSlug ?? null,
    disabled: !canReceive(row),
  };
}

export function agentHitTitle(hit) {
  return recipientLabel(hit);
}

export function agentHitSubtitle(hit) {
  const word = agentStatusWord(hit);
  return hit.disabled
    ? `agent · ${word} · ${shortSessionId(hit.sessionId)} · can’t receive messages`
    : `agent · ${word} · ${shortSessionId(hit.sessionId)}`;
}

// GET /api/agent-sessions for `workspace` ('all' = every workspace the caller
// sees). Quick (Ask AI) sessions included: they are agents a person may answer.
export async function fetchAgentRows(workspace) {
  if (!workspace) return [];
  try {
    return (await api.get(`/api/agent-sessions?workspace=${encodeURIComponent(workspace)}&includeQuick=1`)) ?? [];
  } catch {
    return [];
  }
}

// The recipient chip: "To <label> · <status> · <short id>" plus a remove button.
export function recipientChip(recipient, onRemove) {
  return el('span', { class: 'recipient-chip', title: recipient.sessionId },
    el('span', { class: 'recipient-chip-to muted small' }, 'To'),
    el('span', { class: 'recipient-chip-label' }, recipientLabel(recipient)),
    el('span', { class: 'recipient-chip-meta muted small' }, `${agentStatusWord(recipient)} · ${shortSessionId(recipient.sessionId)}`),
    onRemove ? el('button', {
      class: 'recipient-chip-remove', type: 'button', 'aria-label': `Remove recipient ${recipientLabel(recipient)}`,
      onclick: (ev) => { ev.preventDefault(); onRemove(); },
    }, '×') : null);
}

// The request a recipient send makes — exported so the payload is pinned by a test.
export function newThreadPayload(text, images = []) {
  const body = { text, newThread: true };
  if (images?.length) body.images = images;
  return body;
}

// Starts the thread. Resolves to the route's answer ({queued, threadId,
// messageId, newThread, sessionId}).
export function sendToRecipient(recipient, text, images = []) {
  return api.post(`/api/agent-sessions/${encodeURIComponent(recipient.sessionId)}/messages`, newThreadPayload(text, images));
}
