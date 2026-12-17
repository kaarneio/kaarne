// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/notifications.js — the Inbox tab, "Feed" segment.
//
// #/feed is the desktop right rail's Notifications section on a phone: GET
// /api/workspaces/all/notifications on every poll tick (the server narrows
// "all" to the member's own workspaces), one row per item with the desktop's
// kind words, the workspace slug, the title and the age.
//
//   question / plan   tap = mark seen + open #/questions/:id or #/plans/:id
//   notify / watch    tap = mark seen + expand in place (message, short session id and
//                     an "Open session" link to #/sessions/:id; the session
//                     page reads the row only)
//   notify            Dismiss → POST /api/workspaces/<item.workspaceSlug>/notifications/<id>/dismiss;
//                     a failed dismiss keeps the row and says "Could not dismiss"
//   reap              admin only: a reap run — "Reaping", the start or end
//                     wording as its title; tap = mark seen + expand (status, error); Dismiss through the
//                     `all` path (a run belongs to no workspace). Its start and its end also pop a notice,
//                     the desktop rail's twin (ui/reapNotices.js reapToasts, ui/notices.js).
//
// Read state is the kit's seenMap under the desktop's own key
// ('kaarne.notifications.seen', value = the item's createdAt), so it behaves as the
// rail does.
//
// Not imported: hasNewUnreadItem (views/notificationsTenant.js). That file imports
// quickChatTenant.js, which builds the right rail's container at load time and
// pulls in the orchestrator transcript, composer and mention code; none of it
// belongs on the phone page, and ctx.setBadge() already buzzes on a rise. The
// one pure rule needed here (unread = not in the seen map) is seenMap.isUnread.

import { api } from '../api.js';
import { el, replace, fmtAgo } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js';
import { emptyState, loading, errorNotice } from '../ui/states.js';
import { seenMap } from '../ui/prefs.js';
import { classify, keepPlace } from './net.js';
import { CARDS_V2_CLASSES } from '../ui/page.js';
import { notify } from '../ui/notices.js'; // The start / end notice of a reap run
import { reapToasts, reapPassesLabel, isSilentItem } from '../ui/reapNotices.js';

export const SEEN_KEY = 'kaarne.notifications.seen'; // the desktop rail's key
export const FEED_PATH = '/api/workspaces/all/notifications';

const seen = seenMap(SEEN_KEY);

// The desktop's own words (notificationsTenant.js kindLabel).
export function kindLabel(item) {
  if (item.kind === 'plan') return 'Draft plan';
  if (item.kind === 'watch') return 'Watch fired';
  if (item.kind === 'notify') return 'Needs you';
  if (item.kind === 'reap') return 'Reaping';
  return 'Question';
}

export const itemKey = (item) => `${item.kind}:${item.id}`;
// A silent item (a reap run that ended having reaped nothing, 0 errors) is never unread.
export const isUnread = (item) => !isSilentItem(item) && Boolean(seen.isUnread(itemKey(item), item.createdAt));
export const unreadCount = (items) => (items ?? []).filter(isUnread).length;
export const markSeen = (item) => seen.markSeen(itemKey(item), item.createdAt);

// Where a tap goes: the phone has a question page and a plan page; a notify or a
// watch expands instead (null) and its expanded row links the session (sessionHash).
export function targetHash(item) {
  if (item.kind === 'plan') return `#/plans/${encodeURIComponent(item.id)}`;
  if (item.kind === 'notify' || item.kind === 'watch' || item.kind === 'reap') return null;
  return `#/questions/${encodeURIComponent(item.id)}`;
}

// reapPhases: reap item id -> phase at the previous load (null = no load yet: a baseline).
const state = { items: [], loaded: false, listeners: new Set(), reapPhases: null };

export function resetForTests() {
  state.items = [];
  state.loaded = false;
  state.listeners.clear();
  state.reapPhases = null;
}

async function loadFeed(ctx) {
  const res = await api.get(FEED_PATH, { fresh: true });
  state.items = res?.notifications ?? [];
  state.loaded = true;
  const reap = reapToasts(state.reapPhases, state.items);
  state.reapPhases = reap.phases;
  for (const t of reap.toasts) notify(t.message, { variant: t.variant, id: t.id, duration: 8000 });
  ctx.setBadge('feed', unreadCount(state.items));
  for (const fn of [...state.listeners]) fn();
}

// Every tick, mounted or not: keeps the Feed count current.
export async function poll(ctx) {
  if (!ctx.me) return;
  await loadFeed(ctx);
}

// The session a notify (sessionId) or a fired watch (targetSessionId) is about.
export function sessionIdOf(item) {
  return item?.sessionId ?? item?.targetSessionId ?? null;
}

// The phone's session page for a notify / watch item, or null.
export function sessionHash(item) {
  if (item?.kind !== 'notify' && item?.kind !== 'watch') return null;
  const id = sessionIdOf(item);
  return id ? `#/sessions/${encodeURIComponent(id)}` : null;
}

function sessionShort(item) {
  const id = sessionIdOf(item);
  return id ? String(id).slice(0, 8) : null;
}

export function render(container, ctx) {
  const open = new Set();      // expanded rows, by itemKey
  const dismissFailed = new Set();

  function rowNode(item) {
    const key = itemKey(item);
    const unread = isUnread(item);
    const expandable = item.kind === 'notify' || item.kind === 'watch' || item.kind === 'reap';
    const expanded = open.has(key);
    const href = targetHash(item);

    const head = el('button', {
      class: 'm-feed-head', type: 'button',
      'aria-expanded': expandable ? (expanded ? 'true' : 'false') : null,
      onclick: () => {
        markSeen(item);
        ctx.setBadge('feed', unreadCount(state.items));
        if (href) { ctx.navigate(href); return; }
        if (open.has(key)) open.delete(key); else open.add(key);
        draw();
      },
    },
      el('span', { class: 'm-feed-meta' },
        unread ? el('span', { class: 'm-unread-mark', role: 'img', 'aria-label': 'unread' }, '●') : null,
        el('span', { class: 'm-feed-kind' }, kindLabel(item)),
        item.workspaceSlug ? el('span', { class: 'm-feed-ws' }, item.workspaceSlug) : null,
        el('span', { class: 'm-feed-age muted' }, fmtAgo(item.createdAt))),
      el('span', { class: 'm-feed-title' }, item.title || '(untitled)'));

    const children = [head];
    if (item.kind === 'reap' && expanded) {
      const run = item.reap ?? {};
      children.push(el('div', { class: 'm-feed-detail' },
        el('p', { class: 'muted small' }, [run.status, reapPassesLabel(run.passes ?? run.kind)].filter(Boolean).join(' · ')),
        run.errorText ? el('p', {}, linkifyText(run.errorText, { fileLink: viewerFileLink, ids: false })) : null));
    } else if (expandable && expanded) {
      const sid = sessionShort(item);
      const open = sessionHash(item);
      children.push(el('div', { class: 'm-feed-detail' },
        item.message && item.message !== item.title ? el('p', {}, linkifyText(item.message, { fileLink: viewerFileLink, ids: false })) : null,
        sid ? el('p', { class: 'muted small' }, `Session ${sid}`) : null,
        open ? el('a', { class: 'm-feed-open', href: open }, 'Open session', el('span', { class: 'm-feed-open-chev', 'aria-hidden': 'true' }, '›')) : null));
    }
    if (item.kind === 'notify' || item.kind === 'reap') {
      children.push(el('button', {
        class: 'btn m-feed-dismiss', type: 'button',
        onclick: () => dismiss(item),
      }, 'Dismiss'));
      if (dismissFailed.has(key)) children.push(el('p', { class: 'm-feed-fail', role: 'alert' }, 'Could not dismiss'));
    }
    return el('li', { class: 'm-feed-row' + (unread ? ' m-feed-unread' : '') + (isSilentItem(item) ? ' m-feed-silent muted small' : ''), 'data-key': key }, children);
  }

  async function dismiss(item) {
    const ws = item.kind === 'reap' ? 'all' : item.workspaceSlug; // A run has no workspace
    const key = itemKey(item);
    dismissFailed.delete(key);
    try {
      if (!ws) throw new Error('no workspace');
      // The item's OWN workspace — in the all-workspaces feed it can differ from
      // the one chosen in the status sheet, and the server refuses a mismatch.
      await api.post(`/api/workspaces/${encodeURIComponent(ws)}/notifications/${encodeURIComponent(item.id)}/dismiss`, {});
    } catch (e) {
      dismissFailed.add(key); // the row stays
      if (classify(e) === 'unauthorized') ctx.report(e);
      draw();
      return;
    }
    state.items = state.items.filter((i) => itemKey(i) !== key);
    open.delete(key);
    ctx.setBadge('feed', unreadCount(state.items));
    draw();
  }

  // Redraw when the poll changed an item or one was opened / dismissed here;
  // an unchanged poll leaves the rows (and their expanded state) alone.
  let shown = null;
  function draw(force) {
    const sig = JSON.stringify([state.items, state.items.map(isUnread), [...open], [...dismissFailed]]);
    if (force !== true && sig === shown) return;
    shown = sig;
    keepPlace(ctx, () => {
      if (!state.items.length) {
        replace(container, emptyState({ icon: 'notifications', text: 'Nothing needs you right now.' }));
        return;
      }
      // The feed opts into the card system (its rows stay rows: no frame, a hairline between).
      replace(container, el('ul', { class: `m-feed ${CARDS_V2_CLASSES}` }, state.items.map(rowNode)));
    });
  }
  const onChange = () => draw(false);

  state.listeners.add(onChange);
  replace(container, loading('Loading the feed…'));
  loadFeed(ctx).catch((e) => {
    if (!state.loaded) replace(container, errorNotice(e));
    ctx.report(e);
  });
  return () => { state.listeners.delete(onChange); };
}
