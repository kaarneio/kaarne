// SPDX-License-Identifier: AGPL-3.0-or-later
// The dashboard Inbox: a per-user list
// of agent<->human message threads (open/unread first, the GET
// /api/inbox ordering — see that route's own header comment, ApiRoutes.cpp),
// and a per-thread view (agent messages + human replies chronologically,
// origin session/task links, a reply box, a resolve/reopen button).
//
// Grounding (READ before changing this file):
//   - GET  /api/inbox?user=<slug>            — thread summaries
//   - PATCH /api/inbox/:thread {state}        — resolve/reopen
//   - POST /api/agent-sessions/:id/messages {text, thread?} — reply;
//     `thread` is the field name that route reads — do not rename it.
//   - GET  /api/inbox/:thread/messages        — a thread's full history
//   - POST /api/inbox/:thread/read            — mark agent messages read
//
// Both GET routes carry WHO sent
// the thread — senderRole, senderTitle, senderStatus, senderDeleted, origin
// {kind,id,shortId,title,planId}, depth and parentChain[{sessionId,shortId,
// role,title}] — resolved server-side at read time, so nothing here looks a
// session up per row. senderIdentityNode() renders them; the list row, the
// thread header and every agent bubble use it. The thread view itself is
// mountThreadView(), shared by the Inbox page (#/inbox/:id, the history
// view) and the right rail's Inbox section (inboxTenant.js).
//
// The Inbox PAGE (#/inbox and #/inbox/:id)
// is a panelPage (web/ui/page.js, key 'inbox'): two panels, side by side above
// 820 px of page width and stacked below it — 'Threads' (one stateCard per
// thread, unread first, the needs-you edge on unread) and 'Thread' (the picked
// thread: identity, Resolve/Reopen, messages, reply box — mountThreadView(),
// the SAME function the rail uses, so Reply and Resolve send exactly the
// requests they always did). A click on a card picks it in place: no
// navigation, no hashchange — the address is rewritten with replaceState so a
// reload (and the landing's #/inbox/:id links) opens the same thread.
// threadRowNode()/threadListNode() below are NOT used by the page any more; the
// rail (inboxTenant.js) and the phone page (web/m/inbox.js) still build on them.
//
// DESIGN DECISION — what happens when a thread is resolved: a reply
// into a resolved thread does NOT reopen it (MessageThreadStore.hpp's
// post_thread_message). So a resolved thread's reply box is DISABLED with a
// short explanation rather than silently accepting text that would not
// reopen anything; reopening is its own explicit action (Resolve/Reopen,
// PATCH state="open"). The LIST never lets "resolved" hide an unread
// message: unreadCount renders independent of state on every row.

import { api, friendlyMessage } from '../api.js';
import { replaceHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { el, replace, breadcrumb, notice, fmtAgo, badge, priorityChip, copyButton } from '../dom.js';
import { panelPage, pageHeader } from '../ui/page.js';
import { stateCard, patchStateCard } from '../ui/card.js';
import { paintSet } from './workPagePanels.js';
import { inboxStore } from '../inboxStore.js';
import { renderMessageBody, viewerFileLink } from '../render/messageBody.js';
import { mentionPlainText } from '../ui/mentionChip.js';
import { attachMentionDropdown } from './mentionDropdown.js';
import { mountParticipantsStrip } from './participantsStrip.js';
import { newMessageView } from './newMessage.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { confirm as confirmDialog } from '../ui/dialog.js';
import { questionsStore } from '../questionsStore.js';
import { isQuestionNotice, questionNoticeId } from './questionNotice.js';
import { createTailFollow } from '../ui/tailFollow.js';
import { createImageAttachments } from './imageAttachments.js';
import { attachmentsNode, droppedNote, isImagePlaceholderText } from './attachmentsView.js';
import { withScopeInHash, scopeWorkspace } from '../ui/scope.js';
import { currentScope, inScopeWorkspace, scopeWords } from '../ui/scopeRows.js';
import { readSessionKey, writeSessionKey, removeSessionKey } from '../ui/prefs.js';
import {
  isChannelId, orderChannels, totalChannelUnread, channelCardOptions, channelCardRows, cardRow, mountChannelView, openCreateChannelDialog,
  postHead, attachmentsInset,
} from './channels.js';

const plural = (n, one, many = `${one}s`) => `${n} ${n === 1 ? one : many}`;

// --- shared bits -------------------------------------------------------

// The two legal `direction` values, mirrored from MessageThreadStore.hpp's
// kMessageDirection* constants so a typo can't silently fall through.
const DIRECTION_AGENT_TO_USER = 'agent_to_user';
const DIRECTION_USER_TO_AGENT = 'user_to_agent';

export function originSessionHref(sessionId) {
  return sessionId ? `#/orchestrator/${encodeURIComponent(sessionId)}` : null;
}

// Same routing rule as orchestratorBoard.js's originHref(): a plan has a
// detail page; a task/question links to its plan when it has one, else to
// the flat list (there is no single-task route).
export function originWorkHref(origin) {
  if (!origin) return null;
  if (origin.kind === 'plan') return `#/work/plans/${encodeURIComponent(origin.id)}`;
  if (origin.planId) return `#/work/plans/${encodeURIComponent(origin.planId)}`;
  if (origin.kind === 'question') return '#/work/questions';
  return '#/work/tasks';
}

const ORIGIN_KIND_LABEL = { task: 'Task', plan: 'Plan', question: 'Question' };

// The session/task links of a pre-identity payload (no `origin` field):
// kept for any cached or older response.
export function originLinksNode(thread) {
  const nodes = [];
  if (thread.originSessionId) {
    nodes.push(el('a', {
      href: originSessionHref(thread.originSessionId),
      onclick: (e) => e.stopPropagation(),
    }, `Session ${thread.originSessionId}`));
  }
  if (thread.originTaskId) {
    nodes.push(el('a', {
      href: '#/work/tasks',
      title: `Task ${thread.originTaskId}`,
      onclick: (e) => e.stopPropagation(),
    }, `Task ${thread.originTaskId}`));
  }
  return nodes.length ? el('div', { class: 'inbox-thread-origin muted small' }, nodes) : null;
}

// Who wrote a thread, in words: the role if the session had one; "Agent"
// for an ad-hoc session; "Deleted session" when its row is gone.
export function senderLabel(t) {
  if (t?.senderRole) return t.senderRole;
  if (t?.senderDeleted) return 'Deleted session';
  return 'Agent';
}

// The sender identity block: "<Role> · <session title>" on the first line,
// then the origin work item (linked), the delegation chain ("via Overseer
// <shortId> ← Chief <shortId>") and the session id (secondary, linked to the
// session page, with a copy button for the full id).
export function senderIdentityNode(t, { copy = true } = {}) {
  if (!t || !('senderRole' in t || 'senderDeleted' in t)) return originLinksNode(t ?? {});
  const stop = (e) => e.stopPropagation();
  const who = el('div', { class: 'inbox-sender-who' },
    el('span', { class: 'inbox-sender-role' }, senderLabel(t)),
    t.senderTitle ? el('span', { class: 'inbox-sender-title' }, ` · ${t.senderTitle}`) : null,
    // One correspondent per lineage — the
    // role/title above are the lineage HEAD's; the chip says which iteration.
    t.iteration ? el('span', { class: 'inbox-sender-iteration', title: 'Context-rotation iteration of this correspondent' },
      ' ', badge('neutral', `iteration ${t.iteration}`)) : null);

  const origin = t.origin
    ? el('a', {
        class: 'inbox-sender-origin', href: originWorkHref(t.origin), onclick: stop,
        title: `${ORIGIN_KIND_LABEL[t.origin.kind] ?? t.origin.kind} ${t.origin.id}`,
      }, `${ORIGIN_KIND_LABEL[t.origin.kind] ?? t.origin.kind} ${t.origin.shortId ?? t.origin.id}`,
        t.origin.title ? ` — ${t.origin.title}` : '')
    : null;

  const chain = (t.parentChain ?? []).length
    ? el('span', { class: 'inbox-sender-chain', title: t.parentChain.map((hop) => hop.sessionId).join(' ← ') },
        'via ', t.parentChain.map((hop, i) => [
          i > 0 ? ' ← ' : null,
          el('a', { href: originSessionHref(hop.sessionId), onclick: stop },
            `${hop.role || 'Agent'} ${hop.shortId ?? hop.sessionId}`),
        ]).flat())
    : null;

  // The correspondent is the lineage head when the sender has rotated (a thread
  // written by iteration 1 still talks to iteration N); else the writing session.
  const sessionId = t.lineageHeadSessionId ?? t.originSessionId;
  const idLine = sessionId
    ? el('span', { class: 'inbox-sender-id' },
        t.senderDeleted
          ? el('code', { title: sessionId }, sessionId.slice(0, 8))
          : el('a', { href: originSessionHref(sessionId), onclick: stop, title: sessionId }, el('code', {}, sessionId.slice(0, 8))),
        copy ? (() => { const btn = copyButton(sessionId, 'Copy id'); btn.classList.add('inbox-sender-copy'); btn.addEventListener('click', stop); return btn; })() : null)
    : null;

  return el('div', { class: 'inbox-sender muted small' },
    who,
    origin || chain || idLine ? el('div', { class: 'inbox-sender-meta' }, origin, chain, idLine) : null);
}

// Where a reply to this thread is addressed: the lineage head when the sender
// rotated, else the session that wrote it; null when it was deleted.
export function replyTargetSessionId(thread) {
  return thread?.lineageHeadSessionId ?? thread?.originSessionId ?? null;
}

// --- list view (#/inbox) ------------------------------------------------

// Exported bare (no fetch) so it's directly unit-testable against a plain
// API response. Ordering is NEVER re-sorted here: GET /api/inbox already
// returns open/unread-first, newest-activity-first within each group.
export function threadRowNode(t, onOpen) {
  const unread = (t.unreadCount ?? 0) > 0;
  return el('li', { class: 'task-row inbox-thread-row' + (unread ? ' inbox-thread-row-unread' : '') },
    el('div', {
      class: 'task-row-head inbox-thread-row-head',
      role: 'button', tabindex: '0',
      onclick: () => onOpen(t),
      onkeydown: (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); onOpen(t); } },
    },
      badge(t.state === 'open' ? 'info' : 'neutral', t.state),
      unread ? badge('warning', `${t.unreadCount} unread`) : null,
      el('span', { class: 'inbox-thread-preview' },
        t.lastMessageDirection === DIRECTION_AGENT_TO_USER ? `${senderLabel(t)}: `
          : t.lastMessageDirection === DIRECTION_USER_TO_AGENT ? 'You: ' : '',
        mentionPlainText(t.lastMessageText) || '(no messages)'),
      el('span', { class: 'muted small', title: t.lastActivityAt || '' }, fmtAgo(t.lastActivityAt))),
    senderIdentityNode(t, { copy: false }));
}

export function threadListNode(threads, onOpen) {
  if (!threads.length) return null;
  return el('ul', { class: 'task-list inbox-thread-list' }, threads.map((t) => threadRowNode(t, onOpen)));
}

// --- the daemon's question notices ----------------------------------------------------
//
// The rule that marks a thread as the daemon's question notice has ONE definition, views/questionNotice.js (the attention
// derivation reads the same file). Re-exported here for the list's own callers and tests.
export { isQuestionNotice, questionNoticeId };

// Pure, stable: the feed split into the person-to-agent threads and the daemon's notices.
export function splitQuestionNotices(threads) {
  const out = { people: [], notices: [] };
  for (const t of threads ?? []) (isQuestionNotice(t) ? out.notices : out.people).push(t);
  return out;
}

// Pure: the notices that "Resolve the ruled ones" would resolve — still open, and the question
// they name is NOT among the open questions. A notice whose text names no question is left alone
// (nothing proves it is ruled). `openIds` is a Set (or array) of the open questions' ids; null =
// not read yet, which resolves nothing.
export function noticesToResolve(notices, openIds) {
  if (!openIds) return [];
  const open = openIds instanceof Set ? openIds : new Set(openIds);
  return (notices ?? []).filter((t) => {
    const id = questionNoticeId(t);
    return t.state === 'open' && id != null && !open.has(id);
  });
}

// Pure: how many notices are for a question already ruled (any state), or null while the open
// questions are not known.
export function ruledNoticeCount(notices, openIds) {
  if (!openIds) return null;
  const open = openIds instanceof Set ? openIds : new Set(openIds);
  return (notices ?? []).filter((t) => { const id = questionNoticeId(t); return id != null && !open.has(id); }).length;
}

// The folded line's words: "N question notices from the daemon · M for questions already ruled".
export function noticesLine(count, ruled = null) {
  return `${plural(count, 'question notice')} from the daemon${ruled == null ? '' : ` · ${ruled} for questions already ruled`}`;
}

// The ids of the open questions from a questionsStore snapshot; null until it has loaded.
export function openQuestionIds(snap) {
  return snap?.loaded ? new Set((snap.rows ?? []).map((q) => q.question_id).filter(Boolean)) : null;
}

// "Resolve the ruled ones": one confirmation naming how many, then the same PATCH the thread's own
// Resolve sends, one thread after the other; a failure is kept and the rest go on. Resolves with
// { total, resolved, failed: [{ threadId, message }], cancelled }. `patch` / `confirmFn` are test seams.
export async function resolveRuledNotices(toResolve, { patch = (path, body) => api.patch(path, body), confirmFn = confirmDialog } = {}) {
  const total = toResolve.length;
  const out = { total, resolved: 0, failed: [], cancelled: false };
  if (!total) return out;
  const ok = await confirmFn({
    title: 'Resolve the ruled notices',
    body: `Resolve ${plural(total, 'daemon notice')} for questions that are already ruled? Each one can be reopened.`,
    confirmLabel: `Resolve ${total}`,
  });
  if (!ok) { out.cancelled = true; return out; }
  for (const t of toResolve) {
    try {
      await patch(`/api/inbox/${encodeURIComponent(t.threadId)}`, { state: 'resolved' });
      out.resolved += 1;
    } catch (e) {
      out.failed.push({ threadId: t.threadId, message: friendlyMessage(e) });
    }
  }
  return out;
}

// The words for a failed run (null when nothing failed).
export function resolveFailureText(result) {
  if (!result?.failed?.length) return null;
  return `${result.failed.length} of ${plural(result.total, 'notice')} could not be resolved (${result.failed[0].message}); the others were resolved.`;
}

// The rail's folded line (the page draws the same words as a collapsed panel): the toggle reads
// noticesLine(); opened, `body` (the notices as rows) shows under it. "Resolve the ruled ones" shows
// only while there is one to resolve; `message` is a failed run in words.
export function questionNoticesNode({ notices, openIds, expanded = false, onToggle, onResolve, busy = false, message = null, body = null }) {
  const canResolve = noticesToResolve(notices, openIds).length;
  return el('div', { class: 'inbox-notices' },
    el('div', { class: 'inbox-notices-line' },
      el('button', {
        class: 'btn btn-small inbox-notices-toggle', type: 'button', 'aria-expanded': expanded ? 'true' : 'false',
        onclick: () => onToggle?.(),
      }, `${expanded ? '▾' : '▸'} ${noticesLine(notices.length, ruledNoticeCount(notices, openIds))}`),
      canResolve ? el('button', {
        class: 'btn btn-small inbox-notices-resolve', type: 'button', disabled: busy,
        onclick: () => onResolve?.(),
      }, busy ? 'Resolving…' : 'Resolve the ruled ones') : null),
    message ? el('p', { class: 'field-error inbox-notices-error' }, message) : null,
    expanded ? body : null);
}

// The unread total (app.js's sidebar badge, the rail's Inbox badge) — one
// copy of "how do we total unread across an Inbox response".
// It counts both shapes — the threads' unread and the unread of the channels
// I have joined (a channel I have not joined carries no count and adds none).
// The daemon's question notices are not counted (they are one folded line in the list).
export function totalUnread(threads, channels = []) {
  return (threads ?? []).reduce((sum, t) => sum + (isQuestionNotice(t) ? 0 : (t.unreadCount || 0)), 0) + totalChannelUnread(channels);
}

// --- the page (#/inbox, #/inbox/:threadId) -------------------------------

// Unread threads first. A STABLE partition: inside each group the API's own
// order (open/unread-first, newest activity first — see the header) is kept, so
// nothing is re-sorted by time or state here; only an unread thread that the API
// ranked behind a read one (a read open thread before an unread resolved one)
// moves up.
export function unreadFirst(threads) {
  const list = threads ?? [];
  const unread = list.filter((t) => (t.unreadCount ?? 0) > 0);
  return unread.concat(list.filter((t) => !((t.unreadCount ?? 0) > 0)));
}

// The kit card of one thread. State: unread -> 'needs-you' (the edge), a read open
// thread -> 'idle', a resolved one -> 'done'. The state is also written as words:
// the "N unread" and open/resolved chips, never the edge colour alone.
export function threadCardOptions(t, selected = false) {
  const unreadCount = t.unreadCount ?? 0;
  const preview = (t.lastMessageDirection === DIRECTION_AGENT_TO_USER ? `${senderLabel(t)}: `
    : t.lastMessageDirection === DIRECTION_USER_TO_AGENT ? 'You: ' : '') + (mentionPlainText(t.lastMessageText) || '(no messages)');
  const origin = t.origin
    ? `${ORIGIN_KIND_LABEL[t.origin.kind] ?? t.origin.kind} ${t.origin.shortId ?? t.origin.id}${t.origin.title ? ` — ${t.origin.title}` : ''}`
    : null;
  return {
    state: unreadCount > 0 ? 'needs-you' : (t.state === 'open' ? 'idle' : 'done'),
    title: `${senderLabel(t)}${t.senderTitle ? ` · ${t.senderTitle}` : ''}`,
    meta: fmtAgo(t.lastActivityAt),
    chips: [
      unreadCount > 0 ? badge('warning', `${unreadCount} unread`) : null,
      badge(t.state === 'open' ? 'info' : 'neutral', t.state),
    ],
    chipsSig: `${t.state}|${unreadCount}`,
    line: preview,
    foot: origin,
    selected,
  };
}

// The list's three thread groups. A pure,
// STABLE split of the feed (the API's own order kept inside each group): every thread with an
// unread message needs you, whatever its state; the read ones are open or resolved.
export function groupThreads(threads) {
  const out = { needs: [], open: [], resolved: [] };
  for (const t of threads ?? []) {
    if ((t.unreadCount ?? 0) > 0) out.needs.push(t);
    else if (t.state === 'open') out.open.push(t);
    else out.resolved.push(t);
  }
  return out;
}

// The rows under a thread card's header line: LAST (the preview, "Role:" / "You:" as today) and
// WITH (you and the agent as chips — the people the row itself names; teammates live on the
// participants route, which the list does not read — then the origin and the via chain, muted,
// and the workspace on the right). FILES is absent: the list payload carries no attachments.
export function threadCardRows(t) {
  const o = threadCardOptions(t);
  const chain = (t.parentChain ?? []).length
    ? `via ${t.parentChain.map((hop) => `${hop.role || 'Agent'} ${hop.shortId ?? hop.sessionId}`).join(' ← ')}`
    : null;
  const origin = t.origin
    ? `${ORIGIN_KIND_LABEL[t.origin.kind] ?? t.origin.kind} ${t.origin.shortId ?? t.origin.id}${t.origin.title ? ` — ${t.origin.title}` : ''}`
    : null;
  const meta = [origin, chain].filter(Boolean).join(' · ');
  return el('div', { class: 'rows inbox-card-rows' },
    cardRow('Last', el('span', { class: 'inbox-card-last' }, o.line)),
    cardRow('With',
      el('span', { class: 'inbox-participant-chip' }, 'you'),
      t.senderDeleted && !t.senderRole ? null : el('span', { class: 'inbox-participant-chip' }, senderLabel(t)),
      meta ? el('span', { class: 'muted small inbox-card-meta' }, meta) : null,
      t.workspaceSlug ? el('span', { class: 'inbox-card-ws mono muted' }, t.workspaceSlug) : null));
}

function whoOf(data) {
  if (!data) return '';
  return data.senderRole ? `${data.senderRole}${data.senderTitle ? ` · ${data.senderTitle}` : ''}` : (data.originSessionId ?? '');
}

const shortDate = (iso) => {
  const d = iso ? new Date(iso) : null;
  return d && !Number.isNaN(d.getTime()) ? d.toLocaleDateString(undefined, { month: 'short', day: 'numeric' }) : '';
};

// Builds the page into `container`. Resolves once the first thread (if one is
// named) has rendered; returns the router's teardown.
async function mountInboxPage(container, ctx, { pickedId = null } = {}) {
  const meSlug = ctx.state?.me?.slug;
  // The page reads "Threads" (strings only — the route stays #/inbox).
  const crumbs = (label) => replace(ctx.crumbSlot, breadcrumb(label
    ? [{ label: 'Threads', onClick: () => ctx.navigate('#/inbox') }, { label }]
    : [{ label: 'Threads' }]));

  // The list is the scope's threads (All = the whole inbox, as the
  // all-workspaces mode; a workspace or one of its repos = that workspace's —
  // a thread carries no repo). `allThreads` is the feed whole: an opened thread outside the
  // scope still draws, and its activity is still watched.
  const scope = currentScope(ctx);
  let allThreads = [];
  let allChannels = [];     // The feed's channels array, whole
  let channels = [];        // ... cut to the scope
  let listActionError = null;
  let threads = null;       // null = not loaded yet
  let listError = null;
  let picked = null;        // a thread id, or a channel id (chn_...)
  let page = null;
  let pickSeq = 0;
  let destroyed = false;
  let unsubscribe = null;
  let threadHandle = null;   // { refresh } of the thread (or channel) drawn in the detail panel
  let threadActivity;        // the picked thread's lastActivityAt as the view last read it; undefined = the list had not loaded yet
  const cards = new Map();  // threadId -> card node
  const paints = paintSet();
  // The daemon's question notices are one folded panel; the open questions say which are for
  // a question already ruled (joined only while a notice is in the list).
  let openIds = null;
  let unsubscribeQuestions = null;
  let noticesBusy = false;
  let noticesMessage = null;
  const noticesOf = () => (threads ?? []).filter(isQuestionNotice);
  const peopleOf = () => (threads ?? []).filter((t) => !isQuestionNotice(t));

  const pageSub = () => {
    if (listError) return 'The thread list could not be loaded.';
    if (threads == null) return meSlug ? 'Loading…' : 'Sign in to see your thread list.';
    if (!threads.length && !channels.length) return 'Nothing here yet — an agent’s message(to="user", ...) call lands here.';
    const chs = channels.length ? ` and ${plural(channels.length, 'channel')}` : '';
    const wss = new Set([...threads.map((t) => t.workspaceSlug), ...channels.map((c) => c.workspaceSlug)].filter(Boolean)).size;
    return `${plural(peopleOf().length, 'thread')}${chs}${wss > 1 ? ` across ${wss} workspaces` : ''} — what needs you first. New posts also open in the right rail.`;
  };

  // The four groups' pills and summaries: Needs you = its unread total,
  // Channels = the joined channels' unread; the summaries say what each group holds.
  function decorate() {
    const g = groupThreads(peopleOf());
    const needsUnread = g.needs.reduce((sum, t) => sum + (t.unreadCount || 0), 0);
    const chUnread = totalChannelUnread(channels);
    const mentions = channels.reduce((sum, ch) => sum + (ch.joined ? (ch.mentionUnread || 0) : 0), 0);
    page.setBadge('needs', needsUnread > 0 ? { tone: 'warning', count: needsUnread, label: 'unread' } : null);
    page.setBadge('channels', chUnread > 0 ? { tone: 'warning', count: chUnread, label: 'unread' } : null);
    if (threads) {
      page.setSummary('needs', `${plural(g.needs.length, 'thread')} · ${needsUnread} unread`);
      page.setSummary('open', `${plural(g.open.length, 'thread')} · read · yours to resolve`);
      const last = g.resolved.map((t) => t.lastActivityAt).filter(Boolean).sort().pop();
      page.setSummary('resolved', `${plural(g.resolved.length, 'thread')}${last ? ` · last ${shortDate(last)}` : ''}`);
      page.setSummary('notices', noticesLine(noticesOf().length, ruledNoticeCount(noticesOf(), openIds)));
      resolveButton.hidden = !noticesToResolve(noticesOf(), openIds).length;
      resolveButton.disabled = noticesBusy;
      resolveButton.textContent = noticesBusy ? 'Resolving…' : 'Resolve the ruled ones';
      const joinedN = channels.filter((ch) => ch.joined).length;
      page.setSummary('channels', `${channels.length} in scope · ${joinedN} joined${chUnread ? ` · ${chUnread} unread` : ''}${mentions ? ` · ${plural(mentions, 'mention')}` : ''}`);
    } else {
      for (const id of ['needs', 'open', 'resolved', 'notices', 'channels']) page.setSummary(id, '');
    }
    const sub = page.element.querySelector('.page-sub');
    if (sub) sub.textContent = pageSub();
  }

  const onPick = (t) => () => pick(t.threadId);

  // A list card is the kit's state card (its 3px state edge, the dot, the chips) with the
  // labelled rows as its body (LAST / WITH), not the one mono line + foot. patchStateCard
  // rewrites the class list, so the hook class goes back on after every patch.
  const threadOptions = (t) => ({ ...threadCardOptions(t, t.threadId === picked), line: threadCardRows(t), foot: null, onClick: onPick(t) });
  const hook = (node, cls) => { node.classList.add('inbox-list-card', cls); return node; };

  function pickCard(t) {
    const node = hook(stateCard(threadOptions(t)), 'inbox-thread-card');
    node.setAttribute('role', 'button');
    node.setAttribute('tabindex', '0');
    node.addEventListener('keydown', (e) => {
      if (e.target === node && (e.key === 'Enter' || e.key === ' ')) { e.preventDefault(); pick(t.threadId); }
    });
    return node;
  }

  const channelOptions = (ch) => ({
    ...channelCardOptions(ch, ch.channelId === picked, { onJoin: (c) => joinFromList(c) }),
    line: channelCardRows(ch), foot: null,
  });

  function channelCard(ch) {
    const node = hook(stateCard({ ...channelOptions(ch), onClick: () => pick(ch.channelId) }), 'inbox-channel-card');
    node.setAttribute('role', 'button');
    node.setAttribute('tabindex', '0');
    node.addEventListener('keydown', (e) => {
      if (e.target === node && (e.key === 'Enter' || e.key === ' ')) { e.preventDefault(); pick(ch.channelId); }
    });
    return node;
  }

  // The Join button of a not-joined channel's card: join, then open it (the feed follows).
  async function joinFromList(ch) {
    try {
      listActionError = null;
      await api.post(`/api/channels/${encodeURIComponent(ch.channelId)}/members`, {});
      notify(`Joined #${ch.name}.`, { variant: 'success' }); // UX-NOTICES
      inboxStore.refresh();
      await pick(ch.channelId);
    } catch (e) {
      listActionError = friendlyMessage(e);
      paints.repaint('channels');
    }
  }

  function openCreate() {
    const known = [...new Set([...allChannels.map((c) => c.workspaceSlug), ...allThreads.map((t) => t.workspaceSlug)].filter(Boolean))];
    const current = scopeWorkspace(scope);
    const start = (list) => openCreateChannelDialog({
      workspaces: list, workspace: list.includes(current) ? current : (list[0] ?? null),
      onCreated: (created) => { if (created?.channelId) pick(created.channelId); },
    });
    // Every workspace the signed-in person can reach, not only those that already have traffic.
    api.get('/api/workspaces').then((rows) => start((rows ?? []).map((w) => w.slug)), () => start(known));
  }

  // The "New message" composer in the Thread panel. `@` picks
  // the agent (the scope's workspace, or every workspace under All); a send births the thread
  // server-side and picks it here, so the agent's answer shows up in place.
  function openNewMessage() {
    if (destroyed) return;
    ++pickSeq;
    picked = null;
    paintSelection();
    crumbs('New thread');
    page.setSummary('thread', 'New thread');
    replace(headActions);
    if (page.layout.get('thread') !== 'expanded') page.layout.set('thread', 'expanded');
    threadHandle?.destroy?.();
    threadHandle = null;
    const view = newMessageView({
      workspace: scopeWorkspace(scope) ?? 'all',
      onSent: (res) => {
        inboxStore.refresh();
        if (res?.threadId) pick(res.threadId);
      },
      onCancel: () => {
        threadHandle?.destroy?.();
        threadHandle = null;
        crumbs(null);
        page.setSummary('thread', '');
        replace(headActions);
        replace(threadSlot, el('p', { class: 'muted' }, 'Pick a thread or a channel to read it here.'));
      },
    });
    threadHandle = { destroy: () => view.destroy(), refresh: () => {} };
    replace(threadSlot, view.node);
    view.focus();
  }

  // The list is FOUR groups, each a panel of the kit — Needs you
  // (every unread thread), Open (read, open), Resolved (read, resolved; collapsed by default),
  // Channels (orderChannels' ranking). One paint per group; the cards map spans them all.
  const listState = (body, emptyText) => {
    if (listError) { replace(body, notice('critical', listError)); return true; }
    if (threads == null) { replace(body, el('p', { class: 'muted' }, meSlug ? 'Loading…' : 'Sign in to see your thread list.')); return true; }
    return false;
  };
  const cardList = (nodes) => el('div', { class: 'inbox-card-list' }, nodes);

  function paintGroup(which, empty) {
    return (body) => {
      if (listState(body)) return;
      const list = groupThreads(peopleOf())[which];
      replace(body, list.length
        ? cardList(list.map((t) => {
            const node = pickCard(t);
            cards.set(t.threadId, node);
            return node;
          }))
        : el('p', { class: 'muted inbox-group-empty' }, !allThreads.length ? 'No messages yet.'
          : peopleOf().length ? empty : `No threads in ${scopeWords(scope)} — the scope picker widens it.`));
    };
  }

  function paintNotices(body) {
    if (listState(body)) return;
    const list = noticesOf();
    replace(body,
      noticesMessage ? el('p', { class: 'field-error inbox-notices-error' }, noticesMessage) : null,
      list.length
        ? cardList(list.map((t) => { const node = pickCard(t); cards.set(t.threadId, node); return node; }))
        : el('p', { class: 'muted inbox-group-empty' }, 'No question notices from the daemon.'));
  }

  // "Resolve the ruled ones": one confirmation, the thread's own PATCH per notice, a failure in words.
  async function resolveRuled() {
    if (noticesBusy || destroyed) return;
    noticesBusy = true;
    noticesMessage = null;
    decorate();
    try {
      const result = await resolveRuledNotices(noticesToResolve(noticesOf(), openIds));
      noticesMessage = resolveFailureText(result);
      if (noticesMessage) notify(noticesMessage, { variant: 'error' }); // the panel is folded: the failure is told here too
      if (result.resolved) {
        notify(`Resolved ${result.resolved} daemon notice${result.resolved === 1 ? '' : 's'}.`, { variant: 'success' });
        inboxStore.refresh();
      }
    } finally {
      noticesBusy = false;
      if (!destroyed) { paints.repaint('notices'); decorate(); }
    }
  }

  function syncQuestions() {
    const wanted = noticesOf().length > 0;
    if (wanted && !unsubscribeQuestions) {
      unsubscribeQuestions = questionsStore.subscribe((snap) => {
        openIds = openQuestionIds(snap);
        if (!destroyed && page) { paints.repaint('notices'); decorate(); }
      });
    } else if (!wanted && unsubscribeQuestions) {
      unsubscribeQuestions();
      unsubscribeQuestions = null;
      openIds = null;
    }
  }

  function paintChannels(body) {
    if (listState(body)) return;
    const channelNodes = orderChannels(channels).map((ch) => {
      const node = channelCard(ch);
      cards.set(ch.channelId, node);
      return node;
    });
    replace(body,
      listActionError ? el('p', { class: 'field-error' }, listActionError) : null,
      channelNodes.length
        ? cardList(channelNodes)
        : el('p', { class: 'muted inbox-group-empty' }, allChannels.length ? `No channels in ${scopeWords(scope)} — the scope picker widens it.` : 'No channels yet — create the first one.'));
  }

  const GROUPS = ['needs', 'open', 'resolved', 'notices', 'channels'];
  const repaintList = () => { cards.clear(); for (const id of GROUPS) paints.repaint(id); };

  // The selection moves in place (patchStateCard keeps each card's node, so the
  // focused card stays focused).
  function paintSelection() {
    for (const t of threads ?? []) {
      const node = cards.get(t.threadId);
      if (node) { patchStateCard(node, threadOptions(t)); hook(node, 'inbox-thread-card'); }
    }
    for (const ch of channels) {
      const node = cards.get(ch.channelId);
      if (node) { patchStateCard(node, { ...channelOptions(ch), onClick: () => pick(ch.channelId) }); hook(node, 'inbox-channel-card'); }
    }
  }

  const threadSlot = el('div', { class: 'inbox-thread-slot' });
  // The open thread's / channel's state badge and its actions (Resolve · Reopen, Join ·
  // Leave · Archive) sit in the Thread panel's heading; the views fill this slot.
  const headActions = el('span', { class: 'inbox-head-actions' });

  // The pick goes into the address without navigating (no hashchange, no history
  // entry); where history cannot be written the pick just does not survive a reload.
  function writePickToAddress() {
    const hash = withScopeInHash(`#/inbox/${encodeURIComponent(picked)}`, scope);
    replaceHash(hash); // the live address, or a pinned tab's own (ui/tabRoute.js)
  }

  // One delivery of the shared feed (inboxStore.js). The page asks
  // for nothing itself: no request, no timer — the store owns GET /api/inbox, and
  // the thread view refreshes it after a read / reply / resolve. A failed read
  // keeps the list drawn; only a first load shows the error.
  function onDelivery(snap) {
    if (destroyed) return;
    if (snap.loaded) {
      allThreads = snap.threads ?? [];
      threads = allThreads.filter((t) => inScopeWorkspace(scope, t.workspaceSlug));
      allChannels = snap.channels ?? [];
      channels = allChannels.filter((c) => inScopeWorkspace(scope, c.workspaceSlug));
      listError = null;
      listActionError = null;
    } else if (threads == null && snap.error) {
      listError = 'The thread list could not be loaded. It is retried automatically.';
    } else {
      return;
    }
    syncQuestions();
    repaintList();
    decorate();
    // The picked thread has newer activity: re-read its messages in place (a reply
    // being typed stays untouched). No request while its activity did not move.
    if (picked && threadHandle) {
      const activity = (isChannelId(picked)
        ? allChannels.find((c) => c.channelId === picked)
        : allThreads.find((t) => t.threadId === picked))?.lastActivityAt ?? null;
      const moved = threadActivity !== undefined && activity !== threadActivity;
      threadActivity = activity;
      if (moved) threadHandle.refresh();
    }
  }

  async function pick(threadId) {
    if (!threadId || destroyed) return;
    const seq = ++pickSeq;
    picked = threadId;
    paintSelection();
    writePickToAddress();
    if (isChannelId(threadId)) return pickChannel(threadId, seq);
    crumbs('Thread');
    page.setSummary('thread', '');
    replace(headActions);
    // Picking has to show the thread: a folded or hidden Thread panel opens.
    if (page.layout.get('thread') !== 'expanded') page.layout.set('thread', 'expanded');
    const slot = el('div', { class: 'inbox-thread-body' });
    replace(threadSlot, slot);
    threadHandle?.destroy?.();
    threadHandle = null;
    threadActivity = threads ? (allThreads.find((t) => t.threadId === threadId)?.lastActivityAt ?? null) : undefined;
    const handle = await mountThreadView(slot, threadId, {
      compact: true, ctx, page: true, headSlot: headActions,
      onLoaded: (data) => {
        if (destroyed || seq !== pickSeq || !data) return;
        const who = whoOf(data);
        crumbs(who ? `Thread (${who})` : 'Thread');
        const n = (data.messages ?? []).length;
        page.setSummary('thread', [who, plural(n, 'post'), data.createdAt ? `opened ${shortDate(data.createdAt)}` : null].filter(Boolean).join(' · '));
      },
      // marked read / replied / resolved / reopened: the view refreshes the shared
      // feed itself (inboxStore.refresh()), so the list's unread counts and states
      // follow without a request of the page's own.
    });
    if (!destroyed && seq === pickSeq) threadHandle = handle;
  }

  // A channel in the detail panel: mounted like the thread view (its own body slot, a handle
  // the feed's deliveries refresh); the view marks it read itself.
  async function pickChannel(channelId, seq) {
    const row = allChannels.find((c) => c.channelId === channelId) ?? null;
    crumbs(row ? `#${row.name}` : 'Channel');
    page.setSummary('thread', row ? `#${row.name}` : '');
    replace(headActions);
    if (page.layout.get('thread') !== 'expanded') page.layout.set('thread', 'expanded');
    const slot = el('div', { class: 'inbox-thread-body inbox-channel-body' });
    replace(threadSlot, slot);
    threadHandle?.destroy?.();
    threadHandle = null;
    threadActivity = row ? (row.lastActivityAt ?? null) : undefined;
    const handle = await mountChannelView(slot, channelId, {
      channel: row, meSlug, page: true, headSlot: headActions,
      onLoaded: (info) => {
        if (destroyed || seq !== pickSeq || !info) return;
        crumbs(`#${info.name}`);
        page.setSummary('thread', [`#${info.name}`, info.workspaceSlug].filter(Boolean).join(' · '));
      },
    });
    if (!destroyed && seq === pickSeq) threadHandle = handle;
    else handle?.destroy?.();
  }

  const resolveButton = el('button', { class: 'btn btn-small inbox-notices-resolve', type: 'button', hidden: true, onclick: () => resolveRuled() }, 'Resolve the ruled ones');

  page = panelPage({
    ctx, key: 'inbox', v2: true,
    columns: { detail: ['thread'] },
    defaults: { resolved: 'collapsed', notices: 'collapsed' },
    panels: [
      paints.def('needs', 'Needs you', paintGroup('needs', 'Nothing waits for you.'), {
        icon: 'mail',
        actions: el('button', { class: 'btn btn-small inbox-new-message', type: 'button', onclick: () => openNewMessage() }, '+ New thread'),
      }),
      paints.def('open', 'Open', paintGroup('open', 'No open thread you have read.'), { icon: 'mail' }),
      paints.def('resolved', 'Resolved', paintGroup('resolved', 'No resolved thread.'), { icon: 'mail' }),
      paints.def('notices', 'Question notices', paintNotices, { icon: 'mail', actions: resolveButton }),
      paints.def('channels', 'Channels', paintChannels, {
        icon: 'mail',
        actions: el('button', { class: 'btn btn-small inbox-new-channel', type: 'button', onclick: () => openCreate() }, '+ New channel'),
      }),
      { id: 'thread', title: 'Thread', icon: 'mail', keepMounted: true, actions: headActions, mount(body) { replace(body, threadSlot); return {}; } },
    ],
    header: { crumbs: null, title: 'Threads', sub: pageSub() },
  });
  page.element.classList.add('inbox-page');
  crumbs(null);
  decorate();
  replace(container, page.element);

  const teardown = () => { destroyed = true; unsubscribeQuestions?.(); unsubscribeQuestions = null; unsubscribe?.(); unsubscribe = null; threadHandle?.destroy?.(); page.destroy(); };

  inboxStore.useUser(() => ctx.state?.me);
  unsubscribe = inboxStore.subscribe(onDelivery);
  if (pickedId) await pick(pickedId);
  else replace(threadSlot, el('p', { class: 'muted' }, 'Pick a thread or a channel to read it here.'));
  return teardown;
}

export async function render(container, ctx) {
  replace(ctx.crumbSlot, breadcrumb([{ label: 'Threads' }]));
  if (!ctx.state?.me?.slug) {
    replace(container, notice('critical', 'Sign in to view your threads.'));
    return undefined;
  }
  return mountInboxPage(container, ctx);
}

// --- thread view (#/inbox/:threadId, and the rail) -----------------------

// `sender` — the thread payload (or list row) carrying the identity fields;
// an agent bubble is headed by the sender's role instead of a bare "Agent".
//
// `post: true` (the Threads PAGE only — the rail and the phone keep the bubble): the
// message is a post card — full width, oldest first, its 3px edge the author and the attention
// (data-kind agent | person, data-unread on an agent message not yet read), a header line of
// glyph · author · session title · session id · priority · "new" · time, the markdown body as is,
// and the attachments in an inset (ATTACHMENTS · N). Same classes as the bubble plus inbox-post,
// so the tail follow, the tests' selectors and the rail's CSS see the same node kinds.
export function messageNode(msg, sender = null, { post = false, ids = true } = {}) {
  const isAgent = msg.direction === DIRECTION_AGENT_TO_USER;
  if (post) {
    const sid = isAgent ? (sender?.lineageHeadSessionId ?? sender?.originSessionId ?? null) : null;
    const unread = isAgent && !msg.readAt;
    return el('div', {
      class: 'card inbox-message inbox-post' + (isAgent ? ' inbox-message-agent' : ' inbox-message-user'),
      'data-kind': isAgent ? 'agent' : 'person',
      'data-unread': unread ? 'true' : null,
    },
      postHead({
        agent: isAgent,
        author: isAgent ? senderLabel(sender) : 'You', // the words the bubble has always used
        authorTitle: isAgent && sender?.senderTitle ? sender.senderTitle : '',
        title: isAgent ? sender?.senderTitle : null,
        sessionId: sid,
        extra: [msg.priority > 0 ? priorityChip(msg.priority) : null, unread ? badge('warning', 'new') : null],
        at: msg.createdAt,
      }),
      isImagePlaceholderText(msg.text, msg.attachments) ? null : renderMessageBody(msg.text, { fileLink: viewerFileLink, ids }),
      attachmentsInset(msg.attachments));
  }
  return el('div', { class: 'card inbox-message' + (isAgent ? ' inbox-message-agent' : ' inbox-message-user') },
    el('div', { class: 'inbox-message-head' },
      el('span', { class: 'inbox-message-author', title: isAgent && sender?.senderTitle ? sender.senderTitle : '' },
        isAgent ? senderLabel(sender) : 'You'),
      // Priority is display emphasis only
      // (sorting/visual weight) — never a toast/OS notification.
      msg.priority > 0 ? priorityChip(msg.priority) : null,
      el('span', { class: 'muted small', title: msg.createdAt || '' }, fmtAgo(msg.createdAt))),
    // Markdown for real markdown, the old plain div for plain text.
    // An image-only reply's stand-in text ("[image: a.png]") is hidden once the thumbnails are there.
    isImagePlaceholderText(msg.text, msg.attachments) ? null : renderMessageBody(msg.text, { fileLink: viewerFileLink, ids }),
    // images/files the message carries (thumbnails -> full size).
    attachmentsNode(msg.attachments));
}

export function messageListNode(messages, sender = null, { scrolls = false, post = false } = {}) {
  return el('div', { class: (scrolls ? 'inbox-message-list inbox-posts-scroll' : 'inbox-message-list') + (post ? ' inbox-posts' : '') },
    (messages ?? []).map((m) => messageNode(m, sender, { post })));
}

// The thread's identity as ONE muted line under the panel heading (senderIdentityNode
// flattened by the page's CSS), the workspace slug on the right.
function identityLine(data, workspaceSlug) {
  return el('div', { class: 'inbox-thread-ident' },
    senderIdentityNode(data),
    workspaceSlug ? el('span', { class: 'inbox-card-ws mono muted' }, workspaceSlug) : null);
}

// A reply being typed is never lost. The composer
// of one thread view is built once and kept across state changes (resolve / reopen / a feed
// delivery that flips the state), and its text is also kept per thread id -- in memory for a
// re-mount in the same page (pick another thread and come back) and in sessionStorage for a
// reload -- until a send goes through.
const draftMemory = new Map();
const draftKey = (threadId) => `kaarne.inboxDraft.${threadId}`;
export function loadDraft(threadId) {
  if (draftMemory.has(threadId)) return draftMemory.get(threadId);
  try { return readSessionKey(draftKey(threadId)) ?? ''; } catch { return ''; }
}
export function saveDraft(threadId, text) {
  if (text) draftMemory.set(threadId, text); else draftMemory.delete(threadId);
  try {
    if (text) writeSessionKey(draftKey(threadId), text);
    else removeSessionKey(draftKey(threadId));
  } catch { /* storage full / blocked: the in-memory copy still holds */ }
}

// The one-line hint of the reply / post strip.
export const STRIP_HINT = 'Enter sends · Shift+Enter breaks the line · paste an image to attach it';

// Mounts one thread (header identity, resolve/reopen, messages, reply box)
// into `container`. Shared by the Inbox page and the rail's Inbox section.
//   onLoaded(data)  — called with the thread payload once fetched (the page
//                     uses it for its breadcrumb).
//   onChanged()     — something the list cares about changed (marked read,
//                     replied, resolved/reopened). The shared inbox feed
//                     (inboxStore.js) is refreshed by this view itself, once per
//                     change, so every consumer of it follows; onChanged is for
//                     the caller's own extras.
//   compact         — the rail's narrow layout (smaller title).
//   ctx             — the route ctx; the full layout's pageHeader() reads its hash for the scope chip.
// Resolves once the first render is done, with { refresh } — an in-place reload
// of the thread's messages (the open rail thread asks for it when the feed says
// the thread has newer activity; a reply being typed stays untouched) — or with
// null when the thread could not be loaded.
//   scroller        — test seam: the element that scrolls the view (default: found from the
//                     DOM, ui/tailFollow.js).
// The first draw lands at the bottom; a message that arrives
// (refresh) or is sent (reply) while the reader is at/near the bottom scrolls to it; one that
// arrives while the reader is scrolled up leaves the position alone and raises the
// "N new messages ↓" pill (ui/tailFollow.js).
//   page / headSlot — the Threads PAGE only: posts as cards (messageNode post),
//                     the identity as one line, the reply box a strip with its hint, and the
//                     state badge + Resolve / Reopen in `headSlot` (the panel heading). The rail
//                     never passes them and draws exactly what it drew before.
export async function mountThreadView(container, threadId, { onLoaded = null, onChanged = null, compact = false, ctx = null, workspaceSlug = null, scroller = null, page = false, headSlot = null } = {}) {
  let data;
  try {
    data = await api.get(`/api/inbox/${encodeURIComponent(threadId)}/messages`);
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    onLoaded?.(null);
    return null;
  }
  onLoaded?.(data);

  // Opening the thread marks its unread agent_to_user messages read — a
  // separate POST (a GET must stay side-effect-free). Best-effort: a failed
  // mark-read never blocks the thread from rendering.
  const markRead = () => api.post(`/api/inbox/${encodeURIComponent(threadId)}/read`, {})
    .then(() => { inboxStore.refresh(); onChanged?.(); }, () => {});
  markRead();

  let state = data.state;
  // The list is its own scroll box (style.css .inbox-posts-scroll), so the follow
  // targets it and the page / panel chrome stays where it is.
  const messagesSlot = messageListNode(data.messages, data, { scrolls: true, post: page });
  const follow = createTailFollow({ anchor: messagesSlot, scroller, memoryKey: `${page ? 'page' : 'rail'}:${threadId}` });
  // How many messages of `list` the view has not drawn yet (by id; a payload without ids
  // falls back to the growth in length).
  let drawn = new Set((data.messages ?? []).map((m) => m.id).filter((id) => id != null));
  let drawnCount = (data.messages ?? []).length;
  const redrawMessages = (list, sender, { force = false } = {}) => {
    const fresh = list ?? [];
    const ids = fresh.map((m) => m.id);
    const added = ids.every((id) => id != null)
      ? ids.filter((id) => !drawn.has(id)).length
      : Math.max(0, fresh.length - drawnCount);
    follow.update(() => replace(messagesSlot, fresh.map((m) => messageNode(m, sender, { post: page }))), added, { force });
    drawn = new Set(ids.filter((id) => id != null));
    drawnCount = fresh.length;
  };
  const stateBadgeSlot = el('span', {});
  const resolveBtn = el('button', { class: 'btn btn-small', type: 'button' }, '');
  const replySlot = el('div', { class: page ? 'inbox-reply-slot inbox-strip' : 'inbox-reply-slot' });
  const participantsSlot = el('div', { class: 'inbox-participants-slot' });
  const actionErrSlot = el('p', { class: 'field-error' });

  // The participants strip (loads with the thread, no timer of its own;
  // a refresh() / a reply re-reads it) and the reply composer's @mention dropdown, whose member
  // list comes from the thread's workspace.
  let strip = null;
  mountParticipantsStrip(participantsSlot, threadId, { agentLabel: senderLabel(data) }).then((h) => { strip = h; });
  let mention = null;
  const mentionWorkspace = workspaceSlug
    ?? inboxStore.getThreads().find((t) => t.threadId === threadId)?.workspaceSlug
    ?? null;

  // The composer (textarea, thumbnails, mention dropdown) is built ONCE and lives as long as the
  // view: drawReplyBox() only decides what the slot shows around it, so a state change can never
  // remount it empty. A resolved thread with nothing typed keeps its "reopen to reply" line; one
  // with a draft (text or an image) keeps the composer, with a note that a reply does not reopen.
  let composer = null;
  let shown = null; // 'form' | 'resolved' | 'deleted' -- what replySlot holds now

  function buildComposer() {
    const textInput = el('textarea', { class: 'composer-input', rows: '3', placeholder: page ? 'Reply… @name brings a teammate in. Markdown works.' : 'Reply…', 'aria-label': 'Reply' });
    textInput.value = loadDraft(threadId);
    textInput.addEventListener('input', () => saveDraft(threadId, textInput.value));
    const sendBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Send');
    const errSlot = el('p', { class: 'field-error' });
    // The composer's own paste/browse pipeline (imageAttachments.js):
    // a thumbnail strip with remove-before-send, the Attach button, a paste into the box.
    const imgs = createImageAttachments({ message: errSlot });
    textInput.addEventListener('paste', imgs.onPaste);
    // The hint before Send -- an `@s` / `@<unknown>` token reaches nobody here.
    const hint = el('p', { class: 'small mention-hint thread-mention-hint', role: 'status' });
    const form = el('form', { class: 'composer-form' }, textInput, hint, imgs.strip,
      el('div', { class: 'composer-actions' }, page ? el('span', { class: 'muted small inbox-strip-hint' }, STRIP_HINT) : null, imgs.fileInput, imgs.attachBtn, sendBtn), errSlot);
    const ignoredNote = el('p', { class: 'muted small inbox-ignored-mentions' });
    const resolvedNote = el('p', { class: 'muted small inbox-draft-resolved-note' },
      'This thread is resolved — your draft is kept. A reply does not reopen it; use Reopen to continue the thread.');
    resolvedNote.hidden = true;
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      const text = textInput.value.trim();
      if (!text && !imgs.count()) return; // an image alone is a reply
      sendBtn.disabled = true;
      replace(errSlot);
      try {
        // The route's own field name is `thread` (POST /api/agent-sessions/:id/
        // messages, ApiRoutes.cpp: `body->value("thread", "")`) — not
        // `threadId`. This is the one line that has to get that exactly
        // right for a reply to land in the thread instead of the session's
        // plain follow-up queue. Images ride `images` [{mediaType,data,name}]
        // (the route's own key; channels use `attachments`).
        // A reply goes to the lineage HEAD (the live iteration); the server
        // also accepts the writing iteration's id and routes it to the head.
        const body = { text, thread: threadId };
        if (imgs.count()) body.images = imgs.images();
        const sent = await api.post(`/api/agent-sessions/${encodeURIComponent(replyTargetSessionId(data))}/messages`, body);
        // Only a send that went through clears the box and the strip; a failure keeps both.
        textInput.value = '';
        saveDraft(threadId, '');
        replace(hint);
        imgs.clear();
        // The server may drop an over-cap image and say so (droppedAttachments).
        const dropped = droppedNote(sent);
        if (dropped) { replace(errSlot, dropped); notify(dropped, { variant: 'warning' }); } // UX-NOTICES
        // An @s: mention in a thread reply stays text; say so rather than leave it looking delivered.
        const ignored = Array.isArray(sent?.ignoredMentions) ? sent.ignoredMentions : [];
        if (ignored.length) {
          replace(ignoredNote, `Not sent to ${ignored.join(', ')} — threads reach the agent lineage only.`);
          if (!ignoredNote.parentNode) form.append(ignoredNote);
        } else if (ignoredNote.parentNode) {
          ignoredNote.remove();
        }
        // The reply may have @mentioned someone in: re-read the strip.
        strip?.refresh();
        // `fresh: true`: the mutation above is in the 'api/agent-sessions'
        // cache family, which never invalidates this route's 'api/inbox'
        // entry — without it the reply could sit unseen behind a cached read.
        const refreshed = await api.get(`/api/inbox/${encodeURIComponent(threadId)}/messages`, { fresh: true });
        data = refreshed;
        redrawMessages(refreshed.messages, refreshed, { force: true }); // my own send: always to the bottom
        inboxStore.refresh();
        onChanged?.();
      } catch (e) {
        replace(errSlot, friendlyMessage(e));
      } finally {
        sendBtn.disabled = false;
      }
    });
    // Same Enter-sends / Shift+Enter-newline convention as every composer.
    // The mention popup owns Enter while it is open.
    textInput.addEventListener('keydown', (ev) => {
      if (ev.key === 'Enter' && !ev.shiftKey && !document.querySelector?.('.mention-dropdown')) { ev.preventDefault(); form.requestSubmit?.(); }
    });
    mention = attachMentionDropdown(textInput, {
      workspace: mentionWorkspace, thread: true,
      onHint: (hints) => replace(hint, hints.join(' ')),
    });
    const node = el('div', { class: 'inbox-composer' }, resolvedNote, form);
    return { node, textInput, resolvedNote, hasDraft: () => !!textInput.value.trim() || imgs.count() > 0 };
  }

  function drawReplyBox() {
    if (state !== 'open' && !composer?.hasDraft()) {
      if (shown !== 'resolved') {
        replace(replySlot, el('p', { class: 'muted' }, 'This thread is resolved — reopen it to reply.'));
        shown = 'resolved';
      }
      return;
    }
    if (!replyTargetSessionId(data)) {
      if (shown !== 'deleted') {
        replace(replySlot, el('p', { class: 'muted' }, 'The agent that owned this thread (its whole session lineage) was deleted — nobody can receive a reply. The history stays readable.'));
        shown = 'deleted';
      }
      return;
    }
    if (!composer) composer = buildComposer();
    composer.resolvedNote.hidden = state === 'open';
    if (shown !== 'form') { replace(replySlot, composer.node); shown = 'form'; }
  }

  function drawStateChrome() {
    replace(stateBadgeSlot, badge(state === 'open' ? 'info' : 'neutral', state));
    resolveBtn.textContent = state === 'open' ? 'Resolve' : 'Reopen';
    drawReplyBox();
  }

  resolveBtn.addEventListener('click', async () => {
    resolveBtn.disabled = true;
    replace(actionErrSlot);
    try {
      const next = state === 'open' ? 'resolved' : 'open';
      const updated = await api.patch(`/api/inbox/${encodeURIComponent(threadId)}`, { state: next });
      state = updated.state;
      notify(state === 'open' ? 'Thread reopened.' : 'Thread resolved.', { variant: 'success', id: 'thread-state' }); // UX-NOTICES
      drawStateChrome();
      inboxStore.refresh();
      onChanged?.();
    } catch (e) {
      replace(actionErrSlot, friendlyMessage(e));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    } finally {
      resolveBtn.disabled = false;
    }
  });

  drawStateChrome();

  if (page) {
    // The heading carries the state and the action; the body reads identity · participants
    // · posts · the strip.
    if (headSlot) replace(headSlot, stateBadgeSlot, resolveBtn);
    replace(container,
      identityLine(data, mentionWorkspace),
      participantsSlot,
      headSlot ? null : el('div', { class: 'inbox-thread-actions' }, stateBadgeSlot, resolveBtn),
      actionErrSlot,
      messagesSlot,
      follow.pill,
      replySlot);
  } else {
    replace(container,
      compact
        ? el('div', { class: 'inbox-thread-title' }, stateBadgeSlot)
        : pageHeader(ctx, { title: ['Thread ', stateBadgeSlot] }),
      senderIdentityNode(data),
      participantsSlot,
      el('div', { class: 'inbox-thread-actions' }, resolveBtn),
      actionErrSlot,
      messagesSlot,
      follow.pill,
      replySlot);
  }
  follow.open({ count: (data.messages ?? []).length }); // the first open: where this reader left off, else the newest message

  return {
    // Same fresh:true reasoning as the reply path above. A failed reload keeps
    // what is drawn; a new unread agent message is marked read, as on opening
    // (the user is looking at the thread).
    async refresh() {
      let refreshed;
      try {
        refreshed = await api.get(`/api/inbox/${encodeURIComponent(threadId)}/messages`, { fresh: true });
      } catch {
        return;
      }
      data = refreshed;
      redrawMessages(refreshed.messages, refreshed);
      strip?.refresh();
      if (refreshed.state && refreshed.state !== state) {
        state = refreshed.state;
        drawStateChrome();
      }
      if ((refreshed.messages ?? []).some((m) => m.direction === DIRECTION_AGENT_TO_USER && !m.readAt)) markRead();
    },
    destroy() {
      if (composer) saveDraft(threadId, composer.textInput.value);
      mention?.detach(); mention = null; follow.destroy();
    },
  };
}

// #/inbox/:threadId — the same page with that thread picked.
export async function renderThread(container, ctx) {
  return mountInboxPage(container, ctx, { pickedId: ctx.params[0] });
}
