// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/app.js — the phone shell.
//
// What lives here: the hash router, the bottom tab bar (five tabs, a badge
// on all but Home), the top bar (back, title, connection dot), the status sheet, the poll
// that keeps the badges and the open page current, and the ctx object every
// view module receives. What does not: any page content — the view modules
// (home, inbox, notifications, questions, plans, ask, and the sessions and
// session) own that.
//
// Importing this file has no side effects; web/m/boot.js calls start().
// Syntax and APIs: nothing newer than web/api.js and web/dom.js already use
// (the Sailfish browser). Every optional API is behind
// detectFeatures().

import { api, detectMode, getToken } from '../api.js';
import { el, replace, icon, fmtAgo, fmtDate } from '../dom.js';
import { buildLabel } from '../buildInfo.js';
import { createVersionNotice } from '../versionNotice.js'; // The phone twin of the dashboard's "server was updated" bar
import { loading, errorNotice } from '../ui/states.js';
import { modal, confirm, toast } from '../ui/dialog.js';
import { pref, isKeyEvent } from '../ui/prefs.js';
import { CARDS_V2_CLASSES } from '../ui/page.js';
import * as auth from './auth.js';
import { createPoller, createEventStream, classify, messageFor, worstError, isHiddenDocument, pollInterval } from './net.js';
import * as inboxView from './inbox.js';
import * as notificationsView from './notifications.js';
import * as questionsView from './questions.js';
import * as plansView from './plans.js';
import * as askView from './ask.js';
import * as homeView from './home.js';
import * as sessionsView from './sessions.js';
import * as sessionView from './session.js';

// Home is the first tab and carries no badge: Inbox and
// Questions already show the same numbers one tab over.
export const TABS = [
  { key: 'home', label: 'Home', href: '#/home', icon: 'dashboard', badge: false },
  { key: 'inbox', label: 'Threads', href: '#/inbox', icon: 'mail' },
  { key: 'questions', label: 'Questions', href: '#/questions', icon: 'help' },
  { key: 'plans', label: 'Plans', href: '#/plans', icon: 'clipboard' },
  { key: 'ask', label: 'Ask AI', href: '#/ask', icon: 'hub' },
];

// The page the shell mounts a view into: the card system's root (on the view root only, never on the shell, .m-main or a bar, so
// the chrome keeps its backgrounds by construction). The rules are web/style.css V2-BASE (read-only here) and the phone block of m/style.css.
const PAGE_CLASS = `m-page ${CARDS_V2_CLASSES}`;

export const DEFAULT_VIEWS = {
  home: homeView,
  inbox: inboxView,
  notifications: notificationsView,
  questions: questionsView,
  plans: plansView,
  ask: askView,
  sessions: sessionsView,
  session: sessionView,
};

// ---------------------------------------------------------------------------
// Router
// ---------------------------------------------------------------------------

function seg(s) {
  try { return decodeURIComponent(s); } catch { return s; }
}

const HOME = '#/home';

// '#/inbox/th_1' → {name:'thread', tab:'inbox', view:'inbox', params:{thread:'th_1'}, ...};
// '#/inbox/chn_…' → {name:'channel', …, params:{channel:'chn_…'}}.
// An empty or unknown hash lands on Home (`redirected: true`). #/feed is the
// Inbox tab's second segment, so it keeps the Inbox tab active.
export function parseRoute(hash) {
  const raw = String(hash ?? '').replace(/^#/, '').split('?')[0];
  const parts = raw.split('/').filter(Boolean).map(seg);
  const make = (name, tab, view, params, title, back) => (
    { name, tab, view, params, title, back, hash: '#/' + parts.map(encodeURIComponent).join('/'), redirected: false }
  );
  const [a, b, ...rest] = parts;
  if (rest.length === 0) {
    if (a === 'pair' && b === undefined) return make('pair', null, null, {}, 'Connect this phone', null);
    if (a === 'home' && b === undefined) return make('home', 'home', 'home', {}, 'Home', null);
    if (a === 'inbox') {
      return b === undefined
        ? make('inbox', 'inbox', 'inbox', {}, 'Threads', null)
        : (b.indexOf('chn_') === 0 // A channel id is `chn_…`, a thread id never is
          ? make('channel', 'inbox', 'inbox', { channel: b }, 'Channel', '#/inbox')
          : make('thread', 'inbox', 'inbox', { thread: b }, 'Thread', '#/inbox'));
    }
    if (a === 'feed' && b === undefined) return make('feed', 'inbox', 'notifications', {}, 'Threads', null);
    if (a === 'questions') {
      return b === undefined
        ? make('questions', 'questions', 'questions', {}, 'Questions', null)
        : make('question', 'questions', 'questions', { id: b }, 'Question', '#/questions');
    }
    if (a === 'plans') {
      return b === undefined
        ? make('plans', 'plans', 'plans', {}, 'Plans', null)
        : make('plan', 'plans', 'plans', { id: b }, 'Plan', '#/plans');
    }
    if (a === 'ask' && b === undefined) return make('ask', 'ask', 'ask', {}, 'Ask AI', null);
    // The read-only session list and one session, reached from Home's Sessions
    // panel, the feed's notify/watch rows and the Inbox sender line. No tab of their own
    // (five tabs stay): they light Home.
    if (a === 'sessions') {
      return b === undefined
        ? make('sessions', 'home', 'sessions', {}, 'Sessions', '#/home')
        : make('session', 'home', 'session', { id: b }, 'Session', '#/sessions');
    }
  }
  return { name: 'home', tab: 'home', view: 'home', params: {}, title: 'Home', back: null, hash: HOME, redirected: true };
}

// ---------------------------------------------------------------------------
// Feature tests — every optional API sits behind one of these.
// ---------------------------------------------------------------------------

export function detectFeatures(win = globalThis.window) {
  const w = win ?? {};
  const css = w.CSS;
  return {
    dvh: Boolean(css && typeof css.supports === 'function' && css.supports('height', '100dvh')),
    vibrate: Boolean(w.navigator && typeof w.navigator.vibrate === 'function'),
    abort: typeof w.AbortController === 'function',
    streamBody: typeof w.ReadableStream === 'function',
    // The live event stream: a streamed fetch body decoded by hand. Without any one of
    // these the page stays on the poll (the Sailfish browser is not known to have them).
    liveStream: typeof w.ReadableStream === 'function' && typeof w.TextDecoder === 'function'
      && typeof w.AbortController === 'function' && typeof w.fetch === 'function',
  };
}

// What the event stream refreshes: an event of one kind runs the modules of that
// kind, and Home (the sessions module + the settled listeners) with it. The kinds map to the view
// modules in DEFAULT_VIEWS: inbox -> inbox, feed -> notifications, question -> questions.
export const KIND_VIEWS = { inbox: ['inbox'], feed: ['notifications'], question: ['questions'] };
// Views whose data an event covers. A route outside this set (plans, Ask AI, one session, the
// session list) keeps its poll even while the stream is live: no event says those changed.
export const STREAM_COVERED_VIEWS = ['home', 'inbox', 'notifications', 'questions'];

// The module keys a tick polls for `scope` (a Set of event kinds); null = every module.
export function viewsForKinds(scope) {
  if (!scope) return null;
  const keys = new Set(['sessions']); // Home's own list rides every event: it has no kind
  for (const kind of scope) for (const key of KIND_VIEWS[kind] ?? []) keys.add(key);
  return keys;
}

// The status sheet's "Refreshes" line. Without a stream feature it is the old wording; with one,
// "live" while the stream is, "polling every N s" while it is not.
export function refreshModeText({ stream, live, parked, ms, tab }) {
  if (!stream) return intervalText(ms, tab);
  if (live && parked) return 'live';
  if (live) return `live; this page polls ${intervalText(ms, tab)}`;
  return `polling ${intervalText(ms, tab)}`;
}

// ---------------------------------------------------------------------------
// Small pure helpers (tested)
// ---------------------------------------------------------------------------

export function expiryText(expiresAt, now = Date.now()) {
  if (!expiresAt) return '—';
  const ms = Date.parse(expiresAt);
  if (Number.isNaN(ms)) return '—';
  const days = Math.ceil((ms - now) / 86400000);
  if (days < 0) return `${fmtDate(expiresAt)} (expired)`;
  if (days === 0) return `${fmtDate(expiresAt)} (today)`;
  return `${fmtDate(expiresAt)} (${days} day${days === 1 ? '' : 's'} left)`;
}

export function refreshText(snap, now = Date.now()) {
  if (!snap || snap.lastOkAt == null) return 'not yet';
  const ago = fmtAgo(new Date(snap.lastOkAt).toISOString());
  return snap.lastDurationMs == null ? ago : `${ago} · took ${snap.lastDurationMs} ms`;
}

// "Every 5 s (Inbox)" — the status sheet's line for the cadence in use.
export function intervalText(ms, tab) {
  const secs = `${Math.round(ms / 1000)} s`;
  if (ms >= 15000) return `every ${secs}`;
  return `every ${secs} (${tab === 'questions' ? 'Questions' : 'Threads'} tab)`;
}

const STATE_GLYPH = { fresh: '●', late: '◐', offline: '✕' };
const STATE_WORD = { fresh: 'Connected', late: 'Late', offline: 'Offline' };

function capBadge(n) { return n > 99 ? '99+' : String(n); }

// ---------------------------------------------------------------------------
// The app
// ---------------------------------------------------------------------------

// start({root, win, doc, views, pollerOptions}) → the running app. Every option has a
// browser default; tests pass fakes.
export async function start(options = {}) {
  const win = options.win ?? window;
  const doc = options.doc ?? document;
  const root = options.root ?? doc.getElementById('app');
  const views = options.views ?? DEFAULT_VIEWS;
  const features = detectFeatures(win);

  const workspacePref = pref('kaarne.m.workspace');
  const themePref = pref('kaarne.theme');

  // --- page setup ----------------------------------------------------------
  if (features.dvh) doc.documentElement.classList.add('m-dvh');
  doc.body.classList.add('m-app');
  const theme = themePref.get();
  if (theme === 'light' || theme === 'dark') doc.documentElement.dataset.theme = theme;

  // --- state ---------------------------------------------------------------
  const badges = { inbox: 0, feed: 0, questions: 0, plans: 0, ask: 0 };
  const pollListeners = new Set();
  const pollOwners = new Map(); // onPoll fn -> the view key that registered it (a scoped tick asks)
  const settledListeners = new Set();
  let hasToken = false;
  let pairReason = null;
  // The token each refresher sends, so a 401 drops only the token that was refused.
  let tickToken = null; // the running poll tick's
  let streamToken = null; // the event stream's, from its last (re)start
  let current = null; // the route on screen
  let disposeView = null;
  let mountSeq = 0;
  let seeded = false; // the first completed poll; badges set before it never buzz
  let lastReport = { msg: null, at: 0 };
  let titleOverride = null;
  let closeSheet = null;
  let refreshSheet = null;

  // --- the shell chrome ----------------------------------------------------
  const backLink = el('a', { class: 'm-back m-hidden', href: HOME, 'aria-label': 'Back' }, '‹');
  const titleNode = el('h1', { class: 'm-title' }, 'kaarne');
  const actionsSlot = el('div', { class: 'm-actions' });
  const dotGlyph = el('span', { class: 'm-dot-glyph', 'aria-hidden': 'true' }, STATE_GLYPH.late);
  const dotButton = el('button', { class: 'm-dot m-dot-late', type: 'button', 'aria-label': 'Connection status' }, dotGlyph);
  const topbar = el('header', { class: 'm-topbar' }, backLink, titleNode, actionsSlot, dotButton);
  const banner = el('div', { class: 'm-banner m-hidden', role: 'status' }, 'No connection — retrying');
  const segThreads = el('a', { class: 'm-seg', href: '#/inbox' }, 'Threads ', el('span', { class: 'm-seg-count m-hidden' }));
  const segFeed = el('a', { class: 'm-seg', href: '#/feed' }, 'Feed ', el('span', { class: 'm-seg-count m-hidden' }));
  const segments = el('nav', { class: 'm-segments m-hidden', 'aria-label': 'Threads sections' }, segThreads, segFeed);
  const main = el('main', { class: 'm-main' });
  const tabNodes = {};
  const tabbar = el('nav', { class: 'm-tabbar', 'aria-label': 'Main' }, TABS.map((t) => {
    const badgeNode = t.badge === false ? null : el('span', { class: 'm-tab-badge m-hidden' });
    const node = el('a', { class: 'm-tab', href: t.href, dataset: { tab: t.key } },
      el('span', { class: 'm-tab-icon' }, icon(t.icon, 24), badgeNode),
      el('span', { class: 'm-tab-label' }, t.label));
    tabNodes[t.key] = { node, badgeNode, label: t.label };
    return node;
  }));
  // One quiet bar under the connection banner, fed by the same /api/version feed the dashboard uses; never reloads by itself.
  const versionNotice = options.versionNotice === false ? null : (options.versionNotice ?? createVersionNotice({ classPrefix: 'm-version-notice', ...(options.versionNoticeOptions ?? {}) }));
  const shell = el('div', { class: 'm-shell' }, topbar, banner, versionNotice ? versionNotice.node() : null, segments, main, tabbar);
  replace(root, shell);

  // --- ctx: what every view module receives ---------------------------------
  const ctx = {
    me: null,
    route: null,
    features,

    // Tab badges. Keys: inbox (unread thread messages), feed (unread feed
    // items), questions, plans, ask. The Inbox tab shows inbox + feed; the two
    // Inbox segments show their own counts.
    setBadge(key, n) {
      if (!(key in badges)) return;
      const before = badges.inbox + badges.feed;
      badges[key] = Math.max(0, Math.floor(Number(n) || 0));
      paintBadges();
      if (seeded && badges.inbox + badges.feed > before) ctx.buzz();
    },
    setTitle(text) { titleOverride = text == null ? null : String(text); paintTitle(); },
    // One node (or null) shown in the top bar between the title and the dot —
    // Resolve in a thread, New chat in Ask AI. Cleared on every route change.
    setActions(node) { replace(actionsSlot, node); },
    navigate(hash) { win.location.hash = hash; },
    // The open page's own refresh, run on the same tick as the badge polls.
    // Returns the unsubscribe function; every route change drops them all.
    onPoll(fn) {
      pollListeners.add(fn);
      pollOwners.set(fn, current?.view ?? null);
      return () => { pollListeners.delete(fn); pollOwners.delete(fn); };
    },
    // Like onPoll, but fn runs after every view module's poll() of the tick has
    // finished: the Home page reads what those polls just fetched from the
    // request cache instead of asking the server a second time.
    onPollSettled(fn) { settledListeners.add(fn); return () => settledListeners.delete(fn); },
    // Show an error the way the phone does everywhere (toast, or back to pairing on 401).
    report(err) { report(err); },
    refresh() { return poller.refresh(); },
    // Redraw without losing the person's place: runs fn, then puts back the
    // page's scroll position and the focus (and caret) of the field that had it.
    preserve(fn) {
      const top = main.scrollTop;
      const active = doc.activeElement;
      const fielded = active && active !== doc.body && typeof active.focus === 'function';
      let from = null;
      let to = null;
      if (fielded) { try { from = active.selectionStart; to = active.selectionEnd; } catch { /* not a text field */ } }
      try {
        fn();
      } finally {
        main.scrollTop = top;
        if (fielded && active.isConnected !== false && doc.activeElement !== active) {
          try { active.focus(); } catch { /* ignore */ }
          if (from != null && typeof active.setSelectionRange === 'function') {
            try { active.setSelectionRange(from, to); } catch { /* ignore */ }
          }
        }
      }
    },
    // A short vibration where the browser has it; a no-op elsewhere.
    buzz() {
      if (!features.vibrate) return;
      try { win.navigator.vibrate(200); } catch { /* blocked until a first tap — fine */ }
    },
    get workspace() {
      const list = ctx.me?.workspaces ?? [];
      const saved = workspacePref.get();
      return list.some((w) => w.slug === saved) ? saved : (list[0]?.slug ?? null);
    },
    setWorkspace(slug) { workspacePref.set(slug); },
    connection() { return connectionView(); },
  };

  // --- painting -------------------------------------------------------------
  function paintBadges() {
    const inboxTotal = badges.inbox + badges.feed;
    const totals = { inbox: inboxTotal, questions: badges.questions, plans: badges.plans, ask: badges.ask };
    for (const t of TABS) {
      if (t.badge === false) continue;
      const n = totals[t.key];
      const { node, badgeNode, label } = tabNodes[t.key];
      replace(badgeNode, n > 0 ? capBadge(n) : null);
      badgeNode.classList.toggle('m-hidden', n <= 0);
      node.setAttribute('aria-label', n > 0 ? `${label}, ${n} new` : label);
    }
    for (const [segNode, n] of [[segThreads, badges.inbox], [segFeed, badges.feed]]) {
      const c = segNode.querySelector('.m-seg-count');
      replace(c, n > 0 ? capBadge(n) : null);
      c.classList.toggle('m-hidden', n <= 0);
    }
    doc.title = inboxTotal > 0 ? `(${capBadge(inboxTotal)}) kaarne` : 'kaarne';
  }

  function paintTitle() {
    replace(titleNode, titleOverride ?? current?.title ?? 'kaarne');
  }

  function paintChrome(route) {
    const pairing = route.name === 'pair';
    shell.classList.toggle('m-shell-pair', pairing);
    for (const t of TABS) {
      const on = t.key === route.tab;
      tabNodes[t.key].node.classList.toggle('m-tab-active', on);
      if (on) tabNodes[t.key].node.setAttribute('aria-current', 'page');
      else tabNodes[t.key].node.removeAttribute('aria-current');
    }
    const showSegments = route.name === 'inbox' || route.name === 'feed';
    segments.classList.toggle('m-hidden', !showSegments);
    segThreads.classList.toggle('m-seg-active', route.name === 'inbox');
    segFeed.classList.toggle('m-seg-active', route.name === 'feed');
    backLink.classList.toggle('m-hidden', !route.back);
    if (route.back) backLink.setAttribute('href', route.back);
    paintTitle();
  }

  function paintConnection(snap) {
    const state = snap.state;
    dotGlyph.textContent = STATE_GLYPH[state];
    dotButton.className = `m-dot m-dot-${state}`;
    dotButton.setAttribute('aria-label', `Connection: ${STATE_WORD[state]}. Open status`);
    banner.classList.toggle('m-hidden', state !== 'offline');
    refreshSheet?.();
  }

  // --- views ----------------------------------------------------------------
  function teardownView() {
    mountSeq += 1;
    pollListeners.clear();
    pollOwners.clear();
    settledListeners.clear();
    ctx.setActions(null);
    titleOverride = null;
    const d = disposeView;
    disposeView = null;
    try {
      if (typeof d === 'function') d();
      else if (d && typeof d.dispose === 'function') d.dispose();
    } catch { /* a view's cleanup must not stop navigation */ }
  }

  function replaceHash(hash) {
    if (typeof win.location.replace === 'function') win.location.replace(hash);
    else win.location.hash = hash;
  }

  function mountPair() {
    const page = el('div', { class: PAGE_CLASS });
    replace(main, page);
    // `#/pair?code=XXXX` (the desktop's QR address): take the code, then take it
    // out of the address bar — a history REPLACE, so the code is not left behind
    // in a back-button entry. The code goes nowhere but the field below.
    const initialCode = auth.codeFromHash(win.location.hash);
    if (String(win.location.hash).includes('?')) replaceHash('#/pair');
    disposeView = auth.renderPair(page, {
      initialCode,
      reason: pairReason,
      userAgent: win.navigator?.userAgent ?? '',
      onPaired(me) {
        pairReason = null;
        hasToken = true;
        ctx.me = me;
        replaceHash(HOME);
        startRefreshing();
        current = null;
        renderRoute({ force: true });
      },
    });
  }

  function mountView(route) {
    const mod = views[route.view];
    const page = el('div', { class: PAGE_CLASS });
    replace(main, page);
    main.scrollTop = 0;
    if (!mod || typeof mod.render !== 'function') {
      replace(page, errorNotice(new Error('missing view')));
      return;
    }
    const seq = mountSeq;
    let out;
    try {
      out = mod.render(page, ctx);
    } catch (e) {
      replace(page, errorNotice(e));
      return;
    }
    Promise.resolve(out).then((result) => {
      if (seq !== mountSeq) { // navigated away while the view was loading
        try { (typeof result === 'function' ? result : result?.dispose)?.call(result); } catch { /* ignore */ }
        return;
      }
      disposeView = result ?? null;
    }, (e) => {
      if (seq === mountSeq) replace(page, errorNotice(e));
    });
  }

  function renderRoute({ force = false } = {}) {
    const route = parseRoute(win.location.hash);
    if (route.redirected) replaceHash(route.hash);
    if (!force && current && route.hash === current.hash) return;

    if (route.name !== 'pair' && !ctx.me && !hasToken) { toPair(null); return; }
    if (route.name === 'pair' && ctx.me) { replaceHash(HOME); renderRoute({ force: true }); return; }

    teardownView();
    current = route;
    ctx.route = route;
    paintChrome(route);
    if (route.name === 'pair') { mountPair(); return; }
    if (!ctx.me) { replace(main, el('div', { class: PAGE_CLASS }, loading('Connecting…'))); return; }
    mountView(route);
    poller.reschedule(); // the Inbox and Questions tabs poll faster than the rest
    applyPark(); // a page the stream does not cover polls on its own
  }

  // --- going back to pairing ---------------------------------------------------
  function toPair(reason) {
    poller.stop();
    stream?.stop();
    if (reason) auth.rememberSignOut(reason); // still said after a reload
    if (hasToken || reason) auth.dropToken();
    hasToken = false;
    ctx.me = null;
    pairReason = reason ?? null;
    for (const k of Object.keys(badges)) badges[k] = 0;
    paintBadges();
    closeSheet?.();
    paintConnection({ state: 'late' });
    banner.classList.add('m-hidden');
    current = null;
    // Already on the pair route (maybe with ?code= from the QR): leave the hash for mountPair to read and clean.
    if (parseRoute(win.location.hash).name !== 'pair') win.location.hash = '#/pair';
    renderRoute({ force: true });
  }

  // A 401 for `used` signs this phone out only when
  // `used` is still the stored token. A different stored token (another tab paired again, or the
  // desktop's "New code" was redeemed there) is adopted instead, and the refreshers restart on it.
  // `err` is the 401 itself: the server names a known device row's reason (revoked, expired + when).
  function unauthorized(used, err) {
    const reason = auth.signedOutMessage(err, { knownExpiresAt: ctx.me?.device?.expiresAt ?? null, formatDate: fmtDate });
    auth.rememberSignOut(reason); // first, so another tab that sees the token go can say why
    if (auth.dropTokenIfCurrent(used) === 'adopted') { auth.rememberSignOut(null); resumeOnStoredToken(); return; }
    toPair(reason);
  }
  function resumeOnStoredToken() {
    hasToken = true;
    poller.stop();
    stream?.stop();
    startRefreshing(); // the first tick re-renders when ctx.me changed member (or was signed out)
  }

  function report(err) {
    const kind = classify(err);
    if (kind === 'unauthorized') { unauthorized(getToken(), err); return; }
    const msg = messageFor(err);
    const t = Date.now();
    if (lastReport.msg === msg && t - lastReport.at < 30000) return; // the poll must not nag
    lastReport = { msg, at: t };
    toast(msg, { kind: kind === 'network' ? 'warning' : 'critical' });
  }

  // --- the poll -----------------------------------------------------------------
  // scope: undefined = every module (the poll, a snapshot); a Set of event kinds = only the
  // modules those kinds change, plus Home, plus the open page's own refresh when it is one of them.
  async function tick(scope) {
    const prev = ctx.me;
    tickToken = getToken();
    ctx.me = await auth.loadMe(); // also the heartbeat: a revoked device answers 401 here
    if (!prev || prev.slug !== ctx.me.slug) renderRoute({ force: true }); // first answer, or an adopted token of another member
    const wanted = viewsForKinds(scope);
    const jobs = [];
    for (const [key, v] of Object.entries(views)) {
      if (wanted && !wanted.has(key)) continue;
      if (typeof v.poll === 'function') jobs.push(Promise.resolve().then(() => v.poll(ctx)));
    }
    for (const fn of [...pollListeners]) {
      if (wanted && !wanted.has(pollOwners.get(fn))) continue;
      jobs.push(Promise.resolve().then(fn));
    }
    const failures = await Promise.all(jobs.map((j) => j.then(() => null, (e) => e)));
    // The pages that read what the module polls just fetched (Home) go second.
    const late = [...settledListeners].map((fn) => Promise.resolve().then(fn).then(() => null, (e) => e));
    failures.push(...await Promise.all(late));
    seeded = true;
    const worst = worstError(failures);
    if (worst) throw worst;
  }

  const poller = createPoller({
    tick,
    doc,
    win,
    onChange: () => paintConnection(connectionView()),
    onError: report,
    onFatal: (err) => unauthorized(tickToken, err),
    getInterval: ({ state }) => pollInterval({ tab: current?.tab, state }),
    ...(options.pollerOptions ?? {}), // tests: fake clock and timers
  });

  // --- the live event stream -------------------------------------------------
  // Behind a feature test. While it is live and the open page's data is covered by its events,
  // the poll timer is parked and each event runs a scoped tick; when it drops, is busy, hidden,
  // or the server has no such route, the poll runs as it always did.
  const stream = (features.liveStream && options.stream !== false)
    ? createEventStream({
      doc,
      win,
      onEvents: ({ snapshot, kinds }) => poller.request(snapshot ? undefined : kinds),
      onChange: () => { applyPark(); paintConnection(connectionView()); },
      onFatal: (err) => unauthorized(streamToken, err),
      ...(options.streamOptions ?? {}), // tests: a fake stream, clock and timers
    })
    : null;

  function streamLive() { return Boolean(stream && stream.snapshot().live); }
  function applyPark() {
    poller.setParked(streamLive() && Boolean(current) && STREAM_COVERED_VIEWS.indexOf(current.view) !== -1);
  }
  // The dot: the stream's last byte (LATE_MS on the ping) while it is live and parks the poll,
  // otherwise the poll's own answer.
  function connectionView() {
    const snap = poller.snapshot();
    const s = stream ? stream.snapshot() : null;
    if (s && s.live && snap.parked) return { ...snap, state: s.state, live: true, lastByteAt: s.lastByteAt };
    return { ...snap, live: Boolean(s && s.live), lastByteAt: s ? s.lastByteAt : null };
  }
  function startRefreshing() {
    streamToken = getToken();
    poller.start();
    stream?.start();
  }

  // --- the status sheet ----------------------------------------------------------
  function openStatus() {
    if (!ctx.me) return;
    const versionNode = el('span', {}, '…');
    api.get('/api/version').then(
      (v) => replace(versionNode, buildLabel(v) || '—'),
      () => replace(versionNode, '—'));

    const body = el('div', { class: 'm-status' });
    function paint() {
      const me = ctx.me;
      if (!me) return;
      const snap = connectionView();
      const wsList = me.workspaces;
      let wsNode;
      if (wsList.length > 1) {
        wsNode = el('select', {
          'aria-label': 'Workspace',
          onchange: (ev) => { ctx.setWorkspace(ev.target.value); },
        }, wsList.map((w) => el('option', { value: w.slug }, w.label || w.slug)));
        wsNode.value = ctx.workspace;
      } else {
        wsNode = wsList[0] ? (wsList[0].label || wsList[0].slug) : '—';
      }
      const rows = [
        ['Signed in as', `${me.label} · ${me.isAdmin ? 'admin' : 'member'}`],
        ['Device', me.device ? me.device.label : '—'],
        ['Expires', expiryText(me.device?.expiresAt)],
        ['Workspace', wsNode],
        ['Connection', STATE_WORD[snap.state]],
        ['Last refresh', refreshText(snap)],
        ['Refreshes', refreshModeText({ stream: Boolean(stream), live: snap.live, parked: snap.parked, ms: snap.intervalMs, tab: current?.tab })],
        ['Version', versionNode],
      ];
      replace(body,
        el('dl', { class: 'm-status-list' }, rows.map(([k, v]) => [el('dt', {}, k), el('dd', {}, v)])),
        el('button', {
          class: 'btn btn-danger m-wide-btn', type: 'button',
          onclick: async () => {
            const ok = await confirm({
              title: 'Forget this device?',
              body: 'This phone will be signed out. To use kaarne here again you need a new pairing code from the desktop.',
              confirmLabel: 'Forget this device',
              danger: true,
            });
            if (!ok) return;
            try {
              await auth.forgetThisDevice();
            } catch (e) {
              if (!auth.isUnauthorized(e)) { report(e); return; }
            }
            toPair('This device was forgotten.');
          },
        }, 'Forget this device'));
    }
    paint();
    closeSheet = modal('Status', body, { onClose: () => { closeSheet = null; refreshSheet = null; } });
    refreshSheet = paint;
  }
  dotButton.addEventListener('click', openStatus);
  // The title in the top bar goes home, from any page (a 48 px target, see style.css).
  titleNode.addEventListener('click', () => { if (ctx.me) ctx.navigate(HOME); });

  win.addEventListener('hashchange', () => renderRoute());

  // Another tab of this phone wrote the stored device token. A new value is
  // adopted at once (a re-pair there, or the desktop's "New code" redeemed there, no longer leaves
  // this tab on a dead token); removal signs this tab out only when it held that same token.
  // `storage` never fires in the tab that wrote, so this cannot loop.
  win.addEventListener('storage', (ev) => {
    if (!isKeyEvent(ev.key, auth.TOKEN_KEY) && ev.key !== null) return; // the read name (ui/prefs.js); null: the whole storage was cleared
    const stored = auth.storedToken();
    const mine = getToken();
    if (stored) {
      if (stored === mine) return; // already on it
      auth.dropTokenIfCurrent(mine); // stored differs from mine: adopts it (api.js token + read cache)
      resumeOnStoredToken();
    } else if (hasToken && (ev.key === null || ev.oldValue == null || ev.oldValue === mine)) {
      toPair(auth.lastSignOut() ?? auth.LOST_MESSAGE); // the other tab says why, when it wrote it first
    }
  });

  // --- go ---------------------------------------------------------------------------
  paintBadges();
  paintConnection({ state: 'late' });
  hasToken = Boolean(auth.adoptStoredToken()); // before the first api call
  await detectMode();
  if (!hasToken) {
    // Say why this phone is on the pairing page — the last sign-out's reason, or a lost token
    // (a device name is stored from an earlier pairing, the token is not); a first visit says nothing.
    toPair(auth.lastSignOut() ?? (auth.wasPaired() ? auth.LOST_MESSAGE : null));
  } else {
    renderRoute({ force: true }); // "Connecting…" until the first tick has ctx.me
    startRefreshing();
  }
  return {
    ctx, poller, stream, features, badges,
    renderRoute, toPair, openStatus,
    isHidden: () => isHiddenDocument(doc),
  };
}
