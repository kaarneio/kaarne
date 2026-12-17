// SPDX-License-Identifier: AGPL-3.0-or-later
// The dashboard half of a sleeping
// session: the Wake button and the Wake log panel body. Shared by the board row
// (orchestratorBoard.js) and the session page (sessionView.js).
//
//   GET  /api/agent-sessions/:id/wake-log -> { sessionId, status, events:[{eventId, kind, subject, payload, repeatCount,
//        created, delivered, form, ...}] }, newest first. `delivered` is null while the event waits; `form`
//        ("resume" | "successor") is set once it was delivered, null before.
//   POST /api/agent-sessions/:id/wake     -> 202; records a `poke` wake_event, the wake scheduler does the rest.
//
// No new design language: the log is the panel kit's dataTable inside the session page's panel card, the
// button is the board's own .btn.btn-small.

import { friendlyMessage } from '../api.js';
import { el, badge, fmtAgo } from '../dom.js';
import { dataTable } from '../ui/list.js';
import { notify } from '../ui/notices.js';

export const WAKE_LOG_PATH = (sessionId) => `/api/agent-sessions/${encodeURIComponent(sessionId)}/wake-log`;
export const WAKE_PATH = (sessionId) => `/api/agent-sessions/${encodeURIComponent(sessionId)}/wake`;

export function isSleeping(row) {
  return row?.status === 'sleeping';
}

// "slept 5m ago · 3 events waiting" -- the board/session row's tooltip and the session page's strip text.
export function sleepSummary(row) {
  const parts = [row?.sleptAt ? `slept ${fmtAgo(row.sleptAt)}` : 'asleep'];
  const ready = Number(row?.readyEventCount) || 0;
  parts.push(ready === 0 ? 'no events waiting' : `${ready} event${ready === 1 ? '' : 's'} waiting`);
  return parts.join(' · ');
}

// The wake log's collapsed-panel summary line.
export function wakeLogSummary(events) {
  if (!Array.isArray(events) || events.length === 0) return 'no wake events';
  const waiting = events.filter((e) => !e.delivered).length;
  const total = `${events.length} event${events.length === 1 ? '' : 's'}`;
  return waiting > 0 ? `${total} · ${waiting} waiting` : total;
}

const KIND_TONE = { poke: 'info', report: 'good', question: 'warning', budget: 'warning', child: 'neutral' };

function formBadge(event) {
  if (!event.delivered) return el('span', { class: 'muted' }, '—');
  return badge(event.form === 'successor' ? 'warning' : 'neutral', event.form ?? 'resume');
}

// What the scheduler says about an event it is holding back: the API's
// `refusalReason` -- `max_live` (the node is at its chart cap, no successor may start) or `budget` (the node's day
// is over refuseAt). Shown in the Delivered cell in place of "waiting"; `refusalDetail` is its tooltip.
const REFUSAL_LABEL = { max_live: 'held: node at maxLive', budget: 'held: over budget' };

function deliveredCell(e) {
  if (e.delivered) return el('span', { title: e.delivered }, fmtAgo(e.delivered));
  if (e.refusalReason) {
    return el('span', { class: 'wake-held', title: e.refusalDetail || '' }, badge('warning', REFUSAL_LABEL[e.refusalReason] ?? `held: ${e.refusalReason}`));
  }
  return el('span', { class: 'muted' }, 'waiting');
}

// The log table (a <p> when empty). Columns: kind, subject, created, delivered, form.
export function wakeLogTable(events) {
  return dataTable({
    columns: [
      { label: 'Kind', render: (e) => badge(KIND_TONE[e.kind] ?? 'neutral', e.kind) },
      {
        label: 'Subject',
        render: (e) => el('span', { class: 'mono', title: e.payload || e.subject },
          e.subject, e.repeatCount > 1 ? el('span', { class: 'muted' }, ` ×${e.repeatCount}`) : null),
      },
      { label: 'Created', render: (e) => el('span', { title: e.created ?? '' }, e.created ? fmtAgo(e.created) : '–') },
      { label: 'Delivered', render: deliveredCell },
      { label: 'Form', render: formBadge },
    ],
    rows: Array.isArray(events) ? events : [],
    emptyText: 'No wake events recorded for this session yet.',
  });
}

// The Wake button. Click -> POST .../wake; `onWoken(result)` after the poke is recorded (the caller refreshes its
// log), `onError(message)` otherwise (default: a notice). A second click while the request runs is ignored.
export function wakeButton(row, api, { onWoken = null, onError = null } = {}) {
  if (!isSleeping(row)) return null;
  const btn = el('button', {
    class: 'btn btn-small', type: 'button', 'data-wake-session': row.sessionId,
    title: 'Wake this session now: records a poke event and the wake scheduler resumes it.',
  }, 'Wake');
  btn.addEventListener('click', async (ev) => {
    ev.preventDefault?.();
    ev.stopPropagation?.();
    if (btn.disabled) return;
    btn.disabled = true;
    try {
      const result = await api.post(WAKE_PATH(row.sessionId), {});
      btn.textContent = 'Poked';
      btn.title = 'A poke event is recorded; the scheduler wakes the session on its next pass.';
      if (onWoken) await onWoken(result);
    } catch (e) {
      btn.disabled = false;
      const message = friendlyMessage(e);
      if (onError) onError(message);
      else notify(message, { variant: 'critical' });
    }
  });
  return btn;
}

// GET the log; null on any failure or odd shape (best-effort, like the page's other polls).
export async function fetchWakeLog(api, sessionId) {
  try {
    const resp = await api.get(WAKE_LOG_PATH(sessionId));
    return Array.isArray(resp?.events) ? resp : null;
  } catch {
    return null;
  }
}
