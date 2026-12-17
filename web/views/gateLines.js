// SPDX-License-Identifier: AGPL-3.0-or-later
// The gate content of the bottom bar's "Gate &
// build jobs" panel: the jobs of the machine-wide test gate as plain lines.
//
// It takes a HOST ELEMENT and the jobs store and knows nothing of what holds it
// (the hand-over to the left rail later is "mount this in a card
// there"), so it imports neither a bar nor a layout and writes no class name of
// a bar. Two groups from gateTrain(jobs): 'Running & queued' (the slot, the
// queue, the jobs beside the gate) and 'Last finished' (the recent ones,
// RECENT_LIMIT). Each job is the board's jobLine(job, { who }) with NO actions:
// no Watch and no Cancel here — an action that stops a job stays on the board,
// as Delete and Resume do.
//
// One feed, one owner: the job list belongs to ../buildJobsStore.js. This module
// subscribes to it and sends no request for the list itself (the polling rule:
// "1 place that polls, multiple consumers"); a test reads this file
// as text to see that it imports no module that talks to the server.
//
// Patched in place, keyed by jobId: a poll that changes nothing touches no node,
// a changed job rewrites that line only, and the scroll position inside the
// panel stays. After a failed refresh the last list stays, with the board's note.
//
// LOOKED AT: while the panel is active (expanded) AND the document is visible,
// the newest failed finish is stamped under the board's own key and rule
// (GATE_SEEN_KEY, the `seen` pref), so a badge here and the board's badge never
// disagree. Nothing is stamped while it is not active.

import { el, replace, reconcileChildren } from '../dom.js';
import { gateTrain, gateSummary, gateWho, jobLine, jobView, RECENT_LIMIT } from './boardGate.js';
import { buildBadge, latestFailedStamp } from './sessionActivity.js';

export const GATE_LINES_NOTE = 'Could not refresh the build jobs — showing the last list.';
export const GATE_LINES_EMPTY_LIVE = 'Nothing running or queued.';
export const GATE_LINES_EMPTY_DONE = 'No finished jobs yet.';

const stampMs = (s) => (s == null || s === '' ? NaN : Date.parse(s));

// host: the element the lines are drawn into (its content is replaced).
// jobsStore: { subscribe(fn) -> unsubscribe } — fn({ jobs, loaded, error }).
// getRows(): the session rows the "who" labels read.
// seen: { get(), set(v) } — the board's seen stamp (GATE_SEEN_KEY).
// opts: { doc, onChange } — doc for tests; onChange() after every repaint, so a
//   header that shows summary() / badge() can follow.
// -> { unmount, setActive(on), summary(), badge(), repaint() }
export function createGateLines(host, jobsStore, getRows = () => [], seen = { get: () => null, set: () => {} }, { doc, onChange } = {}) {
  const D = () => (doc !== undefined ? doc : globalThis.document);
  const state = { jobs: [], loaded: false, error: false };
  let active = false;
  let unsubscribe = null;
  let boundDoc = null;

  const note = el('p', { class: 'muted small gate-note' });
  note.hidden = true;
  const liveHost = el('div', { class: 'gate-lines-live' });
  const liveEmpty = el('p', { class: 'muted small' }, GATE_LINES_EMPTY_LIVE);
  const doneHost = el('div', { class: 'gate-lines-done' });
  const doneEmpty = el('p', { class: 'muted small' }, GATE_LINES_EMPTY_DONE);
  const liveSection = el('section', { class: 'gate-lines-group' }, el('h3', {}, 'Running & queued'), liveEmpty, liveHost);
  const doneSection = el('section', { class: 'gate-lines-group' }, el('h3', {}, 'Last finished'), doneEmpty, doneHost);
  const root = el('div', { class: 'gate-panel gate-lines-panel' }, note, el('div', { class: 'gate-lines' }, liveSection, doneSection));
  replace(host, root);

  // A line is rewritten only when what it prints changed.
  function keyed(container, jobs, rows) {
    const items = jobs.map((job) => ({ job, who: gateWho(job, rows) }));
    reconcileChildren(container, items, (it) => it.job.jobId, {
      create: (it) => {
        const n = el('div', { class: 'gate-line' });
        paintLine(n, it);
        return n;
      },
      update: (n, it) => paintLine(n, it),
    });
  }

  function paintLine(n, { job, who }) {
    const sig = JSON.stringify(jobView(job, { who }));
    if (n.dataset.sig === sig) return;
    n.dataset.sig = sig;
    const fresh = jobLine(job, { who });
    n.setAttribute('data-status', job.status);
    replace(n, ...[...fresh.childNodes]);
  }

  function paint() {
    const train = gateTrain(state.jobs);
    const rows = getRows() ?? [];
    const live = [...(train.slot ? [train.slot] : []), ...train.beside, ...train.queue.map((q) => q.job)];
    keyed(liveHost, live, rows);
    liveEmpty.hidden = live.length > 0;
    keyed(doneHost, train.recent.slice(0, RECENT_LIMIT), rows);
    doneEmpty.hidden = train.recent.length > 0;
    note.hidden = !state.error;
    note.textContent = state.error ? GATE_LINES_NOTE : '';
  }

  function stampSeen() {
    if (!active || !state.loaded || D()?.hidden) return;
    const latest = latestFailedStamp(state.jobs);
    if (!latest) return;
    const stored = seen.get();
    if (!stored || !(stampMs(stored) >= stampMs(latest))) seen.set(latest);
  }

  function changed() {
    try { onChange?.(); } catch { /* a listener's bug must not stop the feed */ }
  }

  function onJobs({ jobs, loaded, error }) {
    if (loaded) {
      state.jobs = Array.isArray(jobs) ? jobs : [];
      state.loaded = true;
    }
    state.error = Boolean(error) && state.loaded;
    paint();
    stampSeen();
    changed();
  }

  function onVisibility() {
    if (!D()?.hidden) { stampSeen(); changed(); }
  }

  function bindVisibility() {
    const d = D();
    if (boundDoc || !d?.addEventListener) return;
    d.addEventListener('visibilitychange', onVisibility);
    boundDoc = d;
  }

  function unbindVisibility() {
    boundDoc?.removeEventListener?.('visibilitychange', onVisibility);
    boundDoc = null;
  }

  function setActive(on) {
    const next = Boolean(on);
    if (next === active) return;
    active = next;
    if (active) {
      bindVisibility();
      stampSeen();
      changed();
    } else {
      unbindVisibility();
    }
  }

  function unmount() {
    unsubscribe?.();
    unsubscribe = null;
    unbindVisibility();
    active = false;
  }

  unsubscribe = jobsStore.subscribe(onJobs);

  return {
    unmount,
    setActive,
    summary: () => (state.loaded ? gateSummary(state.jobs) : ''),
    badge: () => (state.loaded ? buildBadge(state.jobs, seen.get()) : null),
    // The session rows the "who" labels read changed: repaint from the list held.
    repaint: () => { if (state.loaded) paint(); },
  };
}
