// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/net.js — the phone page's connection layer: one poll loop,
// the connection states, the retry schedule and the wording of the errors a phone can meet.
//
// Everything here is plain data in, plain data out: the clock, the timers and
// the visibility test are parameters, so web/m/net.test.mjs drives the loop
// with fake timers. Nothing here touches the DOM and nothing imports a view.
//
// Syntax and APIs: nothing newer than web/api.js already uses
// (the page must also run on the Sailfish browser).

import { ApiError, friendlyMessage, MOCK, getToken, mockEventStream } from '../api.js';

export const POLL_MS = 15000; // the desktop rail's cadence (inboxTenant.js)
export const FAST_POLL_MS = 5000; // Inbox / Questions tab on screen and the link fresh
export const LATE_MS = 45000; // a last good answer older than this is "late"
export const RETRY_MS = [2000, 5000, 15000, 30000]; // then 30 s for ever
export const STREAM_STALL_MS = 60000; // no byte for this long (the ping is every 25 s): the stream is dead, reconnect
export const STREAM_BUSY_MS = 30000; // 503 stream_busy without a usable Retry-After
export const STREAM_KINDS = ['inbox', 'feed', 'question', 'channel']; // The event names the page acts on

export const REVOKED_MESSAGE = 'This device was revoked or its pairing expired.';

// What went wrong, in the six words the shell cares about.
//   unauthorized  401: the device token is gone — back to pairing
//   network       no answer (offline, DNS, timeout) or a 5xx: retry on the schedule
//   rate          429: the server is up but wants us to slow down — retry on the schedule
//   scope         403 device_scope: the phone may not use that route
//   forbidden     any other 403: the member may not do that (e.g. needs an admin)
//   other         anything else (404, 400, ...): the server answered, the request was wrong
export function classify(err) {
  if (!(err instanceof ApiError)) return 'network';
  if (err.status === 401) return 'unauthorized';
  if (err.status === 429) return 'rate';
  if (err.status === 403) return err.code === 'device_scope' ? 'scope' : 'forbidden';
  if (err.status === 0 || err.status >= 500) return 'network';
  return 'other';
}

// The line a person reads. Server-authored messages stay for the 'other' kind
// (api.js's curated-error rule); the four phone-specific ones are fixed text.
export function messageFor(err) {
  switch (classify(err)) {
    case 'unauthorized': return REVOKED_MESSAGE;
    case 'scope': return 'Not available on the phone.';
    case 'forbidden': return 'This needs an admin account.';
    case 'rate': return 'Too many requests — wait a moment.';
    case 'network': return 'No connection — check your network and try again.';
    default: return friendlyMessage(err);
  }
}

const SEVERITY = ['unauthorized', 'network', 'rate', 'scope', 'forbidden', 'other'];

// Several requests ran in one tick; the loop reacts to the worst failure only.
export function worstError(errors) {
  let worst = null;
  for (const e of errors) {
    if (e == null) continue;
    if (worst == null || SEVERITY.indexOf(classify(e)) < SEVERITY.indexOf(classify(worst))) worst = e;
  }
  return worst;
}

// fresh | late | offline. `offline` is only ever set by a failed call that
// never reached the server; `late` is "no good answer for 45 s" (or none yet).
export function connectionState({ lastOkAt, offline, now }) {
  if (offline) return 'offline';
  if (lastOkAt == null) return 'late';
  return now - lastOkAt > LATE_MS ? 'late' : 'fresh';
}

export function retryDelay(failures) {
  return RETRY_MS[Math.min(Math.max(failures, 1), RETRY_MS.length) - 1];
}

// The cadence for the next poll: 5 s while the Inbox or Questions tab is the
// one on screen and the last answer was fresh, 15 s everywhere else. Failures
// use the retry schedule instead (createPoller), never this.
export function pollInterval({ tab, state } = {}) {
  return state === 'fresh' && (tab === 'inbox' || tab === 'questions') ? FAST_POLL_MS : POLL_MS;
}

// Run a redraw so the person keeps their place: the scroll position of the page
// and the focused field (a half-typed reply). The shell provides ctx.preserve;
// a bare ctx (a unit test) just runs the redraw.
export function keepPlace(ctx, fn) {
  if (ctx && typeof ctx.preserve === 'function') ctx.preserve(fn);
  else fn();
}

export function isHiddenDocument(doc) {
  return doc.hidden === true || doc.visibilityState === 'hidden';
}

// createPoller({tick, ...}) — one timer, one request at a time.
//   tick()        async; throws on failure (an ApiError or a network TypeError)
//   onChange(s)   called with snapshot() after every settled poll
//   onError(err)  a reachable-server failure the person should hear about
//                 (rate, scope, forbidden, other); never called for 'network'
//   onFatal(err)  401 — the loop has stopped itself
//   getInterval(snap)  ms to the next poll after a good one (default intervalMs);
//                 reschedule() re-asks it, e.g. after a tab change
//   tick(scope)   scope is undefined for a full poll; the stream passes the Set of event
//                 kinds that changed (request(scope)), and the shell polls only those modules
// setParked(true) (the event stream is live) cancels the poll timer and keeps it off; a retry
// back-off after a failed tick still runs. setParked(false) polls at once and resumes the cadence.
// While the document is hidden nothing is polled and no timer is pending; the
// first visibilitychange / focus / online that finds it visible polls at once.
export function createPoller({
  tick,
  onChange = () => {},
  onError = () => {},
  onFatal = () => {},
  doc = document,
  win = window,
  now = () => Date.now(),
  setTimer = (fn, ms) => setTimeout(fn, ms),
  clearTimer = (t) => clearTimeout(t),
  intervalMs = POLL_MS,
  getInterval = null,
} = {}) {
  let timer = null;
  let stopped = true;
  let inFlight = false;
  let failures = 0;
  let offline = false;
  let throttled = false;
  let lastOkAt = null;
  let lastDurationMs = null;
  let parked = false;
  let queued = null; // {all, kinds} — event-driven refreshes that arrived while a tick was in flight

  function currentInterval(state) {
    return getInterval ? getInterval({ state }) : intervalMs;
  }

  function snapshot() {
    const state = connectionState({ lastOkAt, offline, now: now() });
    return {
      state,
      lastOkAt, lastDurationMs, failures, throttled, inFlight, parked,
      intervalMs: currentInterval(state),
    };
  }

  function cancelTimer() {
    if (timer != null) { clearTimer(timer); timer = null; }
  }

  function schedule(ms) {
    cancelTimer();
    timer = setTimer(onTimer, ms);
  }

  function onTimer() {
    timer = null;
    if (stopped || isHiddenDocument(doc)) return; // resumes on visibilitychange
    refresh();
  }

  function queue(scope) {
    if (!queued) queued = { all: false, kinds: new Set() };
    if (scope === undefined) queued.all = true;
    else for (const k of scope) queued.kinds.add(k);
  }

  async function refresh(scope) {
    if (stopped || inFlight) return;
    cancelTimer();
    inFlight = true;
    const started = now();
    let next = null; // null = the normal cadence, worked out after the answer
    let report = null;
    let fatal = null;
    try {
      await tick(scope);
      lastOkAt = now();
      failures = 0;
      offline = false;
      throttled = false;
    } catch (err) {
      const kind = classify(err);
      if (kind === 'unauthorized') {
        fatal = err;
      } else if (kind === 'network' || kind === 'rate') {
        failures += 1;
        next = retryDelay(failures);
        offline = kind === 'network';
        throttled = kind === 'rate';
        if (kind === 'rate') report = err;
      } else {
        // The server answered; the request was refused or wrong. The link is fine.
        lastOkAt = now();
        failures = 0;
        offline = false;
        throttled = false;
        report = err;
      }
    }
    lastDurationMs = now() - started;
    inFlight = false;
    if (fatal) {
      stopped = true;
      cancelTimer();
      detach();
      onChange(snapshot());
      onFatal(fatal);
      return;
    }
    onChange(snapshot());
    if (report) onError(report);
    if (stopped) return;
    if (queued && next == null && !isHiddenDocument(doc)) { // the stream said more changed while this tick ran (after a failure the retry is a full tick)
      const q = queued;
      queued = null;
      refresh(q.all ? undefined : q.kinds);
      return;
    }
    queued = null;
    if (!isHiddenDocument(doc) && (next != null || !parked)) schedule(next ?? currentInterval(snapshot().state));
  }

  function onVisibility() {
    if (stopped) return;
    if (isHiddenDocument(doc)) cancelTimer();
    else refresh();
  }
  function onFocus() { if (!stopped && !isHiddenDocument(doc)) refresh(); }
  function onOnline() {
    if (stopped) return;
    failures = 0; // the network just came back: skip the back-off
    if (!isHiddenDocument(doc)) refresh();
  }

  let attached = false;
  function attach() {
    if (attached) return;
    attached = true;
    doc.addEventListener('visibilitychange', onVisibility);
    win.addEventListener('focus', onFocus);
    win.addEventListener('online', onOnline);
  }
  function detach() {
    if (!attached) return;
    attached = false;
    doc.removeEventListener('visibilitychange', onVisibility);
    win.removeEventListener('focus', onFocus);
    win.removeEventListener('online', onOnline);
  }

  return {
    start() {
      if (!stopped) return;
      stopped = false;
      attach();
      if (!isHiddenDocument(doc)) refresh();
    },
    stop() {
      stopped = true;
      cancelTimer();
      detach();
    },
    refresh,
    // An event from the stream: refresh now, or right after the tick in flight (never dropped).
    // scope undefined = everything; a Set = those event kinds.
    request(scope) {
      if (stopped) return;
      if (inFlight) queue(scope);
      else refresh(scope);
    },
    setParked(value) {
      const was = parked;
      parked = Boolean(value);
      if (stopped || parked === was) return;
      if (parked) cancelTimer();
      else if (!isHiddenDocument(doc)) refresh(); // the stream is gone: poll now, then on the cadence
    },
    snapshot,
    // The cadence changed (another tab): re-time a pending good-news timer. A
    // timer waiting out a retry back-off, or no timer at all, is left alone.
    reschedule() {
      if (stopped || inFlight || parked || timer == null || failures > 0 || isHiddenDocument(doc)) return;
      schedule(currentInterval(snapshot().state));
    },
  };
}

// ---------------------------------------------------------------------------
// The event stream
// ---------------------------------------------------------------------------
//
// GET /api/events?since=<cursor> is a text/event-stream of change SIGNALS (ids and kinds,
// never content): `: connected`, a `snapshot` event when there is no cursor, then
// `event: inbox|feed|question`, with a `: ping` comment every 25 s. The page reads it through a
// streamed fetch body (ReadableStream) and, on an event, refetches through the routes it already
// uses. Where that cannot be had — no ReadableStream (maybe the Sailfish browser), the route
// answering 404/403 (a daemon without the route), a proxy that buffers — it stays on the poll and says
// nothing about it.

// An SSE text parser. push(chunk) → [{comment:true} | {event, data}] for every blank-line-terminated
// block seen so far; a block cut in two by the network waits for the rest.
export function createSseParser() {
  let buf = '';
  return {
    push(chunk) {
      buf += String(chunk).replace(/\r\n?/g, '\n');
      const out = [];
      for (;;) {
        const end = buf.indexOf('\n\n');
        if (end === -1) break;
        const block = buf.slice(0, end);
        buf = buf.slice(end + 2);
        let event = 'message';
        const data = [];
        let comment = false;
        for (const line of block.split('\n')) {
          if (line.startsWith(':')) { comment = true; continue; }
          const colon = line.indexOf(':');
          const field = colon === -1 ? line : line.slice(0, colon);
          let value = colon === -1 ? '' : line.slice(colon + 1);
          if (value.startsWith(' ')) value = value.slice(1);
          if (field === 'event') event = value;
          else if (field === 'data') data.push(value);
        }
        if (data.length > 0) out.push({ event, data: data.join('\n') });
        else if (comment) out.push({ comment: true });
      }
      return out;
    },
  };
}

// Retry-After in seconds → ms; null when absent or not a plain number.
export function retryAfterMs(headers) {
  const raw = headers && typeof headers.get === 'function' ? headers.get('Retry-After') : null;
  const secs = raw == null ? NaN : Number(raw);
  return Number.isFinite(secs) && secs >= 0 ? Math.round(secs * 1000) : null;
}

// The real opener: a streamed fetch of /api/events with the device token (mock mode: api.js's
// mock handler). Tests pass their own `open`.
export function openEventStream({ since = null, signal } = {}) {
  if (MOCK) return mockEventStream({ since, signal });
  const qs = since ? `?since=${encodeURIComponent(since)}` : '';
  return fetch('/api/events' + qs, {
    headers: { Authorization: 'Bearer ' + (getToken() ?? ''), Accept: 'text/event-stream' },
    signal,
  });
}

// createEventStream({...}) — one connection at a time, reconnecting on the RETRY_MS schedule.
//   open({since, signal})  → Promise<Response-like {status, headers, body}>; default openEventStream
//   onEvents({snapshot, kinds})  once per received chunk that carried something to act on
//   onChange(snap)          every status change and every late/fresh change of the dot
//   onFatal(err)            401 — the stream has stopped itself
// status: idle | connecting | live | retrying | busy | paused | unsupported
//   live         first byte seen on an open 200 event-stream; the poll may be parked
//   retrying     the stream dropped or failed: poll meanwhile, reopen after retryDelay(failures)
//   busy         503 stream_busy: poll for the Retry-After, then try again
//   paused       the document is hidden: closed; reopened with since= when it is visible
//   unsupported  the server has no such route (4xx), or the answer is not a stream: poll for good
export function createEventStream({
  open = openEventStream,
  onEvents = () => {},
  onChange = () => {},
  onFatal = () => {},
  doc = document,
  win = window,
  now = () => Date.now(),
  setTimer = (fn, ms) => setTimeout(fn, ms),
  clearTimer = (t) => clearTimeout(t),
  makeDecoder = () => new TextDecoder(),
} = {}) {
  let status = 'idle';
  let started = false;
  let attached = false;
  let cursor = null;
  let failures = 0;
  let lastByteAt = null;
  let runId = 0;
  let aborter = null;
  let reader = null;
  let retryTimer = null;
  let watchTimer = null;
  let late = false;

  function snapshot() {
    const live = status === 'live';
    return {
      status, live, cursor, failures, lastByteAt,
      state: live ? (late ? 'late' : connectionState({ lastOkAt: lastByteAt, offline: false, now: now() })) : null,
    };
  }
  function emit() { onChange(snapshot()); }
  function setStatus(next) { status = next; emit(); }

  function clearRetry() { if (retryTimer != null) { clearTimer(retryTimer); retryTimer = null; } }
  function clearWatch() { if (watchTimer != null) { clearTimer(watchTimer); watchTimer = null; } }

  function closeConn() {
    runId += 1; // anything still arriving from the old connection is ignored
    clearWatch();
    late = false;
    const r = reader;
    reader = null;
    if (r && typeof r.cancel === 'function') { try { Promise.resolve(r.cancel()).catch(() => {}); } catch { /* ignore */ } }
    const a = aborter;
    aborter = null;
    if (a) { try { a.abort(); } catch { /* ignore */ } }
  }

  // One timer watches the last byte: LATE_MS after it the dot goes "late", STALL_MS after it
  // the stream is declared dead (a NAT that dropped it silently) and reopened.
  function armWatch(ms, id) {
    clearWatch();
    watchTimer = setTimer(() => {
      watchTimer = null;
      if (id !== runId || status !== 'live') return;
      if (!late) { late = true; emit(); armWatch(STREAM_STALL_MS - LATE_MS, id); return; }
      closeConn();
      dropped();
    }, ms);
  }

  function retryLater(ms) {
    clearRetry();
    retryTimer = setTimer(() => { retryTimer = null; connect(); }, ms);
  }

  function dropped() {
    if (!started) return;
    failures += 1;
    setStatus('retrying');
    retryLater(retryDelay(failures));
  }

  function handle(events) {
    const kinds = new Set();
    let snap = false;
    for (const ev of events) {
      if (ev.comment) continue;
      let data = null;
      try { data = JSON.parse(ev.data); } catch { /* a malformed block is skipped */ }
      if (ev.event === 'snapshot') {
        snap = true;
        if (data && typeof data.cursor === 'string') cursor = data.cursor;
      } else if (STREAM_KINDS.indexOf(ev.event) !== -1) {
        if (data && typeof data.cursor === 'string') cursor = data.cursor;
        kinds.add(ev.event);
      }
    }
    if (snap || kinds.size > 0) onEvents({ snapshot: snap, kinds });
  }

  async function pump(res, id) {
    let r;
    try { r = res.body.getReader(); } catch { closeConn(); setStatus('unsupported'); return; }
    reader = r;
    const decoder = makeDecoder();
    const parser = createSseParser();
    try {
      for (;;) {
        const { done, value } = await r.read();
        if (id !== runId) return;
        if (done) break;
        lastByteAt = now();
        late = false;
        armWatch(LATE_MS, id);
        if (status !== 'live') { failures = 0; setStatus('live'); } else emit();
        const text = typeof value === 'string' ? value : decoder.decode(value, { stream: true });
        handle(parser.push(text));
      }
    } catch { /* a read that failed is a dropped stream */ }
    if (id !== runId) return;
    closeConn();
    dropped();
  }

  async function connect() {
    if (!started || status === 'unsupported') return;
    if (isHiddenDocument(doc)) { setStatus('paused'); return; }
    clearRetry();
    closeConn();
    const id = runId;
    const AC = win.AbortController ?? globalThis.AbortController;
    aborter = typeof AC === 'function' ? new AC() : null;
    setStatus('connecting');
    let res;
    try {
      res = await open({ since: cursor, signal: aborter ? aborter.signal : undefined });
    } catch (err) {
      if (id !== runId) return;
      closeConn();
      if (classify(err) === 'unauthorized') { started = false; setStatus('idle'); onFatal(err); return; }
      dropped();
      return;
    }
    if (id !== runId) return;
    const code = res.status;
    if (code === 401) {
      closeConn();
      started = false;
      setStatus('idle');
      onFatal(new ApiError(401, 'unauthorized', REVOKED_MESSAGE));
      return;
    }
    if (code === 503) { // stream_busy: the page polls for the Retry-After, then tries again
      const wait = retryAfterMs(res.headers);
      closeConn();
      setStatus('busy');
      retryLater(wait ?? STREAM_BUSY_MS);
      return;
    }
    if (code >= 500 || code === 429 || code === 408) { closeConn(); dropped(); return; }
    const type = res.headers && typeof res.headers.get === 'function' ? String(res.headers.get('content-type') ?? '') : '';
    if (code !== 200 || !res.body || typeof res.body.getReader !== 'function' || type.indexOf('text/event-stream') === -1) {
      closeConn();
      setStatus('unsupported'); // 404/403/...: the route is absent; or a 200 that is not a stream
      return;
    }
    pump(res, id);
  }

  function onVisibility() {
    if (!started || status === 'unsupported') return;
    if (isHiddenDocument(doc)) {
      clearRetry();
      closeConn();
      setStatus('paused');
    } else if (status === 'paused') {
      connect();
    }
  }
  function onOnline() {
    if (!started || isHiddenDocument(doc)) return;
    if (status === 'retrying' || status === 'busy') { failures = 0; connect(); }
  }

  function attach() {
    if (attached) return;
    attached = true;
    doc.addEventListener('visibilitychange', onVisibility);
    win.addEventListener('online', onOnline);
  }
  function detach() {
    if (!attached) return;
    attached = false;
    doc.removeEventListener('visibilitychange', onVisibility);
    win.removeEventListener('online', onOnline);
  }

  return {
    start() {
      if (started) return;
      started = true;
      attach();
      connect();
    },
    stop() {
      started = false;
      clearRetry();
      closeConn();
      detach();
      cursor = null;
      failures = 0;
      lastByteAt = null;
      status = 'idle';
      emit();
    },
    snapshot,
  };
}
