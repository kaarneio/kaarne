// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE live-log streamer both dashboard build panels use (the session view's
// "Live output" and the board's "Build jobs" card). Polls
// GET /api/build-jobs/:id/log?since=<byte> (ApiRoutes.cpp): each response is
// at most 64 KiB, never splits a UTF-8 character, and says `next` (the next
// `since`), `size` (the log's size right now) and `done` (the job is terminal
// and everything was delivered). When `next < size` more output is already
// waiting, so this re-polls at once (bounded by LOG_MAX_CATCHUP per tick)
// instead of falling a 2 s tick behind a fast-printing test run.
//
// Option { fromTail:true } is for a panel that is
// re-opened on a log that kept growing while nobody watched. After the FIRST
// response, when more than 512 KiB are still waiting (size - next), `since`
// jumps to size - 64 KiB and a one-line "earlier output skipped" marker (with
// `logPath`, the job row's log file, when given) heads the text — instead of
// replaying the log from byte 0 at 8 x 64 KiB per 2 s tick. Off by default:
// the board's "Build jobs" card never skips.
//
// Lifecycle: returns { stop }. It also stops by itself once the job is
// `done`, or once `pre` has been detached from the document (a card
// re-render or a navigation replaced it), so a caller that forgets to call
// stop() leaks at most one more tick, never a forever-interval.
//
// ONE READER PER JOB. A job's log is a
// feed with one owner, this file, and the views are its consumers (one place
// polls, multiple consumers). The
// board's Watch, the session view's Live output and the bar's Build log all
// call streamBuildJobLog(jobId, pre, …) exactly as before; inside, there is one
// reader per jobId for the page. The reader owns the position, the text, the
// marker, the timer and the one request; each call adds a SINK (its `pre` and
// its onUpdate). A sink that joins a running reader is painted at once with what
// the reader holds and then gets every update; stop() removes that sink only;
// the reader ends with its last sink or when the job is done; a sink whose `pre`
// left the document is dropped (the rule above, now per sink). `fromTail` is
// decided by the sink that starts the reader; a sink that joins later takes the
// text as it is. The reader's catch-up (LOG_MAX_CATCHUP) is one reader catching
// up, never one per sink, and its timer is its own: it is not tied to the jobs
// store's 5 s.
import { api } from '../api.js';
import { viewLink } from '../ui/viewerLink.js'; // The "full log at" marker links into the content viewer

const LOG_POLL_MS = 2000;
// Keep the newest text only: a full doctest `-d` run is tens of MB, and this
// is a live view, not the log file (whose path the job row carries).
const LOG_MAX_CHARS = 100000;
const LOG_MAX_CATCHUP = 8;
// fromTail: skip ahead only when more than this much is waiting, and then
// resume this far from the end.
export const LOG_TAIL_SKIP_THRESHOLD = 512 * 1024;
export const LOG_TAIL_KEEP_BYTES = 64 * 1024;

export function skippedMarker(logPath) {
  return logPath ? `… earlier output skipped — full log at ${logPath}\n` : '… earlier output skipped\n';
}

// One reader per (http, jobId): the registry is keyed by the http object so a
// test with its own stand-in never meets the page's readers.
const registries = new WeakMap();

function registryFor(http) {
  let reg = registries.get(http);
  if (!reg) {
    reg = new Map();
    registries.set(http, reg);
  }
  return reg;
}

function paintSink(sink, content, marker = '', logPath = '') {
  const { pre } = sink;
  const pinnedToBottom = pre.scrollTop + pre.clientHeight >= pre.scrollHeight - 8;
  // The "full log at <path>" marker carries a View link into the content viewer. A pre that cannot hold
  // child nodes (a test's stand-in) gets the text alone, byte for byte as before.
  // One link node per sink for its whole life: a repaint every poll tick must not swallow a click that is in flight.
  if (sink.markerNode === undefined && marker && typeof pre.replaceChildren === 'function') sink.markerNode = logPath ? viewLink(logPath, logPath, { className: 'mono', title: 'View the full log' }) : null;
  const link = marker ? (sink.markerNode ?? null) : null;
  const at = link ? marker.indexOf(link.textContent) : -1;
  if (link && at >= 0 && typeof pre.replaceChildren === 'function') {
    pre.replaceChildren(marker.slice(0, at), link, marker.slice(at + link.textContent.length) + content.slice(marker.length));
  } else {
    pre.textContent = content;
  }
  if (pinnedToBottom) pre.scrollTop = pre.scrollHeight;
}

function createReader({ jobId, http, timers, fromTail, logPath, registry }) {
  const state = { since: 0, text: '', timer: null, busy: false, ticks: 0, tailChecked: !fromTail, marker: '' };
  const sinks = new Set();
  let ended = false;

  function end() {
    if (ended) return;
    ended = true;
    if (state.timer != null) timers.clearInterval(state.timer);
    state.timer = null;
    if (registry.get(jobId) === reader) registry.delete(jobId);
    sinks.clear();
  }

  function removeSink(sink) {
    sinks.delete(sink);
    if (sinks.size === 0) end();
  }

  function addSink(sink) {
    sinks.add(sink);
    // Joining a reader that already holds text: painted at once.
    if (state.marker || state.text) paintSink(sink, state.marker + state.text, state.marker, logPath);
  }

  function paintAll() {
    for (const sink of [...sinks]) paintSink(sink, state.marker + state.text, state.marker, logPath);
  }

  function update(resp) {
    for (const sink of [...sinks]) sink.onUpdate?.(resp);
  }

  // A sink whose pre left the document (a card re-render or a navigation
  // replaced it) is dropped — from its second tick on, so a pre that is attached
  // a moment after the call is not lost.
  function dropDetached() {
    for (const sink of [...sinks]) {
      if (sink.checked && !sink.pre.isConnected) sinks.delete(sink);
      sink.checked = true;
    }
  }

  async function tick() {
    if (ended || state.busy) return;
    state.ticks += 1;
    dropDetached();
    if (sinks.size === 0) { end(); return; }
    state.busy = true;
    try {
      for (let i = 0; i < LOG_MAX_CATCHUP && !ended; i += 1) {
        let resp;
        try {
          // fresh: the same `since` can legitimately return new bytes a
          // moment later — a cached copy would hide them.
          resp = await http.get(`/api/build-jobs/${encodeURIComponent(jobId)}/log?since=${state.since}`, { fresh: true });
        } catch {
          return; // best-effort — the next tick tries again
        }
        if (ended) return; // every sink stopped while the request was out
        if (!state.tailChecked) {
          state.tailChecked = true;
          if (typeof resp.size === 'number' && typeof resp.next === 'number'
              && resp.size - resp.next > LOG_TAIL_SKIP_THRESHOLD) {
            // Drop this head chunk, resume near the end.
            state.since = resp.size - LOG_TAIL_KEEP_BYTES;
            state.marker = skippedMarker(logPath);
            paintAll();
            update(resp);
            continue;
          }
        }
        if (resp.text) {
          state.text += resp.text;
          if (state.text.length > LOG_MAX_CHARS) {
            state.text = state.text.slice(state.text.length - LOG_MAX_CHARS);
          }
          paintAll();
        }
        if (typeof resp.next === 'number') state.since = resp.next;
        update(resp);
        if (resp.done) {
          end();
          return;
        }
        if (!(typeof resp.next === 'number' && typeof resp.size === 'number' && resp.next < resp.size)) return;
      }
    } finally {
      state.busy = false;
    }
  }

  const reader = {
    addSink,
    removeSink,
    start() {
      tick();
      if (!ended) state.timer = timers.setInterval(tick, LOG_POLL_MS);
    },
    // Test seam.
    _sinks: () => sinks.size,
  };
  return reader;
}

// opts: { onUpdate, fromTail, logPath } as before; { http, timers } are for
// tests (defaults: api, globalThis).
export function streamBuildJobLog(jobId, pre, { onUpdate, fromTail = false, logPath = '', http = api, timers = globalThis } = {}) {
  const registry = registryFor(http);
  const sink = { pre, onUpdate, checked: false };
  let reader = registry.get(jobId);
  const starts = !reader;
  if (!reader) {
    reader = createReader({ jobId, http, timers, fromTail, logPath, registry });
    registry.set(jobId, reader);
  }
  reader.addSink(sink);
  if (starts) reader.start();
  let stopped = false;
  return {
    stop() {
      if (stopped) return;
      stopped = true;
      reader.removeSink(sink);
    },
  };
}
