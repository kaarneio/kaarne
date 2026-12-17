// SPDX-License-Identifier: AGPL-3.0-or-later
// The notifications rail tenant. The backend,
// GET /api/workspaces/:slug/notifications, composes
// open questions + draft plans (derived, no notification table).
// This is the UI half — renders the feed, click-through
// to the question's plan (or the loose-question board) / the plan detail
// page, and a localStorage seen-map for read-state (orchestratorBar.js's
// own isUnread precedent, same per-browser-only tier). Unread count feeds
// the tenant's rail badge.
//
// Registers into the SAME shared right rail quickChatTenant.js already
// constructs, via that module's registerTenant/updateBadge passthroughs
// (rightRail.js's own API works fine called any time after construction,
// not just at mountRightRail's own call site) — the quick chat is
// the first tenant, this is the second: whoever
// builds first builds this chrome, the other mounts into it.
//
// The rail's own all-workspaces mode:
// poll() below now ALWAYS fetches `/api/workspaces/all/notifications`
// (ApiRoutes.cpp's `:slug == "all"` sentinel, mirroring the orchestrator's own
// `?workspace=all`), never the single-workspace path, same "instance-level
// chrome, no workspace needed to have something to show" call
// already made for orchestratorBar.js's own poll(). Reasoning for defaulting
// ON rather than an opt-in toggle: this task's whole motivation is a
// notify() from a DIFFERENT workspace than the one currently selected going
// unseen — a rail that still defaults to scoped-only would just leave that
// exact gap in place with extra steps to fix it. This is NOT the same class
// of default that was refused server-side (an explicit ?workspace=
// is still required, "all" still has to be spelled out, no silent
// fallback-to-all in ApiRoutes.cpp itself) — it's a client-side READ
// default over a route that already refuses to guess, same distinction as
// orchestratorBar.js always passing `workspace=all` explicitly rather than
// the backend defaulting an omitted param to it. Per-row `workspaceSlug`
// (now present on every item, scoped or all — see ApiRoutes.cpp) is
// rendered as a small pill so "where did this come from" stays legible.

import { api, friendlyMessage } from '../api.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { followNotification } from '../ui/notifyTab.js'; // A plain click opens the target in a new tab (Settings -> Me)
import { el, replace, fmtAgo, icon } from '../dom.js';
import { registerTenant, updateBadge, autoExpand } from './quickChatTenant.js';
import { storedScope } from '../ui/scope.js';
import { inScopeWorkspace, scopeKey } from '../ui/scopeRows.js';
// A reap run is one more item kind of this feed ('reap', admin only, no
// workspace); its start and its end also pop a notice (ui/notices.js — the one notice system).
import { notify } from '../ui/notices.js';
import { reapToasts, isSilentItem } from '../ui/reapNotices.js';
import { readKey, writeKey } from '../ui/prefs.js';

const TENANT_ID = 'notifications';
const SEEN_KEY = 'kaarne.notifications.seen';
const POLL_MS = 15000; // same cadence orchestratorBar.js's own poll uses

function loadSeenMap() {
  try {
    return JSON.parse(readKey(SEEN_KEY) ?? '{}');
  } catch {
    return {};
  }
}

function itemKey(item) {
  return `${item.kind}:${item.id}`;
}

// The kinds this panel lists — what needs no act. A question, a draft plan and a ping wait for a person:
// the Needs you panel lists them (attentionStore.js), and this one does not.
const NEWS_KINDS = new Set(['watch', 'reap']);
export function isNews(item) {
  return NEWS_KINDS.has(item?.kind);
}

// Keyed by kind:id -> the createdAt seen at, not just a boolean: an item
// disappearing from the feed (question answered, plan promoted out of
// draft) and a DIFFERENT later item reusing... it can't actually reuse an
// id, but comparing timestamps costs nothing and matches orchbar.js's own
// isUnread precedent (last-seen timestamp, not a bare flag).
function markSeen(item) {
  const seen = loadSeenMap();
  seen[itemKey(item)] = item.createdAt;
  writeKey(SEEN_KEY, JSON.stringify(seen));
}

function isUnread(item, seen) {
  // A silent item (a reap run that ended having reaped nothing, 0 errors) is never news —
  // no badge, no auto-open; it is a compact line the reader finds later.
  if (isSilentItem(item)) return false;
  // A reap item keeps its id from start to end, and its createdAt moves to the end time —
  // a run seen while it was starting reads as unread again once it has ended.
  if (item.kind === 'reap') return !seen[itemKey(item)] || (item.createdAt && seen[itemKey(item)] < item.createdAt);
  return !seen[itemKey(item)];
}

function targetHash(item) {
  // A reap run's page is the Settings page's Reaping panel (its Runs section).
  if (item.kind === 'reap') return '#/settings';
  // A loose item (no plan) has no detail page of its own — the flat
  // board is the honest destination, same as every other loose-question
  // link in this codebase.
  return item.planId ? `#/work/plans/${encodeURIComponent(item.planId)}` : '#/work/questions';
}

// The one human-initiated clear path for a
// 'notify' item (the other, the notifying session's own status leaving
// `running`, is a live join server-side — nothing for the client to do).
// Only 'notify' and 'reap' items are real, stored rows; question/plan/watch items are
// derived from OTHER rows this route has no authority to mutate.
// Dismisses against the item's OWN workspace
// (item.workspaceSlug, always present now — see ApiRoutes.cpp), not
// getState().workspace: in all-workspaces mode those two can legitimately
// differ (that's the whole point of this task), and dismiss_notification
// (Storage) refuses a notification id that doesn't match the workspace
// named in the URL, so dismissing via the VIEWER's current workspace
// instead of the item's own would silently 404 for a merged-in row.
// A ping is dismissed from the Needs you card (needsYouCard.js), which calls this: the answer is
// { ok: true } or { ok: false, message } (the server's own refusal, in words), so the card can say why.
export async function dismissNotification(item) {
  // A reap item belongs to no workspace — the `all` path dismisses it.
  const workspace = item.kind === 'reap' ? 'all' : item.workspaceSlug;
  if (!workspace) return { ok: false, message: 'This notification belongs to no workspace, so it cannot be dismissed.' };
  try {
    await api.post(`/api/workspaces/${encodeURIComponent(workspace)}/notifications/${encodeURIComponent(item.id)}/dismiss`, {});
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) }; // the item just stays until the next successful poll/dismiss
  }
  cachedItems = cachedItems.filter((i) => !(i.kind === item.kind && i.id === item.id));
  tellItemSubscribers();
  updateBadge(TENANT_ID, computeUnreadCount());
  renderActive?.();
  return { ok: true };
}

let getState = () => ({});
// The feed is still the one global read; the scope
// narrows what the list and the badge show of it — All = the whole feed (the all-workspaces
// mode), a workspace or one of its repos = that workspace's items (a notification carries no
// repo). scopeChanged() below repaints them when the scope moves.
let getScope = () => storedScope();
let paintedScope = null; // scopeKey() of the scope the list and badge were last cut with
let cachedItems = [];
// The items of the one feed, for other consumers (attentionStore.js). Told after every
// poll and dismiss, and once at subscribe when a poll has already landed. No request of its own.
const itemSubscribers = new Set();
let itemsLanded = false;
function tellItemSubscribers() {
  for (const fn of [...itemSubscribers]) {
    try { fn(cachedItems); } catch { /* one consumer's bug must not starve the others */ }
  }
}
export function subscribeItems(fn) {
  if (typeof fn !== 'function') return () => {};
  itemSubscribers.add(fn);
  if (itemsLanded) { try { fn(cachedItems); } catch { /* see tellItemSubscribers() */ } }
  return () => { itemSubscribers.delete(fn); };
}
function scopedItems() {
  const scope = getScope();
  paintedScope = scopeKey(scope);
  return cachedItems.filter((i) => isNews(i) && inScopeWorkspace(scope, i.workspaceSlug));
}
// The scope moved (app.js route(), after the address's scope is adopted): repaint the list
// and the badge from the items held. Nothing arrives by this, so it never opens the section.
export function scopeChanged() {
  if (scopeKey(getScope()) === paintedScope) return;
  updateBadge(TENANT_ID, computeUnreadCount());
  renderActive?.();
}
let renderActive = null; // set while the tenant tab is mounted
let pollTimer = null;
let knownKeys = null; // item keys seen by the previous poll; null until the first poll lands
let reapPhases = null; // reap item id -> phase at the previous poll; null until the first poll lands

// "a new notification expands its section": an unread item
// whose key the previous poll did not have. The first poll only sets the
// baseline (opening the dashboard is not "something new arrived").
export function hasNewUnreadItem(previousKeys, items, seen) {
  if (!previousKeys) return false;
  return (items ?? []).some((item) => !previousKeys.has(itemKey(item)) && isUnread(item, seen));
}

function computeUnreadCount() {
  const seen = loadSeenMap();
  return scopedItems().filter((item) => isUnread(item, seen)).length;
}

// Always the global, visibility-filtered feed
// now (ApiRoutes.cpp resolves a non-admin's `all` to their own membership
// set), same "instance-level chrome, no workspace picked needed" call
// already made for orchestratorBar.js's own poll(). getState()
// is kept wired (via init()) for anything a future slice might need, same
// as orchestratorBar.js's node() still taking `state` for its own reasons
// — this poll loop just doesn't gate on it anymore.
async function poll() {
  try {
    // Same fresh:true reasoning as sessionStore.js's own
    // poll: this loop already governs its own staleness window (POLL_MS),
    // api.js's TTL cache underneath it would just be a second, uncoordinated
    // staleness clock on top.
    const res = await api.get('/api/workspaces/all/notifications', { fresh: true });
    cachedItems = res?.notifications ?? [];
  } catch {
    return; // transient failure -- next tick retries, same tolerance orchbar.js's own poll uses
  }
  itemsLanded = true;
  tellItemSubscribers();
  const arrived = hasNewUnreadItem(knownKeys, scopedItems(), loadSeenMap());
  knownKeys = new Set(cachedItems.map(itemKey));
  // A run's start and its end each pop one notice (never for the first poll's baseline).
  const reap = reapToasts(reapPhases, cachedItems);
  reapPhases = reap.phases;
  for (const t of reap.toasts) notify(t.message, { variant: t.variant, id: t.id, duration: 8000 });
  updateBadge(TENANT_ID, computeUnreadCount());
  if (arrived) autoExpand(TENANT_ID);
  renderActive?.();
}

// The small kind label next to a row's title (only a watch and a reap run are listed here).
function kindLabel(item) {
  if (item.kind === 'reap') return 'Reaping';
  return 'Watch fired';
}

function itemNode(item, seen) {
  const unread = isUnread(item, seen);
  const dismissable = item.kind === 'reap'; // A reap run is a stored row (a watch is derived: nothing to write)
  return el('li', {},
    el('button', {
      class: 'notification-row' + (unread ? ' notification-row-unread' : '')
        + (isSilentItem(item) ? ' notification-row-silent' : ''), // The compact line
      type: 'button',
      onclick: (ev) => {
        markSeen(item);
        updateBadge(TENANT_ID, computeUnreadCount());
        // A new dashboard tab (the view you were on stays), or today's in-place navigation
        // when "Open notifications in a new tab" is off.
        followNotification(ev, targetHash(item), item.title || kindLabel(item), { navigate: navigateHash });
      },
      // Middle-click on the row = a tab too (a button gets no click for it).
      onauxclick: (ev) => { if (ev.button === 1) { ev.preventDefault(); markSeen(item); updateBadge(TENANT_ID, computeUnreadCount()); followNotification(ev, targetHash(item), item.title || kindLabel(item), { navigate: navigateHash }); } },
    },
      el('span', { class: 'notification-kind' }, kindLabel(item)),
      // The feed now spans every visible
      // workspace by default, so each row needs its own "where's this
      // from" label; item.workspaceSlug is always present now (scoped or
      // all-mode alike, ApiRoutes.cpp), guarded here only for a stale
      // cached item from before this shipped.
      item.workspaceSlug ? el('span', { class: 'notification-workspace' }, item.workspaceSlug) : null,
      el('span', { class: 'notification-title' }, item.title || '(untitled)'),
      el('span', { class: 'notification-time muted' }, fmtAgo(item.createdAt))),
    // Only a real stored row (a reap run) can be dismissed — a watch is derived,
    // dismissing it here would have nothing to write to.
    dismissable ? el('button', {
      class: 'notification-dismiss',
      type: 'button',
      title: 'Dismiss',
      onclick: (e) => { e.stopPropagation(); void dismissNotification(item); },
    }, '×') : null);
}

function renderList(container) {
  const items = scopedItems();
  if (!items.length) {
    replace(container, el('div', { class: 'notification-empty' }, el('p', { class: 'muted' }, 'Nothing new.')));
    return;
  }
  const seen = loadSeenMap();
  replace(container, el('ul', { class: 'notification-list' }, items.map((item) => itemNode(item, seen))));
}

function notificationsTenantDef() {
  return {
    id: TENANT_ID,
    label: 'News', // The id stays `notifications`
    // Same fix as quickChatTenant.js's own Ask-AI tenant:
    // the rail already renders `icon` when present (incl. collapsed), this
    // tenant just never supplied one. A new dom.js glyph (`notifications`)
    // since nothing bell-shaped existed before.
    icon: icon('notifications'),
    mount(container) {
      renderActive = () => renderList(container);
      renderActive();
      return { unmount: () => { renderActive = null; } };
    },
  };
}

// Call AFTER quickChatTenant.init() — registerTenant()/updateBadge() are
// no-ops until that module's own railApi exists.
export function init(stateGetter, { scope = null } = {}) {
  getState = stateGetter;
  getScope = typeof scope === 'function' ? scope : () => storedScope();
  registerTenant(notificationsTenantDef());
  poll();
  if (pollTimer) clearInterval(pollTimer);
  pollTimer = setInterval(() => { if (!document.hidden) poll(); }, POLL_MS);
  document.addEventListener('visibilitychange', () => { if (!document.hidden) poll(); });
}
