// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/deliveryAttempts.js — the delivery-attempts UI.
//
// A delivery-tracking session (Codex) records each queued message as a durable
// delivery attempt before writing it to the child. An attempt whose outcome is
// unknown ("uncertain") — or a dispatch that began and never settled — blocks
// the session's delivery worker until a human decides: Retry (queue it again)
// or Discard (drop it). A settled wait result needs no human: Resume discards it.
// The API:
//   GET  /api/agent-sessions/:id/delivery-attempts
//        -> {sessionId, queue, unresolved, deliveryAttempts:[{attemptId, state,
//           resolvable, unresolved, text, textTruncated, imageCount, detail, ...}]}
//   POST /api/agent-sessions/:id/delivery-attempts/:attempt/resolve {resolution}
//        -> {resolution, state:'retried'|'discarded', mailboxId, unresolved}
//        409 stale/duplicate/dispatch_begun, 404 reaped, 403 non-admin, 400 bad body
// and every session JSON row carries `unresolvedDeliveryAttempts` (an integer;
// ABSENT on an older daemon — treated as 0, never an error).
//
// Two pieces, both kit-only (dom.js + chips.js, no api.js import — the api is
// injected, like sessionGit.js):
//   deliveryAttemptsChip(row)            the board row/card badge, null at 0
//   mountDeliveryAttemptsPanel({...})    the session page's attempts panel
//
// No polling anywhere: the badge reads the session rows the board already
// fetches; the panel GETs the list once on mount (and on its own Refresh
// button), and mutates from the POST response.

import { el, replace } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js';
import { chip } from './chips.js';
import { notify } from './notices.js'; // UX-NOTICES

const NOT_RESOLVABLE_NOTE = 'A dispatch has begun for this message — it cannot be retried or discarded until it settles.';

// Which decision the user is making. A tool-result attempt's request id is its
// receipt token ("tr_" + hex, ToolResultDeliveryStore). `detail` cannot tell: the
// store replaces it when a generation ends, which is exactly when this panel shows.
export function attemptKind(attempt) {
  return typeof attempt?.requestId === 'string' && attempt.requestId.startsWith('tr_') ? 'tool_result' : 'user_turn';
}

export const ATTEMPT_KIND_HINT = {
  tool_result: 'Wait result: Resume discards this on its own. Decide now only to keep it: retry may deliver a result the model already acted on; discard loses it if it did not.',
  user_turn: 'User message: retry may send a message the agent already started on; discard loses it if it never arrived.',
};

// The unresolved count of a session JSON row. Absent, null, negative, NaN or a
// non-number all mean "nothing to decide" — a stale daemon must never break a row.
export function unresolvedAttemptCount(row) {
  const n = row?.unresolvedDeliveryAttempts;
  return typeof n === 'number' && Number.isFinite(n) && n > 0 ? Math.floor(n) : 0;
}

export function attemptsTitle(n) {
  return `${n} delivery attempt${n === 1 ? '' : 's'} need${n === 1 ? 's' : ''} a decision`;
}

// The board badge: a warning chip carrying the count, null when there is nothing to decide.
export function deliveryAttemptsChip(row) {
  const n = unresolvedAttemptCount(row);
  if (n === 0) return null;
  return el('span', { class: 'orch-delivery-chip', 'data-unresolved': String(n) },
    chip(`${n} to decide`, { tone: 'warning', title: attemptsTitle(n) }));
}

const STATE_TONE = { uncertain: 'warning', rejected: 'critical', dispatch_begun: 'info', retried: 'good', discarded: 'neutral' };

function stateChip(state) {
  return chip(String(state ?? 'unknown').replace(/_/g, ' '), { tone: STATE_TONE[state] ?? 'neutral', title: `State: ${state}` });
}

// ApiError messages are server-authored and safe to show; anything else (a network
// drop, a runtime TypeError) collapses to one generic line — same rule as
// api.js's friendlyMessage, restated here because the kit does not import api.js.
function errorMessage(e) {
  return e && typeof e.status === 'number' && e.message
    ? e.message
    : 'Something went wrong — check your connection and try again.';
}

const attemptPath = (sessionId) => `/api/agent-sessions/${encodeURIComponent(sessionId)}/delivery-attempts`;

// mountDeliveryAttemptsPanel({sessionId, api, initialCount}) -> {element, refresh, count}
//   initialCount — the session row's unresolvedDeliveryAttempts. The panel is
//   hidden and makes NO request while it is 0/absent (a session without the
//   feature, or an older daemon whose list route would 404); with count > 0 it
//   GETs the list once.
export function mountDeliveryAttemptsPanel({ sessionId, api, initialCount = 0 } = {}) {
  const root = el('section', { class: 'card delivery-attempts-panel', 'data-session-id': sessionId });
  root.hidden = true;

  let attempts = [];
  let unresolved = Math.max(0, Number(initialCount) || 0);
  let loadError = null;
  const inFlight = new Set(); // attemptIds with a POST in the air — no double submit
  const errors = new Map();   // attemptId -> message, shown inline next to the attempt

  async function fetchList() {
    try {
      const res = await api.get(attemptPath(sessionId), { fresh: true });
      attempts = Array.isArray(res?.deliveryAttempts) ? res.deliveryAttempts : [];
      if (typeof res?.unresolved === 'number') unresolved = res.unresolved;
      loadError = null;
    } catch (e) {
      loadError = errorMessage(e);
    }
    paint();
  }

  async function resolve(attempt, resolution) {
    const id = attempt.attemptId;
    if (inFlight.has(id)) return;
    inFlight.add(id);
    errors.delete(id);
    paint();
    try {
      const res = await api.post(`${attemptPath(sessionId)}/${encodeURIComponent(id)}/resolve`, { resolution });
      // 200: update from the response — no extra request.
      const hit = attempts.find((a) => a.attemptId === id);
      if (hit) {
        hit.state = res?.state ?? (resolution === 'retry' ? 'retried' : 'discarded');
        hit.resolvable = false;
        hit.unresolved = false;
      }
      if (typeof res?.unresolved === 'number') unresolved = res.unresolved;
      inFlight.delete(id);
      paint();
      notify(resolution === 'retry' ? 'Message queued again.' : 'Message discarded.', { variant: 'success', id: 'delivery-attempt' }); // UX-NOTICES
    } catch (e) {
      errors.set(id, errorMessage(e));
      inFlight.delete(id);
      if (e && (e.status === 409 || e.status === 404)) {
        // Stale / duplicate / reaped: the row we are showing is out of date. This
        // one re-fetch of the list is the ONLY extra request a failed resolve
        // makes; it makes the stale row update or disappear (the message stays).
        await fetchList();
      } else {
        paint(); // 403 / 400 / 5xx / network: re-enable the buttons, nothing else to learn
      }
    }
  }

  function attemptRow(a) {
    const busy = inFlight.has(a.attemptId);
    const text = typeof a.text === 'string' ? a.text : '';
    const meta = [];
    if (a.imageCount > 0) meta.push(`${a.imageCount} image${a.imageCount === 1 ? '' : 's'}`);
    if (a.textTruncated && a.bodyChars > 0) meta.push(`${a.bodyChars} chars in all`);
    const buttons = a.resolvable === true
      ? el('span', { class: 'delivery-attempt-actions' },
        el('button', {
          class: 'btn btn-small', type: 'button', 'data-resolution': 'retry', disabled: busy,
          title: 'Queue this message for delivery again',
          onclick: () => resolve(a, 'retry'),
        }, busy ? 'Working…' : 'Retry'),
        el('button', {
          class: 'btn btn-small btn-danger', type: 'button', 'data-resolution': 'discard', disabled: busy,
          title: 'Drop this message — it will not be delivered',
          onclick: () => resolve(a, 'discard'),
        }, 'Discard'))
      : null;
    const note = a.state === 'dispatch_begun' ? el('p', { class: 'muted delivery-attempt-note' }, NOT_RESOLVABLE_NOTE) : null;
    const hint = a.resolvable === true ? el('p', { class: 'muted delivery-attempt-hint', 'data-kind': attemptKind(a) }, ATTEMPT_KIND_HINT[attemptKind(a)]) : null;
    const err = errors.get(a.attemptId);
    return el('li', { class: 'delivery-attempt', 'data-attempt-id': a.attemptId, 'data-state': a.state },
      el('div', { class: 'delivery-attempt-head' }, stateChip(a.state), buttons),
      text ? el('p', { class: 'delivery-attempt-text mono' }, text, a.textTruncated ? '…' : '') : null,
      meta.length ? el('p', { class: 'muted delivery-attempt-meta' }, meta.join(' · ')) : null,
      a.detail ? el('p', { class: 'muted delivery-attempt-detail' }, linkifyText(a.detail, { fileLink: viewerFileLink })) : null,
      hint,
      note,
      err ? el('p', { class: 'delivery-attempt-error', role: 'alert' }, err) : null);
  }

  function paint() {
    // Shown only when something is (or was) there to decide. An error with no list
    // yet still shows, so a failed load is never a silent empty page.
    const visible = unresolved > 0 || attempts.length > 0 || loadError != null;
    root.hidden = !visible;
    if (!visible) { replace(root); return; }
    // An error whose attempt is gone from the list (reaped -> 404) has no row to sit
    // next to; show it at the panel level so it is never lost.
    const present = new Set(attempts.map((a) => a.attemptId));
    const orphans = [...errors.entries()].filter(([id]) => !present.has(id));
    replace(root,
      el('div', { class: 'delivery-attempts-head' },
        el('h2', { class: 'delivery-attempts-title' }, 'Delivery attempts'),
        unresolved > 0 ? chip(`${unresolved} to decide`, { tone: 'warning', title: attemptsTitle(unresolved) }) : chip('all decided', { tone: 'good' }),
        el('button', {
          class: 'btn btn-small', type: 'button', title: 'Re-read the attempts from the server',
          onclick: () => fetchList(),
        }, 'Refresh')),
      el('p', { class: 'muted' }, 'These messages were queued for the agent but their delivery is unconfirmed. The session will not deliver anything further until each one is retried or discarded.'),
      loadError ? el('p', { class: 'delivery-attempt-error', role: 'alert' }, loadError) : null,
      ...orphans.map(([, msg]) => el('p', { class: 'delivery-attempt-error', role: 'alert' }, msg)),
      el('ul', { class: 'delivery-attempt-list' }, ...attempts.map(attemptRow)));
  }

  paint();
  const ready = unresolved > 0 ? fetchList() : Promise.resolve();
  return { element: root, refresh: fetchList, count: () => unresolved, ready };
}
