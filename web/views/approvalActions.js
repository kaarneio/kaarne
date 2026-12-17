// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/approvalActions.js — the inline answer strip for a Codex approval request.
//
// A Codex session blocked on an approval request shows, wherever the dashboard
// shows its "awaiting approval" badge, WHAT it asks and the buttons to answer it:
// Accept (this once) · Accept for session · Decline. Nothing here is a second
// permission UI: a click goes through the SAME Codex family adapter the transcript
// pane's approve/deny block uses (lib/permissionFamilies.js createCodexFamily:
// GET .../codex-requests for the live `generation`, then POST .../codex-requests/
// :requestId/decide {decision, generation}), i.e. the route orchestrator(action=
// "decide") ends in. The strip exists because the transcript pane can be hidden or
// collapsed while a request waits, and the workers rail never had buttons.
//
// Drawn only for an admin (every answer is require_admin) and only for a command or
// file-change request (the kinds whose answer is a plain decision); any other kind
// (permission grants, MCP form, user input) shows its text and a pointer to the
// session page, where the block has the forms. The row's `pendingApproval.requests`
// is the feed (GET /api/agent-sessions): nothing is polled here.
//
//   approvalItems(row)                        -> the answerable items of a row
//   createApprovalsHost({api, isAdmin, ...})  -> {node, paint(rows)} one DOM host
//
// Every string is server data and is only ever set as text.

import { el, replace, badge } from '../dom.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { createCodexFamily } from '../lib/permissionFamilies.js';

// The three buttons, in order; the wire decision each sends (decisions[] of the
// request says which of them it takes: a request that does not list one gets no
// button for it).
export const QUICK_DECISIONS = [
  { decision: 'accept', label: 'Accept', title: 'Let Codex do this once', tone: 'primary' },
  { decision: 'acceptForSession', label: 'Accept for session', title: 'Let Codex do this, and the same again for the rest of the session', tone: 'primary' },
  { decision: 'decline', label: 'Decline', title: 'Refuse — Codex is told no and carries on', tone: 'danger' },
];

const ANSWERABLE_KINDS = new Set(['command', 'fileChange']);

// [{sessionId, requestId, kind, text, decisions:[QUICK_DECISIONS entries it takes]}] for a
// row: its pending requests, in order. An entry with no decision to offer (an
// unanswerable kind, or no decisions listed) has an empty `decisions`: it is shown
// as text only.
export function approvalItems(row) {
  const requests = Array.isArray(row?.pendingApproval?.requests) ? row.pendingApproval.requests : [];
  return requests
    .filter((r) => r && typeof r.requestId === 'string' && r.requestId)
    .map((r) => {
      const listed = Array.isArray(r.decisions) ? r.decisions : [];
      return {
        sessionId: row.sessionId,
        requestId: r.requestId,
        kind: typeof r.kind === 'string' ? r.kind : '',
        text: typeof r.text === 'string' && r.text ? r.text : 'Codex is waiting for an approval',
        decisions: ANSWERABLE_KINDS.has(r.kind) ? QUICK_DECISIONS.filter((d) => listed.includes(d.decision)) : [],
      };
    });
}

// Answer one request: re-read the live generation (the row's feed has none), check the
// request is still there, then decide. -> {ok:true, status:'allow'|'deny'} | {ok:false,
// stale?, message}. Never retries (a 409 is final).
export async function answerApproval({ api, sessionId, requestId, decision }) {
  const family = createCodexFamily({ api });
  let items;
  try {
    items = await family.poll(sessionId);
  } catch (e) {
    return { ok: false, message: e && typeof e.status === 'number' && e.message ? e.message : 'Could not read the pending requests — try again.' };
  }
  const item = items.find((i) => i.requestId === requestId);
  if (!item) return { ok: false, stale: true, message: 'This request is no longer pending.' };
  return family.decide(sessionId, item, decision);
}

const MORE_NOTE = 'More requests are waiting — open the session to answer them.';

// One host element for any number of rows (the session page's one row, the rail's every
// row with a pending approval). paint(rows) draws, keeping the node of a request that is
// still pending (so a click in flight, its disabled buttons and its result line survive
// the next poll); a request that left the feed disappears with it.
//   deps.api      the dashboard api (get/post)
//   deps.isAdmin  () => boolean   (read at every paint; non-admin = nothing drawn)
//   deps.onDecided(sessionId)     after a successful answer (optional)
//   deps.label(row) -> text       how a row is named in the strip (default: its title)
//   deps.href(row)  -> href|null  makes that name a link to the session (default: none)
export function createApprovalsHost(deps) {
  const node = el('div', { class: 'approval-strip-host' });
  const nodes = new Map(); // `${sessionId}|${requestId}` -> {node, decided}
  let keysShown = '';

  function paintItem(entry, item, row) {
    const busy = { value: false };
    const status = el('span', { class: 'approval-strip-status muted small', role: 'status' });
    const buttons = item.decisions.map((d) => {
      const btn = el('button', { class: `btn btn-small${d.tone === 'danger' ? ' btn-danger' : d.tone === 'primary' ? ' btn-primary' : ''}`, type: 'button', title: d.title, 'data-decision': d.decision }, d.label);
      btn.addEventListener('click', async () => {
        if (busy.value) return;
        busy.value = true;
        for (const b of buttons) b.disabled = true;
        replace(status, 'Sending…');
        const result = await answerApproval({ api: deps.api, sessionId: item.sessionId, requestId: item.requestId, decision: d.decision });
        if (result.ok) {
          const said = d.decision === 'decline' ? 'Declined.' : d.decision === 'acceptForSession' ? 'Accepted for the session.' : 'Accepted.';
          replace(status, said);
          notify(`Codex request: ${said}`, { variant: 'success', id: 'approval-decision' }); // UX-NOTICES
          entry.decided = true;
          deps.onDecided?.(item.sessionId);
          return;
        }
        replace(status, result.message ?? 'Something went wrong — try again.');
        if (!result.stale) { busy.value = false; for (const b of buttons) b.disabled = false; } // stale = final: buttons stay off
      });
      return btn;
    });
    const name = deps.label ? deps.label(row) : null;
    const href = deps.href ? deps.href(row) : null;
    const nameNode = name ? (href ? el('a', { class: 'approval-strip-name', href }, name) : el('strong', { class: 'approval-strip-name' }, name)) : null;
    const text = el('span', { class: 'approval-strip-text', title: item.text }, item.text);
    return el('div', { class: 'approval-strip', 'data-session-id': item.sessionId, 'data-request-id': item.requestId, 'data-kind': item.kind },
      badge('warning', 'awaiting approval'), nameNode, text,
      buttons.length ? el('span', { class: 'approval-strip-buttons' }, ...buttons) : el('span', { class: 'approval-strip-note muted small' }, 'Answer this one on the session page.'),
      status);
  }

  function paint(rows) {
    const live = deps.isAdmin?.() === true ? (Array.isArray(rows) ? rows : []) : [];
    const wanted = [];
    for (const row of live) {
      const items = approvalItems(row);
      if (!items.length) continue;
      const count = Number(row.pendingApproval?.count) || items.length;
      items.forEach((item, i) => wanted.push({ key: `${item.sessionId}|${item.requestId}`, item, row, more: i === items.length - 1 && count > items.length }));
    }
    const keys = wanted.map((w) => w.key);
    for (const k of [...nodes.keys()]) if (!keys.includes(k)) nodes.delete(k);
    const drawn = [];
    for (const w of wanted) {
      let entry = nodes.get(w.key);
      if (!entry) {
        entry = { decided: false };
        entry.node = paintItem(entry, w.item, w.row);
        nodes.set(w.key, entry);
      }
      drawn.push(entry.node);
      if (w.more) drawn.push(el('p', { class: 'approval-strip-more muted small' }, MORE_NOTE));
    }
    const shown = keys.join('\n') + wanted.map((w) => (w.more ? '+' : '-')).join('');
    if (shown !== keysShown) { keysShown = shown; replace(node, ...drawn); }
    node.hidden = drawn.length === 0;
    return drawn.length;
  }

  return { node, paint, _nodes: nodes };
}
