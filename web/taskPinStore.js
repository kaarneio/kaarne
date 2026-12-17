// SPDX-License-Identifier: AGPL-3.0-or-later
// The caller's pinned tasks, as one live feed for the rail.
//
// Contract: the three routes below.
//   GET    /api/me/pinned-tasks          -> { pins: [ { taskId, pinnedAt, task, plan, change, blockedBy } ] }
//   PUT    /api/me/pinned-tasks/:taskId  -> { taskId, pinnedAt }        (404 unknown/invisible; 409 pin_limit)
//   DELETE /api/me/pinned-tasks/:taskId  -> { taskId, pinned: false }
//
// Built like questionsStore.js (subscribe / one timer / one visibility handler / coalesced reads):
//
//   - a read every pollMs (PIN_POLL_MS = 30 s) while the document is visible AND at least one
//     subscriber exists, plus one catch-up read when the document becomes visible;
//   - no subscriber or a hidden document: no timer and no timer-driven request;
//   - the first subscriber starts it with one read; a later one is handed the snapshot at once;
//   - pin(task) / unpin(id): the row is drawn at once (optimistic overlay), the write goes out,
//     and on refusal the overlay is dropped (a rollback) with a notice. After a write that
//     settles while someone listens, one read follows, so the server's truth replaces the overlay;
//   - every row read's `task` is handed to merge(tasks[]) — the task store. A merge
//     function is injected; nothing here copies the task store's code;
//   - SIBLING STORES: the rail's panel, the Tasks board and a plan page each own a store, so a pin made in one is
//     handed to the others the moment it settles: each OTHER live store (one with a subscriber) reads once, at once, when a write
//     succeeds - at most one read per other store per write (a read already in flight takes the one follow-up it always takes),
//     no timer, no state shared but the membership of the group. A refused write changes nothing on the server, so nobody is told.
//   - a read answering 404 means an older daemon with no pin route: available = false, rows
//     empty, one read per poll at most (no retry); pin/unpin are refused without a request;
//   - a failed read keeps the last rows and tells nobody;
//   - ONE STORE PER TAB: the rail panel, a plan page and the Tasks board all read the same route, so
//     they take ONE store from tabPinStore() and subscribe to it - one timer, one GET per pollMs however many are mounted, and a
//     pin written through it reaches every subscriber at once. A view never creates its own store (a source-scan test pins it).
//     createTaskPinStore() stays for a test and for a second transport (its sibling group, above, is how such stores still agree).
//
// A subscriber receives { pins, loaded, available, notice }, told after every change.

import { api } from './api.js';

export const PIN_POLL_MS = 30000;

// The stores of one page that tell each other about a settled write. A store is a member while it has a subscriber. `reads` holds the
// reads of the group in flight ({ owner, done }): api.js hands one GET to every caller of the same path that is asking while it is
// in flight, so a read that began before a write must be over before a read that follows the write begins (see refresh()).
export function createPinGroup() { const group = new Set(); group.reads = new Set(); return group; }
const sharedGroup = createPinGroup();

const tabStores = new WeakMap(); // transport (the http object) -> its one store

// The store of this tab for a transport (default: the app's api). The first caller builds it - its `merge` (the task store's) and test
// seams are the ones kept; every later caller is handed the same store. A test with its own fake http gets its own store.
export function tabPinStore({ http = api, ...rest } = {}) {
  let store = tabStores.get(http);
  if (!store) { store = createTaskPinStore({ http, ...rest }); tabStores.set(http, store); }
  return store;
}

export function resetTabPinStore(http = api) { tabStores.delete(http); }

export function createTaskPinStore({ http, timers, doc, merge, pollMs = PIN_POLL_MS, group = sharedGroup } = {}) {
  const H = () => http ?? api;
  const T = () => timers ?? globalThis;
  const D = () => (doc !== undefined ? doc : globalThis.document);

  let rows = [];            // the server's pins, as the last successful read returned them
  let loaded = false;
  let available = true;
  let notice = null;
  let clock = 0;            // orders reads and settled writes
  let seq = 0;              // one per pin/unpin call
  const ops = new Map();    // taskId -> { op: 'pin'|'unpin', row, seq, settledAt }
  const subscribers = new Set();
  let interval = null;
  let busy = false;
  let again = false;
  let boundDoc = null;
  const listeners = new Set(); // fn(rows): told the server's pin list after every read that answered it
  const member = { read: () => refresh() }; // what the other stores of the group call after their own write settled

  const hidden = () => Boolean(D()?.hidden);

  function displayRows() {
    const out = [];
    for (const [id, o] of ops) {
      if (o.op === 'pin' && !rows.some((r) => r.taskId === id)) out.push({ ...o.row, pending: true });
    }
    for (const r of rows) {
      const o = ops.get(r.taskId);
      if (!o) { out.push(r); continue; }
      if (o.op === 'pin') out.push({ ...r, pending: true });
    }
    return out;
  }

  function snapshot() {
    return { pins: displayRows(), loaded, available, notice };
  }

  function notify() {
    const snap = snapshot();
    for (const fn of [...subscribers]) {
      try { fn(snap); } catch { /* one consumer's bug must not starve the others */ }
    }
  }

  function isPinned(id) {
    const o = ops.get(id);
    if (o) return o.op === 'pin';
    return rows.some((r) => r.taskId === id);
  }

  function handOverTasks(list) {
    if (typeof merge !== 'function') return;
    const tasks = list.map((r) => r.task).filter(Boolean);
    if (tasks.length === 0) return;
    try { merge(tasks); } catch { /* the task store's own failure is not the pin list's */ }
  }

  async function refresh({ force = false } = {}) {
    if (!force && (subscribers.size === 0 || hidden())) return;
    if (busy) { again = true; return; }
    busy = true;
    let changed = false;
    let mine = null;
    try {
      // Another store's read already in flight began before whatever this read follows (api.js would give this read that very answer):
      // let it end first. Nothing to wait for - the usual case - adds no turn.
      const earlier = [...(group.reads ?? [])].filter((r) => r.owner !== member);
      if (earlier.length > 0) await Promise.all(earlier.map((r) => r.done));
      const startedAt = ++clock;
      const asked = H().get('/api/me/pinned-tasks', { fresh: true });
      mine = { owner: member, done: Promise.resolve(asked).then(() => {}, () => {}) };
      group.reads?.add(mine);
      const body = await asked;
      if (Array.isArray(body?.pins)) {
        rows = body.pins;
        loaded = true;
        available = true;
        changed = true;
        // A write that settled before this read began is reflected in what the read returned.
        for (const [id, o] of ops) {
          if (o.settledAt && o.settledAt < startedAt) ops.delete(id);
        }
        for (const fn of [...listeners]) { try { fn(rows); } catch { /* a listener's bug is its own */ } }
        handOverTasks(rows);
      }
    } catch (e) {
      if (e?.status === 404) {
        available = false;
        rows = [];
        loaded = true;
        changed = true;
      }
      // any other failure keeps the last rows
    } finally {
      if (mine) group.reads?.delete(mine);
      busy = false;
    }
    if (changed && subscribers.size > 0) notify();
    if (again) { again = false; refresh({ force }); }
  }

  function syncTimer() {
    const want = subscribers.size > 0 && !hidden();
    if (want && !interval) interval = T().setInterval(() => refresh(), pollMs);
    if (!want && interval) { T().clearInterval(interval); interval = null; }
  }

  function onVisibility() {
    syncTimer();
    if (!hidden()) refresh();
  }

  function bindVisibility() {
    const d = D();
    if (boundDoc || !d?.addEventListener) return;
    d.addEventListener('visibilitychange', onVisibility);
    boundDoc = d;
  }

  function unbindVisibility() {
    if (!boundDoc) return;
    boundDoc.removeEventListener?.('visibilitychange', onVisibility);
    boundDoc = null;
  }

  // fn({ pins, loaded, available, notice }) -> unsubscribe. Subscribing the same function twice is one subscriber.
  function subscribe(fn) {
    if (typeof fn !== 'function') return () => {};
    if (subscribers.has(fn)) return () => unsubscribe(fn);
    const first = subscribers.size === 0;
    subscribers.add(fn);
    group.add(member);
    try { fn(snapshot()); } catch { /* see notify() */ }
    if (first) {
      bindVisibility();
      syncTimer();
      if (!busy) refresh();
    }
    return () => unsubscribe(fn);
  }

  function unsubscribe(fn) {
    if (!subscribers.delete(fn)) return;
    if (subscribers.size === 0) {
      group.delete(member);
      syncTimer();
      unbindVisibility();
      rows = [];
      loaded = false;
    }
  }

  // fn(pins[]) with the server's last pin list (at once when one was read) and after every later read -> stop. The list is the server's
  // truth, never the optimistic overlay (the rail's "settled" list).
  function onList(fn) {
    if (typeof fn !== 'function') return () => {};
    listeners.add(fn);
    if (loaded && available) { try { fn(rows); } catch { /* see refresh() */ } }
    return () => { listeners.delete(fn); };
  }

  function refusal(e, verb) {
    if (e?.status === 404) return 'That task no longer exists or is not visible to you. Your pins are unchanged.';
    if (e?.status === 409 || e?.code === 'pin_limit') return 'You can pin at most 200 tasks. Unpin one first. Your pins are unchanged.';
    return `Could not ${verb} the task. Your pins are unchanged.`;
  }

  // The server holds the new pin list: every other live store of the group reads it now (a hidden page reads when it is shown).
  function tellSiblings() {
    for (const other of [...group]) {
      if (other !== member) other.read();
    }
  }

  // Shared by pin() and unpin(): optimistic overlay, one write, rollback on refusal, one read after.
  async function write(id, op, row, send, verb) {
    const mine = ++seq;
    ops.set(id, { op, row, seq: mine, settledAt: 0 });
    notice = null;
    notify();
    let result;
    try {
      await send();
      const o = ops.get(id);
      if (o && o.seq === mine) o.settledAt = ++clock;
      result = { ok: true };
      tellSiblings();
    } catch (e) {
      const o = ops.get(id);
      if (o && o.seq === mine) {
        ops.delete(id);
        notice = refusal(e, verb);
      }
      result = { ok: false, error: e };
    }
    notify();
    if (subscribers.size > 0) await refresh({ force: true });
    return result;
  }

  // Pins a task (any object with task_id, or taskId). Resolves { ok, error?, reason? }.
  function pin(task) {
    const id = task?.task_id ?? task?.taskId ?? task?.id;
    if (!id) return Promise.resolve({ ok: false, reason: 'no-id' });
    if (!available) {
      notice = 'Pinned tasks are not available on this server yet. Your pins are unchanged.';
      notify();
      return Promise.resolve({ ok: false, reason: 'unavailable' });
    }
    const o = ops.get(id);
    if (!o && isPinned(id)) return Promise.resolve({ ok: true, reason: 'already-pinned' });
    const row = { taskId: id, pinnedAt: null, task, plan: null, change: null, blockedBy: [] };
    return write(id, 'pin', row, () => H().put(`/api/me/pinned-tasks/${encodeURIComponent(id)}`), 'pin');
  }

  // Unpins a task by id. Resolves { ok, error?, reason? }.
  function unpin(id) {
    if (!id) return Promise.resolve({ ok: false, reason: 'no-id' });
    if (!available) {
      notice = 'Pinned tasks are not available on this server yet. Your pins are unchanged.';
      notify();
      return Promise.resolve({ ok: false, reason: 'unavailable' });
    }
    const o = ops.get(id);
    if (!o && !isPinned(id)) return Promise.resolve({ ok: true, reason: 'not-pinned' });
    return write(id, 'unpin', null, () => H().del(`/api/me/pinned-tasks/${encodeURIComponent(id)}`), 'unpin');
  }

  return {
    subscribe,
    pin,
    unpin,
    isPinned,
    refresh,
    snapshot,
    onList,
    _subscriberCount: () => subscribers.size,
    _isMember: () => group.has(member),
    _hasTimer: () => interval != null,
  };
}
