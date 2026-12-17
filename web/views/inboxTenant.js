// SPDX-License-Identifier: AGPL-3.0-or-later
// The Inbox as a right-rail section,
// next to Notifications (the messages' real place is the right rail where
// notifications are). The
// rail section is the working surface: a thread list (open/unread first,
// the sender's role/title/origin on every row), a thread view with the
// reply box and Resolve, all usable while any other page is open, so the
// user can look things up before answering. The #/inbox page stays as the
// full history view.
//
// Registers into the shared rail quickChatTenant.js constructs (same seam
// notificationsTenant.js uses). It READS the inbox feed, it does not poll it:
// inboxStore.js owns the one GET /api/inbox loop and this
// module is one of its consumers — it draws every delivery into the open
// section; the section badge is the unread total, and a NEW unread message
// (an unread count that went up, or a new unread thread, compared with the
// previous delivery) asks the rail to open this section (autoExpand — never
// over a section the user is typing in, never un-collapsing the rail).
//
// The same feed delivery carries the channels. The section lists
// both groups (Direct, Channels — joined first), its badge and the sidebar total count the
// unread of both shapes, a new unread in a joined channel opens the section like a new
// thread does, and a channel opens in the section like a thread (mountChannelView).
//
// An open thread (the thread view) is refreshed in place when the feed says the
// thread has newer activity (its lastActivityAt moved): only its messages are
// re-read, the reply box and a half-typed reply are left alone. A thread whose
// activity did not move costs no request.

import { el, replace, icon } from '../dom.js';
import { registerTenant, updateBadge, autoExpand, activate } from './quickChatTenant.js';
import {
  threadListNode, totalUnread, mountThreadView, isQuestionNotice, splitQuestionNotices, noticesToResolve, openQuestionIds,
  questionNoticesNode, resolveRuledNotices, resolveFailureText,
} from './inbox.js';
import { channelRowNode, channelUnread, mountChannelView, orderChannels, openCreateChannelDialog } from './channels.js';
import { api, friendlyMessage } from '../api.js';
import { inboxStore } from '../inboxStore.js';
import { questionsStore } from '../questionsStore.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { storedScope } from '../ui/scope.js';
import { inScopeWorkspace, scopeKey } from '../ui/scopeRows.js';

export const TENANT_ID = 'inbox';

let getState = () => ({});
// The section lists the scope's threads (All = the whole inbox, the
// all-workspaces mode; a workspace or one of its repos = that workspace's —
// a thread carries no repo). `allThreads` is the feed as delivered; `threads` is what the scope
// leaves of it, and what the list, the badge and the sidebar's unread total are made of.
let getScope = () => storedScope();
let allThreads = [];
let allChannels = []; // the feed's channels, whole
let channels = [];    // ... cut to the scope
let paintedScope = null; // scopeKey() of the scope `threads` was cut with
let threads = [];
let baseline = null; // threadId -> unreadCount from the previous delivery; null until the first one lands
let view = { kind: 'list' }; // | { kind: 'thread', threadId } | { kind: 'channel', channelId }
let renderActive = null; // set while the section is open
let unsubscribe = null;
let onUnreadChanged = null;
let threadHandle = null; // { refresh } of the thread view drawn now (null while the list is shown)
let threadActivity = null; // the open thread's lastActivityAt as the view last read it

// The daemon's question notices are one folded line under the Direct threads. The open
// questions (questionsStore, the read the app already makes) say which notices are for a question
// already ruled; the store is joined only while a notice is in the list, so a feed without one costs
// no request.
let noticesOpen = false;     // the fold is opened
let noticesBusy = false;     // "Resolve the ruled ones" is running
let noticesMessage = null;   // a failed run, in words
let openIds = null;          // Set of the open questions' ids; null until the store has answered
let unsubscribeQuestions = null;

function syncQuestions() {
  const wanted = threads.some(isQuestionNotice);
  if (wanted && !unsubscribeQuestions) {
    unsubscribeQuestions = questionsStore.subscribe((snap) => {
      openIds = openQuestionIds(snap);
      if (view.kind === 'list') renderActive?.();
    });
  } else if (!wanted && unsubscribeQuestions) {
    unsubscribeQuestions();
    unsubscribeQuestions = null;
    openIds = null;
  }
}

async function resolveRuled() {
  if (noticesBusy) return;
  noticesBusy = true;
  noticesMessage = null;
  renderActive?.();
  try {
    const result = await resolveRuledNotices(noticesToResolve(threads.filter(isQuestionNotice), openIds));
    noticesMessage = resolveFailureText(result);
    if (result.resolved) {
      notify(`Resolved ${result.resolved} daemon notice${result.resolved === 1 ? '' : 's'}.`, { variant: 'success' });
      inboxStore.refresh();
    }
  } finally {
    noticesBusy = false;
    renderActive?.();
  }
}

// Pure: did anything NEW and unread arrive between two polls?
export function hasNewUnread(previous, current, currentChannels = []) {
  if (!previous) return false; // the first poll only sets the baseline
  // A daemon question notice never opens the section (it is one folded line, not counted).
  return (current ?? []).some((t) => !isQuestionNotice(t) && (t.unreadCount || 0) > (previous.get(t.threadId) ?? 0))
    || (currentChannels ?? []).some((c) => channelUnread(c) > (previous.get(c.channelId) ?? 0));
}

function snapshot(list, channelList = []) {
  const map = new Map((list ?? []).map((t) => [t.threadId, t.unreadCount || 0]));
  for (const c of channelList ?? []) map.set(c.channelId, channelUnread(c));
  return map;
}

function activityOf(id) {
  return (allThreads.find((t) => t.threadId === id) ?? allChannels.find((c) => c.channelId === id))?.lastActivityAt ?? null;
}

function cutToScope() {
  const scope = getScope();
  paintedScope = scopeKey(scope);
  channels = allChannels.filter((c) => inScopeWorkspace(scope, c.workspaceSlug));
  return allThreads.filter((t) => inScopeWorkspace(scope, t.workspaceSlug));
}

function reportUnread() {
  const unread = totalUnread(threads, channels);
  updateBadge(TENANT_ID, unread);
  onUnreadChanged?.(unread);
}

// The scope moved (app.js route(), after the address's scope is adopted): cut the feed again
// and repaint the list and the badge. Nothing arrives by this, so it never opens the section;
// an open thread stays as it is. A navigation that left the scope alone does nothing.
export function scopeChanged() {
  if (scopeKey(getScope()) === paintedScope) return;
  threads = cutToScope();
  syncQuestions();
  reportUnread();
  if (view.kind === 'list') renderActive?.();
}

// One delivery of the shared feed.
function onDelivery(snap) {
  if (!snap.loaded) return; // an error before any answer: nothing to draw yet
  allThreads = snap.threads ?? [];
  allChannels = snap.channels ?? [];
  const next = cutToScope();
  // (The baseline is the whole feed, so a scope that widens later never reads as "new".)
  const arrived = hasNewUnread(baseline, next, channels);
  threads = next;
  syncQuestions();
  baseline = snapshot(allThreads, allChannels);
  reportUnread();
  if (arrived) {
    // A message that arrives while a thread is open lands in the list the
    // user sees next; it does not yank them out of the thread they're in.
    autoExpand(TENANT_ID);
  }
  if (view.kind === 'list') {
    renderActive?.();
  } else if (renderActive && threadHandle) {
    const activity = activityOf(view.threadId ?? view.channelId);
    if (activity !== threadActivity) {
      threadActivity = activity;
      threadHandle.refresh();
    }
  }
}

let listError = null; // a failed Join from the list

async function joinFromRail(ch) {
  try {
    listError = null;
    await api.post(`/api/channels/${encodeURIComponent(ch.channelId)}/members`, {});
    notify(`Joined #${ch.name}.`, { variant: 'success' }); // UX-NOTICES
    inboxStore.refresh();
    view = { kind: 'channel', channelId: ch.channelId };
  } catch (e) {
    listError = friendlyMessage(e);
  }
  renderActive?.();
}

function newChannel() {
  const known = [...new Set(allChannels.map((c) => c.workspaceSlug).filter(Boolean))];
  const start = (list) => openCreateChannelDialog({
    workspaces: list, workspace: list[0] ?? null,
    onCreated: (created) => { if (created?.channelId) { view = { kind: 'channel', channelId: created.channelId }; renderActive?.(); } },
  });
  api.get('/api/workspaces').then((rows) => start((rows ?? []).map((w) => w.slug)), () => start(known));
}

function listNode() {
  threadHandle?.destroy?.();
  threadHandle = null;
  const openOne = (t) => { view = { kind: 'thread', threadId: t.threadId }; renderActive?.(); };
  const { people, notices } = splitQuestionNotices(threads);
  const list = threadListNode(people, openOne);
  const rows = orderChannels(channels).map((ch) => channelRowNode(ch, {
    onOpen: () => { view = { kind: 'channel', channelId: ch.channelId }; renderActive?.(); },
    onJoin: joinFromRail,
  }));
  return el('div', { class: 'inbox-rail-list' },
    el('div', { class: 'inbox-group-head' }, el('h3', { class: 'inbox-group-title' }, 'Direct'),
      el('span', { class: 'muted small inbox-group-count' }, String(people.length))),
    list ?? el('p', { class: 'muted inbox-rail-empty' }, notices.length ? 'No threads from agents.' : 'No messages yet — an agent’s message(to="user", …) lands here.'),
    notices.length ? questionNoticesNode({
      notices, openIds, expanded: noticesOpen, busy: noticesBusy, message: noticesMessage,
      onToggle: () => { noticesOpen = !noticesOpen; renderActive?.(); },
      onResolve: resolveRuled,
      body: threadListNode(notices, openOne),
    }) : null,
    el('div', { class: 'inbox-group-head' }, el('h3', { class: 'inbox-group-title' }, 'Channels'),
      el('span', { class: 'muted small inbox-group-count' }, String(channels.length)),
      el('button', { class: 'btn btn-small inbox-new-channel', type: 'button', onclick: newChannel }, '+ New channel')),
    listError ? el('p', { class: 'field-error' }, listError) : null,
    rows.length
      ? el('ul', { class: 'task-list inbox-thread-list inbox-channel-list' }, rows)
      : el('p', { class: 'muted inbox-rail-empty' }, 'No channels yet — create the first one.'),
    el('a', { class: 'inbox-rail-history small', href: '#/inbox' }, 'Open the Threads page (history)'));
}

function channelNode(channelId) {
  const body = el('div', { class: 'inbox-rail-thread-body' });
  const back = el('button', {
    class: 'btn btn-small', type: 'button',
    onclick: () => { view = { kind: 'list' }; renderActive?.(); },
  }, '‹ Threads');
  threadHandle?.destroy?.();
  threadHandle = null;
  threadActivity = activityOf(channelId);
  const row = allChannels.find((c) => c.channelId === channelId) ?? null;
  mountChannelView(body, channelId, { channel: row, meSlug: getState().me?.slug ?? null, compact: true }).then((handle) => {
    if (view.kind === 'channel' && view.channelId === channelId && body.isConnected !== false) threadHandle = handle;
    else handle?.destroy?.();
  });
  return el('div', { class: 'inbox-rail-thread' },
    el('div', { class: 'inbox-rail-thread-nav' }, back,
      el('a', { class: 'small', href: `#/inbox/${encodeURIComponent(channelId)}` }, 'Open as page')),
    body);
}

function threadNode(threadId) {
  const body = el('div', { class: 'inbox-rail-thread-body' });
  const back = el('button', {
    class: 'btn btn-small', type: 'button',
    onclick: () => { view = { kind: 'list' }; renderActive?.(); },
  }, '‹ Threads');
  threadHandle = null;
  threadActivity = activityOf(threadId);
  // The view refreshes the shared feed itself after a read / reply / resolve.
  mountThreadView(body, threadId, { compact: true }).then((handle) => {
    if (view.kind === 'thread' && view.threadId === threadId && body.isConnected !== false) threadHandle = handle;
  });
  return el('div', { class: 'inbox-rail-thread' },
    el('div', { class: 'inbox-rail-thread-nav' }, back,
      el('a', { class: 'small', href: `#/inbox/${encodeURIComponent(threadId)}` }, 'Open as page')),
    body);
}

function inboxTenantDef() {
  return {
    id: TENANT_ID,
    label: 'Threads',
    icon: icon('mail'),
    mount(container) {
      renderActive = () => replace(container,
        view.kind === 'thread' ? threadNode(view.threadId)
          : view.kind === 'channel' ? channelNode(view.channelId)
          : listNode());
      renderActive();
      return { unmount: () => { renderActive = null; threadHandle?.destroy?.(); threadHandle = null; } };
    },
  };
}

// The Orchestrator board's attention rows open a thread in this
// section: switch the section to that thread and expand it (a collapsed rail
// opens too). The caller checks that a rail exists (viewport > 800 px, not a
// bare route) and falls back to #/inbox otherwise.
export function openThread(threadId) {
  view = { kind: 'thread', threadId };
  renderActive?.(); // already open: repaint onto the thread
  activate(TENANT_ID); // not open yet: mounts, which renders the thread view just set
}

// Call AFTER quickChatTenant.init(). `unreadChanged(count)` lets app.js keep
// the sidebar's Inbox badge in step with the feed. This subscription lives as
// long as the app does, so the feed's one loop runs on every page; the board's
// Needs-you feed and the Inbox page join it and add no request.
export function init(stateGetter, { unreadChanged = null, scope = null } = {}) {
  getState = stateGetter;
  getScope = typeof scope === 'function' ? scope : () => storedScope();
  onUnreadChanged = unreadChanged;
  registerTenant(inboxTenantDef());
  inboxStore.useUser(() => getState().me);
  unsubscribe?.();
  unsubscribe = inboxStore.subscribe(onDelivery);
}

// Test seam: reset module state between cases.
export function _resetForTest() {
  allThreads = [];
  allChannels = [];
  channels = [];
  listError = null;
  paintedScope = null;
  getScope = () => storedScope();
  threads = [];
  baseline = null;
  view = { kind: 'list' };
  renderActive = null;
  threadHandle = null;
  threadActivity = null;
  noticesOpen = false;
  noticesBusy = false;
  noticesMessage = null;
  openIds = null;
  unsubscribeQuestions?.();
  unsubscribeQuestions = null;
  unsubscribe?.();
  unsubscribe = null;
}
