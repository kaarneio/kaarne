// SPDX-License-Identifier: AGPL-3.0-or-later
// The top-bar chip "N jobs": how many long jobs are not over, a link to #/jobs.
//
// Built like healthBanner.js: node() returns the same persistent element on every shell repaint and subscribes to the one
// shared feed (jobsStore.js) on first use; it never fetches. Hidden while nothing is running or waiting. It is drawn in
// the content bar's account cluster, left of the Theme button, as the build chip of the orchestrator bar is drawn in its
// line (buildJobsStore.js stays the build jobs' own feed — this chip does not count them).
//
// describeJobsChip() is pure: { count, running, waiting, text, title, attention }.

import { el } from './dom.js';
import { jobsStore, activeJobs, needsYou } from './jobsStore.js';

export function describeJobsChip(jobs) {
  const active = activeJobs(jobs);
  const running = active.filter((j) => j.status === 'running').length;
  const waiting = active.filter(needsYou).length;
  const count = active.length;
  const parts = [];
  if (running) parts.push(`${running} running`);
  if (waiting) parts.push(`${waiting} waiting for you`);
  return {
    count, running, waiting,
    text: `${count} ${count === 1 ? 'job' : 'jobs'}`,
    title: count ? `${parts.join(', ') || 'in progress'} — open the Jobs page` : 'No job is running or waiting',
    attention: waiting > 0,
  };
}

// createJobsChip({ store }) — for tests; the app uses the shared `jobsChip`.
export function createJobsChip({ store = jobsStore } = {}) {
  let built = null;
  let unsub = null;
  let last = describeJobsChip([]);

  function build() {
    const root = el('a', { class: 'jobs-chip', href: '#/jobs', 'data-attention': 'false' });
    root.hidden = true;
    built = root;
  }

  function paint(snap) {
    if (!built) build();
    last = describeJobsChip(snap?.jobs ?? []);
    built.hidden = last.count === 0;
    built.textContent = last.text;
    built.setAttribute('title', last.title);
    built.setAttribute('aria-label', `${last.text}. ${last.title}`);
    built.setAttribute('data-attention', String(last.attention));
    built.setAttribute('data-count', String(last.count));
  }

  function node() {
    if (!built) { build(); paint(null); }
    if (!unsub) unsub = store.subscribe(paint);
    return built;
  }

  function destroy() {
    unsub?.();
    unsub = null;
  }

  return { node, destroy, paint, current: () => last };
}

export const jobsChip = createJobsChip();
