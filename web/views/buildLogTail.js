// SPDX-License-Identifier: AGPL-3.0-or-later
// The log content of the bottom bar's "Build log"
// panel: the tail of ONE running build job, with a chip per running job.
//
// Like gateLines.js it takes a HOST ELEMENT and the jobs store and knows
// nothing of what holds it, and it imports no module that talks to the server:
// the job list is the store's (chips and "which job"), the log is the streamer's
// (streamLog = streamBuildJobLog, injectable; the page's ONE reader per job lives
// in buildJobLog.js, so the board's Watch or the session view's Live output on the
// same job make no second request loop).
//
// Which job: it follows the first running job (the one that holds the gate comes
// first) until the user picks a chip; a pick holds while that job runs. No
// running job: 'No job is running.' and no request. When the shown job ends its
// last text stays and the summary says its verdict, until another job runs.
//
// The stream (fromTail: true) runs ONLY while the panel is active (expanded) AND
// the document is visible; collapse, hide, a hidden document and unmount stop it,
// and becoming active/visible again starts it from the tail. Never two streams.

import { el, replace, reconcileChildren, fmtCaseProgress, fmtDuration } from '../dom.js';
import { gateTrain, jobView } from './boardGate.js';
import { streamBuildJobLog } from './buildJobLog.js';

export const NO_JOB_TEXT = 'No job is running.';

// host: the element the content is drawn into (its content is replaced).
// jobsStore: { subscribe(fn) -> unsubscribe } — fn({ jobs, loaded, error }).
// streamLog(jobId, pre, { fromTail, logPath }) -> { stop }
// opts: { doc, onChange } — doc for tests; onChange() when summary() changed.
// -> { unmount, setActive(on), summary() }
export function createBuildLogTail(host, jobsStore, streamLog = streamBuildJobLog, { doc, onChange } = {}) {
  const D = () => (doc !== undefined ? doc : globalThis.document);
  const state = { jobs: [] };
  let active = false;
  let unsubscribe = null;
  let boundDoc = null;
  let picked = null; // the chip the user chose (not stored)
  let shownId = null; // the job whose log the pre shows
  let ended = false; // the shown job is no longer running
  let stream = null;

  const chips = el('div', { class: 'build-log-chips', role: 'group', 'aria-label': 'Running jobs' });
  const empty = el('p', { class: 'muted small build-log-empty' }, NO_JOB_TEXT);
  const pre = el('pre', { class: 'build-job-tail' });
  const root = el('div', { class: 'build-log-tail' }, chips, empty, pre);
  replace(host, root);

  const jobById = (id) => state.jobs.find((j) => j?.jobId === id) ?? null;
  const running = () => {
    const t = gateTrain(state.jobs);
    return [...(t.slot ? [t.slot] : []), ...t.beside];
  };

  function changed() {
    try { onChange?.(); } catch { /* a listener's bug must not stop the feed */ }
  }

  // --- the stream -------------------------------------------------------------
  // A stream may run only while the panel is active and the document visible. An
  // ended job keeps the stream it has until the reader says `done` (the last
  // chunk still arrives), but none is started for it.
  function mayStream() { return active && !D()?.hidden && shownId != null; }

  function stopStream() {
    if (stream) { try { stream.stop(); } catch { /* already stopped */ } }
    stream = null;
  }

  function syncStream() {
    if (!mayStream()) { stopStream(); return; }
    if (stream || ended) return;
    pre.textContent = '';
    stream = streamLog(shownId, pre, { fromTail: true, logPath: jobById(shownId)?.logPath ?? '' });
  }

  // --- which job ----------------------------------------------------------------
  function chooseJob() {
    const list = running();
    if (picked && !list.some((j) => j.jobId === picked)) picked = null;
    const target = picked ?? list[0]?.jobId ?? null;
    if (target != null) {
      if (target !== shownId) {
        stopStream();
        shownId = target;
        pre.textContent = '';
      }
      ended = false;
    } else if (shownId != null && !ended) {
      ended = true; // the shown job ended: its last text stays
    }
  }

  function paintChips() {
    const list = running();
    reconcileChildren(chips, list, (j) => j.jobId, {
      create: (j) => {
        const b = el('button', { class: 'build-log-chip', type: 'button', 'data-job-id': j.jobId, 'aria-pressed': 'false' });
        b.addEventListener('click', () => pick(b.getAttribute('data-job-id')));
        paintChip(b, j);
        return b;
      },
      update: (b, j) => paintChip(b, j),
    });
    chips.hidden = list.length === 0;
    empty.hidden = shownId != null;
    pre.hidden = shownId == null;
  }

  function paintChip(b, job) {
    const v = jobView(job);
    const text = `${v.action} · ${v.worktree}`;
    if (b.textContent !== text) b.textContent = text;
    b.setAttribute('aria-pressed', job.jobId === shownId ? 'true' : 'false');
    b.title = `${job.jobId} — show this job's log`;
  }

  function pick(jobId) {
    picked = jobId;
    chooseJob();
    paintChips();
    syncStream();
    changed();
  }

  // --- data ----------------------------------------------------------------------
  function onJobs({ jobs, loaded }) {
    if (loaded) state.jobs = Array.isArray(jobs) ? jobs : [];
    if (!loaded && state.jobs.length === 0) { paintChips(); return; }
    chooseJob();
    paintChips();
    syncStream();
    changed();
  }

  function onVisibility() {
    syncStream();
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
    if (active) bindVisibility();
    else unbindVisibility();
    syncStream();
  }

  function unmount() {
    unsubscribe?.();
    unsubscribe = null;
    unbindVisibility();
    active = false;
    stopStream();
  }

  // 'jobId · action · progress' (or '… · running for 3m'); an ended job says its verdict.
  function summary() {
    if (shownId == null) return '';
    const job = jobById(shownId);
    if (!job) return `${shownId} · finished`;
    const v = jobView(job);
    if (ended || job.status !== 'running') return `${job.jobId} · ${v.action} · ${v.word}`;
    const progress = fmtCaseProgress(job);
    if (progress) return `${job.jobId} · ${v.action} · ${progress}`;
    const sec = v.elapsed ? v.elapsed : fmtDuration(0);
    return `${job.jobId} · ${v.action} · running for ${sec}`;
  }

  unsubscribe = jobsStore.subscribe(onJobs);

  return { unmount, setActive, summary };
}
