// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE shared store of task rows.
//
// Before this module the Tasks board (views/workTasks.js) read every task once
// when it opened and again only after its own writes, and the plan page
// (views/workPlanDetail.js) did the same. Nothing told one of them that the
// other had changed a task. Sessions already have a shared store
// (sessionStore.js); this is the task counterpart, deliberately smaller:
//
//   - rows are kept by task id (`row.id`); a row without an id is ignored;
//   - merge(rows) keeps, per id, the row with the NEWER `updated_at`. An older
//     row is dropped; an EQUAL one is dropped too and tells nobody (the store
//     already holds that version);
//   - changed(row) is merge() for the single row a PATCH returned (the server
//     answers a task write with the row: src/kaarne/Mcp/ApiRoutes.cpp);
//   - subscribe(fn) calls fn(changedIds) — only the ids that actually changed
//     in that call, never the whole table — and returns an unsubscribe();
//   - one subscriber that throws does not starve the others: each call is
//     isolated, and its error goes to onError (console.error by default).
//
// No request of its own and no timer: a store only ever learns of a row when a
// consumer hands it one. Nothing here imports api.js or any view.
//
// Timestamps: `updated_at` is compared as a point in time (Date.parse), so two
// ISO strings with different UTC offsets compare correctly; a value that does
// not parse is compared as text. A row with no `updated_at` is older than any
// row that has one, and equal to another row with none.
//
// Use the module functions (one shared store for the page) or
// createTaskStore() for an isolated instance (tests).

export function createTaskStore({ onError = (err) => console.error(err) } = {}) {
  const rows = new Map(); // id -> row
  const subscribers = new Set(); // fn, one entry per fn

  function stamp(row) {
    const v = row.updated_at;
    if (v === undefined || v === null || v === '') return null;
    if (typeof v === 'number') return v;
    const ms = Date.parse(v);
    return Number.isFinite(ms) ? ms : String(v);
  }

  // > 0 when a is newer than b. Null (no stamp) is older than any stamp.
  function compareStamps(a, b) {
    if (a === null && b === null) return 0;
    if (a === null) return -1;
    if (b === null) return 1;
    if (typeof a === typeof b) return a < b ? -1 : a > b ? 1 : 0;
    const sa = String(a);
    const sb = String(b);
    return sa < sb ? -1 : sa > sb ? 1 : 0;
  }

  function notify(changedIds) {
    if (changedIds.length === 0) return;
    // Iterate a copy: a subscriber may unsubscribe (or subscribe) while we run.
    for (const fn of [...subscribers]) {
      if (!subscribers.has(fn)) continue; // removed by an earlier subscriber in this round
      try {
        fn(changedIds.slice());
      } catch (err) {
        try {
          onError(err);
        } catch {
          // a throwing error sink must not stop the other subscribers either
        }
      }
    }
  }

  function merge(list) {
    const changedIds = [];
    for (const row of Array.isArray(list) ? list : [list]) {
      if (!row || typeof row !== 'object' || row.id === undefined || row.id === null) continue;
      const id = String(row.id);
      const prev = rows.get(id);
      if (prev && compareStamps(stamp(row), stamp(prev)) <= 0) continue; // older or equal: dropped, silent
      rows.set(id, row);
      if (!changedIds.includes(id)) changedIds.push(id);
    }
    notify(changedIds);
    return changedIds;
  }

  function changed(row) {
    return merge([row]);
  }

  function get(id) {
    return rows.get(String(id));
  }

  function subscribe(fn) {
    if (typeof fn !== 'function') throw new TypeError('subscribe(fn): fn must be a function');
    subscribers.add(fn);
    return function unsubscribe() {
      subscribers.delete(fn);
    };
  }

  return { merge, changed, get, subscribe };
}

// The page's one shared store, and its functions bound to it.
const shared = createTaskStore();

export const merge = shared.merge;
export const changed = shared.changed;
export const get = shared.get;
export const subscribe = shared.subscribe;
