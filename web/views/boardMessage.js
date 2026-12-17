// SPDX-License-Identifier: AGPL-3.0-or-later
// What the board's "Message" buttons do. ONE helper for both: the
// Cockpit Peek's Message button (boardPeek.js) and the Lanes lead line's (boardLanes.js)
// call messageAgent(), so the two cannot drift apart. Before this they navigated to the
// session page and focused its composer — a Message button that turned out to be the
// transcript. The transcript keeps its own labelled button on both surfaces.
//
// messageAgent(sessionId, { ids?, title?, getThreads?, navigate?, api?, openModal?, notify? })
//   1. A thread FROM that agent in the board's already-fetched attention feed (the inbox
//      threads the feed holds — this module never fetches them, so there is no second
//      poll) -> navigate to it: #/inbox/:threadId. The Inbox is where a person talks to
//      an agent that has already written to them.
//   2. None -> a quick-message card (the kit's modal) with a text box; Send posts
//      POST /api/agent-sessions/:id/messages {text} — the route the session page's composer
//      posts to — and the person stays on the board. A failure shows in the card and
//      keeps the text.
//   ids        — every session id the row stands for (a rotated lineage's members): a thread
//                from any of them counts. Defaults to [sessionId].
//   getThreads — () -> the feed's threads (attentionFeed.state.threads).
//
// threadFor(threads, ids) -> threadId | null   pure: the newest OPEN thread whose
//   originSessionId is one of ids (a resolved thread is no way to reach a running agent).
//
// CSP: no style strings, no innerHTML. Class names: board-msg, board-msg-hint,
// board-msg-text, board-msg-result, board-msg-actions (style.css).

import { api as defaultApi, friendlyMessage } from '../api.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { el, replace, notice, parseServerTime } from '../dom.js';
import { modal as defaultModal, toast as defaultToast } from '../ui/dialog.js';

const enc = encodeURIComponent;

export const threadHref = (threadId) => `#/inbox/${enc(threadId)}`;

const stamp = (t) => {
  const ms = t?.lastActivityAt ? parseServerTime(t.lastActivityAt) : NaN;
  return Number.isFinite(ms) ? ms : 0;
};

export function threadFor(threads, ids) {
  const wanted = new Set((Array.isArray(ids) ? ids : [ids]).filter(Boolean));
  if (!wanted.size) return null;
  let best = null;
  for (const t of Array.isArray(threads) ? threads : []) {
    if (!t || t.state !== 'open' || !t.threadId || !wanted.has(t.originSessionId)) continue;
    if (!best || stamp(t) > stamp(best)) best = t;
  }
  return best ? best.threadId : null;
}

// The card's body. onSent() runs after a successful send; onCancel() on Cancel.
export function quickMessageCard({ sessionId, title = '', api = defaultApi, onSent = () => {}, onCancel = () => {} } = {}) {
  let sending = false;
  const text = el('textarea', {
    class: 'board-msg-text', rows: '4', placeholder: 'Message this agent…', 'aria-label': 'Message',
  });
  const result = el('div', { class: 'board-msg-result' });
  const send = el('button', { class: 'btn btn-primary', type: 'button', disabled: true }, 'Send');
  const cancel = el('button', { class: 'btn', type: 'button', onclick: () => onCancel() }, 'Cancel');

  const refresh = () => { send.disabled = sending || !String(text.value ?? '').trim(); };
  async function submit() {
    const body = String(text.value ?? '').trim();
    if (!body || sending) return;
    sending = true;
    refresh();
    replace(result);
    try {
      await api.post(`/api/agent-sessions/${enc(sessionId)}/messages`, { text: body });
      sending = false;
      onSent();
    } catch (e) {
      sending = false;
      replace(result, notice('critical', friendlyMessage(e)));
      refresh();
    }
  }
  send.addEventListener('click', submit);
  text.addEventListener('input', refresh);
  text.addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter' && (ev.ctrlKey || ev.metaKey)) { ev.preventDefault(); submit(); }
  });

  const node = el('div', { class: 'board-msg' },
    el('p', { class: 'board-msg-hint muted small' },
      `No open thread with ${title || 'this agent'} in Threads. It receives this as your next message.`),
    text, result,
    el('div', { class: 'board-msg-actions form-row' }, send, cancel));
  return node;
}

export function messageAgent(sessionId, {
  ids = null, title = '', getThreads = () => [], navigate = (hash) => { navigateHash(hash); },
  api = defaultApi, openModal = defaultModal, notify = defaultToast,
} = {}) {
  const threadId = threadFor(getThreads() ?? [], ids ?? [sessionId]);
  if (threadId) { navigate(threadHref(threadId)); return { kind: 'thread', threadId }; }
  let close = () => {};
  const content = quickMessageCard({
    sessionId, title, api,
    onSent: () => { close(); notify(`Sent to ${title || 'the agent'}.`, { kind: 'good' }); },
    onCancel: () => close(),
  });
  close = openModal(`Message ${title || 'agent'}`, content);
  return { kind: 'card', content };
}
