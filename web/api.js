// SPDX-License-Identifier: AGPL-3.0-or-later
// API access layer.
//
// The one-line switch: the SPA calls /api/*; in mock mode the
// same GETs resolve to ./mock/*.json and mutations run against an in-memory
// overlay that is lost on refresh. The mock folder doubles as the specification
// of the response shapes for whoever implements the routes in C++.
//
// Error shape (implemented by the C++ side in
// Mcp/ApiRoutes.cpp, write_api_error):
//   { "error": { "code": "string", "message": "string" } }
// Sign-in bootstrap signal: GET /api/me on a database with
// zero principals returns 401 with code "no_principals".

import { reapNoticeText, reapIsSilent } from './ui/reapNotices.js'; // The mock feed's reap item title
import { readSessionKey, writeSessionKey, removeSessionKey, readKey } from './ui/prefs.js';

// MOCK is runtime-detected, not an edit-this-flag constant.
// detectMode() probes GET /api/me once at startup (app.js awaits it before
// the first route): behind kaarned the route exists and answers something
// real (401/200 — even the stub answers), while a bare static file server
// (the mock dev harness) answers 404 and file:// throws — both mean "no
// kaarned behind this origin," so the mock layer takes over. `export let` is
// a live binding: every importer sees the resolved value after detectMode()
// settles. The mock stays alive as the development harness instead of dying
// at integration.

export let MOCK = true;

// MOCK defaults to true, so a request that
// reaches dispatch() while the probe below is still in flight would be
// served by the mock layer even on a live daemon (mockDb() then fetches
// ./mock/repos__<ws>.json etc. — 404 Console noise — and feeds mock rows to the
// live bar/rail). app.js starts nothing that reads data until detectMode()
// resolves; this is the second line of defence so a future early caller cannot
// hit this: dispatch() waits for a probe that is in flight. Null when
// detectMode() was never called or has settled — no overhead and no behaviour
// change for anything that does not race it (every test that just imports
// api.js).
let modeProbe = null;

export function detectMode() {
  const probe = probeMode().finally(() => { if (modeProbe === probe) modeProbe = null; });
  modeProbe = probe;
  return probe;
}

async function probeMode() {
  if (location.protocol === 'file:') { MOCK = true; return; }
  try {
    const res = await fetch(BASE + '/api/me', {
      headers: { 'Authorization': 'Bearer ' + (getToken() ?? '') },
    });
    MOCK = res.status === 404;
  } catch {
    MOCK = true;
  }
}

const BASE = ''; // same origin, same port — no CORS exists.

const TOKEN_KEY = 'kaarne.token';

// sessionStorage on purpose, not localStorage: the token dies
// with the tab, which is the right default for an admin tool.
export function getToken() { return readSessionKey(TOKEN_KEY); }
export function setToken(t) { writeSessionKey(TOKEN_KEY, t); }
export function clearToken() { removeSessionKey(TOKEN_KEY); }

// Mock twin of the server's v117 rule: an endpoint label is unique per instance, case-insensitive
// after trim; a duplicate is a 409 `label_taken` naming the holder.
function mockRequireFreeEndpointLabel(endpoints, label, exceptId) {
  const norm = String(label).trim().toLowerCase();
  const holder = (endpoints ?? []).find((ep) => ep.endpointId !== exceptId && String(ep.label ?? '').trim().toLowerCase() === norm);
  if (holder) {
    throw new ApiError(409, 'label_taken',
      `the endpoint label "${String(label).trim()}" is already taken by endpoint "${holder.label}" (${holder.endpointId}) -- endpoint names are unique, case-insensitive; pick another`);
  }
}

// A request body that is sent AS TYPED, not JSON.stringify'd — the org chart routes take the chart
// file's bytes (PUT / POST import / POST validate), and the sha256 the daemon records is of exactly those bytes. api.put(path,
// rawBody(text)) sends `text` verbatim (still Content-Type application/json: the file is JSON).
export class RawBody {
  constructor(text) { this.text = String(text ?? ''); }
}
export const rawBody = (text) => new RawBody(text);

export class ApiError extends Error {
  // extra: the numbers a refusal carries beside its error object. The content route's 413 / 415
  // body is { error, size, maxBytes } -- the file's size and the cap -- and the viewer draws "over the cap" from them.
  constructor(status, code, message, extra) {
    super(message);
    this.status = status;
    this.code = code;
    if (Number.isFinite(extra?.size)) this.size = extra.size;
    if (Number.isFinite(extra?.maxBytes)) this.maxBytes = extra.maxBytes;
  }
}

// Pasting a long sentence into the Connect token
// field puts a non-Latin-1 character (an em dash) into the Authorization
// header, and fetch() itself throws a raw TypeError ("Cannot convert value
// in record<ByteString, ByteString>...") straight through connect.js's
// catch-all. A `String(e)` fallback in every view's error
// handler would let ANY non-ApiError throw — a real network drop, a CORS
// failure, this header-encoding edge case — leak browser/runtime
// internals to a human. ApiError's own message is server-authored and
// already safe to show (the curated-error convention); everything
// else collapses to one generic line. Never the raw exception's toString().
export function friendlyMessage(e) {
  return e instanceof ApiError ? e.message : 'Something went wrong — check your connection and try again.';
}

// The request layer: every GET
// this app issues goes through getRequest() below, every mutation through
// mutateRequest(). Two independent wins, both keyed off the exact request
// path (querystring included, so distinct queries to the same route never
// collide):
//   1. In-flight de-dup — two callers asking for the SAME url while a
//      request for it is already in the air share that one promise instead
//      of each firing their own (the concrete case this fixes: several
//      views' Promise.all-at-top-of-render each independently calling
//      listAllRepos(), which itself fires three GETs of its own).
//   2. A short (~10s) TTL cache for the read that's genuinely a rerun of
//      the same question — "who am I," "what's the server status," "which
//      workspaces exist" are asked by nearly every view/route change and
//      almost never change within a page-to-page navigation. Invalidated
//      by resource FAMILY (see familyOf() below) the instant any mutation
//      touches that family, and wholesale on a workspace switch
//      (app.js's updateContext(), the one place "which workspace" actually
//      changes) since workspace-scoped reads (role-defaults, freshness,
//      notifications, repos...) all become stale at once then.
// A poll loop that intentionally wants a fresh network hit every tick
// (sessionStore.js's adaptive-cadence fetch, notificationsTenant.js's
// poll(), orchestratorTranscript.js's permission-request poll) opts out
// per call via `{ fresh: true }` — that only skips the CACHE READ, not the
// in-flight de-dup (sharing an already-in-flight request is never stale,
// it's just not doing the same network work twice).
//
// BOUNDED. An answer is stored whether or not the read was `fresh` -- a poll keeps the
// entry warm for the views that read the same url without `fresh`, and leaving a fresh answer out would let such a
// read be served an OLDER entry than what the app has already seen. So the map itself is bounded, in storeAnswer():
// an entry past its TTL answers nothing and is dropped at the next write, and at most CACHE_MAX_ENTRIES are kept, the
// oldest written first out. Without it every distinct url stayed until its family was invalidated: the content
// viewer's "Load earlier" (and the build-log poll) left one 64 KiB range per press, for good.
const CACHE_TTL_MS = 10000;
const CACHE_MAX_ENTRIES = 128;
// web/mock/lanes.json is written as of this instant (2026-10-04T15:20:00Z); the /api/lanes mock shifts it to now.
const LANES_MOCK_EPOCH_UNIX = 1791127200;
const cache = new Map(); // path -> { value, expiresAt }
const inFlightGets = new Map(); // path -> Promise<value>

// The resource family a path belongs to, coarse on purpose: invalidating
// too broadly on a mutation just costs a few extra refetches; invalidating
// too narrowly leaves a view showing stale data with no way to know it
// should have refetched. `/api/work/*` (plans/tasks/questions/goals/ledger)
// is deliberately lumped into ONE family — a task PATCH changes its owning
// plan's task_counts, a plan's goal_id edit changes goal contributions, so
// treating those as independently-cacheable families would under-invalidate.
function familyOf(rawPath) {
  const path = rawPath.split('?')[0];
  const parts = path.split('/').filter(Boolean); // ['api', 'workspaces', ...]
  if (parts[0] !== 'api' || !parts[1]) return path;
  if (parts[1] === 'work') return 'api/work';
  return `api/${parts[1]}`;
}

function invalidateFamily(rawPath) {
  const family = familyOf(rawPath);
  for (const key of cache.keys()) {
    if (familyOf(key) === family) cache.delete(key);
  }
}

// app.js's workspace-switch handling calls this — every workspace-scoped
// family goes stale at once when "which workspace" itself changes, so
// clearing everything is the honest, simple answer (as opposed to trying
// to enumerate exactly which families are workspace-scoped and which
// aren't, a distinction that would just bit-rot as new routes are added).
export function clearRequestCache() {
  cache.clear();
  inFlightGets.clear();
  etagAnswers.clear(); // The tagged answers of the polled work routes go with it
}

// The one write into the read cache. The map is kept in the order of writing (a url written again moves to the end),
// which with one TTL is the order of expiry: the expired entries and, at the cap, the oldest live ones are at the front.
function storeAnswer(path, value) {
  const now = Date.now();
  cache.delete(path);
  for (const [key, entry] of cache) {
    if (entry.expiresAt > now && cache.size < CACHE_MAX_ENTRIES) break;
    cache.delete(key);
  }
  cache.set(path, { value, expiresAt: now + CACHE_TTL_MS });
}

// Test seam only (as _debugRequestCount below): how many answers the read cache holds, and its two limits.
export function _debugRequestCache() {
  return { entries: cache.size, maxEntries: CACHE_MAX_ENTRIES, ttlMs: CACHE_TTL_MS };
}

// Test/debug seam only (same precedent as sessionStore.js's own
// _debugSubscriberCount) — the acceptance check ("count
// actual HTTP requests issued on the Settings and Board routes") needs a
// way to observe how many requests actually left this layer, as distinct
// from how many times a view called api.get/post/etc — that's exactly what
// de-dup/caching are supposed to make diverge. Nothing in the app itself
// reads this.
let _debugCount = 0;
export function _debugRequestCount() { return _debugCount; }
export function _debugResetRequestCount() { _debugCount = 0; }

// A window without a token has nothing to ask the daemon — every route but these
// answers 401 "missing-token". /api/me is the sign-in probe and /api/devices/pair is the phone's tokenless redeem.
// Anything else (the bar's session poll, the build-jobs/inbox/notifications feeds, a session view) is refused HERE,
// before any network request: a token-less window would otherwise keep those polls going. The feeds keep
// their timers and resume by themselves the moment a token is stored again (connect.js setToken()).
//
// The refusal is switched on by the app that owns the sign-in (app.js calls requireSignIn() at load): a module imported
// on its own -- a view under test with a stand-in daemon -- keeps talking to whatever answers.
const TOKENLESS_PATHS = new Set(['/api/me', '/api/devices/pair']);
let signInRequired = false;

export function requireSignIn(on = true) { signInRequired = Boolean(on); }

// True when the app requires sign-in and this window has no token (for a caller that bypasses dispatch(), e.g. a stream).
export function isSignedOut() { return signInRequired && !getToken(); }

function needsTokenButHasNone(path) {
  return isSignedOut() && !TOKENLESS_PATHS.has(path.split('?')[0]);
}

async function dispatch(method, path, body, opts) {
  if (modeProbe) await modeProbe; // see modeProbe above: never pick a mode mid-probe
  if (!MOCK && needsTokenButHasNone(path)) {
    throw new ApiError(401, 'no_token', 'Not signed in.');
  }
  _debugCount++;
  return MOCK ? mockRequest(method, path, body) : networkRequest(method, path, body, opts);
}

async function getRequest(path, { fresh = false } = {}) {
  if (!fresh) {
    const hit = cache.get(path);
    if (hit && hit.expiresAt > Date.now()) return clone(hit.value);
  }
  let promise = inFlightGets.get(path);
  if (!promise) {
    promise = dispatch('GET', path).then((value) => {
      storeAnswer(path, value);
      return value;
    });
    promise.finally(() => { inFlightGets.delete(path); }).catch(() => {});
    inFlightGets.set(path, promise);
  }
  return promise.then(clone);
}

async function mutateRequest(method, path, body, opts) {
  try {
    return await dispatch(method, path, body, opts);
  } finally {
    // Invalidate even when the mutation itself failed — a rejected write
    // can still have partially landed server-side (or the caller may retry
    // a corrected version right after); serving a pre-mutation cached read
    // in either case is the wrong kind of "safe."
    invalidateFamily(path);
  }
}

export const api = {
  get: (path, opts) => getRequest(path, opts),
  post: (path, body) => mutateRequest('POST', path, body),
  patch: (path, body) => mutateRequest('PATCH', path, body),
  put: (path, body) => mutateRequest('PUT', path, body),
  // keepalive: the request may outlive the page that sent it (fetch's keepalive), for a drop sent from 'pagehide'.
  // The same headers as every call; the mock answers it like any DELETE.
  del: (path, { keepalive = false } = {}) => mutateRequest('DELETE', path, undefined, keepalive ? { keepalive: true } : undefined),
  // A text/plain body (the wizard's rendered WireGuard configs). NEVER cached or de-duplicated: the
  // phone's config carries that phone's private key, so a read-cache entry would keep it in memory for the TTL.
  // keepBom: the body's bytes decoded with a leading BOM kept — Response.text() drops it, and an exported org chart
  // file must go back out with the bytes its sha256 was taken over.
  getText: (path, { keepBom = false } = {}) => Promise.resolve(modeProbe).then(() => {
    _debugCount++;
    return MOCK ? mockRequest('GET', path) : networkText(path, keepBom);
  }),
};

// Every repo the signed-in principal can see, flattened out of the
// workspace hierarchy the rest of the dashboard uses. Shared by any view
// that has no natural "current workspace" of its own (the atlas' repo
// picker, the file browser) rather than each reimplementing the same
// three-request fan-out.
export async function listAllRepos() {
  const workspaces = await api.get('/api/workspaces');
  const perWorkspace = await Promise.all(
    workspaces.map((ws) => api.get(`/api/workspaces/${ws.slug}/repos`).catch(() => [])));
  const unassigned = await api.get('/api/repos?workspace=none').catch(() => []);

  const rows = [];
  workspaces.forEach((ws, i) => {
    for (const r of perWorkspace[i]) rows.push({ ...r, wsSlug: ws.slug, wsLabel: ws.label, label: `${ws.slug}/${r.repoKey}` });
  });
  for (const r of unassigned) rows.push({ ...r, wsSlug: null, wsLabel: null, label: `${r.repoKey} (unassigned)` });
  return rows;
}

// The Code group's Explorer link falls back gracefully
// through project -> workspace -> workspace-list depending on what's
// currently selected, rather than ever being a dead link. Shared by the
// sidebar (app.js) and the Code group-overview page (groupOverview.js) —
// takes `state` as a plain argument since api.js has no `state` of its own.
//
// The scope (state.scope, the ui/scope.js shape the menu
// passes) leads: a repo scope opens that repo's Explorer directly; under All the
// Explorer has no workspace to open, so the link is the Workspaces list (the pick
// state, one entry per workspace). A repo whose id is not resolved yet falls back
// to its workspace page — never `#/repos/null/browse`.
export function explorerHref(state) {
  if (state.scope?.kind === 'all') return '#/workspaces';
  if (state.project?.id != null) return `#/repos/${state.project.id}/browse`;
  if (state.project?.wsSlug) return `#/workspaces/${state.project.wsSlug}`;
  if (state.workspace) return `#/workspaces/${state.workspace}`;
  return '#/workspaces';
}

// A plain fetch() has no timeout at all: if the connection is already silently dead, a POST could hang
// indefinitely with the send button disabled and no visible error. 20s is generous for
// any real Kaarne route (none do long-running work synchronously) but short
// enough that a genuinely dead connection surfaces as an honest error
// instead of a silent hang.
const REQUEST_TIMEOUT_MS = 20000;

// Attachment bytes. The server authenticates /api with an
// `Authorization: Bearer` header ONLY — there is no cookie and no token query — and a plain
// <img src> / <a href> sends no header, so an attachment url used directly 401s (the broken
// "image.png" placeholder in a channel post; the thread bubble shares the cause).
// So the bytes are fetched here with the header, like every other /api call, and the caller
// shows them from the result: attachmentBlob() is the Blob (open full size / download through an
// object URL), attachmentDataUrl() the same bytes as a data: URL — the one inline image source
// the page CSP (img-src 'self' data:, HttpServer.cpp + index.html) allows; a blob: URL would be
// refused there. The mock keeps what a mock post carried so the browser harness can draw it.
const mockAttachmentBlobs = new Map();
export function mockKeepAttachment(url, mediaType, base64) { mockAttachmentBlobs.set(url, { mediaType, base64 }); }

// The mock twin of ChannelAttachments.cpp: a mock channel post's attachments[{mediaType,data,name}]
// come back as attachments[{n,name,mediaType,bytes,url}] with the route's url shape.
function mockPostAttachments(post, sent) {
  if (!Array.isArray(sent) || !sent.length) return;
  post.attachments = sent.slice(0, 6).map((a, n) => {
    const url = `/api/channels/${post.channelId}/posts/${post.postId}/attachments/${n}`;
    mockKeepAttachment(url, String(a?.mediaType ?? 'application/octet-stream'), String(a?.data ?? ''));
    return { n, name: a?.name || `attachment-${n}`, mediaType: String(a?.mediaType ?? ''), bytes: Math.floor(String(a?.data ?? '').length * 3 / 4), url };
  });
}

// The mock twin of what the question routes do with `attachments` (PATCH a ruling, POST a proposal): at
// most 6 items (the 7th is refused, as the parser does); an item over 7 MB of base64 or not an image is DROPPED, never silently — the
// visible "[attachment not delivered: …]" line is the caller's to append to its text, and `dropped` is the answer's droppedAttachments. A kept
// one is stored behind the route's url (`prefix` + n; n continues after `firstN`) so the mock serves its bytes. The rows have the list shape of
// the real one: [{ n, name, mediaType, bytes, url }].
const MOCK_IMAGE_TYPES = ['image/png', 'image/jpeg', 'image/gif', 'image/webp'];
function mockQuestionImages(items, prefix, firstN = 0) {
  if (items == null) return { rows: [], dropped: [] };
  if (!Array.isArray(items)) throw new ApiError(400, 'bad_request', '`attachments` must be an array.');
  if (items.length > 6) throw new ApiError(400, 'bad_request', 'At most 6 attachments per call.');
  const rows = [];
  const dropped = [];
  for (const it of items) {
    const name = typeof it?.name === 'string' ? it.name : '';
    const mediaType = typeof it?.mediaType === 'string' ? it.mediaType : '';
    const data = typeof it?.data === 'string' ? it.data : '';
    if (data.length > 7 * 1024 * 1024) { dropped.push({ name, mediaType, reason: 'too large' }); continue; }
    if (!MOCK_IMAGE_TYPES.includes(mediaType) || !data || /[^A-Za-z0-9+/=]/.test(data)) { dropped.push({ name, mediaType, reason: 'not a supported image' }); continue; }
    const n = firstN + rows.length;
    const url = `${prefix}${n}`;
    mockKeepAttachment(url, mediaType, data);
    const pad = data.endsWith('==') ? 2 : data.endsWith('=') ? 1 : 0;
    rows.push({ n, name: name || `image-${n + 1}`, mediaType, bytes: Math.max(0, Math.floor((data.length * 3) / 4) - pad), url });
  }
  return { rows, dropped };
}
const mockDroppedLines = (dropped) => dropped.map((x) => `[attachment not delivered: ${x.name || x.mediaType} (${x.reason})]`);

// ---- The mock twin of GET /api/content/roots | dir | file (ContentRoutes.cpp) -----------------
// The files it "has" are web/mock/content.json: paths on a made-up machine, each served from a fixture under
// web/mock/content/ (or, with only `bytes`, a file of that size with no content: what a 413 needs). Folders are implied
// by the paths (`dirs` adds empty ones). Answered as the route answers: a path must be absolute, free of `..` and of
// hidden segments, and inside a root, else ONE 404; a text type is a range of at most 64 KiB that never splits a
// character ({ since, next, size, text, done, mediaType }); a binary type is its bytes whole up to 25 MB, else 413 with
// size and maxBytes; any other type is 415 with size; a folder is a name-sorted list. `denied: <status>` is the one
// MOCK-ONLY entry: that path answers that status (the real route has no per-path 403, auth is the caller's), so the
// viewer's "denied" state can be drawn. Not imitated: the caller's roles (the evidence root is always readable) and repo roots.
const MOCK_CONTENT_BINARY_MAX_BYTES = 25 * 1024 * 1024; // kContentBinaryMaxBytes
const MOCK_CONTENT_TEXT_MIN_BYTES = 4; // kContentTextMinBytes
const MOCK_CONTENT_TEXT_MAX_BYTES = 64 * 1024; // kBuildLogRangeMaxBytes
const MOCK_CONTENT_PATH_MAX = 4096; // kContentPathMaxBytes
// kContentTypes: extension -> [media type, served as text ranges]
const MOCK_CONTENT_TYPES = {
  png: ['image/png', false], jpg: ['image/jpeg', false], jpeg: ['image/jpeg', false], gif: ['image/gif', false], webp: ['image/webp', false],
  pdf: ['application/pdf', false], svg: ['image/svg+xml', false], mp4: ['video/mp4', false], webm: ['video/webm', false],
  mp3: ['audio/mpeg', false], wav: ['audio/wav', false],
  txt: ['text/plain', true], log: ['text/plain', true], md: ['text/markdown', true], markdown: ['text/markdown', true],
  json: ['application/json', true], diff: ['text/x-diff', true], patch: ['text/x-diff', true], csv: ['text/csv', true],
  html: ['text/html', true], htm: ['text/html', true],
};
export const _mockContentTypes = MOCK_CONTENT_TYPES; // test seam: compared with ContentRoutes.cpp's table
// A file the mock "has" beyond content.json, for this page load (as mockKeepAttachment keeps an attachment): a test hands in
// bytes it made itself -- a document larger than the viewer's 1 MiB read, which is not worth a file of that size in the
// repo. Served by the same rules as every other file (it must lie inside a root; its folder lists it).
export async function mockKeepContentFile(rawPath, data) {
  const world = await mockContentWorld();
  const path = mockContentPath(rawPath);
  if (!path) throw new Error(`mockKeepContentFile: not an absolute path: ${rawPath}`);
  world.files.set(mockContentKey(path), { path, fixture: null, bytes: null, denied: null, data: typeof data === 'string' ? new TextEncoder().encode(data) : data });
  world.addDir(mockContentParent(path));
}
// A repository checkout the mock "has" beyond content.json, for this page load: /api/content/roots names it
// as { repoId, localRoot } and its folder becomes a root the file / dir routes read under, as ContentRoutes.cpp does for a
// repository with a local_root. Its files are kept with mockKeepContentFile.
export async function mockKeepContentRepo(repoId, rawRoot) {
  const world = await mockContentWorld();
  const root = mockContentPath(rawRoot);
  if (!root) throw new Error(`mockKeepContentRepo: not an absolute path: ${rawRoot}`);
  world.spec = { ...world.spec, repos: [...(world.spec.repos ?? []), { repoId, localRoot: rawRoot }] };
  world.roots.push(root);
  world.addDir(root);
}
let mockContentWorldPromise = null;
const mockContentFixtures = new Map(); // fixture name -> Promise<Uint8Array>

const mockContentNotFound = () => new ApiError(404, 'not_found', 'No such content.');
// The case rule the mock claims (a Windows drive path folds) and the parent of a "/"-spelled path.
const mockContentKey = (path) => (/^[A-Za-z]:/.test(path) ? path.toLowerCase() : path);
const mockContentParent = (path) => { const i = path.lastIndexOf('/'); return i > 0 ? path.slice(0, i) : '/'; };

// A path in its one spelling ("D:/a/b", "/a/b"), or null for what the route refuses before it reads a disk.
function mockContentPath(raw) {
  if (typeof raw !== 'string' || !raw || raw.length > MOCK_CONTENT_PATH_MAX || /[\u0000-\u001f\u007f]/.test(raw)) return null;
  const s = raw.replace(/\\/g, '/');
  if (s.startsWith('//')) return null; // UNC and device paths
  const drive = /^[A-Za-z]:(?=\/)/.exec(s);
  if (!drive && !s.startsWith('/')) return null;
  if (drive && s.indexOf(':', 2) >= 0) return null; // an alternate data stream
  const segments = [];
  for (const part of s.slice(drive ? 2 : 0).split('/')) {
    if (!part || part === '.') continue;
    if (part === '..') return null;
    segments.push(part);
  }
  return `${drive ? drive[0] : ''}/${segments.join('/')}`.replace(/(.)\/$/, '$1');
}

function mockContentFixture(name) {
  if (!mockContentFixtures.has(name)) {
    mockContentFixtures.set(name, fetch(`./mock/content/${name}`).then(async (res) => {
      if (!res.ok) throw new ApiError(500, 'mock_missing', `mock/content/${name} not found`);
      return new Uint8Array(await res.arrayBuffer());
    }));
  }
  return mockContentFixtures.get(name);
}

function mockContentWorld() {
  mockContentWorldPromise ??= loadJson('content').then((spec) => {
    const roots = [spec.evidence, ...(spec.buildLogs ?? []), ...(spec.repos ?? []).map((r) => r.localRoot)].filter(Boolean).map(mockContentPath);
    const files = new Map(); // key -> { path, fixture, bytes, denied }
    const dirs = new Map(); // key -> path: every folder up to the root of the filesystem
    const addDir = (path) => {
      for (let d = path; !dirs.has(mockContentKey(d)); d = mockContentParent(d)) {
        dirs.set(mockContentKey(d), d);
        if (mockContentParent(d) === d) break;
      }
    };
    roots.forEach(addDir);
    for (const f of spec.files ?? []) {
      const path = mockContentPath(f.path);
      files.set(mockContentKey(path), { path, fixture: f.fixture ?? null, bytes: f.bytes ?? null, denied: f.denied ?? null });
      addDir(mockContentParent(path));
    }
    (spec.dirs ?? []).forEach((d) => addDir(mockContentPath(d)));
    return { spec, roots, files, dirs, addDir };
  });
  return mockContentWorldPromise;
}

// Rules 1-3: the spelling of a path a request may read, or null (the 404).
function mockContentLocate(world, raw) {
  const path = mockContentPath(raw);
  if (!path) return null;
  const key = mockContentKey(path);
  let best = null;
  for (const root of world.roots) {
    const rootKey = mockContentKey(root);
    if ((key === rootKey || key.startsWith(`${rootKey}/`)) && (!best || rootKey.length > best.length)) best = rootKey;
  }
  if (best === null) return null;
  if (key.slice(best.length).split('/').some((part) => part.startsWith('.'))) return null; // nothing hidden below the root
  return { path, key };
}

// How many bytes at the end are the start of a character the slice does not finish (utf8_incomplete_suffix_length).
function mockUtf8IncompleteSuffix(bytes) {
  for (let k = 1; k <= 3 && k <= bytes.length; k += 1) {
    const c = bytes[bytes.length - k];
    if ((c & 0xc0) === 0x80) continue;
    const need = c >= 0xf0 && c <= 0xf4 ? 4 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xc2 && c <= 0xdf ? 2 : 1;
    return need > k ? k : 0;
  }
  return 0;
}

// read_build_log_range(final = true): from `since` up to maxBytes, cut back to a character boundary unless it is the end of the file.
function mockContentRange(bytes, size, since, maxBytes, mediaType) {
  const start = Math.min(since, size);
  const limit = Math.min(Math.max(maxBytes, MOCK_CONTENT_TEXT_MIN_BYTES), MOCK_CONTENT_TEXT_MAX_BYTES);
  let slice = bytes.subarray(start, Math.min(start + limit, size));
  if (start + slice.length < size) slice = slice.subarray(0, slice.length - mockUtf8IncompleteSuffix(slice));
  const next = start + slice.length;
  return { since: start, next, size, text: new TextDecoder('utf-8', { ignoreBOM: true }).decode(slice), done: next >= size, mediaType };
}

// -> { text } (the JSON range) or { bytes, mediaType }; a refusal is thrown.
async function mockContentFile(q) {
  const world = await mockContentWorld();
  const uint = (name) => {
    if (!q.has(name)) return null;
    if (!/^\d+$/.test(q.get(name))) throw new ApiError(400, 'bad_request', '`since` and `maxBytes` must be non-negative integers.');
    return Number(q.get(name));
  };
  const since = uint('since');
  const maxBytes = uint('maxBytes');
  if (!q.has('path')) throw new ApiError(400, 'bad_request', 'Pass ?path=<absolute path>.');
  const at = mockContentLocate(world, q.get('path'));
  const entry = at ? world.files.get(at.key) : null;
  if (!entry) throw mockContentNotFound(); // unknown, outside every root, hidden, or a folder
  if (entry.denied) throw new ApiError(entry.denied, 'forbidden', 'Forbidden.');
  const bytes = entry.data ?? (entry.fixture ? await mockContentFixture(entry.fixture) : new Uint8Array(0));
  const size = entry.bytes ?? bytes.length;
  const type = MOCK_CONTENT_TYPES[(/\.([^./]+)$/.exec(entry.path)?.[1] ?? '').toLowerCase()];
  if (!type) throw new ApiError(415, 'unsupported_type', 'Kaarne does not serve this file type.', { size });
  if (type[1]) return { text: mockContentRange(bytes, size, since ?? 0, maxBytes ?? MOCK_CONTENT_TEXT_MAX_BYTES, type[0]) };
  if (size > MOCK_CONTENT_BINARY_MAX_BYTES) {
    throw new ApiError(413, 'too_large', `The file is larger than the ${MOCK_CONTENT_BINARY_MAX_BYTES / (1024 * 1024)} MB limit for a file served whole.`,
      { size, maxBytes: MOCK_CONTENT_BINARY_MAX_BYTES });
  }
  return { bytes, mediaType: type[0] };
}

async function mockContentDir(q) {
  const world = await mockContentWorld();
  if (!q.has('path')) throw new ApiError(400, 'bad_request', 'Pass ?path=<absolute path>.');
  const at = mockContentLocate(world, q.get('path'));
  if (!at || !world.dirs.has(at.key)) throw mockContentNotFound();
  const modifiedAt = world.spec.modifiedAt ?? null;
  const here = (path) => mockContentKey(mockContentParent(path)) === at.key && !path.slice(path.lastIndexOf('/') + 1).startsWith('.');
  const nameOf = (path) => path.slice(path.lastIndexOf('/') + 1);
  const files = [...world.files.values()].filter((f) => here(f.path) && !f.denied);
  const entries = await Promise.all(files.map(async (f) => ({
    name: nameOf(f.path), kind: 'file', bytes: f.bytes ?? f.data?.length ?? (f.fixture ? (await mockContentFixture(f.fixture)).length : 0), modifiedAt,
  })));
  for (const d of world.dirs.values()) if (d !== '/' && here(d)) entries.push({ name: nameOf(d), kind: 'dir', bytes: null, modifiedAt });
  entries.sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));
  return { entries, truncated: false };
}

async function mockContentRoute(p, q) {
  if (p === '/api/content/roots') {
    const { spec } = await mockContentWorld();
    return { evidence: spec.evidence ?? null, buildLogs: spec.buildLogs ?? [], repos: spec.repos ?? [] };
  }
  if (p === '/api/content/dir') return mockContentDir(q);
  // /file through api.get: a text type is the JSON range; a binary type's bytes are no JSON (the network layer answers null for them)
  return (await mockContentFile(q)).text ?? null;
}

// The mock twin of POST | DELETE /api/content/views (ContentRoutes.cpp): a view of an html / htm / xhtml file
// the content routes may read, mode "balanced" or "interactive" -> { viewId, url, expiresAt, endsAt, mode } (endsAt, the
// absolute end 30 minutes after it was made; expiresAt, the idle deadline as of now); DELETE takes the id in the query (or the
// body), never the path, and answers null (204), or the one 404 for an id it does not hold. NOT imitated: the daemon serves the
// page's folder under /content-view/<id>/ with the Balanced header set; a static page server cannot, so the mock answers a view
// only for a page backed by a fixture under web/mock/content/ and points its url at that fixture's own folder (a file kept with
// mockKeepContentFile has no folder to serve: the one 404, as a daemon that will not serve it). The expiry and the per-principal
// cap are not imitated, and neither is the header set of either mode (an Interactive view's url is the same static fixture: only
// the viewer's <iframe sandbox="allow-scripts"> isolates it here).
const MOCK_CONTENT_VIEW_TYPES = /\.(?:html?|xhtml)$/i;
const mockContentViewIds = new Map(); // viewId -> { path }
export const _mockContentViewIds = mockContentViewIds; // test seam: which views are live
async function mockContentViewRoute(method, body, q) {
  if (method === 'DELETE') {
    const id = q.get('viewId') ?? body?.viewId;
    if (typeof id !== 'string' || !mockContentViewIds.delete(id)) throw mockContentNotFound();
    return null;
  }
  if (typeof body?.path !== 'string') throw new ApiError(400, 'bad_request', 'Pass {"path": <absolute path>, "mode": "balanced" | "interactive"}.');
  if (body.mode !== 'balanced' && body.mode !== 'interactive') throw new ApiError(400, 'bad_request', 'mode must be "balanced" or "interactive".');
  const world = await mockContentWorld();
  const at = mockContentLocate(world, body.path);
  const entry = at ? world.files.get(at.key) : null;
  if (!entry || entry.denied) throw mockContentNotFound();
  if (!MOCK_CONTENT_VIEW_TYPES.test(entry.path)) throw new ApiError(415, 'unsupported_type', 'A view is made of an html page.');
  if (!entry.fixture) throw mockContentNotFound();
  const viewId = Array.from(crypto.getRandomValues(new Uint8Array(32)), (b) => b.toString(16).padStart(2, '0')).join('');
  mockContentViewIds.set(viewId, { path: entry.path, mode: body.mode });
  const url = `/mock/content/${entry.fixture.split('/').map(encodeURIComponent).join('/')}`;
  const now = Date.now();
  return { viewId, url, expiresAt: new Date(now + 10 * 60 * 1000).toISOString(), endsAt: new Date(now + 30 * 60 * 1000).toISOString(), mode: body.mode };
}

// The mock twin of POST /api/content/resolve (ContentRoutes.cpp): where a note's [[links]] point. `from` is
// read as /file reads a path (else the ONE 404 for the whole request); each target is tried against the root of the repo `from` lies
// in, then the document's own folder, then a file of that name (or trailing path) anywhere under that root, without regard to letter
// case: one hit = found, several = ambiguous (sorted, at most 8), none = none. A target with no extension of a served type is tried
// as `<target>.md` first, then as spelled. NOT imitated: the git-ignore filter (the mock world has no work tree), the walk bounds.
const MOCK_RESOLVE_MAX_TARGETS = 64;
const MOCK_RESOLVE_MAX_CANDIDATES = 8;
async function mockContentResolveRoute(body) {
  const targets = body?.targets;
  if (typeof body?.from !== 'string' || !Array.isArray(targets) || targets.length > MOCK_RESOLVE_MAX_TARGETS || targets.some((t) => typeof t !== 'string')) {
    throw new ApiError(400, 'bad_request', 'Pass {"from": <absolute path of the document>, "targets": [<up to 64 names>]}.');
  }
  const world = await mockContentWorld();
  const at = mockContentLocate(world, body.from);
  const here = at ? world.files.get(at.key) : null;
  if (!here || here.denied) throw mockContentNotFound();
  const typeOfPath = (path) => MOCK_CONTENT_TYPES[(/\.([^./]+)$/.exec(path)?.[1] ?? '').toLowerCase()];
  if (!typeOfPath(here.path)) throw mockContentNotFound();
  let rootKey = null;
  for (const root of world.roots) {
    const k = mockContentKey(root);
    if ((at.key === k || at.key.startsWith(`${k}/`)) && (rootKey === null || k.length > rootKey.length)) rootKey = k;
  }
  const root = world.roots.find((r) => mockContentKey(r) === rootKey);
  const folder = mockContentParent(here.path);
  const servable = (path) => {
    const hit = mockContentLocate(world, path);
    const entry = hit ? world.files.get(hit.key) : null;
    return entry && !entry.denied && typeOfPath(entry.path) ? entry.path : null;
  };
  const join = (base, rel) => {
    const out = base.split('/');
    for (const part of rel.split('/')) {
      if (part === '' || part === '.') continue;
      if (part === '..') out.pop(); else out.push(part);
    }
    return out.join('/');
  };
  const results = targets.map((raw) => {
    const t = raw.trim().split(String.fromCharCode(92)).join('/');
    // eslint-disable-next-line no-control-regex
    if (!t || t.length > 512 || /[\u0000-\u001f:]/.test(t)) return { target: raw, status: 'none' };
    const variants = typeOfPath(t) ? [t] : [`${t}.md`, t];
    for (const via of ['root', 'document']) {
      for (const v of variants) {
        const path = servable(join(via === 'root' ? root : folder, v));
        if (path) return { target: raw, status: 'found', path, via };
      }
    }
    for (const v of variants) {
      if (v.split('/').includes('..')) continue;
      const want = v.toLowerCase();
      const hits = [];
      for (const entry of world.files.values()) {
        const rel = mockContentKey(entry.path).startsWith(`${rootKey}/`) ? entry.path.slice(root.length + 1) : null;
        if (rel === null || rel.split('/').some((part) => part.startsWith('.'))) continue;
        const lower = rel.toLowerCase();
        if ((lower === want || lower.endsWith(`/${want}`)) && servable(entry.path)) hits.push(entry.path);
      }
      hits.sort();
      if (hits.length === 1) return { target: raw, status: 'found', path: hits[0], via: 'name' };
      if (hits.length > 1) return { target: raw, status: 'ambiguous', candidates: hits.slice(0, MOCK_RESOLVE_MAX_CANDIDATES) };
    }
    return { target: raw, status: 'none' };
  });
  return { results, walkTruncated: false };
}

// /file through attachmentBlob: a binary type's bytes, or a text type's JSON body, as the route sends them.
async function mockContentBlob(path) {
  const read = await mockContentFile(new URL(path, 'http://mock.invalid').searchParams);
  return read.text ? new Blob([JSON.stringify(read.text)], { type: 'application/json' }) : new Blob([read.bytes], { type: read.mediaType });
}

// The mock twin of GET/PUT /api/instance/reap-settings
// (ApiRoutes.cpp): same shape, same bounds, same refusal text and the same "validate every
// field first, write nothing on a refusal" order. Exported for reapSettings.test.mjs.
export function mockReapSettingsDefaults() {
  const entry = (value, envVar, configKey, extra = {}) => ({ value, source: 'default', envVar, configKey, readOnly: false, ...extra });
  return {
    worktreeReapEnabled: entry(false, 'KAARNE_SESSION_REAP_ENABLED', 'session_reap_enabled', { default: false }),
    worktreeReapAfterHours: entry(24, 'KAARNE_SESSION_REAP_AFTER_HOURS', 'session_reap_after_hours', { default: 24, min: 24, max: 8760, legacyOff: false }),
    buildReapMode: entry('manual', 'KAARNE_BUILD_REAP', 'build_reap', { default: 'manual', options: ['auto', 'manual'] }),
    buildReapAfterHours: entry(24, 'KAARNE_BUILD_REAP_AFTER_HOURS', 'build_reap_after_hours', { default: 24, min: 24, max: 8760 }),
    reapRunIntervalHours: entry(24, 'KAARNE_REAP_RUN_INTERVAL_HOURS', 'reap_run_interval_hours', { default: 24, min: 0.25, max: 168 }),
    quickChatScratchReapDays: entry(7, 'KAARNE_QUICK_CHAT_SCRATCH_REAP_DAYS', 'quick_chat_scratch_reap_days', { default: 7, min: 0, max: 3650 }),
  };
}

// The mock twins of GET/PUT /api/instance/session-caps and GET/PUT
// /api/instance/index-settings (ApiRoutes.cpp): same shape, same bounds, same refusal text and the same
// "validate every field first, write nothing on a refusal" order, so the Gate & build and Indexing cards draw
// (and refuse) the same way in demo mode. Neither real route names a `field` in its error — the card finds the
// field from the message's first word, as it does against the real server. Exported for gateBuild.test.mjs.
export const MOCK_SESSION_CAP_MIN = 1; // Storage::kMinSessionCap
export const MOCK_SESSION_CAP_MAX = 128; // Storage::kMaxSessionCap
export function mockSessionCapsDefaults() {
  return { maxRunningSessions: 16, maxChildrenPerParent: 8, min: MOCK_SESSION_CAP_MIN, max: MOCK_SESSION_CAP_MAX };
}
export function mockApplySessionCaps(current, body) {
  const next = { ...current };
  for (const key of ['maxRunningSessions', 'maxChildrenPerParent']) {
    if (!(key in body)) continue;
    const value = body[key];
    if (typeof value !== 'number' || !Number.isInteger(value)) throw new ApiError(400, 'bad_request', `${key} must be a whole number.`);
    if (value < MOCK_SESSION_CAP_MIN || value > MOCK_SESSION_CAP_MAX) {
      throw new ApiError(400, 'bad_request', `${key} must be between ${MOCK_SESSION_CAP_MIN} and ${MOCK_SESSION_CAP_MAX}.`);
    }
    next[key] = value;
  }
  return next;
}
// The mock twin of GET/PUT /api/instance/auto-resume
// (ApiRoutes.cpp + Storage/AutoResumeSettings.cpp): the ruled defaults, the same refusal words (each starts with the
// setting's own name, which is how the Auto-resume card finds its field), "validate everything first, write nothing
// on a refusal", and `cancelledScheduled` (0 in the mock). Exported for gateBuild.test.mjs.
export const MOCK_AUTO_RESUME_LIMITS = { delayMinMinutes: 1, delayMaxMinutes: 1440, maxAttempts: 10, perDayMin: 1, perDayMax: 100 };
export function mockAutoResumeDefaults() {
  return {
    enabled: true, delaysMinutes: '5,10,15', roles: 'all', maxPerSessionPerDay: 6, usageCap: 'resume_at_reset', childrenNotice: 'on_gave_up',
    limits: { ...MOCK_AUTO_RESUME_LIMITS },
  };
}
export function mockParseAutoResumeDelays(text) {
  const lim = MOCK_AUTO_RESUME_LIMITS;
  const how = `a comma-separated list of whole minutes between ${lim.delayMinMinutes} and ${lim.delayMaxMinutes}, like "5,10,15"`;
  const items = String(text).split(',').map((item) => item.trim());
  for (const item of items) {
    if (item === '') throw new ApiError(400, 'bad_request', `auto_resume_delays_minutes must be ${how}; it has an empty item`);
    if (!/^-?\d+$/.test(item)) throw new ApiError(400, 'bad_request', `auto_resume_delays_minutes item "${item}" is not a whole number of minutes; it must be ${how}`);
    const value = Number(item);
    if (value < lim.delayMinMinutes || value > lim.delayMaxMinutes) throw new ApiError(400, 'bad_request', `auto_resume_delays_minutes item "${item}" is out of range; it must be ${how}`);
  }
  if (items.length > lim.maxAttempts) {
    throw new ApiError(400, 'bad_request', `auto_resume_delays_minutes lists ${items.length} attempts; at most ${lim.maxAttempts} (the count is the cap)`);
  }
  return items.map(Number).join(',');
}
export function mockApplyAutoResume(current, body) {
  const next = { ...current };
  const choices = { roles: ['all', 'leads'], usageCap: ['notify_only', 'resume_at_reset'], childrenNotice: ['never', 'on_gave_up', 'on_first_error'] };
  const names = { enabled: 'auto_resume_enabled', delaysMinutes: 'auto_resume_delays_minutes', roles: 'auto_resume_roles', maxPerSessionPerDay: 'auto_resume_max_per_session_per_day', usageCap: 'auto_resume_usage_cap', childrenNotice: 'auto_resume_children_notice' };
  const lim = MOCK_AUTO_RESUME_LIMITS;
  if ('enabled' in body) {
    if (typeof body.enabled !== 'boolean') throw new ApiError(400, 'bad_request', `${names.enabled} must be a boolean.`);
    next.enabled = body.enabled;
  }
  if ('maxPerSessionPerDay' in body) {
    const value = body.maxPerSessionPerDay;
    if (typeof value !== 'number' || !Number.isInteger(value)) throw new ApiError(400, 'bad_request', `${names.maxPerSessionPerDay} must be a whole number.`);
    if (value < lim.perDayMin || value > lim.perDayMax) throw new ApiError(400, 'bad_request', `${names.maxPerSessionPerDay} must be a whole number ${lim.perDayMin}-${lim.perDayMax}`);
    next.maxPerSessionPerDay = value;
  }
  for (const key of ['delaysMinutes', 'roles', 'usageCap', 'childrenNotice']) {
    if (!(key in body)) continue;
    if (typeof body[key] !== 'string') throw new ApiError(400, 'bad_request', `${names[key]} must be a string.`);
    if (key === 'delaysMinutes') next.delaysMinutes = mockParseAutoResumeDelays(body[key]);
    else if (!choices[key].includes(body[key])) {
      const list = choices[key].length === 2 ? choices[key].join(' or ') : `${choices[key].slice(0, -1).join(', ')} or ${choices[key].at(-1)}`;
      throw new ApiError(400, 'bad_request', `${names[key]} must be ${list}, got "${body[key]}"`);
    } else next[key] = body[key];
  }
  return next;
}
// The walk budget is drawn env-sourced (the mock shows that reading — read-only, the
// variable's NAME as a warning badge).
export function mockIndexSettingsDefaults() {
  return {
    indexMaxDepth: { value: 32, source: 'default', envVar: 'KAARNE_INDEX_MAX_DEPTH', readOnly: false, default: 32, min: 1, max: 256 },
    indexWalkBudgetEntries: { value: 200000, source: 'env', envVar: 'KAARNE_INDEX_WALK_BUDGET_ENTRIES', readOnly: true, default: 200000, min: 1000, max: 10000000 },
  };
}
export function mockApplyIndexSettings(current, body) {
  const next = structuredClone(current);
  for (const key of ['indexMaxDepth', 'indexWalkBudgetEntries']) {
    if (!(key in body)) continue;
    const value = body[key];
    const setting = next[key];
    if (typeof value !== 'number' || !Number.isInteger(value)) throw new ApiError(400, 'bad_request', `${key} must be a whole number.`);
    if (value < setting.min || value > setting.max) throw new ApiError(400, 'bad_request', `${key} must be between ${setting.min} and ${setting.max}.`);
    if (setting.readOnly) {
      throw new ApiError(409, 'env_managed', `${key} is set by the ${setting.envVar} environment variable and is read-only here; change or unset the variable instead.`);
    }
  }
  for (const key of ['indexMaxDepth', 'indexWalkBudgetEntries']) {
    if (key in body) Object.assign(next[key], { value: body[key], source: 'config' });
  }
  return next;
}

// The mock twin of GET/PUT /api/instance/test-pg-root (ApiRoutes.cpp; admin only, both verbs): body
// {"testPgRoot": string}, "" clears. The refusal texts are Storage::set_instance_test_pg_root's own (the route answers
// them 400 bad_request), checked length -> control characters -> absolute path; nothing is written on a refusal.
export const MOCK_TEST_PG_ROOT_MAX = 1024; // Storage::kMaxTestPgRootLength
export function mockApplyTestPgRoot(body) {
  if (typeof body?.testPgRoot !== 'string') throw new ApiError(400, 'bad_request', 'testPgRoot must be a string.');
  const root = body.testPgRoot;
  if (root.length > MOCK_TEST_PG_ROOT_MAX) {
    throw new ApiError(400, 'bad_request', `test_pg_root must be at most ${MOCK_TEST_PG_ROOT_MAX} characters`);
  }
  // eslint-disable-next-line no-control-regex
  if (/[\u0000-\u001f\u007f]/.test(root)) {
    throw new ApiError(400, 'bad_request', 'test_pg_root must not contain control characters or line breaks');
  }
  if (root !== '' && !/^(?:[A-Za-z]:[\\/]|[\\/])/.test(root)) {
    throw new ApiError(400, 'bad_request',
      `test_pg_root must be an absolute path (the Postgres installation root holding bin/ and include/), got "${root}"`);
  }
  return root;
}

// The mock twins of GET/PUT /api/instance/build-settings and GET /api/instance/machine (ApiRoutes.cpp):
// same shape, bounds, refusal text (+ `field`, as the real route sends) and validate-everything-first order.
export const GIB = 1024 ** 3;
export function mockBuildSettingsDefaults() {
  const entry = (value, envVar, configKey, min, max, extra = {}) => ({ value, source: 'default', envVar, configKey, readOnly: false, default: value, min, max, ...extra });
  return {
    testConcurrency: entry(1, 'KAARNE_TEST_CONCURRENCY', 'test_concurrency', 1, 64),
    buildConcurrency: entry(2, 'KAARNE_BUILD_CONCURRENCY', 'build_concurrency', 1, 64),
    webTestConcurrency: entry(2, 'KAARNE_WEB_TEST_CONCURRENCY', 'web_test_concurrency', 1, 64),
    gateSlots: entry(4, 'KAARNE_TEST_CONCURRENCY_CONCURRENT', 'test_concurrency_concurrent', 1, 64),
    maxWorktreesPerRepo: entry(8, 'KAARNE_MAX_WORKTREES_PER_REPO', 'max_worktrees_per_repo', 0, 128),
    buildBudgetBytes: entry(40 * GIB, 'KAARNE_BUILD_BUDGET_BYTES', 'build_budget_bytes', GIB, 64 * 1024 * GIB),
    censusIntervalSeconds: entry(300, 'KAARNE_CENSUS_INTERVAL_SECONDS', 'census_interval_seconds', 30, 86400),
    censusPauseDuringGate: { value: true, source: 'default', envVar: 'KAARNE_CENSUS_PAUSE_DURING_GATE', configKey: 'census_pause_during_gate', readOnly: false, default: true },
  };
}
export const MOCK_BUILD_INT_KEYS = ['testConcurrency', 'buildConcurrency', 'webTestConcurrency', 'gateSlots', 'maxWorktreesPerRepo',
  'buildBudgetBytes', 'censusIntervalSeconds'];
export function mockApplyBuildSettings(current, body) {
  const next = structuredClone(current);
  const refuse = (field, message, status = 400, code = 'bad_request') => {
    const err = new ApiError(status, code, message);
    err.field = field;
    throw err;
  };
  const writable = (key) => {
    if (next[key].readOnly) refuse(key, `${key} is set by the ${next[key].envVar} environment variable and is read-only here; change or unset the variable instead.`, 409, 'env_managed');
  };
  const writes = [];
  for (const key of MOCK_BUILD_INT_KEYS) {
    if (!(key in body)) continue;
    const value = body[key];
    if (typeof value !== 'number' || !Number.isInteger(value)) refuse(key, `${key} must be a whole number.`);
    if (value < next[key].min || value > next[key].max) refuse(key, `${key} must be between ${next[key].min} and ${next[key].max}.`);
    writable(key);
    writes.push([key, value]);
  }
  if ('censusPauseDuringGate' in body) {
    if (typeof body.censusPauseDuringGate !== 'boolean') refuse('censusPauseDuringGate', 'censusPauseDuringGate must be true or false.');
    writable('censusPauseDuringGate');
    writes.push(['censusPauseDuringGate', body.censusPauseDuringGate]);
  }
  for (const [key, value] of writes) Object.assign(next[key], { value, source: 'config' });
  return next;
}
export function mockMachine() {
  const row = (path, source, envVar, configKey) => ({ path, source, envVar, configKey });
  return {
    gateLockDir: row('C:/Projects/ws/build/.gate-lock', 'default', 'KAARNE_GATE_LOCK_DIR', 'gate_lock_dir'),
    buildRoot: row('C:/Projects/ws/build', 'config', 'KAARNE_BUILD_ROOT', 'build_root'),
    cacheRoot: row('C:/Projects/ws/cache', 'config', 'KAARNE_CACHE_ROOT', 'cache_root'),
    worktreesRoot: row('C:/Projects/ws/worktrees', 'config', 'KAARNE_WORKTREES_ROOT', 'worktrees_root'),
  };
}

// The mock twin of GET /api/instance/remote-access (admin + loopback only on the real route; built in
// src/kaarne/RemoteAccess/*). One fixture per detection state, in the report's shape: state, wireguard,
// tunnels, adapter, daemon, and `record` (the public half of <KAARNE_HOME>/remote-access.json: no private key ever)
// from the state the wizard would have left behind. The mock answers `d.remoteAccessState` (default 'tunnel_up');
// a design/QA session sets it to see the other three cards. Exported for settingsRemoteAccess.test.mjs.
export const MOCK_REMOTE_ACCESS_STATES = ['not_installed', 'installed_no_tunnel', 'tunnel_down', 'tunnel_up'];
export function mockRemoteAccess(state = 'tunnel_up', seen = null) {
  // daemon.reachableOverTunnel / note follow src/kaarne/RemoteAccess/Status.cpp daemon_reach (non-loopback bind, lanScope mobile).
  const daemon = {
    bind: '0.0.0.0', port: 8779, lanScope: 'mobile', reachableOverTunnel: true,
    note: 'daemon binds 0.0.0.0:8779, KAARNE_LAN_SCOPE=mobile -> tunnel peers get the phone surface only',
  };
  const wireguard = { found: true, version: '0.5.3', path: 'C:\Program Files\WireGuard\wireguard.exe' };
  const record = {
    tunnelName: 'kaarne', subnet: '10.77.0.0/24', port: 51820, endpointHost: 'home.example.net',
    peers: [
      { label: 'Android', address: '10.77.0.2/32', publicKey: 'hJ2vK8mQw1sLx0Zt3Yb7Nc5dRe4UfGa6PoIiXh9QkAk=', createdAt: '2026-10-26T09:00:00Z' },
      { label: 'Linux phone', address: '10.77.0.3/32', publicKey: 'Rt0cWm5nBv2Xz8LqJd1HsYk7PaE3UgFo4IiTe6CyLm4=', createdAt: '2026-10-26T09:05:00Z' },
    ],
  };
  switch (state) {
    case 'not_installed':
      return { state, wireguard: { found: false, version: null, path: null }, tunnels: [], adapter: { present: false, address: null }, daemon, record: null };
    case 'installed_no_tunnel':
      return {
        state, wireguard, tunnels: [{ name: 'WireGuardTunnel$work-vpn', serviceState: 'running', isKaarne: false }],
        adapter: { present: false, address: null }, daemon, record: null,
      };
    case 'tunnel_down':
      return {
        state, wireguard, tunnels: [{ name: 'WireGuardTunnel$kaarne', serviceState: 'stopped', isKaarne: true }],
        adapter: { present: false, address: null }, daemon, record,
      };
    default:
      return {
        state: 'tunnel_up', wireguard, tunnels: [{ name: 'WireGuardTunnel$kaarne', serviceState: 'running', isKaarne: true }],
        adapter: { present: true, address: '10.77.0.1/24' }, daemon, record,
        // The report's own view of the peers (Status.cpp to_json): seenOverTunnel is null (never) or the matched device row's
        // last_used_at in SQLite's bare UTC form "YYYY-MM-DD HH:MM:SS", with deviceLabel only when seen. `peersSeen` counts them.
        // Default: Android was seen 3 minutes ago via the device 'Pixel', Linux phone never. A test or QA session passes `seen`
        // ({ <label>: {at, deviceLabel} }, {} = nobody seen) to change that.
        ...mockPeerReport(record, seen ?? { Android: { at: mockSqliteUtc(Date.now() - 3 * 60 * 1000), deviceLabel: 'Pixel' } }),
      };
  }
}
export function mockSqliteUtc(ms) { return new Date(ms).toISOString().slice(0, 19).replace('T', ' '); }
function mockPeerReport(record, seen) {
  const peers = record.peers.map((p) => {
    const hit = seen?.[p.label];
    return hit ? { label: p.label, address: p.address, seenOverTunnel: hit.at, deviceLabel: hit.deviceLabel } : { label: p.label, address: p.address, seenOverTunnel: null };
  });
  return { peers, peersSeen: peers.filter((p) => p.seenOverTunnel).length, handshakes: 'not_read', wgShowCommand: 'wg show kaarne' };
}

// The mock twins of the wizard's routes. POST /api/instance/remote-access/session,
// GET .../session/:id/phone/:label/config (text/plain, carries that phone's PRIVATE key), GET .../session/:id/pc/config
// (text/plain, key masked), DELETE .../session/:id. POST .../classify-wan {address} -> {class}. The install routes (shapes assumed
// until they merge): POST .../session/:id/install -> {path, expiresAt}, POST .../session/:id/install/cleanup ->
// {deleted, tempFile:{present}, recordWritten, recordReason?}, GET .../remove-plan -> {lines[]}, DELETE .../record
// -> {deleted:true} or 404 not_found when there is no record, and `tempFile{present}` on the report. The
// `firewallRule{name, state:'present'|'absent'|'unavailable'|'not_applicable', reason?, enabled?, remoteIp?, protocol?, localPort?}`
// (src/kaarne/RemoteAccess/Status.hpp) rides on the report too (null on the real daemon until it is wired). The mock keys are obvious fakes ("MOCK-...").
const MOCK_FIREWALL_RULE = 'Kaarne mobile over WireGuard';
function mockWizardState(d) {
  d.remoteAccessWizard ??= { sessions: new Map(), installed: false, polls: 0, tempFile: false, firewallReads: 0, counter: 0 };
  return d.remoteAccessWizard;
}
export function mockRemoteAccessReport(d) {
  const w = mockWizardState(d);
  if (w.installed && d.remoteAccessState !== 'tunnel_up' && ++w.polls >= 2) d.remoteAccessState = 'tunnel_up';
  const report = mockRemoteAccess(d.remoteAccessState, d.remoteAccessSeen);
  if (w.installed) w.firewallReads += 1;
  return {
    ...report,
    tempFile: { present: w.tempFile },
    firewallRule: w.firewallReads >= 2
      ? { name: MOCK_FIREWALL_RULE, state: 'present', enabled: true, remoteIp: '10.77.0.0/255.255.255.0', protocol: 'TCP', localPort: '8779' }
      : { name: MOCK_FIREWALL_RULE, state: 'absent' },
  };
}
function mockWanClass(address) {
  const m = String(address ?? '').trim().match(/^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/);
  if (!m) return 'invalid';
  const [a, b, c, e] = m.slice(1).map(Number);
  if ([a, b, c, e].some((n) => n > 255)) return 'invalid';
  if (a === 100 && b >= 64 && b <= 127) return 'cgnat';
  if (a === 10 || (a === 172 && b >= 16 && b <= 31) || (a === 192 && b === 168)) return 'private';
  if (a === 127 || a === 0 || a >= 224 || (a === 169 && b === 254)) return 'invalid';
  return 'public';
}
function mockWizardKey(w, kind) {
  w.counter += 1;
  return `MOCK-${kind}-${String(w.counter).padStart(2, '0')}`.padEnd(43, 'x') + '=';
}
function mockWizardPcAddress(subnet) {
  const m = String(subnet).match(/^(\d+\.\d+\.\d+)\.\d+\/(\d+)$/);
  return m ? `${m[1]}.1/${m[2]}` : '10.77.0.1/24';
}
function mockWizardWire(session) {
  const pc = [
    '[Interface]', 'PrivateKey = %PCKEY%', `Address = ${session.pcAddress}`, `ListenPort = ${session.port}`,
    ...session.peers.flatMap((p) => ['', `[Peer]   # ${p.label}`, `PublicKey = ${p.publicKey}`, `AllowedIPs = ${p.address}`]),
  ].join('\n') + '\n';
  const phone = (p) => [
    '[Interface]', `PrivateKey = ${p.privateKey}`, `Address = ${p.address}`, '',
    '[Peer]', `PublicKey = ${session.pcPublicKey}`, `Endpoint = ${session.endpointHost}:${session.port}`,
    `AllowedIPs = ${session.subnet}`, 'PersistentKeepalive = 25',
  ].join('\n') + '\n';
  return { pc, phone };
}
function mockRemoteAccessWizard(d, method, p, body) {
  const w = mockWizardState(d);
  const gone = () => new ApiError(404, 'not_found', 'No live wizard session with that id (sessions end after 30 minutes or on discard).');
  let m;
  if (method === 'POST' && p === '/api/instance/remote-access/classify-wan') {
    return { class: mockWanClass(body?.address) };
  }
  if (method === 'POST' && p === '/api/instance/remote-access/session') {
    const phones = Array.isArray(body?.phones) ? body.phones : [];
    if (!phones.length || phones.some((l) => !/^[A-Za-z0-9._-]{1,32}$/.test(String(l)))) {
      throw new ApiError(400, 'invalid_request', 'phones must be labels of letters, digits, . _ -');
    }
    const subnet = body?.subnet ?? '10.77.0.0/24';
    const pcAddress = mockWizardPcAddress(subnet);
    w.counter += 1;
    const session = {
      sessionId: (4096 + w.counter).toString(16).padStart(32, '0'),
      pcPublicKey: mockWizardKey(w, 'PCPUB'), pcAddress, subnet, port: body?.port ?? 51820, endpointHost: String(body?.endpointHost ?? ''),
      peers: phones.map((label, i) => ({
        label, address: `${pcAddress.replace(/\.1\/\d+$/, '')}.${i + 2}/32`,
        publicKey: mockWizardKey(w, 'PUB'), privateKey: mockWizardKey(w, 'PRIV'),
      })),
    };
    w.sessions.set(session.sessionId, session);
    return {
      sessionId: session.sessionId, pcPublicKey: session.pcPublicKey, pcAddress, subnet, port: session.port,
      endpointHost: session.endpointHost, expiresInSec: 1800,
      peers: session.peers.map(({ label, address, publicKey }) => ({ label, address, publicKey })),
    };
  }
  if ((m = p.match(/^\/api\/instance\/remote-access\/session\/([0-9a-f]{32})(\/.*)?$/))) {
    const session = w.sessions.get(m[1]);
    if (!session) throw gone();
    const rest = m[2] ?? '';
    const wire = mockWizardWire(session);
    if (method === 'DELETE' && rest === '') { w.sessions.delete(m[1]); return { discarded: true }; }
    if (method === 'GET' && rest === '/pc/config') return wire.pc.replace('%PCKEY%', '•'.repeat(43) + '=');
    let pm;
    if (method === 'GET' && (pm = rest.match(/^\/phone\/([A-Za-z0-9._-]{1,32})\/config$/))) {
      const peer = session.peers.find((x) => x.label.toLowerCase() === pm[1].toLowerCase());
      if (!peer) throw gone();
      return wire.phone(peer);
    }
    if (method === 'POST' && rest === '/install') {
      w.installed = true;
      w.tempFile = true;
      return { path: 'C:\\Users\\you\\AppData\\Local\\Kaarne\\tmp\\kaarne.conf', expiresAt: new Date(Date.now() + 10 * 60 * 1000).toISOString() };
    }
    if (method === 'POST' && rest === '/install/cleanup') {
      const deleted = w.tempFile;
      w.tempFile = false;
      return { deleted, tempFile: { present: false }, recordWritten: false, recordReason: 'the kaarne tunnel is not up yet' };
    }
  }
  if (method === 'GET' && p === '/api/instance/remote-access/remove-plan') {
    return { lines: ['"C:\\Program Files\\WireGuard\\wireguard.exe" /uninstalltunnelservice kaarne', `netsh advfirewall firewall delete rule name="${MOCK_FIREWALL_RULE}"`] };
  }
  if (method === 'DELETE' && p === '/api/instance/remote-access/record') {
    if (!mockRemoteAccess(d.remoteAccessState).record) throw new ApiError(404, 'not_found', 'There is no remote-access.json to delete.');
    d.remoteAccessState = 'installed_no_tunnel';
    w.installed = false;
    return { deleted: true };
  }
  return undefined;
}

// The mock twin of the reap run log (GET /api/instance/reap-runs, the
// feed's 'reap' item, reap-settings' next-run fields). Fake runs relative to `baseMs` (the mock's first
// reap read, i.e. page load): the newest is a sweep that STARTS 5 s after it and ends 20 s later — so the
// rail's polls see it appear running and then end, and the start AND the end notice pop live in mock
// mode — then an errored session pass 2 h before, a quiet one 3 h before and an interrupted sweep 26 h
// before. Newest first, the API's shape. Exported for reapNotify.test.mjs.
export const MOCK_REAP_LIVE_START_MS = 5000;
export const MOCK_REAP_LIVE_RUN_MS = 20000;
export function mockReapRuns(baseMs, nowMs = Date.now(), dismissed = new Set()) {
  const at = (ms) => new Date(ms).toISOString().replace(/\.\d{3}Z$/, 'Z');
  const settings = { worktreeAfterHours: 24, buildAfterHours: 24, intervalHours: 24 };
  const zero = { worktreesReaped: 0, worktreesHeld: 0, worktreesYoung: 0, buildDirsReaped: 0, buildDirsSkipped: 0, scratchDirsReaped: 0, bytesFreed: 0, errors: 0 };
  const run = (id, kind, startMs, endMs, status, counts, errorText = null) => {
    const r = {
      id, kind, passes: kind.split('+'), trigger: 'scheduled', status,
      startedAt: at(startMs), endedAt: endMs == null ? null : at(endMs), durationMs: endMs == null ? null : endMs - startMs,
      settings, counts: { ...zero, ...counts }, errorText, dismissed: dismissed.has(id),
    };
    r.notice = reapNoticeText(r);
    r.silent = reapIsSilent(r);
    return r;
  };
  const liveStart = baseMs + MOCK_REAP_LIVE_START_MS;
  const liveEnd = liveStart + MOCK_REAP_LIVE_RUN_MS;
  const h = 3600 * 1000;
  let live = null;
  if (nowMs >= liveEnd) {
    live = run(41, 'sweep', liveStart, liveEnd, 'ok',
      { worktreesReaped: 3, worktreesHeld: 1, worktreesYoung: 2, buildDirsReaped: 2, bytesFreed: 3435973837 });
  } else if (nowMs >= liveStart) {
    live = run(41, 'sweep', liveStart, null, 'running', {});
  }
  return [
    ...(live ? [live] : []),
    run(40, 'quick_chat+session_age', baseMs - 2 * h, baseMs - 2 * h + 3400, 'error',
      { worktreesReaped: 1, worktreesYoung: 5, buildDirsReaped: 1, scratchDirsReaped: 2, bytesFreed: 851443712, errors: 1 },
      'session-age repo C:/Projects/Game: git worktree remove failed (the worktree is locked)'),
    run(39, 'session_age', baseMs - 3 * h, baseMs - 3 * h + 900, 'ok', { worktreesYoung: 6 }),
    run(38, 'sweep', baseMs - 26 * h, baseMs - 26 * h + 61000, 'interrupted', { worktreesReaped: 1 },
      'the daemon stopped before the run finished'),
  ];
}

// The next run for a reap-settings answer: the sweep every interval from the live run's start; with the
// worktree reaper on, the hourly session-age pass comes first (ReapScheduler + next_reap_run's rule).
export function mockReapNext(settings, baseMs, nowMs = Date.now()) {
  const at = (ms) => new Date(ms).toISOString().replace(/\.\d{3}Z$/, 'Z');
  const interval = Math.max(0.25, Number(settings?.reapRunIntervalHours?.value ?? 24)) * 3600 * 1000;
  let sweep = baseMs + interval;
  while (sweep <= nowMs) sweep += interval;
  const on = settings?.worktreeReapEnabled?.value === true;
  const tick = Math.min(3600 * 1000, interval);
  let session = baseMs + 10 * 60 * 1000;
  while (session <= nowMs) session += tick;
  const next = on ? Math.min(sweep, session) : sweep;
  const passes = [];
  if (on && session <= next) passes.push('quick_chat', 'session_age');
  if (sweep <= next) passes.push('sweep');
  return { nextRunAt: at(next), nextRunPasses: passes, nextSweepAt: at(sweep) };
}

// The feed's 'reap' items (ApiRoutes.cpp's rule): the last 24 h, not dismissed, at most 5, one per run.
export function mockReapFeedItems(runs, nowMs = Date.now()) {
  return runs
    .filter((r) => !r.dismissed && Date.parse(r.startedAt) >= nowMs - 24 * 3600 * 1000)
    .slice(0, 5)
    .map((r) => ({
      kind: 'reap', id: `reap-run-${r.id}`, title: reapNoticeText(r), planId: null,
      createdAt: r.endedAt ?? r.startedAt, workspaceId: null, workspaceSlug: null, silent: r.silent,
      reap: { ...r, phase: r.status === 'running' ? 'started' : 'finished' },
    }));
}

function mockReapAfterHoursRefusal(value, setting) {
  if (typeof value !== 'number' || !Number.isFinite(value)) return `${setting} must be a number of hours.`;
  if (value < 24) return `${setting} must be at least 24 hours (got ${value}): nothing is reaped younger than a day.`;
  if (value > 8760) return `${setting} must be at most 8760 hours (got ${value}).`;
  if (Math.floor(value) !== value) return `${setting} must be a whole number of hours (got ${value}).`;
  return null;
}

export function mockApplyReapSettings(current, body) {
  const next = structuredClone(current);
  const refuse = (field, message, status = 400, code = 'bad_request') => {
    const err = new ApiError(status, code, message);
    err.field = field;
    throw err;
  };
  const writable = (field) => {
    if (next[field].readOnly) {
      refuse(field, `${field} is set by the ${next[field].envVar} environment variable and is read-only here; change or unset the variable instead.`, 409, 'env_managed');
    }
  };
  const set = (field, value) => Object.assign(next[field], { value, source: 'config' });
  if ('worktreeReapEnabled' in body) {
    if (typeof body.worktreeReapEnabled !== 'boolean') refuse('worktreeReapEnabled', 'worktreeReapEnabled must be true or false.');
    writable('worktreeReapEnabled');
    set('worktreeReapEnabled', body.worktreeReapEnabled);
  }
  for (const [field, setting] of [['worktreeReapAfterHours', 'worktree_reap_after_hours'], ['buildReapAfterHours', 'build_reap_after_hours']]) {
    if (!(field in body)) continue;
    const refusal = mockReapAfterHoursRefusal(body[field], setting);
    if (refusal) refuse(field, refusal);
    writable(field);
    set(field, body[field]);
  }
  if ('buildReapMode' in body) {
    if (body.buildReapMode !== 'auto' && body.buildReapMode !== 'manual') refuse('buildReapMode', 'buildReapMode must be "auto" or "manual".');
    writable('buildReapMode');
    set('buildReapMode', body.buildReapMode);
  }
  if ('reapRunIntervalHours' in body) {
    const v = body.reapRunIntervalHours;
    if (typeof v !== 'number' || !Number.isFinite(v)) refuse('reapRunIntervalHours', 'reap_run_interval_hours must be a number of hours.');
    if (v < 0.25 || v > 168) refuse('reapRunIntervalHours', `reap_run_interval_hours must be between 0.25 and 168 hours (got ${v}).`);
    writable('reapRunIntervalHours');
    set('reapRunIntervalHours', v);
  }
  // The quick-chat scratch dirs' reap age (ApiRoutes.cpp's words; 0 = off).
  if ('quickChatScratchReapDays' in body) {
    const v = body.quickChatScratchReapDays;
    if (typeof v !== 'number' || !Number.isInteger(v)) refuse('quickChatScratchReapDays', 'quick_chat_scratch_reap_days must be a whole number of days.');
    if (v < 0 || v > 3650) refuse('quickChatScratchReapDays', 'quick_chat_scratch_reap_days must be between 0 and 3650 days (0 = off).');
    writable('quickChatScratchReapDays');
    set('quickChatScratchReapDays', v);
  }
  next.worktreeReapAfterHours.legacyOff = next.worktreeReapAfterHours.value === 0;
  return next;
}

// The mock twins of GET/PUT /api/storage/backup and POST
// /api/storage/backup/run (ApiRoutes.cpp; the keys, defaults and bounds are RootsConfig.hpp's). The mock's backend is
// chosen by the localStorage key 'kaarne.mock.storageBackend' ('postgres' = PostgreSQL, anything else = SQLite), so the
// browser scenario can draw both states. A run completes after MOCK_BACKUP_RUN_MS, as a copy does on the server.
export const MOCK_BACKUP_RUN_MS = 3000;
export const MOCK_BACKUP_COMMAND_MAX = 4096;
export const MOCK_BACKUP_DIR = 'C:\\kaarne-data\\backups';
const MOCK_BACKUP_ENV = {
  enabled: 'KAARNE_STORAGE_BACKUP_ENABLED', intervalMinutes: 'KAARNE_STORAGE_BACKUP_INTERVAL_MINUTES',
  keep: 'KAARNE_STORAGE_BACKUP_KEEP', dir: 'KAARNE_STORAGE_BACKUP_DIR',
  quietWhileGate: 'KAARNE_STORAGE_BACKUP_QUIET_WHILE_GATE', command: 'KAARNE_STORAGE_BACKUP_COMMAND',
};
const MOCK_BACKUP_REFUSAL = 'the postgres backend has no built-in backup: it is handled by your database server (e.g. pg_dump or base backups); set storage.backup.command to have Kaarne run your own backup command';

// The Postgres-typed /api/status storage + database blocks: no path / pageCount / journalMode;
// nullable probes are null where a least-privilege role could not read them.
export const MOCK_POSTGRES_STORAGE_STATUS = {
  storage: { backend: 'postgres', engineVersion: '16.4', latencyMs: 1.9, target: 'postgresql://db.lan:5432/kaarne' },
  database: {
    sizeBytes: 73400320, schema: 'kaarne', serverVersionNum: 160004, blockSize: 8192, databaseSizeBytes: 912261120,
    walLevel: 'replica', synchronousCommit: 'on', inRecovery: false, maxConnections: 100, numBackends: 7,
    cacheHitRatio: 0.998, xactCommit: 18230412, xactRollback: 311, deadlocks: 0, statsReset: '2026-10-02T09:11:00Z',
  },
};

export function mockBackupBackend() {
  try {
    return readKey('kaarne.mock.storageBackend') === 'postgres' ? 'postgres' : 'sqlite';
  } catch {
    return 'sqlite';
  }
}

/** GET /api/storage's answer for the mock backend (the admin's view; ApiRoutes.cpp / RootsConfig.cpp storage_check_to_json keys, snake_case).
 *  PostgreSQL carries `connection` (host/port/database, schema, the password variable's NAME) and no `path`. */
export function mockStorageCheck(backend = 'sqlite') {
  const sqlite = backend !== 'postgres';
  return sqlite
    ? {
      backend: 'sqlite', source: 'default', reachable: true, server_version: '3.46.1', schema_version: 121,
      features: { fts: true, returning: true, online_backup: true, read_pool: true }, writable: true,
      path: 'C:\\kaarne-data\\.kaarne\\kaarne.db',
    }
    : {
      backend: 'postgres', source: 'config', reachable: true, server_version: '16.4', schema_version: 121,
      features: { fts: true, returning: true, online_backup: false, read_pool: true }, writable: true,
      connection: {
        host: 'db.lan', port: '5432', database: 'kaarne', schema: 'kaarne_main',
        password_env: 'KAARNE_STORAGE_PASSWORD', dsn_source: 'config', dsn_set: true,
      },
    };
}

/** The mock's copy file stamp, as the server writes it: YYYYMMDD-HHMMSS (UTC) from an ISO instant. */
export function mockBackupStamp(iso) {
  return `${iso.slice(0, 10).replace(/-/g, '')}-${iso.slice(11, 19).replace(/:/g, '')}`;
}

/** The mock's "timer run waiting for the gate lock" fixture: localStorage kaarne.mock.storageWaiting = '1'. */
export function mockBackupWaitingFixture() {
  try {
    return readKey('kaarne.mock.storageWaiting') === '1';
  } catch {
    return false;
  }
}

/** The mock's "timer on, but no timer scheduled in this server process" fixture: localStorage kaarne.mock.storageNoScheduler = '1'. */
export function mockBackupNoSchedulerFixture() {
  try {
    return readKey('kaarne.mock.storageNoScheduler') === '1';
  } catch {
    return false;
  }
}

/** The mock's storage backup state for one backend: the server's defaults (enabled on sqlite only) and two past copies
 *  (sqlite only: PostgreSQL has no built-in copy, so it has none). `deferred` is a timer run waiting for the gate lock. */
export function mockBackupState(backend = 'sqlite') {
  const sqlite = backend !== 'postgres';
  const entry = (key, value, extra = {}) => ({
    value, source: 'default', envVar: MOCK_BACKUP_ENV[key], configKey: `storage.backup.${key.replace(/[A-Z]/g, (c) => `_${c.toLowerCase()}`)}`,
    readOnly: false, default: value, ...extra,
  });
  const settings = {
    enabled: entry('enabled', sqlite),
    intervalMinutes: entry('intervalMinutes', 60, { min: 1, max: 10080 }),
    keep: entry('keep', 3, { min: 0, max: 1000 }),
    dir: entry('dir', MOCK_BACKUP_DIR),
    quietWhileGate: entry('quietWhileGate', true),
    command: entry('command', '', { maxLength: MOCK_BACKUP_COMMAND_MAX }),
  };
  const ago = (ms) => new Date(Date.now() - ms).toISOString().replace('.000Z', 'Z');
  const copyAt = (ms, bytes) => {
    const createdAt = ago(ms);
    return { path: `${MOCK_BACKUP_DIR}\\kaarne.db.backup-${mockBackupStamp(createdAt)}.bak`, bytes, createdAt };
  };
  const copies = sqlite ? [copyAt(7200e3, 6_900_000_000), copyAt(10800e3, 6_880_000_000)] : [];
  return {
    backend: sqlite ? 'sqlite' : 'postgres', settings, copies, lastResult: null, runEndsAt: null, pending: null,
    deferred: mockBackupWaitingFixture(),
    noScheduler: mockBackupNoSchedulerFixture(),
  };
}

/** The server's refusals for a sparse PUT: every field checked before anything is written; env-managed is 409. */
export function mockApplyBackupSettings(current, body) {
  const next = structuredClone(current);
  const refuse = (field, message, status = 400, code = 'bad_request') => {
    const err = new ApiError(status, code, message);
    err.field = field;
    throw err;
  };
  if (!body || typeof body !== 'object' || Array.isArray(body)) throw new ApiError(400, 'bad_request', 'The body must be a JSON object.');
  for (const key of Object.keys(body)) {
    if (!(key in next)) throw new ApiError(400, 'bad_request', `${key} is not a storage backup setting.`);
  }
  const check = {
    enabled: (v) => typeof v === 'boolean' ? null : 'enabled must be true or false.',
    intervalMinutes: (v) => Number.isInteger(v) && v >= 1 && v <= 10080 ? null : `interval_minutes must be a whole number of minutes from 1 to 10080 (got ${v}).`,
    keep: (v) => Number.isInteger(v) && v >= 0 && v <= 1000 ? null : `keep must be a whole number from 0 to 1000 (got ${v}); 0 keeps every copy.`,
    dir: (v) => typeof v === 'string' ? null : 'dir must be a folder path or "" for the default.',
    quietWhileGate: (v) => typeof v === 'boolean' ? null : 'quiet_while_gate must be true or false.',
    command: (v) => typeof v === 'string' && v.length <= MOCK_BACKUP_COMMAND_MAX ? null : `command must be text of ${MOCK_BACKUP_COMMAND_MAX} characters or fewer.`,
  };
  for (const key of Object.keys(body)) {
    const refusal = check[key](body[key]);
    if (refusal) refuse(key, refusal);
  }
  for (const key of Object.keys(body)) {
    if (next[key].readOnly) {
      refuse(key, `${key} is set by the ${next[key].envVar} environment variable and is read-only here; change or unset the variable instead.`, 409, 'env_managed');
    }
  }
  for (const key of Object.keys(body)) {
    const v = body[key];
    // "" restores the default for dir and command (the server's rule).
    const restoresDefault = (key === 'dir' || key === 'command') && v === '';
    next[key].value = restoresDefault ? next[key].default : v;
    next[key].source = restoresDefault ? 'default' : 'config';
  }
  return next;
}

/** GET /api/storage/backup's answer for the mock state (the admin's view: the command and its output tail). */
export function mockBackupStatus(state) {
  if (state.runEndsAt != null && Date.now() >= state.runEndsAt) {
    // The copy has finished: its result becomes the last one, and a built-in copy joins the copies (pruned to keep).
    const done = state.pending;
    state.lastResult = done;
    if (done.path) {
      state.copies.unshift({ path: done.path, bytes: done.bytes, createdAt: new Date().toISOString().replace('.000Z', 'Z') });
      const keep = state.settings.keep.value;
      done.pruned = keep > 0 && state.copies.length > keep ? state.copies.length - keep : 0;
      if (done.pruned) state.copies.splice(keep);
    }
    state.runEndsAt = null;
    state.pending = null;
  }
  const s = state.settings;
  // `running` is also true while a timer run only waits for the gate lock (no copy yet): waitingForGate says so.
  const waiting = state.deferred === true;
  const running = state.runEndsAt != null || waiting;
  const builtinSupported = state.backend === 'sqlite';
  const command = s.command.value ?? '';
  const enabled = s.enabled.value === true;
  return clone({
    backend: state.backend,
    builtin: builtinSupported
      ? { supported: true, kind: 'sqlite-online-copy', message: null }
      : { supported: false, kind: 'none', message: MOCK_BACKUP_REFUSAL },
    canRunNow: builtinSupported || command !== '',
    settings: {
      ...clone(s),
      command: { ...clone(s.command), value: command, set: command !== '', hidden: false, maxLength: MOCK_BACKUP_COMMAND_MAX },
    },
    service: {
      active: enabled, running, runningTrigger: running ? (waiting ? 'timer' : state.pending?.trigger ?? 'manual') : null,
      queued: false, waitingForGate: waiting,
      nextRunAt: enabled && !running && state.noScheduler !== true ? new Date(Date.now() + s.intervalMinutes.value * 60000).toISOString().replace('.000Z', 'Z') : null,
    },
    copies: { count: state.copies.length, newest: state.copies[0] ?? null },
    lastResult: state.lastResult,
  });
}

/** POST /api/storage/backup/run: 202 with the status plus accepted:true; 409 while a copy runs or when there is no method. */
export function mockBackupRun(state, nowIso = new Date().toISOString().replace('.000Z', 'Z')) {
  mockBackupStatus(state); // settles a finished copy first
  if (state.runEndsAt != null) throw new ApiError(409, 'backup_in_progress', 'A backup is already running.');
  const command = state.settings.command.value ?? '';
  const builtinSupported = state.backend === 'sqlite';
  if (!builtinSupported && !command) throw new ApiError(409, 'no_backup_method', MOCK_BACKUP_REFUSAL);
  // Back up now pre-empts a timer run that only waits for the gate lock (the server's manual request does the same).
  state.deferred = false;
  const path = builtinSupported ? `${state.settings.dir.value || MOCK_BACKUP_DIR}\\kaarne.db.backup-${mockBackupStamp(nowIso)}.bak` : null;
  state.pending = {
    trigger: 'manual', startedAt: nowIso, finishedAt: nowIso, durationMs: MOCK_BACKUP_RUN_MS, ok: true,
    builtin: builtinSupported ? 'copied' : 'external', path, bytes: builtinSupported ? 6_950_000_000 : 0,
    restarts: 0, deferredMs: 0, integrity: builtinSupported ? 'ok' : 'not-run', pruned: 0, error: null,
    command: command ? { ran: true, exitCode: 0, timedOut: false, stopped: false, durationMs: 1200, outputTail: 'backup written', error: null } : null,
  };
  state.runEndsAt = Date.now() + MOCK_BACKUP_RUN_MS;
  return { ...mockBackupStatus(state), accepted: true };
}

export async function attachmentBlob(path) {
  if (modeProbe) await modeProbe;
  if (MOCK) {
    if (path.startsWith('/api/content/file?')) return mockContentBlob(path);
    const kept = mockAttachmentBlobs.get(path);
    if (!kept) throw new ApiError(404, 'not_found', 'No such attachment.');
    const raw = atob(kept.base64);
    const bytes = new Uint8Array(raw.length);
    for (let i = 0; i < raw.length; i += 1) bytes[i] = raw.charCodeAt(i);
    return new Blob([bytes], { type: kept.mediaType });
  }
  let res;
  try {
    res = await fetch(BASE + path, {
      headers: { 'Authorization': 'Bearer ' + (getToken() ?? '') },
      signal: AbortSignal.timeout(REQUEST_TIMEOUT_MS * 3),
    });
  } catch (e) {
    if (e.name === 'TimeoutError' || e.name === 'AbortError') {
      throw new ApiError(0, 'timeout', 'The request timed out — check your connection and try again.');
    }
    throw e;
  }
  if (!res.ok) {
    // The content route's refusals (404, 413, 415) are JSON with size / maxBytes beside the error; a body that is not JSON says nothing more.
    let payload = null;
    try { payload = await res.json(); } catch { /* not JSON */ }
    throw new ApiError(res.status, payload?.error?.code ?? 'error', payload?.error?.message ?? `HTTP ${res.status}`, payload);
  }
  return res.blob();
}

export async function attachmentDataUrl(path) {
  const blob = await attachmentBlob(path);
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(String(reader.result));
    reader.onerror = () => reject(reader.error ?? new Error('could not read the attachment'));
    reader.readAsDataURL(blob);
  });
}

// The two work-board routes the pages POLL -- GET
// /api/work/questions (questionsStore.js every 30 s, the org chart page every 20 s, the phone shell every 5-15 s) and
// GET /api/work/plans (the phone shell) -- answer with an ETag. The last answer of each url (query included) is kept
// with its tag; the next GET of that url sends If-None-Match, and a 304 (the board did not change, the daemon read no
// board) is answered here with that kept body, exactly as if the 200 had come again. A 200 replaces the entry (a 200
// without a tag drops it); a failed read leaves it. Bounded like the read cache: at most ETAG_MAX_ENTRIES urls, the
// oldest written first out. Not a cache in time: every poll still asks the daemon; only the bytes are saved.
const ETAG_PATHS = new Set(['/api/work/questions', '/api/work/plans']);
const ETAG_MAX_ENTRIES = 32;
const etagAnswers = new Map(); // url -> { etag, payload }

function etagEligible(method, path) {
  return method === 'GET' && ETAG_PATHS.has(path.split('?')[0]);
}

function keepEtagAnswer(path, etag, payload) {
  etagAnswers.delete(path);
  while (etagAnswers.size >= ETAG_MAX_ENTRIES) etagAnswers.delete(etagAnswers.keys().next().value);
  etagAnswers.set(path, { etag, payload });
}

// Test seam only: how many tagged answers are kept, and the limit.
export function _debugEtagAnswers() {
  return { entries: etagAnswers.size, maxEntries: ETAG_MAX_ENTRIES };
}

async function networkRequest(method, path, body, opts) {
  const tagged = etagEligible(method, path);
  const kept = tagged ? etagAnswers.get(path) : undefined;
  let res;
  try {
    res = await fetch(BASE + path, {
      method,
      headers: {
        'Authorization': 'Bearer ' + (getToken() ?? ''),
        ...(body !== undefined ? { 'Content-Type': 'application/json' } : {}),
        ...(kept ? { 'If-None-Match': kept.etag } : {}),
      },
      body: body === undefined ? undefined : body instanceof RawBody ? body.text : JSON.stringify(body),
      signal: AbortSignal.timeout(REQUEST_TIMEOUT_MS),
      ...(opts?.keepalive ? { keepalive: true } : {}),
    });
  } catch (e) {
    if (e.name === 'TimeoutError' || e.name === 'AbortError') {
      throw new ApiError(0, 'timeout', 'The request timed out — check your connection and try again.');
    }
    throw e;
  }
  if (res.status === 304 && kept) return kept.payload;
  let payload = null;
  try { payload = await res.json(); } catch { /* non-JSON body */ }
  if (tagged && res.ok) {
    const etag = res.headers?.get?.('ETag');
    if (etag && payload !== null) keepEtagAnswer(path, etag, payload);
    else etagAnswers.delete(path);
  }
  if (!res.ok) {
    const err = payload?.error ?? {};
    const e = new ApiError(res.status, err.code ?? 'error', err.message ?? `HTTP ${res.status}`, payload);
    // A refusal names its field (400 bad value, 409 env_managed); the card puts its message under that field.
    if (typeof err.field === 'string') e.field = err.field;
    // A refused org chart (400 invalid_org_chart) lists one entry per problem.
    if (Array.isArray(err.problems)) e.problems = err.problems.map(String);
    // A device token's 401 may name why (device_revoked | device_expired | device_owner_revoked)
    // and the row's expiry; the phone's pairing page says so.
    if (typeof err.reason === 'string') { e.reason = err.reason; e.expiresAt = err.expiresAt ?? null; }
    throw e;
  }
  return payload;
}

async function networkText(path, keepBom = false) {
  let res;
  try {
    res = await fetch(BASE + path, {
      method: 'GET',
      headers: { 'Authorization': 'Bearer ' + (getToken() ?? '') },
      cache: 'no-store',
      signal: AbortSignal.timeout(REQUEST_TIMEOUT_MS),
    });
  } catch (e) {
    if (e.name === 'TimeoutError' || e.name === 'AbortError') {
      throw new ApiError(0, 'timeout', 'The request timed out — check your connection and try again.');
    }
    throw e;
  }
  if (!res.ok) {
    let payload = null;
    try { payload = await res.json(); } catch { /* non-JSON body */ }
    const err = payload?.error ?? {};
    throw new ApiError(res.status, err.code ?? 'error', err.message ?? `HTTP ${res.status}`);
  }
  return keepBom ? new TextDecoder('utf-8', { ignoreBOM: true }).decode(await res.arrayBuffer()) : res.text();
}

// ---------------------------------------------------------------------------
// Mock layer. Everything below this line exists only while MOCK is true.
// ---------------------------------------------------------------------------

const db = { loaded: false };

// The mock host side of the model store -- the local-models fixture kept as live state so the
// store card can be driven end to end in mock mode. model_pull parks a pending request (size resolves on the next read),
// model_pull_confirm starts it only on the same machine for a loopback peer (the daemon's check), model_serve
// validates like the host's parse_host_config and adds a server entry. Downloads advance 48 MB per second between reads.
async function mockLocalModels(d, advance) {
  if (!d.localModels) { d.localModels = clone(await loadJson('local-models')); d.localModelsAt = Date.now(); d.localModelsSeq = 0; }
  const now = Date.now();
  const seconds = Math.max(0, (now - d.localModelsAt) / 1000);
  d.localModelsAt = now;
  for (const host of d.localModels.hosts) {
    for (const p of host.pendingDownloads ?? []) if (p.sizeBytes == null) p.sizeBytes = 17_300_000_000;
    if (!advance) continue;
    for (const model of host.store?.models ?? []) {
      if (model.state !== 'downloading') continue;
      model.downloadedBytes = Math.min(model.sizeBytes, (model.downloadedBytes ?? 0) + Math.round(48_000_000 * seconds));
      if (model.downloadedBytes >= model.sizeBytes) { model.state = 'ready'; delete model.downloadedBytes; }
    }
  }
  return d.localModels;
}

async function mockLocalModelsCommand(d, runnerId, kind, payload) {
  const doc = await mockLocalModels(d, false);
  const host = doc.hosts.find((h) => h.runnerId === runnerId);
  if (!host) throw new ApiError(404, 'not_found', 'No such runner.');
  const created = { commandId: ++d.localModelsSeq, kind, createdAt: nowIso(), payload };
  if (kind === 'model_pull') {
    if (typeof payload.link !== 'string' || !payload.link.trim()) throw new ApiError(400, 'bad_request', 'payload.link is required.');
    host.pendingDownloads ??= [];
    host.pendingDownloads.push({
      id: `pd_m${d.localModelsSeq}`, link: payload.link, name: payload.link.replace(/^hf\.co\//, '').split('/').pop(), sizeBytes: null,
      requestedBy: 'the dashboard', requestedAt: nowIso(),
    });
  } else if (kind === 'model_pull_confirm') {
    const pending = (host.pendingDownloads ?? []).find((p) => p.id === payload.id);
    if (!pending) throw new ApiError(404, 'not_found', 'No such pending download.');
    if (payload.yes !== 'yes') throw new ApiError(400, 'bad_request', 'The confirm must carry the typed yes.');
    if (host.sameMachine !== true || doc.peerLoopback !== true) throw new ApiError(403, 'forbidden', 'A yes can only be given on the device itself.');
    host.pendingDownloads.splice(host.pendingDownloads.indexOf(pending), 1);
    host.store.models.push({ name: pending.name, link: pending.link, origin: pending.link, sizeBytes: pending.sizeBytes, state: 'downloading', downloadedBytes: 0 });
  } else {
    const port = Number(payload.port);
    const ctx = Number(payload.contextTokens);
    if (!Number.isInteger(port) || port < 1 || port > 65535) throw new ApiError(400, 'bad_request', '"port" must be an integer 1..65535');
    if (!Number.isInteger(ctx) || ctx < 1 || ctx > (1 << 24)) throw new ApiError(400, 'bad_request', '"contextTokens" must be an integer 1..16777216');
    if (payload.kind !== 'ollama' && payload.kind !== 'llama_server') throw new ApiError(400, 'bad_request', '"kind" must be "ollama" or "llama_server"');
    host.servers.push({
      id: `${payload.kind}-${port}`, kind: payload.kind, baseUrl: `http://127.0.0.1:${port}`, state: 'starting', managed: true,
      configuredContextTokens: ctx, effectiveContextTokens: null, models: [{ name: payload.name, contextTokens: ctx }],
    });
  }
  return created;
}

async function loadJson(name) {
  const res = await fetch(`./mock/${name}.json`);
  if (!res.ok) throw new ApiError(500, 'mock_missing', `mock/${name}.json not found`);
  return res.json();
}

// `if (!db.loaded)` only flips true
// at the very end of the populate block below, so two callers that both
// arrive while it's still mid-flight (/api/me is the first call, fully awaited before route() lets anything else fire;
// the bottom bar's poll() is the first thing that calls api.get() THIS early, racing route()'s own bootstrap) each re-enter the
// block and re-run it, and every `db.xyz = {}` reset line stomps whatever
// the OTHER in-flight caller had just written (an agent-sessions
// response silently coming back `undefined`). Memoizing the in-flight
// PROMISE — not just a boolean read after the fact — makes every concurrent
// caller await the exact same single populate run instead of racing their
// own.
let mockDbPromise = null;
// Test seam (precedent: _debugResetRequestCount): the next mock request repopulates every fixture, dropping what a
// test mutated (mock routes change the managed endpoint's host block).
// The backup card's mock state is picked from the backend on first use, so a reset drops it too.
export function _debugResetMock() {
  mockDbPromise = null; delete db.storageBackup; delete db.pinnedTasks; delete db.needsYouThreads;
  try { removeSessionKey(MOCK_PINS_KEY); } catch { /* no storage: nothing kept */ }
}

// The mock's pin list is kept in sessionStorage too, so a pin survives a reload of the page in the
// same browser context (the real server keeps it in its database); a fresh context (another tab's storage, a new browser
// profile) starts from the seed again. Only the pin list itself ([{ taskId, pinnedAt }]) is kept; every other mock datum
// still starts from its fixture on each load. A stored value that does not read as that list is ignored (the seed wins).
const MOCK_PINS_KEY = 'kaarne.mock.pinnedTasks';
function readMockPins() {
  try {
    const raw = readSessionKey(MOCK_PINS_KEY);
    if (raw == null) return null;
    const list = JSON.parse(raw);
    if (!Array.isArray(list) || !list.every((x) => x && typeof x.taskId === 'string' && x.taskId !== '' && typeof x.pinnedAt === 'string')) return null;
    return list.map(({ taskId, pinnedAt }) => ({ taskId, pinnedAt }));
  } catch { return null; }
}
function writeMockPins(pins) {
  try { writeSessionKey(MOCK_PINS_KEY, JSON.stringify(pins.map(({ taskId, pinnedAt }) => ({ taskId, pinnedAt })))); } catch { /* storage full or absent: memory only */ }
}

// ---- Mock rows: the fields the "Needs you" sections read -------------------------
// 1. Every mock session row carries what the server row carries (AgentSessionJson.cpp): depth, parentSessionId, rootSessionId,
//    reportSeq, isQuick, createdAt and origin {kind, id, title, planId}. A fixture row that already has one keeps it; a row
//    without it gets the value the server gives such a row (a root, no report, not a quick chat, no origin).
// 2. Every mock question row carries tier, tier_source and ruled_by (ApiRoutes.cpp, the question row); a row without them is
//    a tier 3 question asked by its author and ruled by the user, the server's own default.
// 3. One NAMED mock state, opt-in: localStorage `kaarne.mock.state` = 'needs-you' (the key that picks the storage backend is the
//    precedent). It adds ONE workspace, `needs-you-demo`, with a row for each of the eight sections; the default mock state
//    adds nothing, so every scenario that counts workspaces, sessions, questions, plans or threads still counts the same.
// The mock's way to play a redeploy. localStorage `kaarne.mock.webFingerprint` makes /api/version carry
// `web: { fingerprint }` (absent by default, like an older daemon) and `kaarne.mock.commit` overrides `commit`; a scenario flips them
// between two polls. Nothing else reads them.
export const MOCK_WEB_FINGERPRINT_KEY = 'kaarne.mock.webFingerprint';
export const MOCK_COMMIT_KEY = 'kaarne.mock.commit';
function mockVersionSkew() {
  let fp = null;
  let commit = null;
  try {
    fp = readKey(MOCK_WEB_FINGERPRINT_KEY) || null;
    commit = readKey(MOCK_COMMIT_KEY) || null;
  } catch { /* storage blocked: no skew */ }
  return { ...(fp ? { web: { fingerprint: fp, computedAt: null } } : {}), ...(commit ? { commit } : {}) };
}

export const MOCK_STATE_KEY = 'kaarne.mock.state';
export const MOCK_STATE_NEEDS_YOU = 'needs-you';
export const NEEDS_YOU_WORKSPACE = 'needs-you-demo';
// The ids of the three questions a daemon notice names: the notice text carries "Question <32 hex>" (questionNotice.js reads only that),
// so these are 32-hex ids; the titles keep the readable ny- words. The other rows of the state keep their ny- ids.
export const NY_Q1 = 'c0de0000000000000000000000000001';
export const NY_Q4 = 'c0de0000000000000000000000000004';
export const NY_Q5 = 'c0de0000000000000000000000000005';

export function mockStateName() {
  try { return readKey(MOCK_STATE_KEY) ?? ''; } catch { return ''; }
}

// Fills the session fields a fixture row lacks. `rows` (the row's whole workspace list) lets a row with a parent but no
// depth get its real depth and root by walking the chain, as Storage::compute_session_ancestry does.
// The keys a session row of GET /api/agent-sessions[/:id] always carries on the
// server (tests/golden/http-contract/v1/current/GET.api.agent-sessions.json), at their resting values, so a sparse fixture row
// has them too; a key the fixture writes wins. LEFT OUT on purpose, because a view draws something from the key's presence
// (httpContract.test.mjs lists each one): usage (the phone's and the lanes' context chip), binding (the role badge),
// capabilities, claudeLaunchOverrides, role (most fixture rows are role-less), unresolvedDeliveryAttempts (a row without it is
// the legacy row deliveryAttempts.test.mjs pins) and, on the detail, promptResolution.
const MOCK_SESSION_RESTING = Object.freeze({
  apiResume: null, askAiDefaultApplied: false, chartWarnings: [], credentialId: null, daemonHandoffCount: 0, denialCount: 0,
  deniedByClassifier: false, endpointId: null, endpointLabel: '', gitConfigDriftHint: null, harnessRetrying: null, inToolForSec: null,
  lastDenial: null, lastHarnessError: null, lastInterrupt: null, lastToolCall: null, lastTurnOutcome: null, leadDown: null,
  mailboxQueued: 0, messageNotActedOn: false, noOpWakeCount: 0, orgBoundAt: null, orgBoundBy: null, orgChartId: null,
  orgChartRevision: null, orgNode: null, permissionMode: null, permissionPrompts: false, policyVariant: '', readyEventCount: 0,
  release: null, resumable: false, rotationAttempts: 0, rotationFailed: false, rotationLastAttemptAt: null, rotationLastError: null,
  rotationNextAttemptAt: null, rotationState: null, runnerStale: false, scopeRepo: null, sleepRequestedAt: null, sleptAt: null,
  stale: false, staleReason: null, stuckHint: null, unackedMessageCount: 0, waiting: null,
  wakeCount: 0, workingDir: '',
});
// ... and the detail route's own extras (GET /api/agent-sessions/:id).
const MOCK_SESSION_DETAIL_RESTING = Object.freeze({ evidence: [], filed: [], hostState: null, lastCompaction: null, lineage: null });

export function mockSessionWithServerFields(row, rows = []) {
  const parent = row.parentSessionId ?? row.spawnedBySessionId ?? null;
  let { depth, rootSessionId: root } = row;
  if (depth == null || root == null) {
    const byId = new Map(rows.map((r) => [r.sessionId, r]));
    const seen = new Set([row.sessionId]);
    let hops = 0;
    let top = row.sessionId;
    for (let at = row; ;) {
      const up = at.parentSessionId ?? at.spawnedBySessionId ?? null;
      if (!up || seen.has(up)) break;
      seen.add(up);
      hops += 1;
      top = up;
      at = byId.get(up);
      if (!at) break;
    }
    depth ??= hops;
    root ??= top;
  }
  return {
    ...MOCK_SESSION_RESTING,
    harnessKey: row.harness ?? '',
    ...row,
    parentSessionId: parent,
    depth,
    rootSessionId: root,
    reportSeq: row.reportSeq ?? 0,
    isQuick: row.isQuick ?? false,
    createdAt: row.createdAt ?? row.startedAt ?? row.updatedAt ?? null,
    origin: row.origin ?? null,
  };
}

// The tier fields of a question row that has none.
export function mockQuestionWithTier(row) {
  return { ...row, tier: row.tier ?? 3, tier_source: row.tier_source ?? 'asker', ruled_by: row.ruled_by ?? 'user' };
}

// The keys the server's work rows always carry and a sparse fixture row leaves
// out, at their resting values (the golden shapes of tests/golden/http-contract/v1/current/ name them). A key the fixture
// writes wins. A plan row: no history, no notes, no deferred tasks. (`organisation` stays out: a plan row carries it only once a
// chart is named, orgChartMock.test.mjs pins that.)
export function mockPlanWithServerFields(row) {
  return { edit_history: [], notes: [], ...row, task_counts: { deferred: 0, ...(row.task_counts ?? {}) } };
}
// A question row: nothing accepted, no images, no history, no proposals. The server's question row has no repo_id / author_id.
export function mockQuestionWithServerFields(row) {
  const { repo_id: _repo, author_id: _author, ...rest } = row;
  void _repo; void _author;
  return { accepted_proposal_id: null, answer_attachments: [], attachments: [], edit_history: [], proposals: [], ...rest };
}
// A task row: nobody closed it, no history, no attestation, not self-closed. (`preferredVariant` is left out on purpose: the
// task row's control is gated on the key, see web/views/taskPreferredVariant.js, and httpContract.test.mjs lists the gap.)
export function mockTaskWithServerFields(row) {
  return { closed_by_session_id: null, edit_history: [], last_attestation: null, self_closed: false, ...row };
}

// The named state `needs-you`: pure data built from fixed instants, so a test can pin every id.
// What it holds, by section of the drawing:
//   Questions for you ........ NY_Q1, ny-q-2 (tier 3, ruled by the user)
//   Questions an agent rules . ny-q-3 (tier 2, ruled by a node)
//   Session updates .......... ny-lead (a lead) with ny-lead-a1 and ny-lead-a2 (reported, idle), ny-lead-a3 (working, stuck);
//                              ny-chat-1, ny-chat-2 (Ask AI chats, idle)
//   Sessions that ask you .... ny-root (the viewer's own root session, idle)
//   Messages ................. th_ny_agent1, th_ny_agent2 (unread, from agents)
//   Draft plans .............. ny-p2, ny-p3 (ny-p1 is the active plan the rows point at); also served as the 'plan' items of the
//                              state's notification feed, which is where attentionStore reads its drafts
//   Worth a look ............. ny-lead-a3 (stuckHint)
//   Tasks started ............ ny-task-1..3 (running, origin kind task)
//   The daemon's notices ..... th_ny_router1, th_ny_router2 (questions NY_Q4, NY_Q5 are answered), th_ny_router3 (NY_Q1 is open)
export function mockNeedsYouState() {
  const ws = NEEDS_YOU_WORKSPACE;
  const at = (hhmm) => `2026-11-17T${hhmm}:00Z`;
  const repo = { id: 9, repoKey: 'kaarne', label: 'kaarne' };
  const taskOrigin = (id, title) => ({ kind: 'task', id, title, planId: 'ny-p1' });
  const session = (sessionId, over) => ({
    sessionId, lineageId: null, rotationIteration: null, rotatedFromSessionId: null, rotatedToSessionId: null, rotatedAtTokens: null,
    repo, status: 'running', title: sessionId, role: null, harness: 'claude_code', runner: 'local', externalSessionId: null,
    origin: null, release: null, spawnedBySessionId: null, parentSessionId: null, depth: 0, rootSessionId: sessionId,
    needsInput: false, openQuestionCount: 0, reportSeq: 0, model: 'claude-sonnet-5', effort: 'high', waiting: null,
    lastToolCall: null, inToolForSec: null, stuckHint: null, messageNotActedOn: false, unackedMessageCount: 0, mailboxQueued: 0,
    resumable: false, isQuick: false, turnCount: 12, toolCallCount: 40, filesTouched: 0,
    createdAt: at('07:00'), updatedAt: at('09:00'), closedAt: null, exitCode: null,
    workspaceSlug: ws,
    ...over,
  });
  const child = (sessionId, parent, over) => session(sessionId, {
    spawnedBySessionId: parent.sessionId, parentSessionId: parent.sessionId, depth: parent.depth + 1, rootSessionId: parent.rootSessionId, ...over,
  });

  // The viewer's own root session: idle, waits for him.
  const root = session('ny-root', { title: 'Heartbeat investigation', needsInput: true, updatedAt: at('08:40') });
  // A lead (launched by the viewer) with three agents: two reported and sit idle, one works and is stuck.
  const lead = session('ny-lead', { title: 'Overseer — lane needs-you', role: 'Overseer', updatedAt: at('09:05') });
  const sessions = [
    root,
    lead,
    child('ny-lead-a1', lead, { title: 'Implementer — NYS-W1 rule', role: 'Implementer', needsInput: true, reportSeq: 2, updatedAt: at('08:50') }),
    child('ny-lead-a2', lead, { title: 'Verifier — NYS-W1', role: 'Verifier', needsInput: true, reportSeq: 1, updatedAt: at('08:55') }),
    child('ny-lead-a3', lead, {
      title: 'Implementer — NYS-W3 list', role: 'Implementer', updatedAt: at('09:02'),
      stuckHint: 'tool "build" has been running 31m (> 30m threshold) — potentially stuck', inToolForSec: 1860,
      lastToolCall: { name: 'build', startedAt: at('08:31'), endedAt: null },
    }),
    // Two Ask AI chats (the right rail's quick chat): idle, wait for nobody.
    session('ny-chat-1', { title: null, isQuick: true, needsInput: true, updatedAt: at('07:30') }),
    session('ny-chat-2', { title: null, isQuick: true, needsInput: true, updatedAt: at('07:45') }),
    // Three sessions whose origin is a task, started by the viewer's root session and at work.
    child('ny-task-1', root, { title: 'Implementer — NYS-W4', role: 'Implementer', origin: taskOrigin('ny-t-w4', 'NYS-W4 SECTIONS-VIEW'), updatedAt: at('09:10') }),
    child('ny-task-2', root, { title: 'Implementer — NYS-W6', role: 'Implementer', origin: taskOrigin('ny-t-w6', 'NYS-W6 CARDS'), updatedAt: at('09:12') }),
    child('ny-task-3', root, { title: 'Implementer — NYS-W10', role: 'Implementer', origin: taskOrigin('ny-t-w10', 'NYS-W10 THREADS-FOLD'), updatedAt: at('09:14') }),
  ];

  const option = (label, body, recommended = false) => ({ label, body, recommended });
  const question = (id, title, over) => ({
    question_id: id, plan_id: 'ny-p1', workspace_id: ws, repo_id: 2, title, body: '', options: [], anchor: null, status: 'open', priority: 2,
    answer: null, chosen_option: null, answered_by: null, answered_at: null, ordinal: 1, author_id: 'claude',
    created_at: at('08:00'), updated_at: at('08:00'), links: [], attachments: [], answer_attachments: [], proposals: [],
    accepted_proposal_id: null, edit_history: [], tier: 3, tier_source: 'asker', ruled_by: 'user',
    ...over,
  });
  const questions = [
    question(NY_Q1, 'Show the sections folded or open when the panel first opens?', {
      body: 'The owner opens the panel once a day.', ordinal: 1, created_at: at('08:10'), updated_at: at('08:10'),
      options: [option('Folded', 'Counts only; one click opens a section.', true), option('Open', 'Every row visible at once.')],
    }),
    question('ny-q-2', 'Keep the Ask AI chats as one folded row?', { ordinal: 2, created_at: at('08:20'), updated_at: at('08:20') }),
    // The one an agent rules: tier 2, ruled by an org-chart node (a lane's Overseer).
    question('ny-q-3', 'Name the lane branch kaarne/lane-needs-you or kaarne/needs-you?', {
      ordinal: 3, tier: 2, tier_source: 'rule', ruled_by: 'overseer-needs-you', created_at: at('08:30'), updated_at: at('08:30'),
    }),
    // Two that are ruled: their daemon notices below are for questions that are no longer open.
    question(NY_Q4, 'Does Tasks started count on the badge?', {
      ordinal: 4, status: 'answered', answer: 'No — a quiet kind.', answered_by: 'dev-user', answered_at: at('08:45'),
      created_at: at('08:05'), updated_at: at('08:45'),
    }),
    question(NY_Q5, 'Does the panel start in "only what needs me"?', {
      ordinal: 5, status: 'answered', answer: 'Yes.', answered_by: 'dev-user', answered_at: at('08:50'),
      created_at: at('08:06'), updated_at: at('08:50'),
    }),
  ];

  const plan = (id, title, status, over) => ({
    plan_id: id, workspace_id: ws, repo_id: null, title, summary: '', status, superseded_by: null, doc_path: null, author_id: 'claude',
    created_at: at('06:00'), updated_at: at('06:00'), task_counts: { total: 0, done: 0, cancelled: 0, deferred: 0 }, links: [],
    goal_id: null, stage_id: null, importance: 2, doc: null, notes: [],
    ...over,
  });
  const plans = [
    plan('ny-p1', 'NEEDS-YOU-SECTIONS — the rail panel in sections', 'active', {}),
    plan('ny-p2', 'DRAFT-ONE — a plan nobody has promoted', 'draft', { created_at: at('06:30'), updated_at: at('06:30') }),
    plan('ny-p3', 'DRAFT-TWO — another plan in draft', 'draft', { created_at: at('06:40'), updated_at: at('06:40') }),
  ];

  // Threads: two unread ones from agents, and three from the daemon's Question router (sender_role 'daemon', no origin session, the
  // text ToolsWork.cpp writes): two for questions that are no longer open (NY_Q4, NY_Q5), one for an open one (NY_Q1).
  const agentThread = (threadId, from, text, activity) => ({
    threadId, workspaceId: 99, workspaceSlug: ws, originSessionId: from.sessionId, originTaskId: null, state: 'open',
    createdAt: activity, lastActivityAt: activity, unreadCount: 1, lastMessageText: text, lastMessageDirection: 'agent_to_user',
    senderDeleted: false, senderRole: from.role, senderTitle: from.title, senderStatus: 'running', origin: from.origin ?? null,
    depth: from.depth, parentChain: [],
  });
  const routerThread = (threadId, q, activity) => ({
    threadId, workspaceId: 99, workspaceSlug: ws, originSessionId: null, originTaskId: null, state: 'open',
    createdAt: activity, lastActivityAt: activity, unreadCount: 1,
    lastMessageText: `A tier 3 question needs you: ${q.title}\nasked tier 3. Question ${q.question_id} -- rule on it on the Questions page or with work(action="answer").`,
    lastMessageDirection: 'agent_to_user', senderDeleted: false, senderRole: 'daemon', senderTitle: 'Question router', senderStatus: null,
    origin: null, depth: 0, parentChain: [],
  });
  const byId = Object.fromEntries(questions.map((qq) => [qq.question_id, qq]));
  const threads = [
    agentThread('th_ny_agent1', lead, 'FYI: NYS-W1 landed on the lane; the rule file is in, tests green.', at('09:06')),
    agentThread('th_ny_agent2', lead, 'Do you want the Overview rebuilt in the same lane, or after the panel?', at('09:04')),
    routerThread('th_ny_router1', byId[NY_Q4], at('08:05')),
    routerThread('th_ny_router2', byId[NY_Q5], at('08:06')),
    routerThread('th_ny_router3', byId[NY_Q1], at('08:10')),
  ];
  const messages = Object.fromEntries(threads.map((t) => [t.threadId, [{
    id: `m_${t.threadId}`, text: t.lastMessageText, direction: t.lastMessageDirection, priority: 0, createdAt: t.lastActivityAt, readAt: null,
  }]]));

  // The notification feed (GET /api/workspaces/:slug/notifications): the real route serves one 'plan' item per draft plan.
  const notifications = plans.filter((p) => p.status === 'draft').map((p) => ({
    kind: 'plan', id: p.plan_id, title: p.title, planId: p.plan_id, createdAt: p.created_at, workspaceSlug: ws,
  }));

  return {
    workspace: { slug: ws, label: 'Needs You Demo (fixture)', projectCount: 0, memberCount: 1 },
    sessions, questions, plans, threads, messages, notifications,
  };
}

// ---- One session per state of ui/sessionStateWords.js -----------------------------------
// A second NAMED mock state, opt-in like 'needs-you': localStorage `kaarne.mock.state` = 'session-states' adds ONE workspace,
// `session-states-demo`, whose sessions are one of each state word: active (the lead), needs you (the user's own, idle), idle
// (a worker that waits for its lead), sleeping, stopped (killed), done (exited 0) and failed (exited 2). The default state adds nothing.
export const MOCK_STATE_SESSION_STATES = 'session-states';
export const SESSION_STATES_WORKSPACE = 'session-states-demo';
export function mockSessionStatesState() {
  const ws = SESSION_STATES_WORKSPACE;
  const at = (hhmm) => `2026-11-18T${hhmm}:00Z`;
  const repo = { id: 9, repoKey: 'kaarne', label: 'kaarne' };
  const session = (sessionId, over) => ({
    sessionId, lineageId: null, rotationIteration: null, rotatedFromSessionId: null, rotatedToSessionId: null, rotatedAtTokens: null,
    repo, status: 'running', title: sessionId, role: 'Implementer', harness: 'claude_code', runner: 'local', externalSessionId: null,
    origin: null, release: null, spawnedBySessionId: null, parentSessionId: null, depth: 0, rootSessionId: sessionId,
    needsInput: false, openQuestionCount: 0, reportSeq: 0, model: 'claude-sonnet-5', effort: 'high', waiting: null,
    lastToolCall: null, inToolForSec: null, stuckHint: null, messageNotActedOn: false, unackedMessageCount: 0, mailboxQueued: 0,
    resumable: false, isQuick: false, turnCount: 12, toolCallCount: 40, filesTouched: 0,
    createdAt: at('07:00'), updatedAt: at('09:00'), closedAt: null, exitCode: null, workspaceSlug: ws,
    ...over,
  });
  const lead = session('st-active', { title: 'Overseer — active lead', role: 'Overseer', createdAt: at('07:00') });
  const under = (sessionId, over) => session(sessionId, {
    spawnedBySessionId: lead.sessionId, parentSessionId: lead.sessionId, depth: 1, rootSessionId: lead.sessionId, ...over,
  });
  const sessions = [
    lead,
    session('st-needs-you', { title: 'Own session — waits for you', role: 'Chief', needsInput: true, createdAt: at('07:01') }),
    under('st-idle', { title: 'Worker — idle, waits for its lead', needsInput: true, reportSeq: 1, createdAt: at('07:02') }),
    under('st-sleeping', { title: 'Worker — sleeping', status: 'sleeping', sleptAt: at('08:30'), readyEventCount: 0, createdAt: at('07:03') }),
    under('st-stopped', { title: 'Worker — stopped (killed)', status: 'killed', closedAt: at('08:00'), exitCode: 137, createdAt: at('07:04') }),
    under('st-done', { title: 'Worker — done (exited 0)', status: 'exited', closedAt: at('08:10'), exitCode: 0, createdAt: at('07:05') }),
    under('st-failed', { title: 'Worker — failed (exited 2)', status: 'exited', closedAt: at('08:20'), exitCode: 2, createdAt: at('07:06') }),
  ];
  return { workspace: { slug: ws, label: 'Session States Demo (fixture)', projectCount: 0, memberCount: 1 }, sessions };
}
// ---- end of the session-states mock ----

async function mockDb() {
  if (mockDbPromise) return mockDbPromise;
  mockDbPromise = (async () => {
    const [me, status, workspaces, principals, jobs, search, searchFiles, memories] = await Promise.all([
      loadJson('me'), loadJson('status'), loadJson('workspaces'),
      loadJson('principals'), loadJson('jobs'), loadJson('search'),
      // scope="files" fixture: raw line-text hits from
      // files with no symbol grammar (CMakeLists.txt, README, config,
      // vault docs), the same resultType:"file_line" shape the MCP search
      // tool documents. Best-effort: an old checkout without this file
      // yet degrades to an empty files scope rather than breaking mockDb.
      loadJson('search_files').catch(() => []),
      loadJson('memories'),
    ]);
    db.me = me;
    db.status = status;
    db.workspaces = workspaces;
    db.principals = principals;
    db.jobs = jobs;
    db.search = search;
    db.searchFiles = searchFiles;
    db.memories = memories;
    db.reposByWs = {};
    for (const ws of workspaces) {
      db.reposByWs[ws.slug] = await loadJson(`repos__${ws.slug}`).catch(() => []);
    }
    db.filesByRepo = {
      1: await loadJson('files__1').catch(() => null),
      2: await loadJson('files__2').catch(() => null), // repo 2 "kaarne": the wiki trail's list_backlinks symbol
    };
    // Repo 3 carries the one vault doc work_plans__p-27b.json's plan.doc
    // points at, so the reasoning-doc card is exercisable in mock
    // mode through the same /file route browse.js uses.
    db.fileContentsByRepo = {
      1: await loadJson('filecontents__1').catch(() => null),
      2: await loadJson('filecontents__2').catch(() => null),
      3: await loadJson('filecontents__3').catch(() => null),
    };
    // The Work surface. Two row fixtures are the working set the
    // mock composes every /api/work/* response from (so browser PATCHes stay
    // coherent across the board, detail, tasks and ledger screens);
    // work_plans__p-27b.json is the checked-in exemplar of the detail
    // envelope, and work_ledger.json is served verbatim.
    db.workPlans = await loadJson('work_plans').catch(() => []);
    // V3's stage members (done plans with cancelled / deferred tasks, an active one
    // with a cancelled task) for the Stages page. A separate file, joined only here: the Plans board's
    // pagers and the fixture-counting tests read work_plans.json alone, and the members carry no
    // goal_id so V3's stored plan_counts (the board's real numbers) are not recomputed from them.
    db.workPlans.push(...(await loadJson('work_plans_v3_members').catch(() => [])));
    // The plans-demo workspace — 76 plans over five releases (V3 with three passed stages, a lane and 22
    // done plans), joined here on their own so no other fixture count moves.
    db.workPlans.push(...(await loadJson('work_plans_ladder').catch(() => [])));
    db.workTasks = await loadJson('work_tasks').catch(() => []);
    // The builder-demo workspace — a V4-shaped planned release (one ordered stage, five
    // lanes, one empty, a plan and two loose tasks in no stage), a plan in no release and a draft plan of another release.
    db.workPlans.push(...(await loadJson('work_plans_builder').catch(() => [])));
    db.workTasks.push(...(await loadJson('work_tasks_builder').catch(() => [])));
    // The org-demo workspace's two plans (one picking marketing-v1, one inheriting), their tasks and three
    // tier-tagged open questions; the charts themselves load lazily per workspace (the org-charts routes below).
    db.workPlans.push(...(await loadJson('work_plans_org').catch(() => [])));
    db.workTasks.push(...(await loadJson('work_tasks_org').catch(() => [])));
    // The ppr-demo workspace — one plan of 37 tasks (titles of 300+ characters, every state), its three live
    // sessions (agent_sessions__ppr-demo.json) and its change rows (changes_by_workspace__ppr-demo.json), for the plan page's rows and cards.
    db.workPlans.push(...(await loadJson('work_plans_ppr').catch(() => [])));
    db.workTasks.push(...(await loadJson('work_tasks_ppr').catch(() => [])));
    db.workLedger = await loadJson('work_ledger').catch(() => null);
    // goals and questions join the working set.
    db.workGoals = await loadJson('work_goals').catch(() => []);
    db.workGoals.push(...(await loadJson('work_goals_ladder').catch(() => [])));
    db.workGoals.push(...(await loadJson('work_goals_builder').catch(() => [])));
    db.workQuestions = await loadJson('work_questions').catch(() => []);
    db.workQuestions.push(...(await loadJson('work_questions_ladder').catch(() => [])));
    db.workQuestions.push(...(await loadJson('work_questions_org').catch(() => [])));
    // The ppr-demo plan's two ruled questions (asked, then ruled), for its History section.
    db.workQuestions.push(...(await loadJson('work_questions_ppr').catch(() => [])));
    db.orgChartsByWs = {}; // Lazy per workspace, see the org-charts routes
    db.freshnessByWs = {}; // Lazy per-workspace, see the GET handler
    db.notificationsByWs = {}; // Lazy per-workspace, see the GET handler
    // The Orchestrator's session board, same lazy per-workspace
    // fixture convention as freshnessByWs above. transcriptsById is a
    // MOCK-ONLY convenience keyed by sessionId: the real
    // GET /api/agent-sessions/:id/events route is an SSE tail with no
    // non-streaming JSON shape at all, which mock mode (a plain fetch
    // layer, no live process to tail) has nothing to imitate faithfully —
    // this is a stand-in the frontend only ever reaches through the MOCK
    // branch in orchestratorTranscript.js, never mistaken for the real
    // contract.
    db.agentSessionsByWs = {};
    db.transcriptsById = {};
    // Endpoints are instance-level
    // (no per-workspace scoping), one shared fixture file, loaded the
    // first time any workspace's Settings page is opened. An endpoint
    // row's `tokenSet` here is just fixture flavor — the mock has no
    // per-machine disk to check, unlike the real route. role-defaults
    // stays per-workspace (endpoint routing is still a per-workspace
    // decision even though the catalog it routes into is shared).
    db.endpoints = null;
    db.roleDefaultsByWs = {};
    // The roster CRUD (settings.js's
    // agent-profiles list/add/edit/remove) has a mock route, since without one
    // Settings' own Promise.all(...) would 404 in mock mode.
    // Lazy per-workspace, same lazy-fixture-with-
    // empty-fallback convention as roleDefaultsByWs just above — no
    // seeded fixture file exists yet, so every workspace just starts with
    // an empty roster in mock mode until one is added through the form.
    db.agentProfilesByWs = {};
    // Lazy per-journal-id, same "load only what
    // the dashboard actually opens" convention as freshnessByWs above.
    // journal__jrn-tool-usability.json is the one seeded fixture; any other
    // id 404s, matching the real route's own "no such journal" answer.
    db.journalsById = {};
    // The Inbox: one shared fixture (mock has no per-user Inbox model to filter
    // against, same "not a security boundary, a design/QA fixture" tier
    // every other cross-cutting mock list in this file already documents),
    // messages lazy per-thread-id, same lazy-per-id convention
    // agent_transcript__<id>.json already established for sessions.
    db.inboxThreads = null;
    db.inboxMessagesByThread = {};
    // A thread's participants (inbox_participants__<id>.json), lazy per id.
    db.inboxParticipantsByThread = {};
    // The board-demo workspace's two open unread threads live in
    // their own fixture (inbox__board-demo.json), NOT in inbox.json: see the
    // GET /api/inbox branch for who is served them.
    db.inboxDemoThreads = null;
    // channels + their posts, one fixture (channels.json), lazy; the
    // mock's caller is the admin principal. Shapes mirror ApiRoutes.cpp's /api/channels*.
    db.channelsFx = null;
    // The phone page's device-token fixture, lazy like the other
    // per-feature overlays; see loadMockDevices() at the end of this file.
    db.devicesDoc = null;
    // The board's build-jobs / worktrees feeds, lazy like the
    // rest (see the /api/build-jobs and /api/agent-sessions/worktrees branches).
    db.buildJobs = null;
    db.agentWorktrees = null;
    db.unassigned = [];
    // Outgoing workspace links per workspace, lazy
    // like freshnessByWs (fixture workspace_links__<slug>.json, [] when none).
    db.linksByWs = {};
    // repo links per workspace, lazy the same way (fixture workspace_repo_links__<slug>.json).
    db.repoLinksByWs = {};
    db.nextRepoId = 100;
    // Every question row carries its tier fields; the named state (opt-in) adds its one workspace and rows.
    db.workQuestions = db.workQuestions.map(mockQuestionWithTier).map(mockQuestionWithServerFields);
    db.workPlans = db.workPlans.map(mockPlanWithServerFields);
    db.workTasks = db.workTasks.map(mockTaskWithServerFields);
    if (mockStateName() === MOCK_STATE_NEEDS_YOU) {
      const state = mockNeedsYouState();
      db.workspaces.push(state.workspace);
      db.reposByWs[state.workspace.slug] = [];
      db.agentSessionsByWs[state.workspace.slug] = state.sessions;
      db.workPlans.push(...state.plans);
      db.notificationsByWs[state.workspace.slug] = state.notifications;
      db.workQuestions.push(...state.questions);
      db.needsYouThreads = state.threads; // joined to the demo list by loadDemoInboxThreads
      Object.assign(db.inboxMessagesByThread, state.messages);
    }
    if (mockStateName() === MOCK_STATE_SESSION_STATES) {
      const state = mockSessionStatesState();
      db.workspaces.push(state.workspace);
      db.reposByWs[state.workspace.slug] = [];
      db.agentSessionsByWs[state.workspace.slug] = state.sessions;
    }
    db.loaded = true;
    return db;
  })();
  return mockDbPromise;
}

function mintToken() {
  const bytes = new Uint8Array(24);
  crypto.getRandomValues(bytes);
  return 'kaarne_mock_' + Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
}

function clone(x) { return x == null ? x : JSON.parse(JSON.stringify(x)); }

function nowIso() { return new Date().toISOString(); }

const SLUG_RE = /^[a-z0-9][a-z0-9-]*$/;

// Mock mode has no DB to scan for "which
// journals exist per workspace," so this is the manifest; each id still
// lazy-loads its own journal__<id>.json fixture (one file per journal, no
// duplicated summary to keep in sync by hand).
const JOURNAL_IDS_BY_WORKSPACE = { tooling: ['jrn-tool-usability'] };

// The reverse of every forward link the plan/task/
// question fixtures already carry inline, shared by /api/wiki/backlinks
// and the tree route's backlinkCounts so both derive from the exact same
// scan instead of two slightly-different copies.
function wikiBacklinkRows(d, targetKind, targetId) {
  const rows = [];
  for (const plan of d.workPlans) {
    for (const l of plan.links ?? []) {
      if (l.target_kind === targetKind && l.target_id === targetId) {
        rows.push({ owner_kind: 'plan', owner_id: plan.plan_id, owner_title: plan.title, owner_status: plan.status, owner_plan_id: null, relation: l.relation });
      }
    }
  }
  for (const task of d.workTasks) {
    for (const l of task.links ?? []) {
      if (l.target_kind === targetKind && l.target_id === targetId) {
        rows.push({ owner_kind: 'task', owner_id: task.task_id, owner_title: task.title, owner_status: task.status, owner_plan_id: task.plan_id || null, relation: l.relation });
      }
    }
  }
  for (const qq of d.workQuestions) {
    for (const l of qq.links ?? []) {
      if (l.target_kind === targetKind && l.target_id === targetId) {
        rows.push({ owner_kind: 'question', owner_id: qq.question_id, owner_title: qq.title, owner_status: qq.status, owner_plan_id: qq.plan_id || null, relation: l.relation });
      }
    }
  }
  return rows;
}

// Mock: task.goal_id is the raw override column (null = inherits its
// plan's default); resolved_goal_id is read live off the owning plan, never
// cached — same derive-don't-bake precedent open_question_count already
// set. Both keys always present in the served row, whether or not the
// fixture object itself carries a goal_id.
function resolveTaskGoal(task, planById) {
  if (task.goal_id) return task.goal_id;
  const plan = task.plan_id ? planById.get(task.plan_id) : null;
  return plan?.goal_id ?? null;
}

function withResolvedGoal(task, planById) {
  return { ...task, goal_id: task.goal_id ?? null, resolved_goal_id: resolveTaskGoal(task, planById) };
}

// Mock — the same raw/resolved split one tier down for stages:
// task.stage_id is the override (null = inherits its plan's own stage_id);
// resolved_stage_id is read live off the owning plan, same derive-don't-
// bake discipline as resolveTaskGoal above.
function resolveTaskStage(task, planById) {
  if (task.stage_id) return task.stage_id;
  const plan = task.plan_id ? planById.get(task.plan_id) : null;
  return plan?.stage_id ?? null;
}

function withResolvedStage(task, planById) {
  return { ...task, stage_id: task.stage_id ?? null, resolved_stage_id: resolveTaskStage(task, planById) };
}

// Mock: goal plan_counts/loose_task_counts, split-aware — mirrors
// WorkStore::compute_goal_contributions. A
// plan is "split" when ANY of its tasks carries its own goal_id, even one;
// an unsplit plan counts once toward its own default goal_id via
// plan.status === 'done'. A split plan counts toward EVERY goal its tasks
// resolve to (its own default too, iff some task still inherits it),
// counted by task math over that goal's own subset — cancelled tasks
// excluded from both denominator and numerator, and a
// subset emptied by cancellation/override drops the plan from that goal's
// counts entirely (no vacuous 0/0 "done"). Loose todos with their own
// goal_id count separately, never folded into plan_counts.
function computeGoalContributions(plans, tasks) {
  const contrib = new Map(); // goal_id -> { planTotal, planDone, looseTotal, looseDone }
  function bump(goalId, key) {
    if (!goalId) return;
    if (!contrib.has(goalId)) contrib.set(goalId, { planTotal: 0, planDone: 0, looseTotal: 0, looseDone: 0 });
    contrib.get(goalId)[key] += 1;
  }
  const tasksByPlan = new Map();
  for (const t of tasks) {
    if (!t.plan_id) continue;
    if (!tasksByPlan.has(t.plan_id)) tasksByPlan.set(t.plan_id, []);
    tasksByPlan.get(t.plan_id).push(t);
  }
  for (const plan of plans) {
    const planTasks = tasksByPlan.get(plan.plan_id) ?? [];
    const isSplit = planTasks.some((t) => t.goal_id);
    if (!isSplit) {
      if (plan.goal_id) {
        bump(plan.goal_id, 'planTotal');
        if (plan.status === 'done') bump(plan.goal_id, 'planDone');
      }
      continue;
    }
    const touchedGoals = new Set(planTasks.map((t) => t.goal_id || plan.goal_id || null));
    touchedGoals.delete(null);
    for (const goalId of touchedGoals) {
      const subset = planTasks.filter((t) => (t.goal_id || plan.goal_id) === goalId && t.status !== 'cancelled' && t.status !== 'deferred');
      if (subset.length === 0) continue; // emptied subset — no vacuous progress theater
      bump(goalId, 'planTotal');
      if (subset.every((t) => t.status === 'done')) bump(goalId, 'planDone');
    }
  }
  for (const t of tasks) {
    if (t.plan_id || !t.goal_id) continue;
    bump(t.goal_id, 'looseTotal');
    if (t.status === 'done') bump(t.goal_id, 'looseDone');
  }
  return contrib;
}

// The release-shaped goal rows. A gate
// passes when it is green (computed) or ticked (manual); the kinds are the
// store's (GoalGateStore).
const GATE_KINDS = ['manual', 'members_done', 'questions_closed', 'tip_attested_full', 'tip_attested_web', 'last_landed_attested'];
const gatePasses = (state) => state === 'green' || state === 'ticked';
const lifecycleOf = (status) => (status === 'current' ? 'open' : status === 'reached' ? 'released' : status);

// Fills in what a sparse fixture row leaves out, once, IN PLACE (so the PATCH
// mocks and the GET see the same stored rows): the release keys of a goal and
// the lifecycle / gates / review / plans / landed keys of each of its stages —
// the empty values the live route answers for a release with none of them.
// The stage status `current` (pre-v101) reads as `open`, as the migration
// folded it.
function releaseGoals(d) {
  if (d.workGoalsReleaseShaped) return d.workGoals;
  for (const g of d.workGoals) {
    g.tag ??= null;
    g.frozen_at ??= null;
    g.released_sha ??= null;
    g.release_note ??= null;
    g.tipSha ??= null;
    g.tipNote ??= ''; // the server's row carries the tip note as text, empty when there is none
    g.gates ??= [];
    g.reviews ??= [];
    g.changeCounts ??= { gated: 0, landed: 0 };
    g.loose_task_counts ??= { total: 0, done: 0 };
    g.stages ??= [];
    for (const s of g.stages) {
      if (s.status === 'current') s.status = 'open';
      // A stage past planned was opened (and a passed one passed): the live store stamps both, so a sparse row gets them from its own dates.
      s.openedAt ??= s.status === 'planned' ? null : s.created_at;
      s.passedAt ??= s.status === 'passed' ? (s.closed_at ?? s.updated_at) : null;
      s.body ??= null; // The stage's scope text
      s.gates ??= [];
      s.review ??= { approved: false, by: null, at: null };
      s.plans ??= { done: 0, total: 0, open: [] };
      s.landed ??= 0;
      s.redAfterPass ??= false;
    }
  }
  d.workGoalsReleaseShaped = true;
  return d.workGoals;
}

// The derived keys of a goal row — recomputed on every read, never stored: the
// lifecycle label and the stage roll-up (green once a stage has passed and is
// not red after pass).
function releaseDerived(g) {
  return {
    ...g,
    lifecycle: lifecycleOf(g.status),
    stagePassed: g.stages.map((s) => ({
      stageId: s.stage_id,
      title: s.title,
      state: s.status === 'passed' && !s.redAfterPass ? 'green' : 'red',
      detail: s.status === 'passed' ? `passed ${s.passedAt ?? ''}`.trim() : `${s.status} — not passed yet`,
    })),
  };
}

// The canned job log GET /api/build-jobs/:id/log serves in mock
// mode: a few lines per job, ASCII only so the streamer's byte offsets equal
// string offsets. A queued job has written nothing yet.
function mockBuildJobLogText(job) {
  if (job.status === 'queued') return '';
  const tree = (job.workingDir ?? '').split(/[\\/]/).filter(Boolean).pop() ?? 'worktree';
  const lines = [`# ${job.action} ${job.headSha ?? ''} in ${tree}`, 'configuring: cmake -S . -B build (cache hit)'];
  if (job.action === 'test') {
    lines.push('[doctest] doctest version is "2.4.11"', '[1/2812] concurrent phase started');
    if (job.casesDone != null) lines.push(`[${job.casesDone}/${job.casesTotal}] ${job.phase ?? 'doctest'} running`);
  } else {
    lines.push('[212/640] Building CXX object src/kaarne/Mcp/ApiRoutes.cpp.obj');
  }
  if (job.status === 'cancelled') lines.push('-- cancelled --');
  else if (job.status === 'failed') lines.push('[doctest] test cases: 2812 | 2809 passed | 3 failed', `exit code ${job.exitCode ?? 1}`);
  else if (job.status === 'succeeded') lines.push(job.action === 'test' ? '[doctest] test cases: 2810 | 2810 passed | 0 failed' : 'build finished', 'exit code 0');
  return lines.join('\n') + '\n';
}

// `scope.device` is true when the request carries a paired-device token (the
// phone: web/m/**) — see GET /api/inbox's board-demo comment.
// ---- The mock twin of the org chart WRITE routes (OrgChartRoutes.hpp): validate, import, PUT a new
// revision, GET one revision, export. The store is the org chart fixture (web/mock/org_charts__<slug>.json) made real: every
// revision gets stored bytes (the fixture's `history` patches turn the newest document into the older ones) and the sha256 of
// those bytes, so an export → import round trip shows the same sha256 here as against a daemon. The checks are a small subset of
// Storage::validate_org_chart (parse, names, references, cycles, stop-at, tier 3 to the user, Σ maxLive over the instance cap) —
// enough that a refusal reads like the daemon's: "<where>: <what>", one line per problem.
const ORG_MOCK_MAX_RUNNING = 64;
const ORG_MOCK_ID = /^[A-Za-z0-9][A-Za-z0-9_-]*$/;
const ORG_USAGE_ZERO = { input: 0, cacheCreation: 0, cacheRead: 0, output: 0 };

// FIPS 180-4 over the UTF-8 bytes of `text`; the constants come from the primes, so there is no table to mistype.
export function sha256Hex(text) {
  const primes = [];
  for (let n = 2; primes.length < 64; n++) if (primes.every((q) => n % q)) primes.push(n);
  const frac = (x) => Math.floor((x - Math.floor(x)) * 2 ** 32) >>> 0;
  const K = primes.map((q) => frac(Math.cbrt(q)));
  const H = primes.slice(0, 8).map((q) => frac(Math.sqrt(q)));
  const data = new TextEncoder().encode(text);
  const padded = new Uint8Array(((data.length + 9 + 63) >> 6) << 6);
  padded.set(data);
  padded[data.length] = 0x80;
  const view = new DataView(padded.buffer);
  view.setUint32(padded.length - 8, Math.floor((data.length * 8) / 2 ** 32));
  view.setUint32(padded.length - 4, (data.length * 8) >>> 0);
  const rotr = (x, n) => (x >>> n) | (x << (32 - n));
  const w = new Uint32Array(64);
  for (let off = 0; off < padded.length; off += 64) {
    for (let i = 0; i < 16; i++) w[i] = view.getUint32(off + i * 4);
    for (let i = 16; i < 64; i++) {
      const s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >>> 3);
      const s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >>> 10);
      w[i] = (w[i - 16] + s0 + w[i - 7] + s1) >>> 0;
    }
    let [a, b, c, dd, e, f, g, h] = H;
    for (let i = 0; i < 64; i++) {
      const t1 = (h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i]) >>> 0;
      const t2 = ((rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c))) >>> 0;
      h = g; g = f; f = e; e = (dd + t1) >>> 0; dd = c; c = b; b = a; a = (t1 + t2) >>> 0;
    }
    [a, b, c, dd, e, f, g, h].forEach((x, i) => { H[i] = (H[i] + x) >>> 0; });
  }
  return H.map((x) => x.toString(16).padStart(8, '0')).join('');
}

const orgPretty = (doc) => `${JSON.stringify(doc, null, 2)}\n`;
const orgBytes = (text) => new TextEncoder().encode(text).length;

// The fixture's newest document + its `history` ({ chart: { "<rev>": [{ id, set }] } }: what to change on a node to get from
// revision rev+1 back to rev) → the document of revision `rev`.
function orgDocAt(latest, history, rev, newest) {
  const doc = JSON.parse(JSON.stringify(latest));
  for (let k = newest - 1; k >= rev; k--) {
    for (const patch of history?.[String(k)] ?? []) Object.assign(doc.nodes.find((n) => n.id === patch.id) ?? {}, patch.set);
  }
  return doc;
}

function orgMaterialize(store) {
  if (store.raws) return store;
  store.raws = {};
  for (const header of store.charts) {
    const latest = store.documents[header.name];
    if (!latest) continue;
    const revs = store.revisions[header.name] ?? [];
    store.raws[header.name] = {};
    for (const r of revs) {
      const raw = orgPretty(orgDocAt(latest, store.history?.[header.name], r.revision, revs.length));
      store.raws[header.name][r.revision] = raw;
      r.sha256 = sha256Hex(raw);
      r.bytes = orgBytes(raw);
    }
    header.sha256 = revs.at(-1)?.sha256 ?? header.sha256;
  }
  return store;
}

async function orgMockStore(d, slug) {
  if (!d.orgChartsByWs[slug]) d.orgChartsByWs[slug] = await loadJson(`org_charts__${slug}`).catch(() => ({ charts: [], documents: {}, live: {}, revisions: {} }));
  return orgMaterialize(d.orgChartsByWs[slug]);
}

// `text` is the file as sent, `held` the stored chart header of the same name, if any. One line per problem, "<where>: <what>".
function orgMockProblems(text, slug, held) {
  let doc;
  try { doc = JSON.parse(String(text).replace(/^﻿/, '')); } catch (e) { return [`document: not valid JSON -- ${e.message}`]; }
  if (!doc || typeof doc !== 'object' || Array.isArray(doc)) return ['document: must be a JSON object'];
  const out = [];
  // The format key, read as the daemon reads it (OrgChartStore.cpp): kaarneOrgChart is the only spelling.
  if (doc.kaarneOrgChart === undefined) {
    const keys = Object.keys(doc);
    out.push(`kaarneOrgChart: is required (top-level keys found: ${keys.slice(0, 5).join(', ') || 'none'}${keys.length > 5 ? `, ... (${keys.length - 5} more)` : ''}); a chart file written by another version must be exported, given this key and imported as a new revision`);
  } else if (doc.kaarneOrgChart !== 1) out.push(`kaarneOrgChart: this binary reads format 1, the file says ${JSON.stringify(doc.kaarneOrgChart)}`);
  if (typeof doc.name !== 'string' || !ORG_MOCK_ID.test(doc.name)) out.push('name: is required and must be [A-Za-z0-9][A-Za-z0-9_-]*');
  if (!['engineering', 'marketing', 'research', 'custom'].includes(doc.kind)) out.push('kind: is not one of engineering, marketing, research, custom');
  if (doc.workspace != null && doc.workspace !== slug) out.push(`workspace: the chart names "${doc.workspace}", this is "${slug}"`);
  const user = doc.user ?? {};
  if (!user.id) out.push('user.id: is required');
  if (!(user.rules ?? []).includes('tier3')) out.push('user.rules: must hold tier3, the user node always rules it');
  const nodes = Array.isArray(doc.nodes) ? doc.nodes : [];
  if (!nodes.length) out.push('nodes: must not be empty');
  const ids = new Set(nodes.map((n) => n.id));
  const label = (n) => `nodes[${n.id ?? '?'}]`;
  const seen = new Set();
  for (const n of nodes) {
    if (typeof n.id !== 'string' || !ORG_MOCK_ID.test(n.id)) out.push(`${label(n)}.id: is required and must be [A-Za-z0-9][A-Za-z0-9_-]*`);
    else if (seen.has(n.id) || n.id === user.id) out.push(`${label(n)}.id: used by more than one node`);
    seen.add(n.id);
    if (!n.policy) out.push(`${label(n)}.policy: is required`);
    if (!Number.isInteger(n.maxLive) || n.maxLive < 0) out.push(`${label(n)}.maxLive: must be a whole number from 0 to 100000`);
    else if (n.stopLaunchingAt != null && n.stopLaunchingAt > n.maxLive) out.push(`${label(n)}.stopLaunchingAt: ${n.stopLaunchingAt} is over maxLive ${n.maxLive}`);
    if (n.reportsTo !== user.id && !ids.has(n.reportsTo)) out.push(`${label(n)}.reportsTo: "${n.reportsTo ?? ''}" is not a node of this chart`);
    for (const t of n.mayLaunch ?? []) if (!ids.has(t)) out.push(`${label(n)}.mayLaunch: "${t}" is not a node of this chart`);
    if ((n.rules ?? []).includes('tier3')) out.push(`${label(n)}.rules: tier3 belongs to the user node alone`);
    if (n.budget && n.budget.refuseAt != null && n.budget.warnAt != null && n.budget.refuseAt < n.budget.warnAt) out.push(`${label(n)}.budget.refuseAt: must not be below warnAt`);
  }
  for (const c of doc.questionClasses ?? []) {
    const where = `questionClasses[${c.tier}]`;
    if (c.ruledBy !== user.id && !ids.has(c.ruledBy)) out.push(`${where}.ruledBy: "${c.ruledBy}" is not a node of this chart`);
    if (c.tier === 3 && c.ruledBy !== user.id) out.push(`${where}.ruledBy: "${c.ruledBy}" -- a tier 3 class is ruled by the user node alone`);
  }
  for (const n of nodes) { // a reporting cycle
    const trail = [n.id];
    for (let at = n.reportsTo; at && at !== user.id; at = nodes.find((x) => x.id === at)?.reportsTo) {
      if (trail.includes(at)) { out.push(`nodes[${n.id}].reportsTo: a reporting cycle: ${[...trail, at].join(' -> ')}`); break; }
      trail.push(at);
    }
  }
  const live = nodes.reduce((sum, n) => sum + (Number.isInteger(n.maxLive) ? n.maxLive : 0), 0);
  if (live > ORG_MOCK_MAX_RUNNING) out.push(`nodes: the maxLive values add up to ${live}, over max_running_sessions ${ORG_MOCK_MAX_RUNNING}`);
  if (held) {
    if (doc.kind !== held.kind) out.push(`kind: this chart was created with "${held.kind}" and the file says "${doc.kind}"; it is fixed when the chart is created`);
    if ((doc.enforcement ?? 'enforce') !== held.enforcement) out.push(`enforcement: this chart was created with "${held.enforcement}" and the file says "${doc.enforcement ?? 'enforce'}"; it is fixed when the chart is created`);
  }
  return [...new Set(out)];
}

function orgRefusal(problems) {
  const e = new ApiError(400, 'invalid_org_chart', ['This org chart was refused:', ...problems.map((x) => `  ${x}`)].join('\n'));
  e.problems = problems;
  return e;
}

// The text the write routes got: a RawBody (api.put(path, rawBody(text))), or a plain string.
const orgBodyText = (body) => (body instanceof RawBody ? body.text : typeof body === 'string' ? body : '');

// Parse + check + store `text` as the next revision (revision 1 of a new chart when none of that name exists).
// existingName: the PUT's :name, which the file's `name` must equal.
function orgMockWrite(d, store, slug, text, { existingName = null, note = '' } = {}) {
  if (!text) throw new ApiError(400, 'bad_request', 'The body is the org chart file\'s bytes; it was empty.');
  let name = null;
  try { name = JSON.parse(text.replace(/^﻿/, '')).name; } catch { /* the check below says so */ }
  if (existingName && name !== existingName) throw orgRefusal([`name: the path names chart "${existingName}" but the file's \`name\` is "${name}"`]);
  const held = store.charts.find((c) => c.name === name) ?? null;
  const problems = orgMockProblems(text, slug, held);
  if (problems.length) throw orgRefusal(problems);
  const doc = JSON.parse(text.replace(/^﻿/, ''));
  const row = { name, revision: (held?.latestRevision ?? 0) + 1, sha256: sha256Hex(text), authorId: String(d.me?.name ?? 'you'), createdAt: nowIso(), note: note || null, bytes: orgBytes(text) };
  const header = held ?? { name, kind: doc.kind, enforcement: doc.enforcement ?? 'enforce', workspaceDefault: false, latestRevision: 0, revisions: 0, createdBy: row.authorId, createdAt: row.createdAt };
  if (!held) { store.charts.push(header); store.revisions[name] = []; store.raws[name] = {}; }
  store.revisions[name].push(row);
  store.raws[name][row.revision] = text;
  store.documents[name] = doc;
  Object.assign(header, { latestRevision: row.revision, revisions: row.revision, sha256: row.sha256, updatedAt: row.createdAt });
  return { ...row, created: row.revision === 1 };
}

// The `live` block of a chart whose document may have changed since the fixture was cut: its rows kept, new nodes at zero.
// The mock twin of POST /api/workspaces/:slug/org-charts/:name/assign. The governing chart is the
// workspace default (the fixture's plans and tasks pick no other for these rows); a role's policy key is its words, lower-cased and
// hyphen-joined; maxLive counts the node's live block besides this session. Refusals are 409 `refused` with the real sentence.
async function orgMockAssign(d, store, slug, header, body) {
  const sessionId = typeof body?.sessionId === 'string' ? body.sessionId : '';
  const nodeId = typeof body?.node === 'string' ? body.node : '';
  if (!sessionId || !nodeId) throw new ApiError(400, 'bad_request', 'The body is {"sessionId": "<session id>", "node": "<node id>"}.');
  d.agentSessionsByWs[slug] ??= await loadJson(`agent_sessions__${slug}`).catch(() => []);
  const row = d.agentSessionsByWs[slug].find((r) => r.sessionId === sessionId);
  if (!row) throw new ApiError(404, 'not_found', `no session ${sessionId} in this workspace`);
  const refuse = (why) => { throw new ApiError(409, 'refused', `assign refused: ${why}`); };
  if (row.status !== 'running' && row.status !== 'sleeping') refuse(`session ${sessionId} is ${row.status}, not running`);
  if (row.orgChartId != null && row.orgNode && row.orgNode !== 'unassigned') refuse(`session ${sessionId} already sits on node ${row.orgNode}; moving a session to another node is not possible yet`);
  const governing = store.charts.find((c) => c.workspaceDefault);
  if (!governing) refuse(`no chart governs session ${sessionId}`);
  if (governing.name !== header.name) refuse(`chart ${header.name} does not govern session ${sessionId}; chart ${governing.name} does`);
  const doc = store.documents[header.name];
  const node = (doc?.nodes ?? []).find((n) => n.id === nodeId);
  if (!node) refuse(`node ${nodeId} is not in chart ${header.name} (revision ${header.latestRevision})`);
  const policy = String(row.role ?? '').trim().toLowerCase().replace(/\s+/g, '-');
  if (policy !== node.policy) refuse(`node ${node.id} takes policy ${node.policy}; session ${sessionId} is ${policy ? `policy ${policy}` : 'of no role policy'}`);
  const live = (store.live[header.name] ??= { day: nowIso().slice(0, 10), nodes: [] });
  const entryOf = (id) => {
    let e = live.nodes.find((x) => x.node === id);
    if (!e) live.nodes.push((e = { node: id, live: 0, sleeping: 0, launching: 0, unbound: 0, sessions: [], usedToday: { ...ORG_USAGE_ZERO }, budget: null }));
    return e;
  };
  const target = entryOf(node.id);
  const here = (target.sessions ?? []).some((s) => s.sessionId === sessionId);
  const others = (target.live ?? 0) - (here ? 1 : 0) + (target.launching ?? 0);
  const violation = others >= node.maxLive ? `node ${node.id}: ${others} live besides this lineage, of maxLive ${node.maxLive}` : '';
  if (violation && header.enforcement !== 'advise') refuse(violation);
  // Off the node the gate counted it on (as unbound), onto this one as bound.
  for (const e of live.nodes) {
    const at = (e.sessions ?? []).findIndex((s) => s.sessionId === sessionId && !s.bound);
    if (at < 0) continue;
    e.sessions.splice(at, 1);
    e.live = Math.max(0, (e.live ?? 0) - 1);
    e.unbound = Math.max(0, (e.unbound ?? 0) - 1);
    if (row.status === 'sleeping') e.sleeping = Math.max(0, (e.sleeping ?? 0) - 1);
  }
  target.sessions = [...(target.sessions ?? []).filter((s) => s.bound), { sessionId, bound: true }, ...(target.sessions ?? []).filter((s) => !s.bound)];
  target.live = (target.live ?? 0) + 1;
  if (row.status === 'sleeping') target.sleeping = (target.sleeping ?? 0) + 1;
  const boundBy = `principal:${d.me?.principalId ?? d.me?.id ?? 1}`;
  const boundAt = nowIso().slice(0, 19).replace('T', ' ');
  Object.assign(row, { orgChartId: header.chartId, orgChartRevision: header.latestRevision, orgNode: node.id, orgBoundBy: boundBy, orgBoundAt: boundAt });
  return { sessionId, orgChart: header.name, orgChartId: header.chartId, orgChartRevision: header.latestRevision, orgNode: node.id,
    orgBoundBy: boundBy, orgBoundAt: boundAt, chartWarnings: violation ? [violation] : [] };
}

function orgMockLive(store, name, doc) {
  const live = store.live[name];
  const by = new Map((live?.nodes ?? []).map((r) => [r.node, r]));
  return { day: live?.day ?? nowIso().slice(0, 10), nodes: doc.nodes.map((n) => by.get(n.id) ?? { node: n.id, live: 0, sleeping: 0, launching: 0, usedToday: { ...ORG_USAGE_ZERO }, budget: null }) };
}

async function mockRequestInner(method, path, body, scope = {}) {
  const d = await mockDb();
  const url = new URL(path, 'http://mock.invalid');
  const p = url.pathname;
  const q = url.searchParams;
  const token = getToken() ?? '';

  // Sign-in probe. Special mock tokens exercise the failure states
  // (documented in web/README.md): "revoked" → 401, "bootstrap" → the
  // no-principals-yet first-run signal.
  if (method === 'GET' && p === '/api/me') {
    if (token === 'bootstrap') throw new ApiError(401, 'no_principals', 'No principals exist yet.');
    if (!token || token === 'revoked') throw new ApiError(401, 'unauthorized', 'Invalid or revoked token.');
    return clone({ ...d.me, workspaces: d.workspaces.map((w) => ({ slug: w.slug, label: w.label, canWrite: true, canMaintain: d.me.isAdmin === true })) });
  }

  // The device routes (the phone page,
  // web/m.html). See the block comment at the end of this file for what the
  // mock does and does not imitate.
  if (p === '/api/devices' || p.startsWith('/api/devices/')) {
    const handled = await mockDeviceRoutes(d, method, p, body, token);
    if (handled !== undefined) return handled;
  }
  // The content routes web/ui/viewer.js reads; their mock twin is mockContentRoute below.
  if (method === 'GET' && (p === '/api/content/roots' || p === '/api/content/dir' || p === '/api/content/file')) {
    return clone(await mockContentRoute(p, q));
  }
  if (p === '/api/content/views' && (method === 'POST' || method === 'DELETE')) return clone(await mockContentViewRoute(method, body, q));
  if (p === '/api/content/resolve' && method === 'POST') return clone(await mockContentResolveRoute(body));
  if (method === 'GET' && p === '/api/version') {
    // `health` is the watchdog's verdict; healthy unless the fixture says otherwise.
    // The server's GET /api/version has its own key set (schemaVersion, version, the two protocol numbers, `job`), not
    // /api/status's `version` block (schema, migrationsPending): web/httpContract.test.mjs holds it to the golden.
    const { schema, migrationsPending: _pending, web: _web, ...build } = d.status.version ?? { version: 'mock' };
    void _pending; void _web; // a default mock answers like an older daemon: no `web` block (m/versionNotice.test.mjs); /api/version writes `version` only
    return clone({
      ...build, pid: d.status.pid ?? 0, schemaVersion: schema ?? 0, internalProtocol: 1, runnerProtocol: 1,
      job: { inJob: false, breakaway: 'unknown', limits: 'none', parentImage: '', parentPid: 0, parentPinned: false, parentPinReason: null, probed: true, detachMode: null },
      health: d.status.health ?? { ok: true, sampledAt: null, stalls: [], leads: [] },
      ...mockVersionSkew(),
    });
  }

  // The same localStorage key that picks the mock's storage backend (kaarne.mock.storageBackend =
  // 'postgres') makes /api/status answer with the Postgres-typed storage + database blocks, so the Status page can be seen both ways.
  if (method === 'GET' && p === '/api/status') return clone(mockBackupBackend() === 'postgres' ? { ...d.status, ...MOCK_POSTGRES_STORAGE_STATUS } : d.status);
  if (method === 'GET' && p === '/api/jobs') return clone(d.jobs);
  if (method === 'GET' && p === '/api/workspaces') return clone(d.workspaces);

  if (method === 'POST' && p === '/api/workspaces') {
    const { slug, label } = body ?? {};
    if (!SLUG_RE.test(slug ?? '')) throw new ApiError(400, 'bad_slug', 'Slug must match ^[a-z0-9][a-z0-9-]*$');
    if (d.workspaces.some((w) => w.slug === slug)) throw new ApiError(409, 'exists', `Workspace "${slug}" already exists.`);
    const ws = { slug, label: label || slug, projectCount: 0, memberCount: 1 };
    d.workspaces.push(ws);
    d.reposByWs[slug] = [];
    return clone(ws);
  }

  let m;
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)$/)) && method === 'PATCH') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (body?.label != null) ws.label = body.label;
    return clone(ws);
  }

  // Deletion severs bindings, destroys nothing — mirrors the real
  // Storage::delete_workspace cascade: repos to Unassigned, memberships
  // removed, memories unbound (the mock has no memory-per-workspace state
  // to update, so that count is fixture flavor).
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)$/)) && method === 'DELETE') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const repos = d.reposByWs[ws.slug] ?? [];
    d.unassigned.push(...repos);
    delete d.reposByWs[ws.slug];
    delete d.linksByWs[ws.slug];
    d.workspaces.splice(d.workspaces.indexOf(ws), 1);
    let removedMembers = 0;
    for (const pr of d.principals) {
      const before = pr.memberships.length;
      pr.memberships = pr.memberships.filter((mm) => mm.workspace !== ws.slug);
      removedMembers += before - pr.memberships.length;
    }
    return { detachedRepos: repos.length, removedMembers, unboundMemories: 0 };
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/repos$/))) {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (method === 'GET') return clone(d.reposByWs[ws.slug] ?? []);
    if (method === 'POST') {
      const { repoKey, label } = body ?? {};
      if (!SLUG_RE.test(repoKey ?? '')) throw new ApiError(400, 'bad_slug', 'Repo key must match ^[a-z0-9][a-z0-9-]*$');
      if ((d.reposByWs[ws.slug] ?? []).some((r) => r.repoKey === repoKey)) {
        throw new ApiError(409, 'exists', `"${repoKey}" is already registered in this workspace.`);
      }
      const repo = {
        id: d.nextRepoId++, repoKey, label: label || repoKey,
        files: 0, symbols: 0, distinctBlobs: 0, embedded: null,
        lastIngest: null, currentTask: null,
      };
      d.reposByWs[ws.slug].push(repo);
      ws.projectCount = d.reposByWs[ws.slug].length;
      return clone(repo);
    }
  }

  // Language breakdown + parse-health for the
  // Code group overview's stat tiles. Fixture-per-workspace, same
  // convention as repos__<slug>.json.
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/code-stats$/)) && method === 'GET') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const data = await loadJson(`code_stats__${ws.slug}`).catch(() => ({ totalFiles: 0, healthyFiles: 0, byLanguage: [] }));
    return clone(data);
  }

  // GET /api/workspaces/:slug/summary, the
  // workspace page's header counts. Fixture-per-workspace like code-stats
  // above; an unfixtured workspace answers the same all-zero shape the real
  // route gives an empty workspace (key set pinned by apiContract.test.mjs
  // and by the C++ route test).
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/summary$/)) && method === 'GET') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const empty = {
      slug: ws.slug, label: ws.label || ws.slug,
      repos: { count: 0, local: 0, vault: 0 }, files: 0, symbols: 0,
      plans: { active: 0, draft: 0, done: 0 }, tasks: { open: 0, blocked: 0 },
      sessions: { running: 0, needsInput: 0 }, memories: { count: 0 },
    };
    const data = await loadJson(`workspace_summary__${ws.slug}`).catch(() => empty);
    return clone(data);
  }

  // The workspace page's Links panel: the real
  // GET/POST /api/workspaces/:slug/links and DELETE .../links/:toSlug
  // (ApiRoutes.cpp; the Configure hub's "Vaults & links" page reads the GET too). A row is {toSlug, toLabel, createdBy, createdAt}; POST
  // answers the whole refreshed list (like the real route), DELETE
  // {removed: true}. Mutations live in the in-memory overlay only.
  async function loadLinks(ws) {
    if (!d.linksByWs[ws.slug]) d.linksByWs[ws.slug] = await loadJson(`workspace_links__${ws.slug}`).catch(() => []);
    return d.linksByWs[ws.slug];
  }
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/links$/)) && (method === 'GET' || method === 'POST')) {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const links = await loadLinks(ws);
    if (method === 'POST') {
      const to = body?.to ?? '';
      if (!to) throw new ApiError(400, 'bad_request', '"to" (the target workspace slug) is required.');
      if (to === ws.slug) throw new ApiError(400, 'bad_request', 'A workspace cannot link to itself.');
      const target = d.workspaces.find((w) => w.slug === to);
      if (!target) throw new ApiError(404, 'not_found', `No such workspace "${to}".`);
      if (!links.some((l) => l.toSlug === to)) {
        links.push({ toSlug: to, toLabel: target.label || to, createdBy: d.me.slug, createdAt: nowIso() });
      }
    }
    return clone(links);
  }
  // GET/POST /api/workspaces/:slug/repo-links and DELETE .../repo-links/:repoId (ApiRoutes.cpp):
  // a row is {repoId, repo, workspace, label, createdBy, createdAt}; POST {repo: "ws/key"} answers the refreshed list,
  // DELETE {removed: true}. The same refusals as the real route (own repo, unknown repo); mutations stay in memory.
  async function loadRepoLinks(ws) {
    if (!d.repoLinksByWs[ws.slug]) d.repoLinksByWs[ws.slug] = await loadJson(`workspace_repo_links__${ws.slug}`).catch(() => []);
    return d.repoLinksByWs[ws.slug];
  }
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/repo-links$/)) && (method === 'GET' || method === 'POST')) {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const links = await loadRepoLinks(ws);
    if (method === 'POST') {
      const name = body?.repo ?? '';
      if (!name) throw new ApiError(400, 'bad_request', '"repo" (the repo name, "workspace/key") is required.');
      const [slug, key] = [name.slice(0, name.indexOf('/')), name.slice(name.indexOf('/') + 1)];
      const owner = d.workspaces.find((w) => w.slug === slug);
      const repo = owner ? (d.reposByWs[owner.slug] ?? []).find((r) => r.repoKey === key) : null;
      if (!repo) throw new ApiError(404, 'not_found', `No such repo "${name}".`);
      if (slug === ws.slug) throw new ApiError(400, 'bad_request', `"${name}" is one of this workspace's own repos.`);
      if (!links.some((l) => l.repoId === repo.id)) {
        links.push({ repoId: repo.id, repo: name, workspace: slug, label: repo.label ?? '', createdBy: d.me.slug, createdAt: nowIso() });
        links.sort((a, b) => a.repo.localeCompare(b.repo));
      }
    }
    return clone(links);
  }
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/repo-links\/([^/]+)$/)) && method === 'DELETE') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const links = await loadRepoLinks(ws);
    const at = links.findIndex((l) => String(l.repoId) === m[2]);
    if (at === -1) throw new ApiError(404, 'not_found', 'No such repo link.');
    links.splice(at, 1);
    return { removed: true };
  }
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/links\/([^/]+)$/)) && method === 'DELETE') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const links = await loadLinks(ws);
    const at = links.findIndex((l) => l.toSlug === m[2]);
    if (at === -1) throw new ApiError(404, 'not_found', 'No such workspace link.');
    links.splice(at, 1);
    return { removed: true };
  }

  // session(action="notify")'s
  // manual-verification fixture: the real route composes open questions +
  // draft plans + fired watches + active session(notify) rows (Storage::
  // list_active_notifications_for_workspace) in one feed; the mock only
  // stands in the 'notify' kind (the other three kinds have no mock route).
  // Lazy per-workspace, same convention as freshnessByWs. POST
  // .../:id/dismiss removes it from THIS in-memory list only — a refresh
  // reloads the fixture, same "lost on refresh" contract every other mock
  // mutation in this file already carries.
  // `:slug === "all"` mirrors the real route's
  // own explicit global-visibility sentinel (ApiRoutes.cpp), same
  // convention the /api/agent-sessions?workspace=all mock branch above
  // already established: every fixture workspace's rows, merged, each
  // tagged with workspaceId/workspaceSlug (always present now, scoped or
  // all alike — the real route's own shape). No visibility/membership
  // filtering here, same "not a security boundary, a design/QA fixture"
  // tier the agent-sessions mock branch already documents.
  async function loadNotificationRows(wsSlug) {
    if (!d.notificationsByWs[wsSlug]) {
      d.notificationsByWs[wsSlug] = await loadJson(`notifications__${wsSlug}`).catch(() => []);
    }
    return d.notificationsByWs[wsSlug];
  }
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/notifications$/)) && method === 'GET') {
    let rows;
    if (m[1] === 'all') {
      const perWorkspace = await Promise.all(d.workspaces.map(async (ws, i) => {
        const wsRows = await loadNotificationRows(ws.slug);
        return wsRows.map((n) => ({ ...n, workspaceId: n.workspaceId ?? i + 1, workspaceSlug: n.workspaceSlug ?? ws.slug }));
      }));
      // The instance-level 'reap' items join the `all` feed (the real route:
      // admin only; the mock's signed-in member is the fixture admin).
      d.reapBaseMs ??= Date.now();
      d.reapDismissed ??= new Set();
      const reapItems = mockReapFeedItems(mockReapRuns(d.reapBaseMs, Date.now(), d.reapDismissed));
      rows = [...perWorkspace.flat(), ...reapItems].sort((a, b) => (b.createdAt ?? '').localeCompare(a.createdAt ?? ''));
    } else {
      const ws = d.workspaces.find((w) => w.slug === m[1]);
      if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
      const wsIndex = d.workspaces.findIndex((w) => w.slug === ws.slug);
      rows = (await loadNotificationRows(ws.slug)).map((n) => (
        { ...n, workspaceId: n.workspaceId ?? wsIndex + 1, workspaceSlug: n.workspaceSlug ?? ws.slug }
      ));
    }
    // The real route wraps the array as {notifications: [...]}
    // (ApiRoutes.cpp's own res.set_content shape) — notificationsTenant.js
    // reads `res?.notifications`, so a bare array here would silently look
    // like zero results instead of a real fixture.
    return { notifications: clone(rows) };
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/notifications\/([^/]+)\/dismiss$/)) && method === 'POST') {
    // A reap-run item belongs to no workspace — the slug is not consulted (clients send `all`).
    const reapId = /^reap-run-(\d+)$/.exec(m[2]);
    if (reapId) {
      d.reapBaseMs ??= Date.now();
      d.reapDismissed ??= new Set();
      const id = Number(reapId[1]);
      if (!mockReapRuns(d.reapBaseMs).some((r) => r.id === id)) throw new ApiError(404, 'not_found', 'No such notification.');
      d.reapDismissed.add(id);
      return { dismissed: true };
    }
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (!d.notificationsByWs[ws.slug]) {
      d.notificationsByWs[ws.slug] = await loadJson(`notifications__${ws.slug}`).catch(() => []);
    }
    const list = d.notificationsByWs[ws.slug];
    const idx = list.findIndex((n) => n.id === m[2]);
    if (idx === -1) throw new ApiError(404, 'not_found', 'No such notification.');
    list.splice(idx, 1);
    return { dismissed: true };
  }

  if ((m = p.match(/^\/api\/repos\/(\d+)$/)) && method === 'PATCH') {
    const id = Number(m[1]);
    for (const [slug, repos] of Object.entries(d.reposByWs)) {
      const repo = repos.find((r) => r.id === id);
      if (!repo) continue;
      if (body?.label != null) repo.label = body.label;
      // The hand-set content profile ("code" | "documents", null = back to the guess). The guess and
      // its reasons stay beside an override, like the daemon's repo JSON.
      if (body && 'contentProfile' in body) {
        if (body.contentProfile !== null && body.contentProfile !== 'code' && body.contentProfile !== 'documents') {
          throw new ApiError(400, 'bad_request', 'contentProfile must be "code", "documents" or null.');
        }
        const was = repo.contentProfile ?? null;
        const guessed = was?.guessedProfile ?? null;
        if (body.contentProfile !== null) {
          repo.contentProfile = { profile: body.contentProfile, reasons: was?.reasons ?? [], setByHand: true, guessedProfile: guessed };
        } else {
          repo.contentProfile = guessed ? { profile: guessed, reasons: was?.reasons ?? [], setByHand: false, guessedProfile: guessed } : null;
        }
      }
      if (body && 'workspaceId' in body && body.workspaceId === null) {
        repos.splice(repos.indexOf(repo), 1);
        d.unassigned.push(repo);
        const ws = d.workspaces.find((w) => w.slug === slug);
        if (ws) ws.projectCount = repos.length;
      }
      // The freshness page's toggle — flip it on whatever
      // freshness fixture happens to be loaded (lazy per-workspace, so a
      // repo whose freshness page was never opened this session just
      // won't reflect the change, an acceptable dev-harness-only gap).
      if (body && typeof body.autoRepair === 'boolean') {
        for (const doc of Object.values(d.freshnessByWs)) {
          const row = doc.repos.find((r) => r.repoId === id);
          if (row) row.autoRepair = body.autoRepair;
        }
      }
      return clone(repo);
    }
    throw new ApiError(404, 'not_found', 'No such repo.');
  }

  // The freshness surface: stale/dirty counts + the
  // auto-repair flag per repo, one aggregate call per workspace (mirrors
  // GET /api/repos/:id/files' per-repo fixtures, but keyed by workspace
  // since that's the page's own scope).
  if (method === 'GET' && p === '/api/freshness') {
    const slug = q.get('workspace');
    if (!slug) throw new ApiError(400, 'bad_request', 'Freshness is per-workspace — pass ?workspace=<slug>.');
    if (!d.workspaces.some((w) => w.slug === slug)) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (!d.freshnessByWs[slug]) {
      d.freshnessByWs[slug] = await loadJson(`freshness__${slug}`).catch(() => ({ repos: [], totals: { changedCount: 0, missingCount: 0, dirtyCount: 0 } }));
    }
    return clone(d.freshnessByWs[slug]);
  }

  // The Orchestrator's session board. Same per-workspace,
  // required-query-param convention as /api/freshness above. `status`
  // narrows client-side here (the real route pushes it into SQL — mock
  // mode has no SQL to push it into, so it just filters the fixture array,
  // same observable behavior).
  //
  // `?workspace=all` mirrors the real route's own explicit global mode
  // (ApiRoutes.cpp): every workspace's fixture, merged, each row tagged
  // with workspaceId/workspaceSlug the same way the real
  // agent_session_row_json now does (AgentSessionJson.cpp) — the board and
  // bar's new sectioning reads those fields, so mock mode has to carry
  // them or the whole "look at it in a browser" workflow (web/README.md)
  // breaks for this page. No visibility/membership filtering here (mock
  // mode has no principal-membership model to filter against) — every
  // fixture workspace's sessions show, same "not a security boundary, a
  // design/QA fixture" tier as the rest of this file's mock mutations.
  // Settings' sessions-maintenance list, in the real
  // route's shape. Read off the fixtures instead of
  // always empty — a row carrying `stale: true` (+ staleReason, the list route's own
  // fields) is listed, and a fixture row's mock-only `mockStaleExclusion`
  // (heldBranch | liveProcess | liveSuccessor | liveDescendant) is the verdict the real
  // scan would have reached for it. Only the maintenance-demo fixture carries either, so
  // every other demo still answers "nothing stale, nothing excluded". A DELETE splices the
  // row out of the same arrays, so a deleted row leaves this answer too.
  if (method === 'GET' && p === '/api/agent-sessions/stale') {
    await Promise.all(d.workspaces.filter((w) => !d.agentSessionsByWs[w.slug]).map(async (w) => {
      const loaded = await loadJson(`agent_sessions__${w.slug}`).catch(() => []);
      d.agentSessionsByWs[w.slug] ??= loaded;
    }));
    const all = Object.values(d.agentSessionsByWs).flat();
    const exclusions = ['heldBranch', 'liveProcess', 'liveSuccessor', 'liveDescendant'];
    const excludedIds = Object.fromEntries(exclusions.map((k) => [k, all.filter((r) => r.mockStaleExclusion === k).map((r) => r.sessionId)]));
    const sessions = all.filter((r) => r.stale === true).map((r) => ({
      sessionId: r.sessionId, title: r.title ?? null, role: r.role ?? null, status: r.status,
      origin: r.origin ? { kind: r.origin.kind, id: r.origin.id } : null, spawnedBy: r.spawnedBySessionId ?? null,
      lineageId: r.lineageId ?? null, closedAt: r.closedAt ?? null,
      ageHours: r.closedAt ? Math.round((Date.now() - Date.parse(r.closedAt)) / 360000) / 10 : null,
      staleReason: r.staleReason ?? null, worktree: null, buildDir: null,
    }));
    return {
      olderThanHours: Number(q.get('olderThanHours')) || 24, generatedAt: new Date().toISOString(), count: sessions.length,
      totals: { rows: sessions.length, worktrees: 0, buildDirs: 0, buildBytes: 0, checkoutBytes: 0, sizesComplete: true }, sessions,
      excluded: Object.fromEntries(exclusions.map((k) => [k, excludedIds[k].length])), excludedIds,
    };
  }
  if (method === 'GET' && p === '/api/agent-sessions') {
    const slug = q.get('workspace');
    if (!slug) throw new ApiError(400, 'bad_request', 'Agent sessions are per-workspace — pass ?workspace=<slug> or ?workspace=all.');

    async function loadWorkspaceRows(wsSlug) {
      if (!d.agentSessionsByWs[wsSlug]) {
        d.agentSessionsByWs[wsSlug] = await loadJson(`agent_sessions__${wsSlug}`).catch(() => []);
      }
      return d.agentSessionsByWs[wsSlug];
    }

    let rows;
    if (slug === 'all') {
      const perWorkspace = await Promise.all(d.workspaces.map(async (ws, i) => {
        const wsRows = await loadWorkspaceRows(ws.slug);
        return wsRows.map((r) => ({ ...mockSessionWithServerFields(r, wsRows), workspaceId: r.workspaceId ?? i + 1, workspaceSlug: r.workspaceSlug ?? ws.slug }));
      }));
      rows = perWorkspace.flat().sort((a, b) => (b.updatedAt ?? '').localeCompare(a.updatedAt ?? ''));
    } else {
      if (!d.workspaces.some((w) => w.slug === slug)) throw new ApiError(404, 'not_found', 'No such workspace.');
      const wsIndex = d.workspaces.findIndex((w) => w.slug === slug);
      const wsRows = await loadWorkspaceRows(slug);
      rows = wsRows.map((r) => ({ ...mockSessionWithServerFields(r, wsRows), workspaceId: r.workspaceId ?? wsIndex + 1, workspaceSlug: r.workspaceSlug ?? slug }));
    }

    // Mirrors
    // ApiRoutes.cpp's own `?under=<sessionId>` subtree filter, needed
    // in mock mode by orchestratorBoard.js's own live-descendant-count
    // probe (the delete confirmation). Walks
    // spawnedBySessionId (the one parent-chain field every mock fixture
    // row already carries — see agent_sessions__*.json) instead of a real
    // depth/rootSessionId column, built against the FULL candidate set
    // (before the status filter below narrows it) so an exited
    // descendant's own still-running children are still reachable.
    const under = q.get('under');
    if (under) {
      const childrenOf = new Map();
      for (const r of rows) {
        if (!r.spawnedBySessionId) continue;
        if (!childrenOf.has(r.spawnedBySessionId)) childrenOf.set(r.spawnedBySessionId, []);
        childrenOf.get(r.spawnedBySessionId).push(r.sessionId);
      }
      const descendantIds = new Set();
      const stack = [under];
      while (stack.length) {
        for (const childId of childrenOf.get(stack.pop()) ?? []) {
          if (!descendantIds.has(childId)) { descendantIds.add(childId); stack.push(childId); }
        }
      }
      rows = rows.filter((r) => descendantIds.has(r.sessionId));
    }

    const status = q.get('status');
    if (status) rows = rows.filter((r) => r.status === status);
    // The includeQuick filter mirrors the real route's own default —
    // quick-chat-tenant sessions stay out unless explicitly asked for.
    if (q.get('includeQuick') !== '1') rows = rows.filter((r) => !r.isQuick);
    // The mock-only stale verdict (see /stale above) is not a list field.
    return clone(rows.map(({ mockStaleExclusion: _verdict, ...r }) => r));
  }

  // The launch route (task: the "New session" form, launchSession.js).
  // Mock mode has no real process to spawn — it just appends a plausible
  // row so the just-launched session actually shows up back on the board,
  // the same round-trip the real route's persistence fix guarantees.
  if (method === 'POST' && p === '/api/agent-sessions') {
    const slug = body?.workspace;
    if (!slug) throw new ApiError(400, 'bad_request', 'Agent sessions are per-workspace — pass `workspace` (slug).');
    if (!d.workspaces.some((w) => w.slug === slug)) throw new ApiError(404, 'not_found', 'No such workspace.');
    // workspace is the only mandatory field:
    // a real launch without workingDir/repoId defaults to a general
    // working directory rather than refusing; mock mode mirrors that.
    if (!d.agentSessionsByWs[slug]) {
      d.agentSessionsByWs[slug] = await loadJson(`agent_sessions__${slug}`).catch(() => []);
    }
    const sessionId = `mock-launch-${Math.random().toString(16).slice(2, 10)}`;
    const now = nowIso();
    d.agentSessionsByWs[slug].push({
      sessionId,
      repo: null,
      status: 'running',
      title: body.title || null,
      harness: 'claude_code',
      harnessKey: 'claude_code',
      capabilities: ['protocol_interrupt', 'slash_compact', 'usage_events', 'images', 'resume'],
      runner: 'local',
      externalSessionId: null,
      model: body.model || null,
      permissionMode: body.permissionMode || null,
      effort: body.effort || null,
      origin: body.originKind ? { kind: body.originKind, id: body.originId, title: body.originId, planId: null } : null,
      isQuick: !!body.isQuick,
      needsInput: false,
      createdAt: now,
      updatedAt: now,
      closedAt: null,
      exitCode: null,
    });
    // The launch answer's binding / askAiDefaultApplied / scopeRepo (LaunchBinding of the real route): the mock has no role policies,
    // so the binding is the raw-arguments one, built from what the request carried.
    const response = {
      sessionId, askAiDefaultApplied: false, scopeRepo: null,
      binding: {
        effort: body.effort || '', endpointId: '', gateCapabilities: 0, harness: 'claude_code', instructionMode: 'replace', model: body.model || '',
        permissionCeiling: '', permissionMode: body.permissionMode || '', policyId: '', policyKey: '', policyRevision: 0, selectedBy: 'raw',
        variantId: '', variantKey: '', variantLabel: '', variantRevision: 0,
      },
    };
    if (body.useWorktree) response.worktree = { path: `/mock/worktrees/${sessionId}`, branch: `kaarne/${body.worktreeName || sessionId}` };
    return response;
  }

  // Mock-only transcript stand-in — see db.transcriptsById's own comment
  // in mockDb() for why this isn't the real SSE shape.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/events$/)) && method === 'GET') {
    if (!(m[1] in d.transcriptsById)) {
      d.transcriptsById[m[1]] = await loadJson(`agent_transcript__${m[1]}`).catch(() => []);
    }
    return clone(d.transcriptsById[m[1]]);
  }

  // The windowed history read, the mock half of
  // ApiRoutes.cpp's GET /:id/transcript (its own JSON channel,
  // /events untouched). Fixture rows carry no event ids, so the row's
  // 1-based array position stands in for eventId — strictly increasing and
  // append-only, which is all the real rowid guarantees the cursor
  // arithmetic relies on. `?before=` is exclusive (0/omitted = tail),
  // `?limit=` clamps to the real route's own bounds.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/transcript$/)) && method === 'GET') {
    if (!(m[1] in d.transcriptsById)) {
      d.transcriptsById[m[1]] = await loadJson(`agent_transcript__${m[1]}`).catch(() => []);
    }
    const all = d.transcriptsById[m[1]].map((row, i) => ({ eventId: i + 1, body: row.body }));
    const before = Number(q.get('before')) || 0;
    const limit = Math.min(Math.max(Number(q.get('limit')) || 200, 1), 1000);
    const eligible = before > 0 ? all.filter((r) => r.eventId < before) : all;
    const rows = eligible.slice(-limit);
    return { rows: clone(rows), hasMore: eligible.length > rows.length };
  }

  // The mock half of
  // ApiRoutes.cpp's GET /:id/outline. That route's own real turns come
  // from parse_turns_from_window over persisted transcript events; mock
  // mode has no such parser (and no NDJSON transcript fixture shaped for
  // one), so this reads a purpose-built `agent_outline__<id>` fixture
  // instead — same per-session-file naming convention `agent_transcript__
  // <id>` already established just above, same graceful `.catch(() => ...)`
  // empty-outline fallback for any session that doesn't have one (a
  // genuinely new/quick session, or one this mock set simply never wrote
  // fixture turns for).
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/outline$/)) && method === 'GET') {
    const outline = await loadJson(`agent_outline__${m[1]}`).catch(() => ({ turns: [], counts: { turns: 0, toolCalls: 0, filesTouched: 0 } }));
    return clone(outline);
  }

  // The mock half of GET /:id/changes
  // ({ sessionId, workingDir, status, diffStat, touchedFiles }; status is
  // `git status --porcelain` text, diffStat `git diff HEAD --stat` text). A
  // purpose-built `agent_changes__<id>` fixture carries a dirty tree; any
  // other session answers a clean one so the "no uncommitted changes" state
  // is exercisable too.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/changes$/)) && method === 'GET') {
    const id = decodeURIComponent(m[1]);
    const changes = await loadJson(`agent_changes__${id}`).catch(() => ({
      sessionId: id, workingDir: `/mock/worktrees/${id}`, status: '', diffStat: '', touchedFiles: [],
    }));
    return clone(changes);
  }

  // The follow-up queue endpoint: mock mode has no live turn to be
  // mid-way through, so it always "sends immediately" — the row's
  // needsInput flips to false the same way a real mid-turn write would
  // read on the NEXT list refresh (a real turn ending is what flips it
  // back, which this mock has no process to simulate — acceptable: the
  // composer's own "queued" vs "sent" copy is driven by the needsInput
  // value read BEFORE this call, not by this response).
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/messages$/)) && method === 'POST') {
    // Text OR images — same rule as the real route (image-paste plan:
    // a pasted screenshot with no caption is a valid message).
    const msgImages = Array.isArray(body?.images) ? body.images : [];
    if (!body?.text && !msgImages.length) throw new ApiError(400, 'bad_request', 'A message needs text or at least one image.');
    if (msgImages.length > 6) throw new ApiError(400, 'bad_request', 'images must be an array of at most 6 items.');
    // `newThread:true` — mirrors the real route (ApiRoutes.cpp):
    // exclusive with `thread`, needs text, the target must be running (409 not_live otherwise,
    // nothing written); a thread is born with the human's user_to_agent first row, origin = the
    // target, the sender a 'reply' participant; the answer adds threadId/messageId/newThread/sessionId.
    let bornThread = null;
    if (body?.newThread != null && typeof body.newThread !== 'boolean') throw new ApiError(400, 'bad_request', '`newThread` must be a boolean.');
    if (body?.newThread === true) {
      if (body.thread) throw new ApiError(400, 'bad_request', 'Pass `thread` to reply into a thread, or `newThread` to start one -- not both.');
      if (!String(body.text ?? '').trim()) throw new ApiError(400, 'bad_request', 'A new thread needs text.');
      let target = null;
      let targetWs = null;
      for (const [wsSlug, rows] of Object.entries(d.agentSessionsByWs)) {
        const row = rows.find((r) => r.sessionId === m[1]);
        if (row) { target = row; targetWs = row.workspaceSlug ?? wsSlug; }
      }
      if (!target) throw new ApiError(404, 'not_found', 'No such agent session.');
      if (target.status !== 'running') {
        throw new ApiError(409, 'not_live', `This agent session is not running (${target.status}), so it can't receive a new message. Pick a running agent, or resume this one first.`);
      }
      const threads = await loadBaseInboxThreads();
      const now = nowIso();
      const threadId = 'th_' + Math.random().toString(16).slice(2, 14);
      const messageId = 'm_' + Math.random().toString(16).slice(2, 10);
      bornThread = {
        threadId, workspaceId: target.workspaceId ?? ((d.workspaces ?? []).findIndex((w) => w.slug === targetWs) + 1 || null), workspaceSlug: targetWs,
        originSessionId: target.sessionId, originTaskId: null, state: 'open', createdAt: now, lastActivityAt: now,
        unreadCount: 0, lastMessageText: body.text, lastMessageDirection: 'user_to_agent',
        senderDeleted: false, senderRole: target.role ?? null, senderTitle: target.title ?? null, senderStatus: target.status,
        origin: null, depth: target.depth ?? 0, parentChain: [],
      };
      threads.push(bornThread);
      d.inboxMessagesByThread[threadId] = [{ id: messageId, text: body.text, direction: 'user_to_agent', priority: 0, createdAt: now, readAt: null }];
      const me = inboxMe();
      d.inboxParticipantsByThread[threadId] = [{ principalId: principalIdOf(me), slug: me, addedBy: 'reply', addedAt: now, addedByPrincipalId: null }];
      bornThread = { ...bornThread, messageId };
    }
    let wasIdle = true;
    // A plain send to a row with no live process is the real route's 409 not_live (resumable says
    // whether Resume can bring it back), never a silent success. Thread replies keep their own path below.
    if (!body?.thread && !body?.newThread) {
      for (const rows of Object.values(d.agentSessionsByWs)) {
        const row = rows.find((r) => r.sessionId === m[1]);
        if (row && row.status !== 'running' && row.status !== 'sleeping') {
          throw new ApiError(409, 'not_live', 'This session has ended; Resume it first');
        }
      }
    }
    for (const rows of Object.values(d.agentSessionsByWs)) {
      const row = rows.find((r) => r.sessionId === m[1]);
      if (row) {
        wasIdle = row.needsInput;
        row.needsInput = false;
        row.updatedAt = nowIso();
      }
    }
    // Mock support: a real mid-turn send QUEUES
    // (FollowUpQueue.hpp) instead of writing immediately -- the mock
    // otherwise "always sends immediately" per this block's own header
    // comment, which left nothing for GET/DELETE .../queue below to show.
    // Tracked separately from d.agentSessionsByWs since the queue is
    // per-session state the real backend keeps in-memory, not a session
    // row field.
    if (!wasIdle && body?.text) {
      if (!d.queueBySession) d.queueBySession = {};
      if (!d.queueBySession[m[1]]) d.queueBySession[m[1]] = [];
      d.queueBySession[m[1]].push(body.text);
    }
    // Mirror the real route's chat echo (a kaarne_user_message transcript
    // event) so a remounted mock transcript shows the user's turn too,
    // images included.
    if (d.transcriptsById[m[1]]) {
      const echo = { type: 'kaarne_user_message', text: body.text ?? '', author: 'you' };
      if (msgImages.length) echo.images = msgImages;
      d.transcriptsById[m[1]].push({ body: JSON.stringify(echo) });
    }
    // The `thread` field — a reply from the Inbox's own thread view
    // (web/views/inbox.js). Mirrors the real route's own contract exactly
    // (ApiRoutes.cpp): additive, `{queued:true}` alone when `thread` is
    // absent (every pre-existing caller of this mock route is
    // unchanged), `{queued:true, threadId,
    // messageId}` when it's a thread reply. A 409 on an unknown/mismatched
    // thread would need cross-checking the thread's own originSessionId
    // against `m[1]` — the real route does exactly that (409 "This thread
    // belongs to a different agent session.") — mirrored here too, rather
    // than silently accepting a reply into someone else's thread.
    let response = { queued: true };
    if (bornThread) {
      response = { queued: true, threadId: bornThread.threadId, messageId: bornThread.messageId, newThread: true, sessionId: m[1] };
    } else if (body?.thread) {
      const threads = await loadInboxThreads();
      const thread = threads.find((t) => t.threadId === body.thread);
      if (!thread) throw new ApiError(404, 'not_found', 'No such thread.');
      if (thread.originSessionId !== m[1]) {
        throw new ApiError(409, 'conflict', 'This thread belongs to a different agent session.');
      }
      const messages = await loadInboxMessages(thread.threadId);
      const messageId = 'm_' + Math.random().toString(16).slice(2, 10);
      messages.push({ id: messageId, text: body.text ?? '', direction: 'user_to_agent', priority: 0, createdAt: nowIso(), readAt: null });
      recomputeUnread(thread, messages);
      response = { queued: true, threadId: thread.threadId, messageId };
      // Mirrored: the replier takes part ('reply'; an origin/backfill row is
      // upgraded), an @<slug> naming a not-revoked member of the thread's workspace is invited
      // ('mention', addedByPrincipalId = the replier), and an @s:<id> stays text and is listed in
      // `ignoredMentions` (present only when non-empty) -- a thread has one lineage, no fan-out.
      const people = await loadInboxParticipants(thread.threadId);
      const me = inboxMe();
      const replier = people.find((x) => x.slug === me);
      if (!replier) people.push({ principalId: principalIdOf(me), slug: me, addedBy: 'reply', addedAt: nowIso(), addedByPrincipalId: null });
      else if (replier.addedBy === 'origin' || replier.addedBy === 'backfill') replier.addedBy = 'reply';
      const ignored = [];
      for (const token of new Set(String(body.text ?? '').match(/(?:^|\s)@[A-Za-z0-9:_-]+/g)?.map((x) => x.trim()) ?? [])) {
        if (token.startsWith('@s:')) { ignored.push(token); continue; }
        const slug = token.slice(1);
        const person = d.principals.find((pr) => pr.slug === slug && !pr.revokedAt
          && (pr.isAdmin || (pr.memberships ?? []).some((ms) => ms.workspace === thread.workspaceSlug)));
        if (person && !people.some((x) => x.slug === slug)) {
          people.push({ principalId: principalIdOf(slug), slug, addedBy: 'mention', addedAt: nowIso(), addedByPrincipalId: principalIdOf(me) });
        }
      }
      if (ignored.length) response.ignoredMentions = ignored;
    }
    return response;
  }

  // Esc-interrupt — mock mode has no live process to
  // close stdin on, so this just mirrors the real route's minimal
  // response shape ({stopped:true}) so the composer's own error path
  // isn't exercised by a route mock simply doesn't recognize.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/stop$/)) && method === 'POST') {
    let found = false;
    for (const rows of Object.values(d.agentSessionsByWs)) {
      const row = rows.find((r) => r.sessionId === m[1]);
      if (row) {
        found = true;
        // stop closes stdin, which ENDS the session (see the Esc comment in the composer).
        if (row.status === 'running') { row.status = 'exited'; row.closedAt = nowIso(); row.updatedAt = row.closedAt; row.needsInput = false; }
        break;
      }
    }
    if (!found) throw new ApiError(404, 'not_found', 'No such agent session.');
    return { stopped: true };
  }

  // The real .../interrupt route (ApiRoutes.cpp) replaces
  // Esc's own call to .../stop above (orchestratorComposer.js's Escape
  // handler); without a handler for it this mock would
  // 404 through the fallback catch-all below. Mirrors the real
  // route's own documented finding: SIGINT ends the process
  // the same as stop did, so it auto-respawns — respawned:true is the
  // honest, common case; needsInput flips true the same way a real
  // interrupt leaves the session ready for the next message.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/interrupt$/)) && method === 'POST') {
    let found = false;
    for (const rows of Object.values(d.agentSessionsByWs)) {
      const row = rows.find((r) => r.sessionId === m[1]);
      if (row) { found = true; row.needsInput = true; row.updatedAt = nowIso(); break; }
    }
    if (!found) throw new ApiError(404, 'not_found', 'No such agent session.');
    return { respawned: true };
  }

  // Queue management: mirrors the real GET/DELETE
  // .../queue routes (ApiRoutes.cpp) over the mock queue populated above
  // in the /messages handler. AgentSessionRegistry::interrupt() does not
  // touch follow_ups on the real backend, so this mock doesn't clear
  // d.queueBySession on interrupt either — an interrupted queue stays
  // queued, same honest gap the frontend deliberately left unpromised.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/queue$/)) && method === 'GET') {
    const items = d.queueBySession?.[m[1]] ?? [];
    return { queue: items.map((text, index) => ({ index, text })) };
  }
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/queue\/(\d+)$/)) && method === 'DELETE') {
    const items = d.queueBySession?.[m[1]];
    const index = Number(m[2]);
    if (!items || index < 0 || index >= items.length) throw new ApiError(404, 'not_found', 'No such queued message.');
    items.splice(index, 1);
    return {};
  }

  // Session resume plan — mock mode has no registry to actually lose
  // track of, so nothing here ever sets resumable:true on its own; this
  // handler exists so a row an authored fixture DOES mark
  // resumable (or a plain closed one with an externalSessionId) can
  // still be clicked through the same UI path in mock mode.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/resume$/)) && method === 'POST') {
    let found = null;
    for (const rows of Object.values(d.agentSessionsByWs)) {
      const row = rows.find((r) => r.sessionId === m[1]);
      if (row) { found = row; break; }
    }
    if (!found) throw new ApiError(404, 'not_found', 'No such agent session.');
    if (!found.externalSessionId) {
      throw new ApiError(400, 'bad_request', 'This session has no external session id recorded — nothing to resume.');
    }
    found.status = 'running';
    found.resumable = false;
    found.closedAt = null;
    found.exitCode = null;
    found.updatedAt = nowIso();
    if (body?.model) found.model = body.model;
    if (body?.permissionMode) found.permissionMode = body.permissionMode;
    if (body?.effort) found.effort = body.effort;
    return { resumed: true };
  }

  // The wake log and the Wake button, mirroring WakeRoutes.cpp. State lives in
  // d.wakeEventsBySession (lazy, from wake_log__<sessionId>.json when a fixture exists, else empty), newest first.
  // A poke on a sleeping session records one `poke` event (a second poke by the same member folds into it, as the
  // server's idempotent record does); a session that is not sleeping answers the real 409.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/(wake-log|wake)$/)) && ((m[2] === 'wake-log' && method === 'GET') || (m[2] === 'wake' && method === 'POST'))) {
    const sid = decodeURIComponent(m[1]);
    const findWakeRow = () => Object.values(d.agentSessionsByWs).flat().find((r) => r.sessionId === sid);
    let row = findWakeRow();
    if (!row) { // a cold layer: the session page opens a row by id before any list is fetched
      await Promise.all(d.workspaces.filter((w) => !d.agentSessionsByWs[w.slug]).map(async (w) => {
        const loaded = await loadJson(`agent_sessions__${w.slug}`).catch(() => []);
        d.agentSessionsByWs[w.slug] ??= loaded;
      }));
      row = findWakeRow();
    }
    if (!row) throw new ApiError(404, 'not_found', 'No such agent session.');
    d.wakeEventsBySession ??= {};
    if (!d.wakeEventsBySession[sid]) {
      const doc = await loadJson(`wake_log__${sid}`).catch(() => null);
      d.wakeEventsBySession[sid] = doc?.events ?? [];
    }
    const events = d.wakeEventsBySession[sid];
    if (m[2] === 'wake-log') return clone({ sessionId: sid, status: row.status, events });
    if (row.status !== 'sleeping') {
      throw new ApiError(409, 'not_sleeping', `Only a sleeping session can be woken; this one is ${row.status}.`);
    }
    const subject = `poke:${d.me?.slug ?? 'admin'}`;
    const existing = events.find((e) => e.kind === 'poke' && e.subject === subject && !e.delivered);
    const stamp = nowIso();
    if (existing) {
      existing.repeatCount += 1;
      existing.updated = stamp;
    } else {
      events.unshift({
        eventId: Math.max(0, ...events.map((e) => e.eventId)) + 1, kind: 'poke', subject, payload: `poked by ${d.me?.slug ?? 'admin'}`,
        repeatCount: 1, created: stamp, updated: stamp, delivered: null, attempts: 0, form: null,
      });
    }
    row.readyEventCount = (row.readyEventCount ?? 0) + (existing ? 0 : 1);
    return clone({ sessionId: sid, eventId: (existing ?? events[0]).eventId, created: !existing, kind: 'poke', subject });
  }

  // Delivery attempts, mirroring
  // ApiRoutes.cpp's GET .../delivery-attempts and POST
  // .../delivery-attempts/:attempt/resolve. State lives in
  // d.deliveryAttemptsBySession (lazy, from delivery_attempts__<sessionId>.json;
  // a session with no fixture has an empty list). Only a rejected/uncertain
  // attempt resolves; anything else — dispatch_begun, an already retried/discarded
  // one (a duplicate click), or an id ending "-stale" (MOCK: another tab settled it
  // first, so the first click answers 409 and the row flips to settled) — is the
  // real route's 409 with its message shape; an unknown id is a 404.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/delivery-attempts(?:\/([^/]+)\/resolve)?$/))) {
    const sid = decodeURIComponent(m[1]);
    const row = Object.values(d.agentSessionsByWs).flat().find((r) => r.sessionId === sid);
    const known = row || (await Promise.all(d.workspaces.filter((w) => !d.agentSessionsByWs[w.slug]).map(async (w) => {
      d.agentSessionsByWs[w.slug] ??= await loadJson(`agent_sessions__${w.slug}`).catch(() => []);
    })), Object.values(d.agentSessionsByWs).flat().find((r) => r.sessionId === sid));
    if (!known) throw new ApiError(404, 'not_found', 'No such agent session.');
    d.deliveryAttemptsBySession ??= {};
    if (!d.deliveryAttemptsBySession[sid]) {
      const doc = await loadJson(`delivery_attempts__${sid}`).catch(() => null);
      d.deliveryAttemptsBySession[sid] = doc?.deliveryAttempts ?? [];
    }
    const attempts = d.deliveryAttemptsBySession[sid];
    const unresolvedNow = () => attempts.filter((a) => a.unresolved).length;
    if (method === 'GET' && m[2] === undefined) {
      return clone({ sessionId: sid, queue: `agent-session:${sid}`, unresolved: unresolvedNow(), deliveryAttempts: attempts });
    }
    if (method === 'POST' && m[2] !== undefined) {
      if (body?.resolution !== 'retry' && body?.resolution !== 'discard') {
        throw new ApiError(400, 'bad_request', '`resolution` must be "retry" or "discard".');
      }
      const attempt = attempts.find((a) => a.attemptId === decodeURIComponent(m[2]));
      if (!attempt) throw new ApiError(404, 'not_found', 'No such delivery attempt on this session.');
      const settleElsewhere = attempt.attemptId.endsWith('-stale') && attempt.resolvable;
      if (!attempt.resolvable || settleElsewhere) {
        const was = settleElsewhere ? 'retried' : attempt.state;
        if (settleElsewhere) { attempt.state = 'retried'; attempt.resolvable = false; attempt.unresolved = false; }
        throw new ApiError(409, 'conflict', `Delivery attempt is "${was}" — only a rejected or uncertain attempt can be resolved (already resolved, or not settled yet); nothing changed.`);
      }
      attempt.state = body.resolution === 'retry' ? 'retried' : 'discarded';
      attempt.resolvable = false;
      attempt.unresolved = false;
      if (row && 'unresolvedDeliveryAttempts' in row) row.unresolvedDeliveryAttempts = unresolvedNow();
      return {
        sessionId: sid, attemptId: attempt.attemptId, resolution: body.resolution, state: attempt.state,
        mailboxId: body.resolution === 'retry' ? 'mbx_' + Math.random().toString(16).slice(2, 10) : null,
        unresolved: unresolvedNow(),
      };
    }
  }

  // pending Codex requests, mirroring ApiRoutes.cpp's
  // GET .../codex-requests and POST .../codex-requests/:requestId/decide. State is
  // d.codexRequestsBySession (lazy, from codex_requests__<sessionId>.json; a session
  // with no fixture is live:false with no requests, as for a session with no Codex
  // adapter). The POST echoes the real route's gates: 400 bad decision / missing
  // generation, 409 a wrong generation or a request that is not pending (a request
  // id ending "-stale" answers 409 once and is then gone: another tab decided it).
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/codex-requests(?:\/([^/]+)\/decide)?$/))) {
    const sid = decodeURIComponent(m[1]);
    const known = (await Promise.all(d.workspaces.filter((w) => !d.agentSessionsByWs[w.slug]).map(async (w) => {
      d.agentSessionsByWs[w.slug] ??= await loadJson(`agent_sessions__${w.slug}`).catch(() => []);
    })), Object.values(d.agentSessionsByWs).flat().find((r) => r.sessionId === sid));
    if (!known) throw new ApiError(404, 'not_found', 'No such agent session.');
    d.codexRequestsBySession ??= {};
    if (!d.codexRequestsBySession[sid]) {
      const doc = await loadJson(`codex_requests__${sid}`).catch(() => null);
      d.codexRequestsBySession[sid] = doc ?? { sessionId: sid, live: false, generation: null, requests: [] };
    }
    const state = d.codexRequestsBySession[sid];
    if (method === 'GET' && m[2] === undefined) return clone(state);
    if (method === 'POST' && m[2] !== undefined) {
      const decision = body?.decision;
      if (!['accept', 'acceptForSession', 'decline', 'cancel'].includes(decision)) {
        throw new ApiError(400, 'bad_request', '`decision` must be "accept", "acceptForSession", "decline" or "cancel" (the request\'s `decisions` say which it takes).');
      }
      if (typeof body?.generation !== 'string' || body.generation === '') {
        throw new ApiError(400, 'bad_request', '`generation` is required: echo the token GET /api/agent-sessions/:id/codex-requests returned.');
      }
      if (!state.live) throw new ApiError(409, 'conflict', 'This session has no live Codex app-server process; the request is gone.');
      const requestId = decodeURIComponent(m[2]);
      const idx = state.requests.findIndex((r) => r.requestId === requestId);
      if (body.generation !== state.generation || idx === -1) {
        throw new ApiError(409, 'conflict', 'That request is not pending (already answered, or the process was replaced).');
      }
      if (requestId.endsWith('-stale') && !state.staleSpent) {
        state.staleSpent = true;
        state.requests.splice(idx, 1);
        throw new ApiError(409, 'conflict', 'That request is not pending (already answered, or the process was replaced).');
      }
      state.requests.splice(idx, 1);
      return { sessionId: sid, requestId, decision, generation: state.generation, status: 'queued' };
    }
  }

  // The board's two bottom cards read these routes in mock mode:
  // GET /api/build-jobs (+ ?session= / ?worktree= /
  // ?limit=, the real route's ApiRoutes.cpp query params), its per-job
  // /log stream and POST /cancel, and GET /api/agent-sessions/worktrees.
  // Field names are the real routes' (build_job_row_json_http; the worktrees
  // response orchestratorBoard.js reads); the rows live in
  // web/mock/build_jobs.json / agent_worktrees.json, and a cancel only flips
  // the in-memory overlay (lost on refresh, like every other mock mutation).
  // The worktrees route MUST sit above the single-session read below — its
  // `:id` pattern would otherwise swallow "worktrees" as a session id.
  if (method === 'GET' && p === '/api/agent-sessions/worktrees') {
    if (!d.agentWorktrees) d.agentWorktrees = await loadJson('agent_worktrees');
    return clone(d.agentWorktrees);
  }
  async function mockJobRows() {
    // one load, shared by calls that overlap; rows an upsert added before it finished stay
    mockJobsStore.ready ??= (async () => {
      const fx = await loadJson('job_table');
      const shift = Math.round(Date.now() / 1000) - Math.round(Date.parse(fx.epoch) / 1000);
      const iso = (t) => (t ? new Date(Date.parse(t) + shift * 1000).toISOString().replace('.000Z', 'Z') : t);
      mockJobsStore.rows = [...fx.jobs.map((j) => ({ ...j, createdAt: iso(j.createdAt), startedAt: iso(j.startedAt), finishedAt: iso(j.finishedAt), updatedAt: iso(j.updatedAt) })), ...(mockJobsStore.rows ?? [])];
    })();
    await mockJobsStore.ready;
    return mockJobsStore.rows;
  }
  async function mockBuildJobs() {
    if (!d.buildJobs) d.buildJobs = (await loadJson('build_jobs')).jobs;
    return d.buildJobs;
  }
  // GET /api/lanes [?lane=kaarne/lane-<name>], the lane_status data
  // function over HTTP (LaneRefs.hpp lane_status_json). The rows live in web/mock/lanes.json (three
  // lanes of the board-demo Overseers: P sweeping, N ready to land, M stale); every time in it is written
  // relative to LANES_MOCK_EPOCH and shifted to "now" here, so the ages and the stale rule stay true on any day.
  if (method === 'GET' && p === '/api/lanes') {
    const fixture = await loadJson('lanes').catch(() => ({ lanes: [], total: 0, primaryTip: null }));
    const shift = Math.round(Date.now() / 1000) - LANES_MOCK_EPOCH_UNIX;
    const iso = (s) => (s ? new Date(Date.parse(s) + shift * 1000).toISOString().replace('.000Z', 'Z') : s);
    const want = q.get('lane');
    let lanes = clone(fixture.lanes ?? []);
    if (want) {
      lanes = lanes.filter((l) => l.lane === want);
      if (!lanes.length) throw new ApiError(404, 'not_found', `lane ${want} does not exist (no refs/heads/${want}).`);
    }
    for (const l of lanes) {
      for (const e of l.ledger ?? []) { e.atUnix += shift; e.at = iso(e.at); }
      if (l.due?.createdAt) l.due.createdAt = iso(l.due.createdAt);
      for (const r of l.fullAttestations ?? []) r.createdAt = iso(r.createdAt);
    }
    return { lanes, total: lanes.length, primaryTip: fixture.primaryTip ?? null };
  }
  // GET /api/jobs/list, GET /api/jobs/:id and POST /api/jobs/:id/(cancel|confirm|resume), the routes of
  // Mcp/JobRoutes.cpp. Rows are web/mock/job_table.json (jobs.json stays the legacy GET /api/jobs array), key for key the server's job_json (the detail adds params and
  // report); the times are written relative to the fixture's epoch and shifted to now. A confirm repeats the server's check (a count
  // other than the report's is a 409 with the server's sentence); the mutations run on the in-memory overlay and publish the
  // "job" event of /api/events, as the server's watermark tick does. mockJobsUpsert() is the seam a test or a developer uses to
  // start, move or finish a job from outside (the "job" event follows).
  if (p === '/api/jobs/list' && method === 'GET') {
    const rows = await mockJobRows();
    let list = [...rows].sort((a, b) => (b.createdAt ?? '').localeCompare(a.createdAt ?? '') || b.id.localeCompare(a.id));
    const statuses = (q.get('status') ?? '').split(',').filter(Boolean);
    if (statuses.length) list = list.filter((j) => statuses.includes(j.status));
    if (q.get('kind')) list = list.filter((j) => j.kind === q.get('kind'));
    if (q.get('source')) list = list.filter((j) => j.source === q.get('source'));
    const limit = q.has('limit') ? Number(q.get('limit')) : 50;
    const offset = q.has('offset') ? Number(q.get('offset')) : 0;
    if (!Number.isInteger(limit) || limit < 1 || limit > 200 || !Number.isInteger(offset) || offset < 0) throw new ApiError(400, 'invalid_params', 'limit must be 1..200 and offset >= 0');
    const page = list.slice(offset, offset + limit).map((j) => { const { params, report, ...light } = j; void params; void report; return mockJobGate(light); });
    return clone({ jobs: page, limit, offset, hasMore: list.length > offset + limit });
  }
  if ((m = p.match(/^\/api\/jobs\/([^/]+)$/)) && method === 'GET') {
    const job = (await mockJobRows()).find((j) => j.id === decodeURIComponent(m[1]));
    if (!job) throw new ApiError(404, 'not_found', 'No such job.');
    return clone({ job: mockJobGate(job) });
  }
  if ((m = p.match(/^\/api\/jobs\/([^/]+)\/(cancel|confirm|resume)$/)) && method === 'POST') {
    const job = (await mockJobRows()).find((j) => j.id === decodeURIComponent(m[1]));
    if (!job) throw new ApiError(404, 'not_found', 'No such job.');
    const refuse = (message) => { throw new ApiError(409, 'refused', message); };
    const move = (status, extra = {}) => { mockJobsUpsert({ id: job.id, status, updatedAt: nowIso(), ...extra }); };
    if (m[2] === 'confirm') {
      if (!body || !Number.isInteger(body.expectedCount)) throw new ApiError(400, 'invalid_params', "expectedCount (an integer) is required: the count the job's dry run reported -- read it from GET /api/jobs/:id");
      if (job.status !== 'awaiting_confirmation') refuse(`job ${job.id} is ${job.status}, not awaiting confirmation`);
      if (body.expectedCount !== job.expectedCount) refuse(`the count changed: the dry run now finds ${job.expectedCount}, not ${body.expectedCount}; read the new report and confirm again with expectedCount=${job.expectedCount}`);
      move('running', { holding: true, startedAt: nowIso(), backupPath: `/mock/backups/${job.id}.db`, phase: 'apply', batches: 0 });
    } else if (m[2] === 'resume') {
      if (!job.resumable) refuse(`job ${job.id} is ${job.status} and cannot be resumed`);
      move('running', { resumable: false, error: null });
    } else {
      if (['done', 'undone', 'cancelled'].includes(job.status)) refuse(`job ${job.id} is ${job.status} and cannot be cancelled`);
      const wasRunning = job.status === 'running';
      move(job.source === 'task' || !wasRunning ? 'cancelled' : 'interrupted', { holding: false, resumable: job.source === 'runner' && wasRunning, finishedAt: wasRunning && job.source === 'runner' ? null : nowIso() });
    }
    return clone({ accepted: true, job: (await mockJobRows()).find((j) => j.id === job.id) });
  }
  if (method === 'GET' && p === '/api/build-jobs') {
    const rawLimit = q.get('limit');
    let limit = 50; // the real route's default; max 500
    if (rawLimit != null) {
      limit = Number(rawLimit);
      if (!Number.isInteger(limit) || limit < 1) throw new ApiError(400, 'bad_request', '`limit` must be a positive integer.');
      limit = Math.min(limit, 500);
    }
    const session = q.get('session');
    const worktree = q.get('worktree');
    let rows = [...(await mockBuildJobs())].sort((a, b) => (b.queuedAt ?? '').localeCompare(a.queuedAt ?? ''));
    if (session) rows = rows.filter((j) => j.sessionId === session);
    if (worktree) rows = rows.filter((j) => j.workingDir === worktree);
    return { jobs: clone(rows.slice(0, limit)) };
  }
  if ((m = p.match(/^\/api\/build-jobs\/([^/]+)\/log$/)) && method === 'GET') {
    const job = (await mockBuildJobs()).find((j) => j.jobId === decodeURIComponent(m[1]));
    if (!job) throw new ApiError(404, 'not_found', 'No such build job.');
    const sinceRaw = q.get('since');
    const since = sinceRaw == null ? 0 : Number(sinceRaw);
    if (!Number.isInteger(since) || since < 0) throw new ApiError(400, 'bad_request', '`since` must be a non-negative integer byte offset.');
    const text = mockBuildJobLogText(job); // ASCII only, so char offsets are byte offsets
    const terminal = job.status !== 'queued' && job.status !== 'running';
    const from = Math.min(since, text.length);
    // `nextOffset` is the older /tail route's name for `next` — carried too so
    // either reader works against the mock.
    return {
      jobId: job.jobId, status: job.status, verdict: job.verdict ?? null, queueReason: job.queueReason ?? null,
      since: from, next: text.length, nextOffset: text.length, size: text.length, text: text.slice(from), done: terminal,
    };
  }
  if ((m = p.match(/^\/api\/build-jobs\/([^/]+)\/cancel$/)) && method === 'POST') {
    const job = (await mockBuildJobs()).find((j) => j.jobId === decodeURIComponent(m[1]));
    if (!job) throw new ApiError(404, 'not_found', 'No such build job.');
    if (job.status === 'queued' || job.status === 'running') {
      job.status = 'cancelled';
      job.finishedAt = nowIso();
      job.osPid = null;
      job.queuePosition = 0;
      job.queueReason = null;
      for (const k of ['phase', 'casesDone', 'casesTotal', 'phaseEtaSec']) delete job[k];
    }
    return clone(job);
  }

  // The single-session read (real route: ApiRoutes.cpp's GET /api/agent-sessions/:id)
  // that orchestratorComposer.js's doResume() needs: it
  // re-fetches this exact route right after POST .../resume to read back
  // what actually took (see that function's own header comment on why it
  // doesn't just trust the picker's pre-resume guess). Same
  // Object.values(d.agentSessionsByWs) scan every other single-id handler
  // in this file already uses (interrupt/stop/resume above) — only
  // already-loaded workspaces are searched, same as those.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)$/)) && method === 'GET') {
    const findRow = () => {
      for (const [wsSlug, rows] of Object.entries(d.agentSessionsByWs)) {
        const row = rows.find((r) => r.sessionId === m[1]);
        if (row) {
          const wsIndex = d.workspaces.findIndex((w) => w.slug === wsSlug);
          const { mailboxQueued, ...detail } = mockSessionWithServerFields(row, rows); // the list row's mailboxQueued is not a member of the detail
          return clone({ ...MOCK_SESSION_DETAIL_RESTING, ...detail, ...('mailboxQueued' in row ? { mailboxQueued } : {}), workspaceId: row.workspaceId ?? wsIndex + 1, workspaceSlug: row.workspaceSlug ?? wsSlug });
        }
      }
      return null;
    };
    const found = findRow();
    if (found) return found;
    // A row of a workspace whose list was never fetched (Peek and
    // the session view open a board-demo session by id straight from a link):
    // load the not-yet-loaded workspace fixtures once, then look again.
    await Promise.all(d.workspaces.filter((w) => !d.agentSessionsByWs[w.slug]).map(async (w) => {
      const loaded = await loadJson(`agent_sessions__${w.slug}`).catch(() => []);
      d.agentSessionsByWs[w.slug] ??= loaded; // never clobber an array a concurrent list call already installed
    }));
    const afterLoad = findRow();
    if (afterLoad) return afterLoad;
    throw new ApiError(404, 'not_found', 'No such agent session.');
  }

  // Mock counterpart for ApiRoutes.cpp's GET
  // /api/agent-sessions/:id/tool-calls (without it,
  // orchestratorSession.js's tool-call timeline card is untestable in mock
  // mode at all -- a failed fetch there is swallowed as best-effort, so it
  // just silently never renders). Synthesized rather than fixture-backed:
  // a real fixture file large enough to exercise the "windowed
  // to the last 200, 'load older' up to the server's 500 clamp" acceptance
  // would be dead weight nobody reads. `limit` clamped the same shape as
  // ApiRoutes.cpp's own k_max_limit (500); rows are always newest-first,
  // same ordering AgentSessionToolCall.cpp's own tool_call_timeline query
  // relies on.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)\/tool-calls$/)) && method === 'GET') {
    const sessionId = m[1];
    const known = Object.values(d.agentSessionsByWs).some((rows) => rows.some((r) => r.sessionId === sessionId));
    if (!known) throw new ApiError(404, 'not_found', 'No such agent session.');

    // "sess-running-plan" is the one
    // fixture session whose transcript (agent_transcript__sess-running-
    // plan.json) carries REAL tool_use ids (toolu_01/02/03/04) instead of
    // the generic synthesizer's own made-up numeric ones below, which
    // never match anything a transcript could join against. Without this,
    // mock mode could demo the flat table but never the inline
    // annotation (the join has nothing to join on) -- this hand-keys
    // toolUseId to those exact ids so mock mode genuinely exercises the
    // new join, one row per real tool_use in that fixture, covering all
    // three annotation states: a short success (toolu_01), an error
    // (toolu_02), a call past the long-wait threshold (toolu_04, matching
    // toolCallBlock.js's own LONG_WAIT_THRESHOLD_MS), and one still
    // in-flight with no durationMs yet (toolu_03, matching that fixture's
    // own dangling last call).
    if (sessionId === 'sess-running-plan') {
      const now = Date.now();
      return clone({
        toolCalls: [
          {
            id: 4, name: 'Bash', status: 'pending', durationMs: null,
            startedAt: new Date(now - 5000).toISOString(), completedAt: null,
            parameters: null, result: null, error: null, toolUseId: 'toolu_03',
          },
          {
            id: 3, name: 'Edit', status: 'success', durationMs: 42000,
            startedAt: new Date(now - 60000).toISOString(), completedAt: new Date(now - 18000).toISOString(),
            parameters: null, result: null, error: null, toolUseId: 'toolu_04',
          },
          {
            id: 2, name: 'Bash', status: 'error', durationMs: 1200,
            startedAt: new Date(now - 120000).toISOString(), completedAt: new Date(now - 118800).toISOString(),
            parameters: null, result: null, error: 'exit code 1', toolUseId: 'toolu_02',
          },
          {
            id: 1, name: 'Read', status: 'success', durationMs: 850,
            startedAt: new Date(now - 180000).toISOString(), completedAt: new Date(now - 179150).toISOString(),
            parameters: null, result: null, error: null, toolUseId: 'toolu_01',
          },
        ],
      });
    }

    const TOTAL_AVAILABLE = 640; // comfortably past 200 (default) + one "load older" step, and the server's own 500 hard clamp
    const limit = Math.min(TOTAL_AVAILABLE, Math.max(1, Number(q.get('limit')) || 50));
    const names = ['Read', 'Edit', 'Bash', 'Grep', 'Glob', 'Write', 'orchestrator', 'work'];
    const now = Date.now();
    const toolCalls = Array.from({ length: limit }, (_, i) => {
      const durationMs = 40 + ((i * 37) % 4000);
      const status = i === 0 ? 'pending' : (i % 23 === 0 ? 'error' : 'success');
      const startedAt = new Date(now - i * 45000).toISOString();
      return {
        id: TOTAL_AVAILABLE - i,
        name: names[i % names.length],
        status,
        durationMs: status === 'pending' ? null : durationMs,
        startedAt,
        completedAt: status === 'pending' ? null : new Date(now - i * 45000 + durationMs).toISOString(),
        parameters: null,
        result: null,
        error: status === 'error' ? 'mock failure' : null,
      };
    });
    return clone({ toolCalls });
  }

  // The board's own "remove this from the list" action (real route:
  // Mcp/ApiRoutes.cpp's DELETE /api/agent-sessions/:id) — mock mode just
  // splices the fixture row out, same as every other mock mutation here.
  if ((m = p.match(/^\/api\/agent-sessions\/([^/]+)$/)) && method === 'DELETE') {
    // Mirrors the real route: ?lineage=1 removes every
    // iteration of the session's rotation lineage (refused 409, nothing
    // deleted, while any of them is still running); a plain delete removes one
    // row and splices the chain around it (the successor takes the deleted
    // row's predecessor; iterations are not renumbered).
    const all = Object.values(d.agentSessionsByWs).flat();
    const target = all.find((r) => r.sessionId === m[1]);
    if (!target) throw new ApiError(404, 'not_found', 'No such agent session.');
    const dropRow = (id) => {
      for (const rows of Object.values(d.agentSessionsByWs)) {
        const idx = rows.findIndex((r) => r.sessionId === id);
        if (idx !== -1) { rows.splice(idx, 1); return; }
      }
    };
    if ((q.get('lineage') === '1' || q.get('lineage') === 'true') && target.lineageId) {
      const members = all
        .filter((r) => r.lineageId === target.lineageId)
        .sort((a, b) => (a.rotationIteration ?? 0) - (b.rotationIteration ?? 0));
      const live = members.filter((r) => r.status === 'running').map((r) => r.sessionId);
      if (live.length) {
        throw new ApiError(409, 'conflict',
          `Refusing to delete the whole lineage of "${m[1]}" (${members.length} iteration(s)) — nothing was deleted. Still running: iteration session(s) [${live.join(', ')}]. Stop the lineage's head first, then delete.`);
      }
      for (const member of members) dropRow(member.sessionId);
      return { deleted: true, lineage: true, deletedCount: members.length, deletedSessionIds: members.map((r) => r.sessionId) };
    }
    const successor = all.find((r) => r.rotatedFromSessionId === m[1]);
    if (successor) successor.rotatedFromSessionId = target.rotatedFromSessionId ?? null;
    const predecessor = all.find((r) => r.rotatedToSessionId === m[1]);
    if (predecessor) predecessor.rotatedToSessionId = successor ? successor.sessionId : null;
    dropRow(m[1]);
    return { deleted: true };
  }

  // Endpoint settings + connection probe, instance-level (no :slug).
  // A real endpoint's `tokenSet` reflects THIS machine's own
  // local secret file (Providers/LocalSecretStore.hpp) — the mock has no
  // such disk to check, so it just carries whatever the fixture/previous
  // mutation set it to; a token value itself is never echoed back by
  // either side.
  // Settings' render() awaits ALL of its Promise.all fetches
  // (endpoints/role-defaults/harnesses/my-session-default/principals/
  // agent-profiles) and shows nothing but an error notice if even ONE
  // rejects, so without a /api/harnesses mock handler the entire
  // Settings page (not just the roster section) would not render in mock mode. Minimal read-only
  // stub, same static-registry shape ApiRoutes.cpp's own GET /api/harnesses
  // returns (Orchestrator::known_harnesses()) — this section is read-only
  // in the real UI too (no fake CRUD over an in-code registry).
  if (p === '/api/harnesses' && method === 'GET') {
    return clone([
      { key: 'claude_code', displayName: 'Claude Code', authModes: [{ key: 'ambient-subscription', headlessOk: true }, { key: 'byok-endpoint', headlessOk: true }],
        capabilities: ['protocol_interrupt', 'slash_compact', 'usage_events', 'images', 'resume'], enabled: true, launchable: true, isDefault: true },
      { key: 'codex', displayName: 'Codex', authModes: [{ key: 'ambient-subscription', headlessOk: true }],
        capabilities: ['delivery_outcomes', 'tool_result_receipts', 'protocol_interrupt', 'resume'], enabled: false, launchable: false, isDefault: false },
    ]);
  }
  // instance default harness + codex gate (real route: ApiRoutes.cpp /api/instance/harness-settings).
  if (p === '/api/instance/harness-settings' && method === 'GET') {
    return { defaultHarness: 'claude_code', codexEnabled: false, codexToolReceipts: false };
  }

  // The Gate & build panel's caps card and the Indexing card. Real routes: ApiRoutes.cpp
  // GET/PUT /api/instance/session-caps and /api/instance/index-settings (PUT admin only there too).
  if (p === '/api/instance/session-caps') {
    d.sessionCaps ??= mockSessionCapsDefaults();
    if (method === 'GET') return clone(d.sessionCaps);
    if (method === 'PUT') {
      d.sessionCaps = mockApplySessionCaps(d.sessionCaps, body ?? {});
      return clone(d.sessionCaps);
    }
  }
  // Real routes: ApiRoutes.cpp GET/PUT /api/instance/auto-resume.
  if (p === '/api/instance/auto-resume') {
    d.autoResume ??= mockAutoResumeDefaults();
    if (method === 'GET') return clone(d.autoResume);
    if (method === 'PUT') {
      d.autoResume = mockApplyAutoResume(d.autoResume, body ?? {});
      return { ...clone(d.autoResume), cancelledScheduled: 0 };
    }
  }
  if (p === '/api/instance/index-settings') {
    d.indexSettings ??= mockIndexSettingsDefaults();
    if (method === 'GET') return clone(d.indexSettings);
    if (method === 'PUT') {
      d.indexSettings = mockApplyIndexSettings(d.indexSettings, body ?? {});
      return clone(d.indexSettings);
    }
  }
  // The Gate & build card's build knobs and the This machine card. Real routes: ApiRoutes.cpp
  // GET/PUT /api/instance/build-settings and GET /api/instance/machine (both admin only there).
  if (p === '/api/instance/build-settings') {
    d.buildSettings ??= mockBuildSettingsDefaults();
    if (method === 'GET') return clone(d.buildSettings);
    if (method === 'PUT') {
      d.buildSettings = mockApplyBuildSettings(d.buildSettings, body ?? {});
      return clone(d.buildSettings);
    }
  }
  // The Gate & build panel's test_pg_root card. Real route: ApiRoutes.cpp GET/PUT
  // /api/instance/test-pg-root (admin only for both verbs; the answer is {testPgRoot}).
  if (p === '/api/instance/test-pg-root') {
    d.testPgRoot ??= '';
    if (method === 'GET') return { testPgRoot: d.testPgRoot };
    if (method === 'PUT') {
      d.testPgRoot = mockApplyTestPgRoot(body ?? {});
      return { testPgRoot: d.testPgRoot };
    }
  }
  if (p === '/api/instance/machine' && method === 'GET') return mockMachine();
  if (p === '/api/instance/remote-access' && method === 'GET') return mockRemoteAccessReport(d);
  if (p.startsWith('/api/instance/remote-access/')) {
    const wizard = mockRemoteAccessWizard(d, method, p, body);
    if (wizard !== undefined) return wizard;
  }
  // GET /api/local-models, the Local models panel's feed.
  if (p === '/api/local-models' && method === 'GET') return clone(await mockLocalModels(d, true));
  // A workspace's "refuse self-close of tasks" flag. Real route: ApiRoutes.cpp GET/PUT
  // /api/workspaces/:slug/settings (GET any member, PUT admin; the boolean is required).
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/settings$/)) && (method === 'GET' || method === 'PUT')) {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    d.workspaceSettings ??= {};
    if (method === 'PUT') {
      if (typeof body?.refuseSelfCloseTasks !== 'boolean') throw new ApiError(400, 'bad_request', '`refuseSelfCloseTasks` (boolean) is required.');
      d.workspaceSettings[ws.slug] = body.refuseSelfCloseTasks;
    }
    return { refuseSelfCloseTasks: d.workspaceSettings[ws.slug] === true };
  }

  // The Settings page's Reaping card. Real route:
  // ApiRoutes.cpp GET/PUT /api/instance/reap-settings; the refusal messages are the
  // C++ shared validator's own text (RootsConfig.cpp validate_reap_after_hours /
  // validate_reap_run_interval_hours), so the card shows the same words in both modes.
  if (p === '/api/instance/reap-settings') {
    d.reapSettings ??= mockReapSettingsDefaults();
    d.reapBaseMs ??= Date.now(); // The mock reap thread's start
    if (method === 'GET') return { ...clone(d.reapSettings), ...mockReapNext(d.reapSettings, d.reapBaseMs) };
    if (method === 'PUT') {
      const next = mockApplyReapSettings(d.reapSettings, body ?? {});
      d.reapSettings = next;
      return { ...clone(next), ...mockReapNext(next, d.reapBaseMs) };
    }
  }

  // The reap run log. Real route: ApiRoutes.cpp GET /api/instance/reap-runs
  // (admin only, newest first, ?limit=1..200, default 20).
  if (p === '/api/instance/reap-runs' && method === 'GET') {
    d.reapBaseMs ??= Date.now();
    d.reapDismissed ??= new Set();
    const raw = q.get('limit');
    const limit = raw == null ? 20 : Number(raw);
    if (!Number.isInteger(limit) || limit < 1 || limit > 200) throw new ApiError(400, 'bad_request', 'limit must be a whole number from 1 to 200.');
    return { runs: mockReapRuns(d.reapBaseMs, Date.now(), d.reapDismissed).slice(0, limit) };
  }

  // The Settings › Storage card. Real routes: ApiRoutes.cpp GET/PUT /api/storage/backup
  // and POST /api/storage/backup/run (admin + loopback on the writes; the mock answers as the admin it is signed in as).
  if (p === '/api/storage' && method === 'GET') return clone(mockStorageCheck(mockBackupBackend()));
  if (p === '/api/storage/backup' && (method === 'GET' || method === 'PUT')) {
    d.storageBackup ??= mockBackupState(mockBackupBackend());
    if (method === 'PUT') d.storageBackup.settings = mockApplyBackupSettings(d.storageBackup.settings, body ?? {});
    return mockBackupStatus(d.storageBackup);
  }
  if (p === '/api/storage/backup/run' && method === 'POST') {
    d.storageBackup ??= mockBackupState(mockBackupBackend());
    return mockBackupRun(d.storageBackup);
  }

  // Like /api/harnesses just above, Settings' myDefault fetch needs a mock handler. Resolved shape
  // mirrors ApiRoutes.cpp's own resolved_session_default_json — always
  // fully present (null fields, not a missing row), matching the "merged,
  // always-fully-present answer" that route promises.
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/me\/session-default$/)) && method === 'GET') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    return clone({ endpointId: null, credentialId: null, model: null, effort: null, permissionMode: null });
  }

  // The caller's pinned tasks. The stored state is the pin alone,
  // d.pinnedTasks = [{ taskId, pinnedAt }] newest first (seeded on first use from web/mock/pinned_tasks.json, of which
  // only those two keys are read; the rest of that file is the full-shape exemplar, held equal to this GET by
  // web/taskPinRoutes.test.mjs); everything
  // else in a pin is derived at READ time from the live working set, so a PATCHed task, a moved plan or a new change row
  // shows in the next read (the server joins the same tables per read). A pin whose task is gone is left out, not deleted.
  // A pin must name a task the mock knows (404 otherwise, even when pinned); 200 pins at most (409). Pinning again
  // answers with the existing pin's time; unpinning what is not pinned answers the same. A pin write is also kept
  // in this browser context's sessionStorage, and a reload starts from that list instead of the seed (readMockPins).
  const loadPins = async () => {
    if (!d.pinnedTasks) d.pinnedTasks = readMockPins(); // The list a reload of this context kept, else the seed
    if (!d.pinnedTasks) {
      const seed = (await loadJson('pinned_tasks').catch(() => ({ pins: [] }))).pins ?? [];
      d.pinnedTasks = seed.map(({ taskId, pinnedAt }) => ({ taskId, pinnedAt }))
        .sort((a, b) => (a.pinnedAt < b.pinnedAt ? 1 : a.pinnedAt > b.pinnedAt ? -1 : 0));
    }
    return d.pinnedTasks;
  };
  if (method === 'GET' && p === '/api/me/pinned-tasks') {
    const pins = await loadPins();
    const planById = new Map(d.workPlans.map((x) => [x.plan_id, x]));
    const taskById = new Map(d.workTasks.map((t) => [t.task_id, t]));
    const changesOf = new Map(); // workspace -> the rows GET /api/changes?workspace=<ws> serves
    const changeRows = async (ws) => {
      if (!changesOf.has(ws)) {
        const all = (await loadJson('changes').catch(() => ({ changes: [] }))).changes ?? [];
        const own = ws ? ((await loadJson(`changes_by_workspace__${ws}`).catch(() => null))?.changes ?? []) : [];
        changesOf.set(ws, [...all, ...own]);
      }
      return changesOf.get(ws);
    };
    const out = [];
    for (const pin of [...pins]) { // The list as it stood when the read began (a PUT unshifts the live array while this loop awaits)
      const t = taskById.get(pin.taskId);
      if (!t) continue;
      const plan = t.plan_id ? planById.get(t.plan_id) : null;
      const change = (await changeRows(t.workspace_id))
        .filter((c) => c.task?.taskId === t.task_id)
        .reduce((best, c) => (!best || String(c.createdAt) > String(best.createdAt) ? c : best), null);
      // blocks is stored once on the blocking task (owner blocks target); the blocked end is every task whose blocks
      // link names this one -- the same derivation as workShared.js blockEdges and WorkStore's list_tasks target filter.
      const blockedBy = d.workTasks
        .filter((o) => (o.links ?? []).some((l) => l.relation === 'blocks' && l.target_kind === 'task' && l.target_id === t.task_id))
        .map((o) => ({ task_id: o.task_id, title: o.title }));
      out.push({
        taskId: pin.taskId,
        pinnedAt: pin.pinnedAt,
        task: withResolvedStage(withResolvedGoal(t, planById), planById),
        plan: plan ? { plan_id: plan.plan_id, title: plan.title, status: plan.status, goal_id: plan.goal_id ?? null } : null,
        change: change ?? null,
        blockedBy,
      });
    }
    return clone({ pins: out });
  }
  const pinMatch = p.match(/^\/api\/me\/pinned-tasks\/([^/]+)$/);
  if (pinMatch && (method === 'PUT' || method === 'DELETE')) {
    const pins = await loadPins();
    const taskId = decodeURIComponent(pinMatch[1]);
    if (method === 'DELETE') {
      d.pinnedTasks = pins.filter((x) => x.taskId !== taskId);
      writeMockPins(d.pinnedTasks);
      return { taskId, pinned: false };
    }
    if (!d.workTasks.some((t) => t.task_id === taskId)) throw new ApiError(404, 'not_found', 'No such task.');
    const have = pins.find((x) => x.taskId === taskId);
    if (have) return { taskId, pinnedAt: have.pinnedAt };
    if (pins.length >= 200) throw new ApiError(409, 'pin_limit', 'You can pin at most 200 tasks. Unpin one first.');
    const pinnedAt = nowIso();
    pins.unshift({ taskId, pinnedAt });
    writeMockPins(pins);
    return { taskId, pinnedAt };
  }

  // The Me tier of Settings needs a workspace-INDEPENDENT read, matching the GET /api/me/
  // session-default ApiRoutes.cpp route: this handler answers either verb at this path,
  // since without it "Save my defaults" in settings.js would be silently broken in mock mode. `d.myDefault` is separate state
  // from the workspace-scoped resolved fixture above (real backend
  // convention: the personal row has no workspace_id at all).
  if (p === '/api/me/session-default') {
    if (!d.myDefault) d.myDefault = { principalId: 1, endpointId: null, credentialId: null, model: null, effort: null, permissionMode: null, updatedAt: null };
    if (method === 'GET') return clone(d.myDefault);
    if (method === 'PUT') {
      const { endpointId, credentialId, model, effort, permissionMode } = body ?? {};
      Object.assign(d.myDefault, {
        endpointId: endpointId || null, credentialId: credentialId || null,
        model: model || null, effort: effort || null, permissionMode: permissionMode || null,
        updatedAt: nowIso(),
      });
      return clone(d.myDefault);
    }
  }

  if (p === '/api/endpoints') {
    if (!d.endpoints) {
      d.endpoints = await loadJson('endpoints').catch(() => []);
    }
    if (method === 'GET') return clone(d.endpoints);
    if (method === 'POST') {
      const { label, baseUrl, protocols, canAgent, canRaw, defaultModel, systemPrompt, extraEnv, allowRemote, token } = body ?? {};
      if (!String(label ?? '').trim()) throw new ApiError(400, 'bad_request', 'An endpoint needs a label.');
      mockRequireFreeEndpointLabel(d.endpoints, String(label), null);
      const endpoint = {
        endpointId: 'ep-' + Math.random().toString(16).slice(2),
        label: String(label).trim(),
        baseUrl: baseUrl || null,
        protocols: Array.isArray(protocols) ? protocols : [],
        canAgent: canAgent !== false,
        canRaw: canRaw !== false,
        defaultModel: defaultModel || null,
        systemPrompt: systemPrompt || null,
        extraEnv: extraEnv || null,
        allowRemote: !!allowRemote,
        tokenSet: !!token,
        lastProbeAt: null, lastProbeOk: null, lastProbeMessage: null, lastProbeModels: [],
        presets: [],
        createdAt: nowIso(), updatedAt: nowIso(),
      };
      d.endpoints.push(endpoint);
      return clone(endpoint);
    }
  }

  // The model-host routes. The fixture's managed row carries the link and the
  // `modelHost` block the real GET /api/endpoints[/:id] serialises. Commands are queued server-side and applied by
  // the host later; the mock plays the host at once so a click visibly changes the block.
  if ((m = p.match(/^\/api\/endpoints\/([^/]+)$/)) && method === 'GET') {
    if (!d.endpoints) {
      d.endpoints = await loadJson('endpoints').catch(() => []);
    }
    const endpoint = d.endpoints.find((ep) => ep.endpointId === m[1]);
    if (!endpoint) throw new ApiError(404, 'not_found', 'No such endpoint.');
    return clone(endpoint);
  }

  if ((m = p.match(/^\/api\/endpoints\/([^/]+)\/apply-context$/)) && method === 'POST') {
    if (!d.endpoints) {
      d.endpoints = await loadJson('endpoints').catch(() => []);
    }
    const endpoint = d.endpoints.find((ep) => ep.endpointId === m[1]);
    if (!endpoint) throw new ApiError(404, 'not_found', 'No such endpoint.');
    if (!endpoint.managed || !endpoint.modelHost) throw new ApiError(409, 'not_managed', 'This endpoint is not managed by a model host.');
    if (endpoint.contextTokens == null) throw new ApiError(409, 'no_context_tokens', 'This endpoint has no configured context to apply.');
    if (endpoint.modelHost.revoked) throw new ApiError(409, 'host_unavailable', 'The linked model host has been revoked.');
    const host = endpoint.modelHost;
    host.state = 'ready';
    host.serverReported = true;
    host.effectiveContextTokens = endpoint.contextTokens;
    if (host.status) {
      host.status.state = 'ready';
      host.status.contextTokens = endpoint.contextTokens;
      host.status.effectiveContextTokens = endpoint.contextTokens;
      host.status.restarts = (host.status.restarts ?? 0) + 1;
      host.status.lastError = null;
    }
    return {
      runnerId: host.runnerId,
      command: {
        commandId: Math.floor(Math.random() * 1e6), kind: 'model_apply', createdAt: nowIso(),
        payload: { server: host.server, endpointId: endpoint.endpointId, desired: { name: host.server, contextTokens: endpoint.contextTokens } },
      },
    };
  }

  if ((m = p.match(/^\/api\/runners\/([^/]+)\/commands$/)) && method === 'POST') {
    if (!d.endpoints) {
      d.endpoints = await loadJson('endpoints').catch(() => []);
    }
    const kind = body?.kind;
    if (kind === 'model_pull' || kind === 'model_pull_confirm' || kind === 'model_serve') {
      return mockLocalModelsCommand(d, m[1], kind, body.payload ?? {});
    }
    const server = body?.payload?.server;
    if (kind !== 'model_stop' || typeof server !== 'string' || !server) {
      throw new ApiError(400, 'bad_request', 'The mock only plays model_stop commands (payload.server required).');
    }
    const endpoint = d.endpoints.find((ep) => ep.modelHost?.runnerId === m[1] && ep.modelHost.server === server);
    if (!endpoint) throw new ApiError(404, 'not_found', 'No such runner.');
    endpoint.modelHost.state = 'stopped';
    if (endpoint.modelHost.status) endpoint.modelHost.status.state = 'stopped';
    return { commandId: Math.floor(Math.random() * 1e6), kind, createdAt: nowIso(), payload: { server } };
  }

  if ((m = p.match(/^\/api\/endpoints\/([^/]+)$/)) && (method === 'PATCH' || method === 'DELETE')) {
    if (!d.endpoints) {
      d.endpoints = await loadJson('endpoints').catch(() => []);
    }
    const endpoint = d.endpoints.find((ep) => ep.endpointId === m[1]);
    if (!endpoint) throw new ApiError(404, 'not_found', 'No such endpoint.');
    if (method === 'DELETE') {
      d.endpoints.splice(d.endpoints.indexOf(endpoint), 1);
      return {};
    }
    if (body && body.label != null) {
      if (!String(body.label).trim()) throw new ApiError(400, 'bad_request', 'An endpoint needs a label.');
      mockRequireFreeEndpointLabel(d.endpoints, String(body.label), endpoint.endpointId);
      body = { ...body, label: String(body.label).trim() };
    }
    for (const key of ['label', 'baseUrl', 'defaultModel', 'systemPrompt', 'extraEnv']) {
      if (body && body[key] != null) endpoint[key] = body[key];
    }
    if (body && Array.isArray(body.protocols)) endpoint.protocols = body.protocols;
    if (body && typeof body.canAgent === 'boolean') endpoint.canAgent = body.canAgent;
    if (body && typeof body.canRaw === 'boolean') endpoint.canRaw = body.canRaw;
    if (body && typeof body.allowRemote === 'boolean') endpoint.allowRemote = body.allowRemote;
    if (body?.clearToken) endpoint.tokenSet = false;
    else if (body?.token) endpoint.tokenSet = true;
    endpoint.updatedAt = nowIso();
    return clone(endpoint);
  }

  // The connection probe: mock mode can't actually reach Ollama or spawn a
  // CLI, so it fakes a plausible pass — an endpoint speaking ollama-native
  // echoes back its own defaultModel as the one "available" model,
  // anything else echoes a "not yet supported" message (matching the
  // real route's own honesty here — no generic model-listing client
  // exists yet for anthropic-messages/openai-chat-only targets). Good
  // enough to exercise the button/badge/inline-result wiring.
  if ((m = p.match(/^\/api\/endpoints\/([^/]+)\/probe$/)) && method === 'POST') {
    if (!d.endpoints) {
      d.endpoints = await loadJson('endpoints').catch(() => []);
    }
    const endpoint = d.endpoints.find((ep) => ep.endpointId === m[1]);
    if (!endpoint) throw new ApiError(404, 'not_found', 'No such endpoint.');
    const speaksOllama = (endpoint.protocols ?? []).includes('ollama-native');
    const models = speaksOllama && endpoint.defaultModel ? [endpoint.defaultModel] : [];
    const result = {
      ok: speaksOllama,
      message: speaksOllama
        ? `${models.length} model(s) available`
        : "connection probe not yet supported for this endpoint's protocols",
      models,
    };
    endpoint.lastProbeAt = nowIso();
    endpoint.lastProbeOk = result.ok;
    endpoint.lastProbeMessage = result.message;
    endpoint.lastProbeModels = result.models;
    endpoint.updatedAt = nowIso();
    return clone(result);
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/role-defaults$/)) && method === 'GET') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (!d.roleDefaultsByWs[ws.slug]) {
      d.roleDefaultsByWs[ws.slug] = await loadJson(`role_defaults__${ws.slug}`).catch(() => []);
    }
    return clone(d.roleDefaultsByWs[ws.slug]);
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/role-defaults\/([^/]+)$/)) && method === 'PUT') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (!d.roleDefaultsByWs[ws.slug]) {
      d.roleDefaultsByWs[ws.slug] = await loadJson(`role_defaults__${ws.slug}`).catch(() => []);
    }
    const rows = d.roleDefaultsByWs[ws.slug];
    let row = rows.find((r) => r.role === m[2]);
    if (!row) { row = { role: m[2] }; rows.push(row); }
    row.endpointId = body?.endpointId || null;
    row.model = body?.model || null;
    row.effort = body?.effort || null;
    row.permissionMode = body?.permissionMode || null;
    row.updatedAt = nowIso();
    return clone(row);
  }

  // The roster: same shape as role-defaults just above,
  // but real CRUD (a named list, not one-row-per-role) matching
  // ApiRoutes.cpp's own GET/POST/PATCH/DELETE. canNotifyUsers mirrors
  // that route's own JSON field name (added it there and
  // to orchestrator(action="roster")'s response).
  // canDelegate and maxDelegationDepth (0-5, 0 = no delegation allowed) are mirrored alongside it.
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/agent-profiles$/)) && method === 'GET') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (!d.agentProfilesByWs[ws.slug]) d.agentProfilesByWs[ws.slug] = [];
    return clone(d.agentProfilesByWs[ws.slug]);
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/agent-profiles$/)) && method === 'POST') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (!body?.name || !body?.role) throw new ApiError(400, 'bad_request', 'Name and role are both required.');
    if (!d.agentProfilesByWs[ws.slug]) d.agentProfilesByWs[ws.slug] = [];
    const row = {
      profileId: `mock-profile-${Math.random().toString(16).slice(2, 10)}`,
      name: body.name,
      role: body.role,
      endpointId: body.endpointId || null,
      model: body.model || null,
      effort: body.effort || null,
      permissionMode: body.permissionMode || null,
      systemPromptAppend: body.systemPromptAppend || null,
      allowedTools: Array.isArray(body.allowedTools) ? body.allowedTools : null,
      canNotifyUsers: !!body.canNotifyUsers,
      canDelegate: !!body.canDelegate,
      maxDelegationDepth: Number.isInteger(body.maxDelegationDepth) ? body.maxDelegationDepth : 0,
      createdAt: nowIso(),
      updatedAt: nowIso(),
    };
    d.agentProfilesByWs[ws.slug].push(row);
    return clone(row);
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/agent-profiles\/([^/]+)$/)) && method === 'PATCH') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const rows = d.agentProfilesByWs[ws.slug] ?? [];
    const row = rows.find((r) => r.profileId === m[2]);
    if (!row) throw new ApiError(404, 'not_found', 'No such agent profile.');
    if ('name' in body) row.name = body.name;
    if ('role' in body) row.role = body.role;
    if ('endpointId' in body) row.endpointId = body.endpointId || null;
    if ('model' in body) row.model = body.model || null;
    if ('effort' in body) row.effort = body.effort || null;
    if ('permissionMode' in body) row.permissionMode = body.permissionMode || null;
    if ('systemPromptAppend' in body) row.systemPromptAppend = body.systemPromptAppend || null;
    if (Array.isArray(body?.allowedTools)) row.allowedTools = body.allowedTools;
    if ('canNotifyUsers' in body) row.canNotifyUsers = !!body.canNotifyUsers;
    if ('canDelegate' in body) row.canDelegate = !!body.canDelegate;
    if (Number.isInteger(body?.maxDelegationDepth)) row.maxDelegationDepth = body.maxDelegationDepth;
    row.updatedAt = nowIso();
    return clone(row);
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/agent-profiles\/([^/]+)$/)) && method === 'DELETE') {
    const ws = d.workspaces.find((w) => w.slug === m[1]);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    const rows = d.agentProfilesByWs[ws.slug] ?? [];
    const idx = rows.findIndex((r) => r.profileId === m[2]);
    if (idx === -1) throw new ApiError(404, 'not_found', 'No such agent profile.');
    rows.splice(idx, 1);
    return {};
  }

  // The list of every journal in a workspace, titles/counts only (mirrors
  // Storage::list_journals — never entry content). Mock mode has no DB to
  // scan, so JOURNAL_IDS_BY_WORKSPACE is the manifest of which fixture ids
  // exist per workspace; each id still lazy-loads through d.journalsById
  // exactly like the detail route below, so there's one fixture per
  // journal, not a duplicated summary to keep in sync by hand.
  if ((m = p.match(/^\/api\/journals$/)) && method === 'GET') {
    const slug = q.get('workspace');
    if (!slug) throw new ApiError(400, 'bad_request', 'Journals are per-workspace — pass ?workspace=<slug>.');
    if (!d.workspaces.some((w) => w.slug === slug)) throw new ApiError(404, 'not_found', 'No such workspace.');
    const ids = JOURNAL_IDS_BY_WORKSPACE[slug] ?? [];
    const journals = [];
    for (const id of ids) {
      if (!(id in d.journalsById)) {
        d.journalsById[id] = await loadJson(`journal__${id}`).catch(() => null);
      }
      const journal = d.journalsById[id];
      if (!journal || journal.workspace !== slug) continue;
      const entries = journal.entries ?? [];
      journals.push({
        journalId: journal.journalId,
        title: journal.title,
        entryCount: entries.length,
        createdAt: journal.createdAt ?? null,
        lastEntryAt: entries.length ? entries[entries.length - 1].createdAt : null,
      });
    }
    return clone({ journals });
  }

  // The one Journal dashboard route: one journal's entries, paginated, oldest first — mirrors
  // Storage::read_journal's own envelope byte-for-byte ({journalId, title,
  // entries[], page, pageSize, total}). `?workspace=` is required the same
  // way `/api/freshness` requires it (a journal is workspace-scoped);
  // page/pageSize follow /api/search's own default (25) / cap (100).
  if ((m = p.match(/^\/api\/journals\/([^/]+)$/)) && method === 'GET') {
    const slug = q.get('workspace');
    if (!slug) throw new ApiError(400, 'bad_request', 'Journals are per-workspace — pass ?workspace=<slug>.');
    if (!d.workspaces.some((w) => w.slug === slug)) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (!(m[1] in d.journalsById)) {
      d.journalsById[m[1]] = await loadJson(`journal__${m[1]}`).catch(() => null);
    }
    const journal = d.journalsById[m[1]];
    if (!journal || journal.workspace !== slug) throw new ApiError(404, 'not_found', 'No such journal in this workspace.');
    const page = Math.max(1, parseInt(q.get('page') ?? '1', 10) || 1);
    const pageSize = Math.min(100, Math.max(1, parseInt(q.get('pageSize') ?? '25', 10) || 25));
    const offset = (page - 1) * pageSize;
    return clone({
      journalId: journal.journalId,
      title: journal.title,
      entries: journal.entries.slice(offset, offset + pageSize),
      page,
      pageSize,
      total: journal.entries.length,
    });
  }

  // The flat, paginated path list — the honest substitute for a file tree.
  if ((m = p.match(/^\/api\/repos\/(\d+)\/files$/)) && method === 'GET') {
    const data = d.filesByRepo[Number(m[1])];
    if (!data) return { total: 0, page: 1, pageSize: 50, paths: [] };
    const needle = (q.get('q') ?? '').toLowerCase();
    const filtered = needle ? data.paths.filter((x) => x.toLowerCase().includes(needle)) : data.paths;
    const page = Math.max(1, Number(q.get('page') ?? 1));
    const pageSize = 50;
    return {
      total: needle ? filtered.length : data.total,
      sampled: data.paths.length < data.total,
      page, pageSize,
      paths: filtered.slice((page - 1) * pageSize, page * pageSize),
    };
  }

  // current content, and an optional historical version of
  // the same file. The blob-reachability check is load-bearing:
  // a blob_id that isn't in *this* file's history must be
  // refused, since blob content is shared across files by design.
  if ((m = p.match(/^\/api\/repos\/(\d+)\/file$/)) && method === 'GET') {
    const path = q.get('path') ?? '';
    const record = (d.fileContentsByRepo[Number(m[1])] ?? {})[path];
    if (!record) throw new ApiError(404, 'not_found', `"${path}" is not tracked by this project.`);
    const blob = q.get('blob');
    let version = { blobId: record.blobId, byteLen: record.byteLen, observedAt: record.indexedAt, content: record.content };
    if (blob && blob !== record.blobId) {
      const hit = (record.history ?? []).find((h) => h.blobId === blob);
      if (!hit || hit.content == null) {
        throw new ApiError(404, 'not_found', 'That version is not associated with this file.');
      }
      version = hit;
    }
    if (version.byteLen > 2_000_000) throw new ApiError(413, 'too_large', 'File exceeds the 2 MB preview limit.');
    return clone({
      path, blobId: version.blobId, byteLen: version.byteLen,
      language: record.language, indexedAt: version.observedAt, content: version.content,
      symbols: record.symbols ?? [], // the wiki's symbol cards (a fixture without them just lists none)
    });
  }

  // The version list. `source: "history"` rows come from
  // the (mocked) append-only file_blob_history table; `derived` rows stand
  // in for the symbol_occurrence reconstruction — same honesty flag the
  // real API contract specifies, so the UI never claims false precision.
  if ((m = p.match(/^\/api\/repos\/(\d+)\/file\/history$/)) && method === 'GET') {
    const path = q.get('path') ?? '';
    const record = (d.fileContentsByRepo[Number(m[1])] ?? {})[path];
    if (!record) throw new ApiError(404, 'not_found', `"${path}" is not tracked by this project.`);
    const versions = [...(record.history ?? [])]
      .sort((a, b) => (a.observedAt < b.observedAt ? 1 : -1))
      .map((h) => ({ blobId: h.blobId, byteLen: h.byteLen, observedAt: h.observedAt, source: h.source }));
    return clone({ path, current: record.blobId, versions });
  }

  // Proposed addition (Screen 3's detach target needs to be visible somewhere).
  if (method === 'GET' && p === '/api/repos' && q.get('workspace') === 'none') {
    return clone(d.unassigned);
  }

  if (method === 'GET' && p === '/api/principals') return clone(d.principals);

  if (method === 'POST' && p === '/api/principals') {
    const { slug, label, workspace, canWrite, isAdmin } = body ?? {};
    if (!SLUG_RE.test(slug ?? '')) throw new ApiError(400, 'bad_slug', 'Slug must match ^[a-z0-9][a-z0-9-]*$');
    if (d.principals.some((pr) => pr.slug === slug)) throw new ApiError(409, 'exists', `Principal "${slug}" already exists.`);
    const principal = {
      slug, label: label || slug, isAdmin: !!isAdmin,
      createdAt: nowIso(), revokedAt: null,
      memberships: workspace ? [{ workspace, canWrite: !!canWrite }] : [],
    };
    d.principals.push(principal);
    const ws = d.workspaces.find((w) => w.slug === workspace);
    if (ws) ws.memberCount += 1;
    // The only response that ever contains a token.
    return { token: mintToken(), principal: clone(principal) };
  }

  if ((m = p.match(/^\/api\/principals\/([^/]+)\/token$/)) && method === 'POST') {
    const pr = d.principals.find((x) => x.slug === m[1]);
    if (!pr) throw new ApiError(404, 'not_found', 'No such principal.');
    return { token: mintToken() };
  }

  if ((m = p.match(/^\/api\/principals\/([^/]+)\/revoke$/)) && method === 'POST') {
    const pr = d.principals.find((x) => x.slug === m[1]);
    if (!pr) throw new ApiError(404, 'not_found', 'No such principal.');
    if (pr.slug === d.me.slug) throw new ApiError(400, 'self_revoke', 'You cannot revoke your own token from the UI. Use the console.');
    pr.revokedAt = nowIso();
    return clone(pr);
  }

  // An is_admin toggle (the sketch has no route for it).
  if ((m = p.match(/^\/api\/principals\/([^/]+)$/)) && method === 'PATCH') {
    const pr = d.principals.find((x) => x.slug === m[1]);
    if (!pr) throw new ApiError(404, 'not_found', 'No such principal.');
    if (body && 'isAdmin' in body) {
      const admins = d.principals.filter((x) => x.isAdmin && !x.revokedAt);
      if (!body.isAdmin && pr.isAdmin && admins.length <= 1) {
        throw new ApiError(400, 'last_admin', 'Cannot remove the last administrator.');
      }
      pr.isAdmin = !!body.isAdmin;
    }
    if (body?.label != null) pr.label = body.label;
    return clone(pr);
  }

  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/members\/([^/]+)$/)) && method === 'PUT') {
    const pr = d.principals.find((x) => x.slug === m[2]);
    if (!pr) throw new ApiError(404, 'not_found', 'No such principal.');
    const existing = pr.memberships.find((mm) => mm.workspace === m[1]);
    if (existing) existing.canWrite = !!body?.canWrite;
    else {
      pr.memberships.push({ workspace: m[1], canWrite: !!body?.canWrite });
      const ws = d.workspaces.find((w) => w.slug === m[1]);
      if (ws) ws.memberCount += 1;
    }
    return clone(pr);
  }

  // The real /api/search returns a {page, pageSize,
  // hasMore, hits} envelope, not a bare array — mirrored here so the
  // mock stays the spec. page/pageSize follow the same default (25)/cap
  // (100) convention as the real route and the MCP search tool.
  //
  // `scope` opts into the MCP search tool's own five-way
  // split (the "work" scope included); the real HTTP route is
  // still Symbols-only (it has no `scope` query
  // param), but per this project's "mock is the spec" convention
  // (api.js's own header comment) search.js is built against the shape
  // the route will need once it catches up — the same order later work
  // already followed elsewhere (mock ships the contract, C++ fills it
  // in). Omitted `scope` keeps the pre-existing symbols-only behavior
  // byte-for-byte. Every hit, every scope, carries `resultType` — even
  // the symbols shape below gains one — using the exact string values
  // ToolsSearch.cpp's hits[].resultType already uses ("symbol" |
  // "memory" | "work" | "file_line"), so scope="all" can section its one
  // paginated hit list by type without a second contract.
  if (method === 'GET' && p === '/api/search') {
    const needle = (q.get('q') ?? '').toLowerCase();
    const emptyPage = (page, pageSize) => ({ page, pageSize, hasMore: false, hits: [] });
    const page = Math.max(1, parseInt(q.get('page') ?? '1', 10) || 1);
    const pageSize = Math.min(100, Math.max(1, parseInt(q.get('pageSize') ?? '25', 10) || 25));
    if (!needle) return emptyPage(page, pageSize);

    const scope = q.get('scope') || 'symbols';
    // GET /api/search?repo=<ws>/<key>: the repo cuts symbol and file-line hits to
    // itself (the server's repo_id scope) and implies its workspace for the rest; it wins over `workspace`.
    const repoPath = q.get('repo') || '';
    const repoKey = repoPath.slice(repoPath.indexOf('/') + 1);
    const workspace = repoPath ? repoPath.split('/')[0] : (q.get('workspace') || '');

    // A symbol/file_line hit only carries a bare repoKey (`crawler`,
    // `kaarne`, …) — the workspace filter (`?workspace=<slug>`) needs the
    // owning workspace, resolved the same place the real route resolves
    // it (repo_root's workspace prefix): scan reposByWs once per call,
    // small fixture set, no need to cache.
    function repoWorkspace(repoKey) {
      for (const [slug, repos] of Object.entries(d.reposByWs)) {
        if (repos.some((r) => r.repoKey === repoKey)) return slug;
      }
      return null;
    }

    function symbolHits() {
      let rows = d.search.filter((r) =>
        r.path.toLowerCase().includes(needle) || r.symbol.toLowerCase().includes(needle));
      if (workspace) rows = rows.filter((r) => repoWorkspace(r.repo) === workspace);
      if (repoPath) rows = rows.filter((r) => r.repo === repoKey);
      return rows.map((r) => ({ resultType: 'symbol', ...r }));
    }

    // Default: kind="session" excluded unless asked for
    // explicitly — this route never takes `kinds` (that's the MCP tool's
    // own parameter), so a search hit never surfaces a session record,
    // matching the same convention GET /api/memories already follows.
    function memoryHits() {
      let rows = d.memories.filter((m) => m.scope !== 'session' &&
        (m.title.toLowerCase().includes(needle) || (m.body ?? '').toLowerCase().includes(needle)));
      if (workspace) rows = rows.filter((m) => m.workspace === workspace);
      return rows.map((m) => ({ resultType: 'memory', ...m }));
    }

    // Plans, tasks and questions, one merged arm — matching the MCP
    // tool's documented scope="work" behavior ("searches plans and
    // tasks... superseded plans never surface, their successor should").
    // `planId` rides along on task/question hits so a result row can link
    // to the owning plan the same way workShared.js's linkChip does for a
    // task with a plan (a loose todo/question keeps planId null).
    function workHits() {
      const rows = [];
      for (const plan of d.workPlans) {
        if (plan.status === 'superseded') continue;
        if (workspace && plan.workspace_id !== workspace) continue;
        if (plan.title.toLowerCase().includes(needle) || (plan.summary ?? '').toLowerCase().includes(needle)) {
          rows.push({ resultType: 'work', workId: plan.plan_id, workKind: 'plan', workStatus: plan.status, title: plan.title, body: plan.summary, planId: null });
        }
      }
      for (const t of d.workTasks) {
        if (workspace && t.workspace_id !== workspace) continue;
        if (t.title.toLowerCase().includes(needle) || (t.body ?? '').toLowerCase().includes(needle)) {
          rows.push({ resultType: 'work', workId: t.task_id, workKind: 'task', workStatus: t.status, title: t.title, body: t.body, planId: t.plan_id ?? null });
        }
      }
      for (const qq of d.workQuestions) {
        if (workspace && qq.workspace_id !== workspace) continue;
        if (qq.title.toLowerCase().includes(needle) || (qq.body ?? '').toLowerCase().includes(needle)) {
          rows.push({ resultType: 'work', workId: qq.question_id, workKind: 'question', workStatus: qq.status, title: qq.title, body: qq.body, planId: qq.plan_id ?? null });
        }
      }
      return rows;
    }

    function fileLineHits() {
      let rows = (d.searchFiles ?? []).filter((f) =>
        f.path.toLowerCase().includes(needle) || (f.signature ?? '').toLowerCase().includes(needle));
      if (workspace) rows = rows.filter((f) => repoWorkspace(f.repo) === workspace);
      if (repoPath) rows = rows.filter((f) => (f.repoRoot ? f.repoRoot === repoPath : f.repo === repoKey));
      return rows.map((f) => ({ resultType: 'file_line', ...f }));
    }

    let results;
    if (scope === 'symbols') results = symbolHits();
    else if (scope === 'memories') results = memoryHits();
    else if (scope === 'work') results = workHits();
    else if (scope === 'files') results = fileLineHits();
    // scope="all" (or anything else unrecognized — same lenient-default
    // convention `limit`/`page` already use in this file): one merged,
    // resultType-tagged list, paginated as a single slice — the caller
    // (search.js) sections THIS PAGE's mixed hits by resultType rather
    // than paginating each arm independently (sectioned, not a
    // flat merged list, but still one shared page of results).
    else results = [...symbolHits(), ...memoryHits(), ...workHits(), ...fileLineHits()];

    const offset = (page - 1) * pageSize;
    return {
      page,
      pageSize,
      hasMore: results.length > offset + pageSize,
      hits: clone(results.slice(offset, offset + pageSize)),
    };
  }

  // The atlas' file-level graph.
  // level=symbol&file=<id> is the drill-in: same {nodes, edges,
  // truncated} envelope, one file's symbol graph instead of the whole
  // repo's file graph. Fixture-per-file (graph_symbol__<id>.json) —
  // only file id 1 has one seeded; any other id answers empty nodes
  // rather than 404 (the real route does the same for a file with no
  // recorded calls: the honest-empty convention).
  if (method === 'GET' && p === '/api/graph') {
    const level = q.get('level') || 'file';
    if (level === 'symbol') {
      if (!q.get('file')) throw new ApiError(400, 'bad_request', 'level=symbol requires ?file=<file id>.');
      const data = await loadJson(`graph_symbol__${q.get('file')}`).catch(() => ({ nodes: [], edges: [], truncated: false }));
      return clone(data);
    }
    if (level !== 'file') throw new ApiError(400, 'bad_request', 'Only level=file and level=symbol are supported.');
    const data = await loadJson(`graph__${q.get('repo')}`).catch(() => null);
    if (!data) throw new ApiError(404, 'not_found', 'No such repo.');
    return clone(data);
  }

  // The reverse of every forward link the plan/
  // task/question fixtures already carry inline. Derived, not a separate
  // fixture file — same data the real route's list_backlinks resolves
  // server-side.
  if (method === 'GET' && p === '/api/wiki/backlinks') {
    const targetKind = q.get('target_kind');
    const targetId = q.get('target_id');
    if (!targetKind || !targetId) throw new ApiError(400, 'bad_request', 'target_kind and target_id are both required.');
    return clone(wikiBacklinkRows(d, targetKind, targetId));
  }

  // GET /api/provenance/trail?symbol=<id> (the real route's one root). The
  // fixture web/mock/provenance_trail__<id>.json is the contract's
  // specification; an id with no fixture is a trail
  // with no nodes, which the view renders as its empty state.
  //
  // The forward trail: ?question=|memory=|task=|plan=<id>&direction=caused. The
  // fixture is web/mock/provenance_trail__caused_<id>.json; an id with no fixture is an empty trail. The
  // real route is not merged yet: these are the parameter names kept in trail.js's trailUrl().
  if (method === 'GET' && p === '/api/provenance/trail') {
    if (q.get('direction') === 'caused') {
      const rootKind = ['question', 'memory', 'task', 'plan'].find((k) => q.get(k));
      if (!rootKind) throw new ApiError(400, 'bad_request', 'Pass ?question=<id>, ?memory=<id>, ?task=<id> or ?plan=<id> with direction=caused.');
      const rootId = q.get(rootKind);
      const data = await loadJson(`provenance_trail__caused_${rootId}`).catch(() => null);
      return clone(data ?? { root: { kind: rootKind, id: rootId }, direction: 'caused', nodes: [], edges: [], truncated: {}, warnings: [] });
    }
    const rootKind = 'symbol';
    const rootId = q.get('symbol');
    if (!rootId) throw new ApiError(400, 'bad_request', 'Pass ?symbol=<id>, or ?repo=<id>&path=<path>&line=<n>.');
    const data = await loadJson(`provenance_trail__${rootId}`).catch(() => null);
    return clone(data ?? { root: { kind: rootKind, id: rootId }, direction: 'why', nodes: [], edges: [], truncated: {}, warnings: [] });
  }

  // GET /api/tool-calls?workspace=<slug|all>&names=&since=&limit=: the cross-session
  // listing of Kaarne index-tool calls, newest first. web/mock/tool_calls__all.json mirrors the real JSON exactly
  // ({toolCalls:[{id, sessionId, sessionTitle, role, workspace, name, startedAt, durationMs, error, target:{symbolId,
  // path, line, query, repo}, parameters (a JSON text), parametersTruncated}]}). One mock-only liberty: the fixture's
  // timestamps are shifted so its newest row started two minutes ago, so the ages read as they would live. The
  // route's own rules are kept: workspace is required (400 without), names defaults to the five index tools, limit
  // is clamped to 1..200.
  if (method === 'GET' && p === '/api/tool-calls') {
    const slug = q.get('workspace');
    if (!slug) throw new ApiError(400, 'bad_request', 'Tool calls are per-workspace -- pass ?workspace=<slug> or ?workspace=all.');
    const data = clone(await loadJson('tool_calls__all'));
    const names = q.get('names') ? q.get('names').split(',').filter(Boolean)
      : ['mcp__kaarne__search', 'mcp__kaarne__graph', 'mcp__kaarne__parse', 'mcp__kaarne__index', 'mcp__kaarne__git'];
    const limit = Math.min(200, Math.max(1, Number.parseInt(q.get('limit') ?? '50', 10) || 50));
    let rows = data.toolCalls.filter((r) => names.includes(r.name) && (slug === 'all' || r.workspace === slug));
    rows.sort((a, b) => Date.parse(b.startedAt) - Date.parse(a.startedAt));
    const since = q.get('since');
    if (since) rows = rows.filter((r) => Date.parse(r.startedAt) >= Date.parse(since));
    const shift = rows.length ? Date.now() - 120000 - Date.parse(rows[0].startedAt) : 0;
    return { toolCalls: rows.slice(0, limit).map((r) => ({ ...r, startedAt: new Date(Date.parse(r.startedAt) + shift).toISOString().replace(/\.\d+Z$/, 'Z') })) };
  }

  // GET /api/provenance/overlay?repo=<id>[&prefix=<dir>]: the code tree's work overlay.
  // web/mock/provenance_overlay__<repo>.json mirrors the real JSON exactly ({repo, prefix, headSha, files:{path:{commits,
  // tasks, plans, rulings, lastRef, links, stale}}, directories:{path:{commits, tasks, plans, rulings, lastRef, files,
  // staleFiles}}, computedMs, historyCached, historyCommits, scanCapped, warnings}). A repo with no fixture answers what
  // the real route does for a repo with no checkout: an empty overlay and a warning, never an error. `prefix` narrows
  // the files and directories to that directory, as the real route does.
  if (method === 'GET' && p === '/api/provenance/overlay') {
    const repoId = q.get('repo');
    if (!repoId) throw new ApiError(400, 'bad_request', 'Pass ?repo=<id>[&prefix=<dir>].');
    const data = await loadJson(`provenance_overlay__${repoId}`).catch(() => null);
    const prefix = (q.get('prefix') ?? '').replaceAll('\\', '/').replace(/^(\.?\/)+/, '').replace(/\/+$/, '');
    if (!data) {
      return { repo: Number(repoId), prefix, headSha: '', files: {}, directories: {}, computedMs: 0, historyCached: false, historyCommits: 0, scanCapped: false, warnings: ['this repo has no local checkout: no commits were read, so the overlay is empty'] };
    }
    const out = clone(data);
    out.prefix = prefix;
    if (prefix) {
      const under = (path) => path.length > prefix.length && path.startsWith(prefix) && path[prefix.length] === '/';
      out.files = Object.fromEntries(Object.entries(out.files).filter(([path]) => under(path)));
      out.directories = Object.fromEntries(Object.entries(out.directories).filter(([path]) => path === prefix || under(path)));
    }
    return out;
  }

  // GET /api/provenance/changes?repo=<id>&base=<ref>[&head=<ref>]: the change-review overlay's
  // data. web/mock/provenance_changes__<repo>.json mirrors the real JSON exactly ({repoId, base:{ref,sha}, head:{ref,sha,
  // workingTree}, counts:{added,modified,removed,files,impacted}, files:[{path,status,symbolsKnown,symbolsNote,parseError,
  // indexed,stale,commits,refs:[{kind,id,token,title,sha,date}],symbols:[{name,qualifiedName,kind,status,startLine,endLine,
  // linesAdded,linesRemoved,symbolId,baseStartLine?,baseEndLine?}]}], impacted:[{symbolId,name,qualifiedName,kind,path,
  // startLine,endLine,test,stale,calls}], truncated, warnings, computedMs}). A symbolId is a STRING here (the route
  // serialises the index row id as text). Like the real route: a missing repo/base or an unsafe ref is a 400, and the base
  // the caller asked for is echoed back; a repo with no fixture answers an empty change set with a warning. No diff text.
  if (method === 'GET' && p === '/api/provenance/changes') {
    const repoId = q.get('repo');
    const base = q.get('base') ?? '';
    const head = q.get('head') ?? '';
    if (!repoId || !base) throw new ApiError(400, 'bad_request', 'Pass ?repo=<id>&base=<ref>[&head=<ref>].');
    const safeRef = (ref) => ref.length >= 1 && ref.length <= 200 && /^[A-Za-z0-9._/~^@{}-]+$/.test(ref) && !ref.startsWith('-') && !ref.includes('..');
    if (!safeRef(base) || (head && !safeRef(head))) throw new ApiError(400, 'bad_request', 'That is not a git ref this route accepts.');
    const data = await loadJson(`provenance_changes__${repoId}`).catch(() => null);
    const out = data ? clone(data) : {
      repoId: Number(repoId), base: { ref: base, sha: null }, head: { ref: null, sha: null, workingTree: true },
      counts: { added: 0, modified: 0, removed: 0, files: 0, impacted: 0 }, files: [], impacted: [], truncated: {},
      warnings: ['this repo has no local checkout: nothing could be compared'], computedMs: 0,
    };
    out.base.ref = base;
    out.head.ref = head || null;
    out.head.workingTree = !head;
    return out;
  }

  // The file tree (with backlinkCounts) — same
  // path list /files already paginates, unpaginated, plus a sparse
  // per-path count derived the same way the backlinks route is.
  if ((m = p.match(/^\/api\/repos\/(\d+)\/tree$/)) && method === 'GET') {
    const data = d.filesByRepo[Number(m[1])];
    const paths = data ? data.paths : [];
    const backlinkCounts = {};
    for (const path of paths) {
      const count = wikiBacklinkRows(d, 'file', path).length;
      if (count > 0) backlinkCounts[path] = count;
    }
    return { paths: clone(paths), backlinkCounts };
  }

  // ---- The org chart routes (OrgChartRoutes.hpp): the list, one chart (header + the revision asked
  // + parsed document + revisions + today's live counts), the workspace-default pick (4a), and (4b) validate, import, PUT a new
  // revision and export. A workspace with no org_charts__<slug>.json holds no chart, which is the shipped state. The write routes
  // take the file's bytes (a RawBody) and need Maintainer; see the helpers above mockRequestInner.
  if ((m = p.match(/^\/api\/workspaces\/([^/]+)\/org-charts(?:\/([^/]+))?(\/default|\/export|\/assign)?$/))) {
    const slug = decodeURIComponent(m[1]);
    const store = await orgMockStore(d, slug);
    const sub = m[3];
    const maintainer = () => { if (d.me?.isAdmin !== true) throw new ApiError(403, 'forbidden', 'Maintainer access (or higher) in this workspace required to edit an org chart.'); };
    if (method === 'GET' && !m[2]) return clone({ orgCharts: store.charts });
    if (method === 'POST' && m[2] === 'validate' && !sub) {
      const text = orgBodyText(body);
      if (!text) throw new ApiError(400, 'bad_request', 'The body is the org chart file\'s bytes; it was empty.');
      let name = null;
      try { name = JSON.parse(text.replace(/^﻿/, '')).name; } catch { /* reported below */ }
      const held = store.charts.find((c) => c.name === name) ?? null;
      const problems = orgMockProblems(text, slug, held);
      if (problems.length) return { ok: false, message: ['This org chart was refused:', ...problems.map((x) => `  ${x}`)].join('\n'), problems };
      return { ok: true, name, wouldBeRevision: (held?.latestRevision ?? 0) + 1, created: !held, sha256: sha256Hex(text), bytes: orgBytes(text) };
    }
    if (method === 'POST' && m[2] === 'import' && !sub) {
      maintainer();
      return clone(orgMockWrite(d, store, slug, orgBodyText(body), { note: q.get('note') ?? '' }));
    }
    const header = m[2] ? store.charts.find((c) => c.name === decodeURIComponent(m[2])) : null;
    if (m[2] && !header) throw new ApiError(404, 'not_found', 'No such org chart.');
    const revParam = q.get('revision');
    const revision = revParam == null ? header?.latestRevision : Number(revParam);
    if (header && revParam != null && !(Number.isInteger(revision) && revision >= 1)) throw new ApiError(400, 'bad_request', 'revision must be a positive integer');
    if (method === 'GET' && header && !sub) {
      const row = (store.revisions[header.name] ?? []).find((r) => r.revision === revision);
      if (!row) throw new ApiError(404, 'not_found', 'No such org chart revision.');
      const document = JSON.parse(store.raws[header.name][revision].replace(/^﻿/, ''));
      return clone({ chart: header, revision: row, document, revisions: store.revisions[header.name], live: orgMockLive(store, header.name, store.documents[header.name]) });
    }
    if (method === 'GET' && header && sub === '/export') {
      const raw = store.raws[header.name]?.[revision];
      if (raw == null) throw new ApiError(404, 'not_found', 'No such org chart revision.');
      return raw;
    }
    if (method === 'PUT' && header && !sub) {
      maintainer();
      return clone(orgMockWrite(d, store, slug, orgBodyText(body), { existingName: header.name, note: q.get('note') ?? '' }));
    }
    // POST .../assign {sessionId, node} — the real route's rules and sentences (OrgChartRoutes.cpp,
    // LaunchPreflight's assign_session_to_org_node), over the fixture: the row gains its binding, the live block counts it bound.
    if (method === 'POST' && header && sub === '/assign') {
      if (d.me?.isAdmin !== true) throw new ApiError(403, 'forbidden', 'Maintainer access (or higher) in this workspace required to assign a session to a node.');
      return clone(await orgMockAssign(d, store, slug, header, body));
    }
    if (method === 'PUT' && header && sub === '/default') {
      maintainer();
      const on = body?.default !== false;
      for (const c of store.charts) c.workspaceDefault = on && c.name === header.name;
      return clone(header);
    }
  }

  // ---- The five /api/work/* routes (dashboard twins of the
  // `work` tool's actions; the real handlers delegate to WorkStore, never
  // route-side SQL). Column names and enums come verbatim from the work tool
  // itself; the fixtures in mock/work_*.json are the response-shape
  // contract the C++ implementation must match.

  // The role policies of the ppr-demo workspace, so a task card's "launch as" tray has choices (taskPreferredVariant.js).
  if (method === 'GET' && p === '/api/workspaces/ppr-demo/role-policies') {
    return [
      { policyKey: 'implementer', variants: [{ variantKey: 'claude', harness: 'claude_code', available: true }, { variantKey: 'codex', harness: 'codex', available: true }] },
      { policyKey: 'verifier', variants: [{ variantKey: 'claude', harness: 'claude_code', available: true }, { variantKey: 'claude-api', harness: 'claude_code', available: false }] },
    ];
  }

  if (method === 'GET' && p === '/api/work/plans') {
    let rows = d.workPlans;
    const status = q.get('status');
    if (status) rows = rows.filter((r) => r.status === status);
    const ws = q.get('workspace'); // the real routes narrow by ?workspace=<slug>
    if (ws) rows = rows.filter((r) => r.workspace_id === ws);
    // open_question_count, derived the same way
    // the real route groups it — from the live question rows, not a
    // hand-baked column that could drift out of sync with work_questions.json.
    return clone(rows).map((r) => ({
      ...r,
      open_question_count: d.workQuestions.filter((qq) => qq.plan_id === r.plan_id && qq.status === 'open').length,
    }));
  }

  // One payload: plan + ordered tasks (+ work_link rows inline on both) —
  // the envelope work_plans__p-27b.json documents. Composed from the row
  // fixtures rather than served from per-plan files so a PATCHed task shows
  // the same status here as everywhere else.
  // GET /api/work/plans/:id/doc returns the
  // plan document's text only (the server resolves doc_path). The mock text
  // is generated from the plan row; the real shape is still to be confirmed.
  if ((m = p.match(/^\/api\/work\/plans\/([^/]+)\/doc$/)) && method === 'GET') {
    const plan = d.workPlans.find((x) => x.plan_id === m[1]);
    if (!plan) throw new ApiError(404, 'not_found', 'No such plan.');
    return { planId: plan.plan_id, docPath: plan.doc_path ?? '', path: plan.doc_path ?? '', text: `# ${plan.title}\n\n${plan.summary ?? ''}\n\n## Notes\n\nMock document for ${plan.doc_path ?? 'a plan without a document'}.\n` };
  }

  if ((m = p.match(/^\/api\/work\/plans\/([^/]+)$/)) && method === 'GET') {
    const plan = d.workPlans.find((x) => x.plan_id === m[1]);
    if (!plan) throw new ApiError(404, 'not_found', 'No such plan.');
    const planById = new Map(d.workPlans.map((x) => [x.plan_id, x]));
    const tasks = d.workTasks
      .filter((t) => t.plan_id === plan.plan_id)
      .sort((a, b) => (a.ordinal ?? 0) - (b.ordinal ?? 0))
      .map((t) => withResolvedStage(withResolvedGoal(t, planById), planById));
    // The detail envelope carries the plan's questions, ordinal
    // order — work_plans__p-27b.json documents the three-part shape.
    const questions = d.workQuestions
      .filter((qq) => qq.plan_id === plan.plan_id)
      .sort((a, b) => (a.ordinal ?? 0) - (b.ordinal ?? 0));
    return clone({ plan, tasks, questions });
  }

  // The mock twin of a task's deliverables.
  //   GET  /api/work/tasks/:id/deliverables       { taskId, deliverables: [...] }, the rows the work tool's `get` carries
  //   POST /api/work/tasks/:id/deliverables       { declare?, accept?, remove? } -> 200 { taskId, deliverables } (read after the write) |
  //                                               400 deliverables_refused (nothing written) | 400 bad_request; caps 50 per call, 200 per task
  //   GET  /api/work/tasks/:id/deliverable-candidates   (unknown task = 404): { taskId, total, candidates: [{ path, kind, reason:
  //                                               outside_worktree|other_repo|evidence, sessions: [ids], bytes? | entries?, modifiedAt }] } — MOCK_CANDIDATE_SHAPE;
  //                                               evidence folder first; a candidate that is declared is not listed
  // Seed (mockTaskDeliverables): the first ppr-demo task lists three files of the mock content world (present, changed, present) and has two
  // candidates (its evidence folder, a file outside the worktree); every other task lists nothing. The state of a row is the seed's (the mock
  // reads no disk). A write is kept for this page load.
  if ((m = p.match(/^\/api\/work\/tasks\/([^/]+)\/(deliverables|deliverable-candidates)$/)) && (method === 'GET' || (method === 'POST' && m[2] === 'deliverables'))) {
    const id = decodeURIComponent(m[1]);
    const t = d.workTasks.find((x) => x.task_id === id);
    if (!t) throw new ApiError(404, 'not_found', 'No such task.');
    const store = mockTaskDeliverables(d, id);
    if (method === 'GET' && m[2] === 'deliverable-candidates') {
      const candidates = store.detected.filter((c) => !store.rows.some((r) => r.path === c.path));
      return clone({ taskId: id, total: candidates.length, candidates });
    }
    if (method === 'GET') return clone({ taskId: id, deliverables: store.rows });
    mockApplyDeliverables(store, id, body);
    return clone({ taskId: id, deliverables: store.rows });
  }

  // GET /api/work/tasks/:id/notes?limit=<1..100, default 50>&before=<iso> — a task's notes IN FULL,
  // newest first: { notes: [{ edited_at, edited_by, text, note_kind, note_title }], total, more }; `before` is exclusive. The ppr-demo
  // tasks' whole notes are work_task_notes_ppr.json (their edit_history carries the 80-character clips, as the live route's does); any
  // other task answers from its edit_history note rows (the clip is all the fixture has). An unknown task is a 404, as on the live route.
  if ((m = p.match(/^\/api\/work\/tasks\/([^/]+)\/notes$/)) && method === 'GET') {
    const id = decodeURIComponent(m[1]);
    const t = d.workTasks.find((x) => x.task_id === id);
    if (!t) throw new ApiError(404, 'not_found', 'No such task.');
    const limitText = q.get('limit');
    const parsed = limitText == null ? 50 : Number(limitText);
    if (!Number.isInteger(parsed) || parsed < 1) throw new ApiError(400, 'bad_limit', 'limit is an integer from 1 to 100.');
    const before = q.get('before');
    if (before != null && !/^\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(\.\d+)?Z?$/.test(before)) {
      throw new ApiError(400, 'bad_before', 'before is an ISO-8601 UTC time such as 2026-11-09T12:00:00Z.');
    }
    const whole = (await loadJson('work_task_notes_ppr').catch(() => ({})))[id];
    const all = (whole ?? (t.edit_history ?? []).filter((h) => h.field === 'note').map((h) => ({
      edited_at: h.edited_at, edited_by: h.edited_by ?? null, text: h.preview ?? '', note_kind: h.note_kind ?? null, note_title: h.note_title ?? null,
    }))).slice().sort((a, b) => (a.edited_at < b.edited_at ? 1 : a.edited_at > b.edited_at ? -1 : 0));
    const rest = before ? all.filter((n) => n.edited_at < before) : all;
    const limit = Math.min(parsed, 100);
    return clone({ notes: rest.slice(0, limit), total: all.length, more: rest.length > limit });
  }

  // The goal tier. A goal row
  // is a release row — tag, lifecycle, gates, the stage roll-up, reviews,
  // change counts, and stages that carry their own gates / review / plans.
  // web/mock/work_goals.json is the specification of that shape (the live
  // ApiRoutes.cpp route is tested against the same keys, tests/
  // work_release_routes_test.cpp). Rows the fixture leaves sparse (V0, the
  // dropped experiment, V1's stages) get the empty defaults the live route
  // would answer; the mutations below act on the stored rows so a browser
  // PATCH stays coherent across the release page, the stages page and the
  // board.
  if (method === 'GET' && p === '/api/work/goals') {
    let rows = releaseGoals(d);
    const status = q.get('status');
    if (status) rows = rows.filter((g) => g.status === status);
    const ws = q.get('workspace');
    if (ws) rows = rows.filter((g) => g.workspace_id === ws);
    // plan_counts/loose_task_counts are split-aware and computed
    // live off the row fixtures (computeGoalContributions), not carried as
    // static JSON — the fixture's own stored plan_counts would drift the
    // moment a task's goal_id override changed the picture. A goal NO
    // fixture plan/task contributes to keeps its stored counts (V3/V4 carry
    // the board's real numbers without 38 fixture plans behind them).
    const contrib = computeGoalContributions(d.workPlans, d.workTasks);
    return clone(rows).map((g) => {
      const c = contrib.get(g.goal_id);
      const out = releaseDerived(g);
      if (!c) return out;
      return {
        ...out,
        plan_counts: { total: c.planTotal, done: c.planDone },
        loose_task_counts: { total: c.looseTotal, done: c.looseDone },
      };
    });
  }

  // A new release (Maintainer), the work tool's goal action: born planned (the live route
  // answers 201; the mock answers the row).
  if (method === 'POST' && p === '/api/work/goals') {
    const title = body?.title;
    if (typeof title !== 'string' || !title.trim()) throw new ApiError(400, 'bad_title', 'A release needs a title (a non-empty string).');
    if (body.summary != null && typeof body.summary !== 'string') throw new ApiError(400, 'bad_request', '`summary` must be a string.');
    if (body.tag != null && typeof body.tag !== 'string') throw new ApiError(400, 'bad_request', '`tag` must be a string.');
    const now = nowIso();
    const ws = q.get('workspace') ?? body.workspace ?? body.workspace_id ?? d.workGoals[0]?.workspace_id ?? null;
    const goal = {
      goal_id: 'g-' + Math.random().toString(16).slice(2, 10), workspace_id: ws, title: title.trim(), summary: body.summary ?? null, status: 'planned',
      ordinal: Math.max(0, ...d.workGoals.filter((g) => g.workspace_id === ws).map((g) => g.ordinal ?? 0)) + 1,
      created_at: now, updated_at: now, closed_at: null, close_note: null, plan_counts: { total: 0, done: 0 }, tag: body.tag || null,
    };
    d.workGoals.push(goal);
    d.workGoalsReleaseShaped = false; // fill in the release keys (gates, stages …) the way the fixture rows get them
    releaseGoals(d);
    return clone(releaseDerived(goal));
  }

  // The release's own edits (Maintainer): freeze (or
  // unfreeze with a note), the tag, the release note. Mirrors the PATCH route:
  // reaching/dropping stays with the work tool.
  if ((m = p.match(/^\/api\/work\/goals\/([^/]+)$/)) && method === 'PATCH') {
    const goal = releaseGoals(d).find((g) => g.goal_id === m[1]);
    if (!goal) throw new ApiError(404, 'not_found', 'No such goal.');
    const has = (k) => body && Object.prototype.hasOwnProperty.call(body, k);
    // status widens to planned|current|frozen (Open release is planned → current; the
    // reverse answers as the store's 409); reached / dropped stay with the work tool. title / summary are the release's own text.
    if (has('status') && !['planned', 'current', 'frozen'].includes(body.status)) {
      throw new ApiError(400, 'bad_status', 'A release moves to `planned`, `current` or `frozen` here (planned → current opens it; frozen back to current needs a note); reaching or dropping it goes through the work tool.');
    }
    for (const k of ['tag', 'release_note']) {
      if (has(k) && body[k] !== null && typeof body[k] !== 'string') throw new ApiError(400, 'bad_request', `\`${k}\` must be a string (or null to clear it).`);
    }
    if (has('title') && (typeof body.title !== 'string' || !body.title.trim())) throw new ApiError(400, 'bad_title', 'title must be a non-empty string.');
    if (has('summary') && body.summary !== null && typeof body.summary !== 'string') throw new ApiError(400, 'bad_request', '`summary` must be a string (or null to clear it).');
    if (!['status', 'tag', 'release_note', 'title', 'summary'].some(has)) {
      throw new ApiError(400, 'bad_request', 'Nothing to update — pass status (planned|current|frozen), title, summary, tag and/or release_note.');
    }
    if (has('status') && body.status !== goal.status) {
      if (body.status === 'frozen') {
        if (goal.status !== 'current') throw new ApiError(409, 'conflict', `only a current release can be frozen — this goal is ${goal.status}`);
        goal.status = 'frozen';
        goal.lifecycle = 'frozen';
        goal.frozen_at = nowIso();
      } else if (body.status === 'planned') {
        if (goal.status !== 'current') throw new ApiError(409, 'conflict', `only an open release goes back to planned — this goal is ${goal.status}`);
        const openOne = goal.stages.find((s) => s.status === 'open');
        if (openOne) throw new ApiError(409, 'conflict', `a release goes back to planned only while no stage is open — ${openOne.title} is open`);
        goal.status = 'planned';
        goal.lifecycle = 'planned';
      } else if (goal.status === 'frozen') {
        if (!body.note) throw new ApiError(409, 'conflict', 'unfreezing a release needs a note saying why it takes new members again');
        goal.status = 'current';
        goal.lifecycle = 'open';
        goal.frozen_at = null;
      } else if (goal.status === 'planned') {
        goal.status = 'current';
        goal.lifecycle = 'open';
      } else {
        throw new ApiError(409, 'conflict', `a ${goal.status} release can't be opened — this goal is ${goal.status}`);
      }
    }
    if (has('title')) goal.title = body.title.trim();
    if (has('summary')) goal.summary = body.summary || null;
    if (has('tag')) goal.tag = body.tag || null;
    if (has('release_note')) goal.release_note = body.release_note || null;
    goal.updated_at = nowIso();
    return clone(releaseDerived(goal));
  }

  // The stage lifecycle (Maintainer): planned → open →
  // passed, passed → open with a note, and the title. The refusals are the
  // store's, as 409s. Also `body`, the
  // stage's scope text (a string; '' or null clears it).
  if ((m = p.match(/^\/api\/work\/stages\/([^/]+)$/)) && method === 'PATCH') {
    const goal = releaseGoals(d).find((g) => g.stages.some((s) => s.stage_id === m[1]));
    if (!goal) throw new ApiError(404, 'not_found', 'No such stage.');
    const stage = goal.stages.find((s) => s.stage_id === m[1]);
    const has = (k) => body && Object.prototype.hasOwnProperty.call(body, k);
    if (has('status') && body.status !== 'open' && body.status !== 'passed') throw new ApiError(400, 'bad_status', 'A stage moves to `open` or `passed`.');
    if (has('title') && (typeof body.title !== 'string' || !body.title)) throw new ApiError(400, 'bad_title', 'title must be a non-empty string.');
    if (has('body') && body.body !== null && typeof body.body !== 'string') throw new ApiError(400, 'bad_request', 'body must be a string (or null to clear it).');
    // `ordinal` (an integer, or null = a lane); a planned stage only.
    if (has('ordinal') && body.ordinal !== null && !Number.isInteger(body.ordinal)) throw new ApiError(400, 'bad_request', 'ordinal must be an integer (or null for a lane).');
    if (!has('status') && !has('title') && !has('body') && !has('ordinal')) throw new ApiError(400, 'bad_request', has('note') ? 'A stage note rides on a status change (a reopen needs one).' : 'Nothing to update — pass status, title, body and/or ordinal.');
    if (has('note') && !has('status')) throw new ApiError(400, 'bad_request', 'A stage note rides on a status change (a reopen needs one).');
    const stageLabel = (s) => `'${s.title}'` + (s.ordinal != null ? ` (stage ${s.ordinal})` : ' (lane)');
    const label = stageLabel(stage);
    if (has('ordinal') && body.ordinal !== stage.ordinal && stage.status !== 'planned') {
      throw new ApiError(409, 'conflict', `a stage changes its kind or number only while planned (it is ${stage.status})`);
    }
    if (has('status') && body.status !== stage.status) {
      if (stage.status === 'planned' && body.status === 'open') {
        if (goal.status !== 'current' && goal.status !== 'frozen') {
          throw new ApiError(409, 'conflict', `a stage opens only inside an open release — goal '${goal.title}' is ${goal.status}`);
        }
        if (stage.ordinal != null) {
          const ordered = goal.stages.filter((s) => s.stage_id !== stage.stage_id && s.ordinal != null);
          const openOne = ordered.find((s) => s.status === 'open');
          if (openOne) throw new ApiError(409, 'conflict', `stage ${stageLabel(openOne)} is already open — one ordered stage at a time; pass it first (lanes may open beside it)`);
          const lower = ordered.find((s) => s.ordinal < stage.ordinal && s.status !== 'passed');
          if (lower) throw new ApiError(409, 'conflict', `stage ${stageLabel(lower)} has not passed (${lower.status}) — a later stage opens only after every earlier one passed`);
        }
        stage.status = 'open';
        stage.openedAt = nowIso();
      } else if (stage.status === 'open' && body.status === 'passed') {
        const reasons = stage.gates.filter((g) => !gatePasses(g.state)).map((g) => `gate '${g.title}' is ${g.state} (${g.detail ?? ''})`);
        if (!stage.review?.approved) reasons.push('no approve review on the stage from a Maintainer-or-above');
        if (reasons.length) throw new ApiError(409, 'conflict', `stage ${label} can't pass yet — ${reasons.join('; ')}`);
        stage.status = 'passed';
        stage.passedAt = nowIso();
        stage.closed_at = stage.passedAt;
      } else if (stage.status === 'passed' && body.status === 'open') {
        if (!body.note) throw new ApiError(409, 'conflict', "reopening a passed stage needs a note saying why — it lands in the stage's close note");
        const later = goal.stages.find((s) => s.ordinal != null && stage.ordinal != null && s.ordinal > stage.ordinal && s.status === 'open');
        if (later) throw new ApiError(409, 'conflict', `stage ${stageLabel(later)} is open — a stage reopens only while no later ordered stage is open`);
        stage.status = 'open';
        stage.passedAt = null;
        stage.closed_at = null;
        stage.close_note = body.note;
      } else {
        throw new ApiError(409, 'conflict', `stage ${label} can't move ${stage.status} → ${body.status} (planned → open → passed; a passed stage reopens to open with a note)`);
      }
    }
    if (has('title')) stage.title = body.title;
    if (has('body')) stage.body = body.body || null;
    if (has('ordinal')) stage.ordinal = body.ordinal;
    stage.updated_at = nowIso();
    return clone(stage);
  }

  // The reorder verb (renumbering): the full ordered set in its new order,
  // the stages renumbered 1…n. Every refusal is the store's (reorder_goal_stages), a 409, and nothing changes.
  if ((m = p.match(/^\/api\/work\/goals\/([^/]+)\/stages\/order$/)) && method === 'PUT') {
    const goal = releaseGoals(d).find((g) => g.goal_id === m[1]);
    if (!goal) throw new ApiError(404, 'not_found', 'No such goal.');
    if (!Array.isArray(body?.stageIds) || body.stageIds.some((id) => typeof id !== 'string')) throw new ApiError(400, 'bad_request', 'stageIds must be an array of stage ids.');
    const label = (s) => `'${s.title}'` + (s.ordinal != null ? ` (stage ${s.ordinal})` : ' (lane)');
    const ordered = goal.stages.filter((s) => s.ordinal != null).sort((x, y) => x.ordinal - y.ordinal);
    const wanted = [];
    const seen = new Set();
    for (const id of body.stageIds) {
      const stage = goal.stages.find((s) => s.stage_id === id);
      if (!stage) throw new ApiError(409, 'conflict', `stage_id \`${id}\` is not a stage of this goal`);
      if (stage.ordinal == null) throw new ApiError(409, 'conflict', `stage ${label(stage)} is a lane — the order lists the ordered stages only (lanes are untouched)`);
      if (seen.has(id)) throw new ApiError(409, 'conflict', `stage ${label(stage)} is listed twice`);
      seen.add(id);
      wanted.push(stage);
    }
    const missing = ordered.find((s) => !seen.has(s.stage_id));
    if (missing) throw new ApiError(409, 'conflict', `the order must list every ordered stage of the goal — missing ${label(missing)}`);
    for (let i = 0; i < ordered.length; i += 1) {
      if (ordered[i].status !== 'planned' && wanted[i] !== ordered[i]) {
        throw new ApiError(409, 'conflict', `stage ${label(ordered[i])} is ${ordered[i].status} — an open or passed stage keeps its place in the order; only planned stages move around it`);
      }
    }
    wanted.forEach((s, i) => {
      if (s.ordinal !== i + 1) {
        s.ordinal = i + 1;
        s.updated_at = nowIso();
      }
    });
    return clone(releaseDerived(goal).stages);
  }

  // remove a stage (Maintainer): only a planned one with nothing bound to it (the plans,
  // tasks and manual checks still hanging on it are named in the 409).
  if ((m = p.match(/^\/api\/work\/stages\/([^/]+)$/)) && method === 'DELETE') {
    const goal = releaseGoals(d).find((g) => g.stages.some((s) => s.stage_id === m[1]));
    if (!goal) throw new ApiError(404, 'not_found', 'No such stage.');
    const stage = goal.stages.find((s) => s.stage_id === m[1]);
    const label = `'${stage.title}'` + (stage.ordinal != null ? ` (stage ${stage.ordinal})` : ' (lane)');
    if (stage.status !== 'planned') throw new ApiError(409, 'conflict', `stage ${label} is ${stage.status} — only a planned stage is removed`);
    const plansIn = d.workPlans.filter((x) => x.stage_id === stage.stage_id);
    const tasksIn = d.workTasks.filter((x) => x.stage_id === stage.stage_id);
    const manual = stage.gates.filter((g) => g.kind === 'manual');
    const counted = (n, noun) => `${n} ${noun}${n === 1 ? '' : 's'}`;
    const blockers = [];
    if (plansIn.length) blockers.push(`${counted(plansIn.length, 'plan')} still bound (${plansIn.map((x) => x.title).join(', ')})`);
    if (tasksIn.length) blockers.push(`${counted(tasksIn.length, 'task')} still bound (${tasksIn.map((x) => x.title).join(', ')})`);
    if (manual.length) blockers.push(`${counted(manual.length, 'manual check')} (${manual.map((g) => g.title).join(', ')})`);
    if (blockers.length) throw new ApiError(409, 'conflict', `stage ${label} can't be removed — ${blockers.join(', ')}`);
    goal.stages.splice(goal.stages.indexOf(stage), 1);
    return { stageId: stage.stage_id, goalId: goal.goal_id, deleted: true };
  }

  // A new stage on a release (Maintainer), the
  // work tool's action="stage" semantics: title, ordinal (absent/null = a
  // lane), status planned (default) | open. Born open runs the planned → open
  // checks. Born with its three computed stage gates (not evaluated in the mock).
  if ((m = p.match(/^\/api\/work\/goals\/([^/]+)\/stages$/)) && method === 'POST') {
    const goal = releaseGoals(d).find((g) => g.goal_id === m[1]);
    if (!goal) throw new ApiError(404, 'not_found', 'No such goal.');
    const title = body?.title;
    if (typeof title !== 'string' || !title) throw new ApiError(400, 'bad_title', 'A stage needs a title (a non-empty string).');
    const ordinal = body?.ordinal ?? null;
    if (ordinal !== null && !Number.isInteger(ordinal)) throw new ApiError(400, 'bad_request', 'ordinal must be an integer (or null / absent for a lane).');
    const status = body?.status ?? 'planned';
    if (!['planned', 'open', 'current'].includes(status)) throw new ApiError(400, 'bad_status', 'A stage is created `planned` (the default) or `open`.');
    const bornOpen = status !== 'planned';
    if (bornOpen) {
      if (goal.status !== 'current' && goal.status !== 'frozen') {
        throw new ApiError(409, 'conflict', `a stage opens only inside an open release — goal '${goal.title}' is ${goal.status}`);
      }
      if (ordinal !== null) {
        const label = (s) => `'${s.title}'` + (s.ordinal != null ? ` (stage ${s.ordinal})` : ' (lane)');
        const ordered = goal.stages.filter((s) => s.ordinal != null);
        const openOne = ordered.find((s) => s.status === 'open');
        if (openOne) throw new ApiError(409, 'conflict', `stage ${label(openOne)} is already open — one ordered stage at a time; pass it first (lanes may open beside it)`);
        const lower = ordered.find((s) => s.ordinal < ordinal && s.status !== 'passed');
        if (lower) throw new ApiError(409, 'conflict', `stage ${label(lower)} has not passed (${lower.status}) — a later stage opens only after every earlier one passed`);
      }
    }
    const stageId = 'st-' + Math.random().toString(16).slice(2, 10);
    const now = nowIso();
    const computed = [['members_done', 'Every member done'], ['questions_closed', 'No open questions'], ['last_landed_attested', 'Last landed change attested']];
    const stage = {
      stage_id: stageId, goal_id: goal.goal_id, title, body: null, ordinal, status: bornOpen ? 'open' : 'planned',
      created_at: now, updated_at: now, closed_at: null, close_note: null, openedAt: bornOpen ? now : null, passedAt: null,
      gates: computed.map(([kind, gateTitle]) => ({
        gateId: 'gg-' + Math.random().toString(16).slice(2, 10), kind, stageId, title: gateTitle, state: 'unknown',
        detail: 'not evaluated in the mock', tickedBy: null, tickedAt: null, note: null,
      })),
      review: { approved: false, by: null, at: null }, plans: { done: 0, total: 0, open: [] }, landed: 0, redAfterPass: false,
    };
    goal.stages.push(stage);
    return clone(stage);
  }

  // A new gate row on a release (or, with stageId, on
  // one of its stages): Contributor. kind defaults to manual.
  if ((m = p.match(/^\/api\/work\/goals\/([^/]+)\/gates$/)) && method === 'POST') {
    const goal = releaseGoals(d).find((g) => g.goal_id === m[1]);
    if (!goal) throw new ApiError(404, 'not_found', 'No such goal.');
    const kind = body?.kind ?? 'manual';
    const title = body?.title;
    if (typeof title !== 'string' || !title) throw new ApiError(400, 'bad_title', 'A gate needs a title.');
    if (!GATE_KINDS.includes(kind)) throw new ApiError(400, 'bad_request', `gate: unknown kind '${kind}'`);
    const stage = body?.stageId ? goal.stages.find((s) => s.stage_id === body.stageId) : null;
    if (body?.stageId && !stage) throw new ApiError(404, 'not_found', `gate: no stage with id \`${body.stageId}\``);
    if (!stage && kind === 'last_landed_attested') throw new ApiError(400, 'bad_request', 'gate: last_landed_attested is a stage gate — the release gates its tip (tip_attested_full/web)');
    if (stage && kind.startsWith('tip_attested')) throw new ApiError(400, 'bad_request', `gate: ${kind} is a release gate — a stage gates its own landed changes (last_landed_attested)`);
    const rows = stage ? stage.gates : goal.gates;
    if (kind !== 'manual' && rows.some((g) => g.kind === kind)) {
      throw new ApiError(409, 'conflict', `gate: this ${stage ? 'stage' : 'release'} already has its ${kind} row`);
    }
    const gate = {
      gateId: 'gg-' + Math.random().toString(16).slice(2, 10),
      kind,
      stageId: stage ? stage.stage_id : null,
      title,
      state: kind === 'manual' ? 'unticked' : 'unknown',
      detail: kind === 'manual' ? 'not ticked' : 'not evaluated in the mock',
      tickedBy: null,
      tickedAt: null,
      note: null,
    };
    rows.push(gate);
    return clone(gate);
  }

  // tick / untick a MANUAL gate (Maintainer); a
  // computed kind answers 409. `title` renames a
  // MANUAL gate (computed: 409); ticked and title may ride together.
  const findGate = (id) => {
    for (const goal of releaseGoals(d)) {
      for (const rows of [goal.gates, ...goal.stages.map((s) => s.gates)]) {
        const at = rows.findIndex((g) => g.gateId === id);
        if (at >= 0) return { rows, at, gate: rows[at] };
      }
    }
    return null;
  };
  if ((m = p.match(/^\/api\/work\/gates\/([^/]+)$/)) && method === 'PATCH') {
    const found = findGate(m[1]);
    if (!found) throw new ApiError(404, 'not_found', 'No such gate.');
    const { gate } = found;
    const has = (k) => body && Object.prototype.hasOwnProperty.call(body, k);
    if ((!has('ticked') && !has('title')) || (has('ticked') && typeof body.ticked !== 'boolean')) {
      throw new ApiError(400, 'bad_request', 'Pass ticked (true|false) and/or title, and optionally a note.');
    }
    if (has('title') && (typeof body.title !== 'string' || !body.title)) throw new ApiError(400, 'bad_title', 'title must be a non-empty string.');
    if (gate.kind !== 'manual') {
      const verb = has('title') ? 'renamed' : body.ticked ? 'ticked' : 'unticked';
      throw new ApiError(409, 'conflict', `gate: ${gate.kind} is computed on read — only a manual gate is ${verb}`);
    }
    if (has('title')) gate.title = body.title;
    if (has('ticked')) {
      gate.state = body.ticked ? 'ticked' : 'unticked';
      gate.tickedBy = body.ticked ? (d.me.slug ?? 'admin') : null;
      gate.tickedAt = body.ticked ? nowIso() : null;
      gate.detail = body.ticked ? `ticked by ${gate.tickedBy}` : 'not ticked';
    }
    if (typeof body.note === 'string') gate.note = body.note || null;
    return clone(gate);
  }

  // remove a MANUAL gate (Maintainer); a
  // computed kind answers 409.
  if ((m = p.match(/^\/api\/work\/gates\/([^/]+)$/)) && method === 'DELETE') {
    const found = findGate(m[1]);
    if (!found) throw new ApiError(404, 'not_found', 'No such gate.');
    if (found.gate.kind !== 'manual') {
      throw new ApiError(409, 'conflict', `gate: ${found.gate.kind} is computed on read — only a manual gate is removed`);
    }
    found.rows.splice(found.at, 1);
    const goal = releaseGoals(d).find((g) => g.gates === found.rows || g.stages.some((s) => s.gates === found.rows));
    return { gateId: found.gate.gateId, goalId: goal?.goal_id ?? null, stageId: found.gate.stageId ?? null, deleted: true };
  }

  // file a verdict on a goal, a stage or a task
  // (Maintainer). A stage approval is what lets that stage pass.
  if (method === 'POST' && p === '/api/work/reviews') {
    const kind = body?.subjectKind;
    const id = body?.subjectId;
    if (!['goal', 'stage', 'task'].includes(kind) || typeof id !== 'string' || !id || !['approve', 'request_changes'].includes(body?.verdict)) {
      throw new ApiError(400, 'bad_request', 'Pass subjectKind (goal|stage|task), subjectId and verdict (approve|request_changes), and optionally a note.');
    }
    const goals = releaseGoals(d);
    let owner = null;
    let stage = null;
    if (kind === 'goal') owner = goals.find((g) => g.goal_id === id) ?? null;
    if (kind === 'stage') {
      owner = goals.find((g) => g.stages.some((s) => s.stage_id === id)) ?? null;
      stage = owner?.stages.find((s) => s.stage_id === id) ?? null;
    }
    if (kind === 'task') {
      const task = d.workTasks.find((t) => t.task_id === id);
      const plan = task ? d.workPlans.find((x) => x.plan_id === task.plan_id) : null;
      owner = task ? (goals.find((g) => g.goal_id === (task.goal_id || plan?.goal_id)) ?? goals[0] ?? null) : null;
      if (!task) owner = null;
    }
    if (!owner) throw new ApiError(404, 'not_found', `review: no ${kind} with id \`${id}\``);
    const review = {
      reviewId: 'rv-' + Math.random().toString(16).slice(2, 10),
      subjectKind: kind,
      subjectId: id,
      reviewer: d.me.slug ?? 'admin',
      verdict: body.verdict,
      note: typeof body.note === 'string' && body.note ? body.note : null,
      createdAt: nowIso(),
    };
    // Newest verdict per reviewer per subject, newest first (the live read).
    owner.reviews = [review, ...owner.reviews.filter((r) => !(r.subjectKind === kind && r.subjectId === id && r.reviewer === review.reviewer))];
    if (stage) stage.review = body.verdict === 'approve' ? { approved: true, by: review.reviewer, at: review.createdAt } : { approved: false, by: null, at: null };
    return clone(review);
  }

  // The changes (the thin PR/CL record). The list is
  // changes.json (the live route's envelope: { changes, total, limit, offset }),
  // filtered and paged like the route; the detail is one changes__<id>.json
  // per change (task with its notes, attestation, build job, the session's
  // report, the task's reviews).
  if (method === 'GET' && p === '/api/changes') {
    const all = await loadJson('changes').catch(() => ({ changes: [] }));
    let rows = all.changes ?? [];
    // A workspace's own change rows (changes_by_workspace__<slug>.json — the graph-demo board fixture) join the
    // list only when that workspace is asked for, so the unscoped Changes page keeps its rows.
    const wsAsked = q.get('workspace');
    if (wsAsked) {
      const own = await loadJson(`changes_by_workspace__${wsAsked}`).catch(() => null);
      if (own?.changes) rows = [...rows, ...own.changes];
    }
    const goal = q.get('goal');
    if (goal) rows = rows.filter((c) => c.goal?.goalId === goal);
    const stage = q.get('stage');
    if (stage) rows = rows.filter((c) => c.stage?.stageId === stage);
    const plan = q.get('plan');
    if (plan) rows = rows.filter((c) => c.plan?.planId === plan);
    const status = q.get('status');
    if (status) {
      if (status !== 'gated' && status !== 'landed') throw new ApiError(400, 'bad_status', 'status is gated or landed.');
      rows = rows.filter((c) => c.status === status);
    }
    const ws = q.get('workspace');
    if (ws) rows = rows.filter((c) => c.workspace === ws);
    const limit = Math.min(200, Math.max(1, Number.parseInt(q.get('limit') ?? '50', 10) || 50));
    const offset = Math.max(0, Number.parseInt(q.get('offset') ?? '0', 10) || 0);
    return clone({ changes: rows.slice(offset, offset + limit), total: rows.length, limit, offset });
  }
  if ((m = p.match(/^\/api\/changes\/([^/]+)$/)) && method === 'GET') {
    const id = decodeURIComponent(m[1]);
    const detail = await loadJson(`changes__${id}`).catch(() => null);
    if (detail) return clone(detail);
    // A listed change with no purpose-built detail fixture: the list row, with the detail keys empty.
    const all = await loadJson('changes').catch(() => ({ changes: [] }));
    const row = (all.changes ?? []).find((c) => c.changeId === id);
    if (!row) throw new ApiError(404, 'not_found', 'No such change.');
    return clone({ ...row, buildJob: null, sessionReport: null, reviews: [] });
  }


  // questions across plans ("everything awaiting ruling").
  // plan=none means loose-to-the-team, the tasks route's precedent.
  if (method === 'GET' && p === '/api/work/questions') {
    let rows = d.workQuestions;
    const ws = q.get('workspace');
    if (ws) rows = rows.filter((qq) => qq.workspace_id === ws);
    const plan = q.get('plan');
    if (plan === 'none') rows = rows.filter((qq) => qq.plan_id === null);
    else if (plan) rows = rows.filter((qq) => qq.plan_id === plan);
    const status = q.get('status');
    if (status) rows = rows.filter((qq) => qq.status === status);
    return clone(rows);
  }

  // A person poses a question. The row and
  // the refusals are the bodies captured from the real route (mock/work_questions_ask__created.json and
  // __errors.json; nothing here is hand-written): an empty title, an unknown plan, more than 6
  // attachments and an item by `path` are refused with the captured status, code and message, in the
  // real route's order (and neither a plan nor a workspace, so the mock never lists a row that lands
  // nowhere). Otherwise the captured `created` row comes back with the request's title, body, options,
  // priority, plan and workspace written in, a fresh question_id, one attachment row per accepted image (kept, so
  // its url serves it in mock mode) and a droppedAttachments item (and the visible line on the body) for every
  // `data` over 7 MB of base64; the row joins d.workQuestions, so the list shows it. The role gates, the
  // workspace gate and the tier rule are the server's and are not simulated: the mock always answers tier 2.
  if (method === 'POST' && p === '/api/work/questions') {
    const captured = await loadJson('work_questions_ask__errors');
    const refuse = (name) => {
      const { status, body: refusal } = captured[name];
      throw new ApiError(status, refusal.error.code, refusal.error.message);
    };
    if (typeof body?.title !== 'string' || !body.title.trim()) refuse('E5');
    const planId = typeof body.plan === 'string' && body.plan ? body.plan : null;
    if (!planId && !(typeof body.workspace === 'string' && body.workspace)) refuse('E11');
    const plan = planId ? d.workPlans.find((x) => x.plan_id === planId) : null;
    if (planId && !plan) refuse('E12');
    const items = body.attachments ?? [];
    if (!Array.isArray(items) || items.length > 6) refuse('E17');
    if (items.some((it) => it && typeof it === 'object' && 'path' in it)) refuse('E19');

    const row = clone(await loadJson('work_questions_ask__created'));
    const questionId = Array.from({ length: 32 }, () => Math.floor(Math.random() * 16).toString(16)).join('');
    const kept = [];
    const dropped = [];
    for (const it of items) {
      const data = typeof it?.data === 'string' ? it.data : '';
      if (data.length > 7 * 1024 * 1024) dropped.push({ name: it.name ?? '', mediaType: it.mediaType ?? '', reason: 'too large' });
      else kept.push({ name: it.name ?? '', mediaType: it.mediaType ?? '', data });
    }
    const now = nowIso().replace(/\.\d+Z$/, 'Z');
    const text = [typeof body.body === 'string' ? body.body : '',
      ...dropped.map((x) => `[attachment not delivered: ${x.name || x.mediaType} (${x.reason})]`)].filter(Boolean).join('\n');
    Object.assign(row, {
      question_id: questionId,
      plan_id: planId,
      workspace_id: plan ? plan.workspace_id : body.workspace,
      title: body.title,
      body: text || null,
      options: (Array.isArray(body.options) ? body.options : [])
        .map((o) => ({ label: o.label, body: typeof o.body === 'string' ? o.body : '', recommended: o.recommended === true })),
      priority: Number.isInteger(body.priority) ? body.priority : 1,
      ordinal: plan
        ? d.workQuestions.filter((x) => x.plan_id === planId).reduce((max, x) => Math.max(max, x.ordinal ?? -1), -1) + 1
        : null,
      created_at: now,
      updated_at: now,
      attachments: kept.map((x, n) => {
        const url = `/api/work/questions/${questionId}/attachments/${n}`;
        mockKeepAttachment(url, x.mediaType, x.data);
        const pad = x.data.endsWith('==') ? 2 : x.data.endsWith('=') ? 1 : 0;
        return { n, name: x.name, mediaType: x.mediaType, bytes: Math.max(0, Math.floor((x.data.length * 3) / 4) - pad), url };
      }),
    });
    delete row.droppedAttachments; // the list row does not carry it; the answer does
    d.workQuestions.push(row);
    return { ...clone(row), droppedAttachments: dropped };
  }

  // Propose: any signed-in user, not admin-gated (the real
  // route's require_contributor floor) — refused once the question has
  // left 'open'. Returns the new proposal row, echoed the same way the
  // question PATCH echoes its own row.
  if ((m = p.match(/^\/api\/work\/questions\/([^/]+)\/proposals$/)) && method === 'POST') {
    const qq = d.workQuestions.find((x) => x.question_id === m[1]);
    if (!qq) throw new ApiError(404, 'not_found', 'No such question.');
    const proposalBody = typeof body?.body === 'string' ? body.body.trim() : '';
    if (!proposalBody) throw new ApiError(400, 'bad_request', 'A proposal needs body text.');
    if (qq.status !== 'open') {
      throw new ApiError(400, 'bad_request', `This question is already ${qq.status} — proposals are only accepted on open questions.`);
    }
    const proposalId = 'prop-' + Math.random().toString(16).slice(2);
    const images = mockQuestionImages(body?.attachments, `/api/work/questions/${qq.question_id}/proposals/${proposalId}/attachments/`);
    const proposal = {
      proposal_id: proposalId,
      question_id: qq.question_id,
      body: [proposalBody, ...mockDroppedLines(images.dropped)].join('\n'),
      proposed_by: d.me.slug ?? 'admin',
      created_at: nowIso(),
      attachments: images.rows,
    };
    qq.proposals = [...(qq.proposals ?? []), proposal];
    return { ...clone(proposal), droppedAttachments: images.dropped };
  }

  // The ruling from the browser (the dashboard's first genuinely
  // two-way surface). Answer with text and/or a chosen option index and/or
  // chosen_proposal_id, or withdraw with a note. The real route is
  // admin-gated (chosen_proposal_id: Contributor via require_contributor
  // for the propose route above; the ruling PATCH itself stays admin-only)
  // and auto-writes the decision memory (with supersession on re-answer) —
  // the mock only mutates the row and stamps the caller.
  if ((m = p.match(/^\/api\/work\/questions\/([^/]+)$/)) && method === 'PATCH') {
    const qq = d.workQuestions.find((x) => x.question_id === m[1]);
    if (!qq) throw new ApiError(404, 'not_found', 'No such question.');
    let ruledDropped = []; // What the ruling's images lost, listed in the answer
    if (body?.status === 'withdrawn') {
      if (!body.note) throw new ApiError(400, 'withdraw_needs_note', 'Withdrawing a question requires a note.');
      qq.status = 'withdrawn';
      qq.answer = body.note;
      qq.accepted_proposal_id = null;
      qq.answered_by = d.me.slug ?? 'admin';
      qq.answered_at = nowIso();
    } else {
      const hasAnswer = typeof body?.answer === 'string' && body.answer.length > 0;
      const hasChoice = Number.isInteger(body?.chosen_option);
      const chosenProposal = typeof body?.chosen_proposal_id === 'string'
        ? (qq.proposals ?? []).find((p) => p.proposal_id === body.chosen_proposal_id)
        : null;
      if (body?.chosen_proposal_id && !chosenProposal) {
        throw new ApiError(400, 'bad_proposal', `No proposal "${body.chosen_proposal_id}" on this question.`);
      }
      if (!hasAnswer && !hasChoice && !chosenProposal) {
        throw new ApiError(400, 'answer_needs_substance',
          'Pass answer text and/or chosen_option and/or chosen_proposal_id (or status "withdrawn" with a note).');
      }
      if (hasChoice && (body.chosen_option < 0 || body.chosen_option >= (qq.options ?? []).length)) {
        throw new ApiError(400, 'bad_option', `chosen_option ${body.chosen_option} is out of range.`);
      }
      // The ruling's pictures. A re-answer KEEPS every one not named in remove_attachments (their `n`); a number that is
      // not on the ruling refuses the whole call; new ones take the next numbers.
      const had = Array.isArray(qq.answer_attachments) ? qq.answer_attachments : [];
      const remove = body?.remove_attachments ?? [];
      if (!Array.isArray(remove) || remove.some((n) => !Number.isInteger(n))) {
        throw new ApiError(400, 'bad_request', '`remove_attachments` must be an array of image numbers (the `n` of answer_attachments on the ruling).');
      }
      const stray = remove.find((n) => !had.some((a) => a.n === n));
      if (stray !== undefined) throw new ApiError(400, 'bad_request', `remove_attachments names image ${stray}, which is not on the ruling.`);
      const nextN = had.reduce((max, a) => Math.max(max, a.n + 1), 0);
      const added = mockQuestionImages(body?.attachments, `/api/work/questions/${qq.question_id}/answer/attachments/`, nextN);
      ruledDropped = added.dropped;
      qq.answer_attachments = [...had.filter((a) => !remove.includes(a.n)), ...added.rows];
      qq.status = 'answered';
      // Accept-as-is: no answer text given, so the accepted proposal's own
      // body becomes the ruling verbatim — the real route's rule_question
      // fallback, mirrored here.
      qq.answer = [hasAnswer ? body.answer : (chosenProposal ? chosenProposal.body : null), ...mockDroppedLines(ruledDropped)].filter(Boolean).join('\n') || null;
      qq.chosen_option = hasChoice ? body.chosen_option : null;
      qq.accepted_proposal_id = chosenProposal ? chosenProposal.proposal_id : null;
      qq.answered_by = d.me.slug ?? 'admin';
      qq.answered_at = nowIso();
    }
    qq.updated_at = nowIso();
    return { ...clone(qq), droppedAttachments: ruledDropped }; // the ruling's answer lists the images it dropped
  }

  if (method === 'GET' && p === '/api/work/tasks') {
    let rows = d.workTasks;
    const ws = q.get('workspace');
    if (ws) rows = rows.filter((t) => t.workspace_id === ws);
    const plan = q.get('plan');
    if (plan === 'none') rows = rows.filter((t) => t.plan_id === null);
    else if (plan) rows = rows.filter((t) => t.plan_id === plan);
    const status = q.get('status');
    if (status) rows = rows.filter((t) => t.status === status);
    // "Everything touching X": target=<target_kind>:<target_id>, matched
    // against the task's work_link rows. (The kind prefix is this mock's
    // proposal: the param's format is left open.)
    const target = q.get('target');
    if (target) {
      const i = target.indexOf(':');
      const kind = i === -1 ? 'file' : target.slice(0, i);
      const id = i === -1 ? target : target.slice(i + 1);
      rows = rows.filter((t) => (t.links ?? []).some((l) => l.target_kind === kind && l.target_id === id));
    }
    const planById = new Map(d.workPlans.map((x) => [x.plan_id, x]));
    return clone(rows).map((t) => withResolvedStage(withResolvedGoal(t, planById), planById));
  }

  // The one browser mutation: status transition +
  // close_note. Enforces the same blocked-requires-edge rule WorkStore
  // does — `blocked` needs a blocks edge on either end, or a note.
  // The plan-status half of the mock, shared by the plan PATCH
  // (a Maintainer's Close/Reopen) and the task PATCH's auto-close. Every status change leaves
  // the same edit-history row the store writes (field 'status', the old value); the auto-close
  // adds its plan note too.
  const planOpenQuestions = (planId) => d.workQuestions.filter((qq) => qq.plan_id === planId && qq.status === 'open');
  const setMockPlanStatus = (plan, next, note = null) => {
    plan.edit_history = plan.edit_history ?? [];
    plan.edit_history.push({ field: 'status', old_value: plan.status, new_value: next, reason: null, edited_by: null, edited_at: nowIso() });
    if (note) {
      plan.notes = [...(plan.notes ?? []), { note, edited_by: null, edited_at: nowIso() }];
    }
    plan.status = next;
    plan.updated_at = nowIso();
  };

  if ((m = p.match(/^\/api\/work\/tasks\/([^/]+)$/)) && method === 'PATCH') {
    const t = d.workTasks.find((x) => x.task_id === m[1]);
    if (!t) throw new ApiError(404, 'not_found', 'No such task.');
    const TASK_STATUSES = ['pending', 'in_progress', 'blocked', 'done', 'cancelled', 'deferred'];
    if (body?.status != null) {
      if (!TASK_STATUSES.includes(body.status)) {
        throw new ApiError(400, 'bad_status', `status must be one of: ${TASK_STATUSES.join(', ')}.`);
      }
      if (body.status === 'blocked') {
        const hasEdge = (t.links ?? []).some((l) => l.relation === 'blocks' && l.target_kind === 'task')
          || d.workTasks.some((o) => (o.links ?? []).some((l) =>
               l.relation === 'blocks' && l.target_kind === 'task' && l.target_id === t.task_id));
        if (!hasEdge && !body.close_note && !(scope.device && body.note)) {
          throw new ApiError(400, 'blocked_needs_edge',
            'blocked requires a blocks link or a note saying what blocks it.');
        }
      }
      // Mirrors WorkStore -- only an open task is parked, and it needs the reason note.
      if (body.status === 'deferred' && t.status !== 'deferred') {
        if (!['pending', 'in_progress', 'blocked'].includes(t.status)) {
          throw new ApiError(400, 'bad_request', `only an open task can be 'deferred' -- this one is '${t.status}'; re-open it first`);
        }
        if (!body.close_note) throw new ApiError(400, 'bad_request', "a task can only be 'deferred' WITH a reason: add a `note` saying why it is parked and what un-parks it");
      }
      t.status = body.status;
      t.closed_at = body.status === 'done' || body.status === 'cancelled' ? nowIso() : null;
    }
    if (body && 'close_note' in body) t.close_note = body.close_note ?? null;
    // goal_id (string | null — a loose task's only path into a release) and stage_id
    // (string | null), the stage validated against the task's resolved goal; both in one body = bind into that goal's stage.
    if (body && ('goal_id' in body || 'stage_id' in body)) {
      const nextGoalId = 'goal_id' in body ? body.goal_id : t.goal_id;
      if (nextGoalId != null && !d.workGoals.some((g) => g.goal_id === nextGoalId)) throw new ApiError(400, 'bad_goal', 'No such goal.');
      const planOf = t.plan_id ? d.workPlans.find((x) => x.plan_id === t.plan_id) : null;
      const resolvedGoalId = nextGoalId ?? planOf?.goal_id ?? null;
      let nextStageId = 'stage_id' in body ? body.stage_id : t.stage_id;
      if ('goal_id' in body && !('stage_id' in body) && nextGoalId !== t.goal_id) nextStageId = null; // a stage never follows a task across goals
      if (nextStageId != null) {
        const goal = resolvedGoalId ? d.workGoals.find((g) => g.goal_id === resolvedGoalId) : null;
        const stage = d.workGoals.flatMap((g) => g.stages ?? []).find((s) => s.stage_id === nextStageId);
        if (!stage) throw new ApiError(400, 'bad_stage', 'No such stage.');
        if (!goal || !(goal.stages ?? []).some((s) => s.stage_id === nextStageId)) {
          throw new ApiError(400, 'bad_stage', `stage belongs to goal ${stage.goal_id}${resolvedGoalId ? `, not ${resolvedGoalId}` : ' (this task is in no goal)'}`);
        }
      }
      if ('goal_id' in body) t.goal_id = nextGoalId;
      t.stage_id = nextStageId;
    }
    // plan_id mirrors the real route -- "" / null detaches the task into a standalone
    // one (ordinal cleared), a plan id reassigns it (must exist, ordinal appended after the target plan's last). Status,
    // priority, links, notes and the task's own goal/stage override ride along. The old plan id lands in the edit trail
    // (field plan_id, old_value), and the close_note of the same call as a note row, as the store writes them.
    const oldPlanId = t.plan_id ?? null;
    if (body && 'plan_id' in body) {
      const nextPlanId = body.plan_id || null;
      if (nextPlanId && !d.workPlans.some((x) => x.plan_id === nextPlanId)) {
        throw new ApiError(400, 'bad_request', `plan_id: no plan with id \`${nextPlanId}\``);
      }
      t.edit_history = [...(t.edit_history ?? []),
        { field: 'plan_id', old_value: oldPlanId ?? '', edited_by: null, edited_at: nowIso() }];
      if (typeof body.close_note === 'string' && body.close_note) {
        t.edit_history.push({ field: 'note', kind: 'note', old_value: '', preview: body.close_note.slice(0, 80), edited_by: null, edited_at: nowIso() });
      }
      t.plan_id = nextPlanId;
      t.ordinal = nextPlanId
        ? Math.max(-1, ...d.workTasks.filter((x) => x !== t && x.plan_id === nextPlanId).map((x) => x.ordinal ?? -1)) + 1
        : null;
    }
    // The phone's spelling of the note (a device body is status + note); empty says nothing.
    if (scope.device && typeof body?.note === 'string' && body.note) t.close_note = body.note;
    // The priority chip edits from where you
    // look. Same 0-3 enum as everywhere.
    if (Number.isInteger(body?.priority)) {
      if (body.priority < 0 || body.priority > 3) throw new ApiError(400, 'bad_priority', 'priority is 0-3.');
      t.priority = body.priority;
    }
    t.updated_at = nowIso();
    if (oldPlanId !== (t.plan_id ?? null) && oldPlanId) {
      // the plan the task just left: its counts follow the move (the counts of the plan it joins are recomputed below)
      const left = d.workPlans.find((x) => x.plan_id === oldPlanId);
      if (left?.task_counts) {
        const mineLeft = d.workTasks.filter((x) => x.plan_id === oldPlanId);
        left.task_counts.total = mineLeft.length;
        left.task_counts.done = mineLeft.filter((x) => x.status === 'done').length;
        left.task_counts.cancelled = mineLeft.filter((x) => x.status === 'cancelled').length;
        left.task_counts.deferred = mineLeft.filter((x) => x.status === 'deferred').length;
        left.updated_at = t.updated_at;
      }
    }
    const plan = d.workPlans.find((x) => x.plan_id === t.plan_id);
    if (plan?.task_counts) {
      if (oldPlanId !== (t.plan_id ?? null)) plan.task_counts.total = d.workTasks.filter((x) => x.plan_id === t.plan_id).length;
      plan.task_counts.done = d.workTasks.filter((x) => x.plan_id === t.plan_id && x.status === 'done').length;
      // Cancelled is tracked alongside done, never folded
      // into it — a cancelled task is a resolved outcome, not progress.
      plan.task_counts.cancelled = d.workTasks.filter((x) => x.plan_id === t.plan_id && x.status === 'cancelled').length;
      plan.task_counts.deferred = d.workTasks.filter((x) => x.plan_id === t.plan_id && x.status === 'deferred').length;
      plan.updated_at = t.updated_at;
      // Mirrors WorkStore's auto-close: closing the last open
      // task of an ACTIVE plan with no open question sets it done, with the status history
      // row and the "auto-closed" note. Reopening a task never reopens the plan.
      const mine = d.workTasks.filter((x) => x.plan_id === t.plan_id);
      if (plan.status === 'active' && (body?.status === 'done' || body?.status === 'cancelled' || body?.status === 'deferred')
          && !mine.some((x) => ['pending', 'in_progress', 'blocked'].includes(x.status))
          && !planOpenQuestions(plan.plan_id).length) {
        setMockPlanStatus(plan, 'done', 'auto-closed: last task closed');
      }
    }
    // The task row the real route answers carries its resolved goal and stage, as the list and the plan detail do.
    const planById = new Map(d.workPlans.map((x) => [x.plan_id, x]));
    return clone(withResolvedStage(withResolvedGoal(t, planById), planById));
  }

  // The plan-side knobs the tool already
  // has: importance (0-3), goal binding (goal_id string binds, null
  // unbinds) and status (the store's one rule kept: `done`
  // is refused while a question is open; `superseded` needs its pointer).
  if ((m = p.match(/^\/api\/work\/plans\/([^/]+)$/)) && method === 'PATCH') {
    const plan = d.workPlans.find((x) => x.plan_id === m[1]);
    if (!plan) throw new ApiError(404, 'not_found', 'No such plan.');
    if (body?.status != null) {
      if (!['draft', 'active', 'done', 'superseded', 'abandoned'].includes(body.status)) {
        throw new ApiError(400, 'bad_status', 'status must be one of: draft, active, done, superseded, abandoned.');
      }
      if (body.status === 'superseded' && !body.superseded_by) {
        throw new ApiError(400, 'bad_status', "status 'superseded' requires superseded_by naming the successor plan.");
      }
      const blockers = body.status === 'done' ? planOpenQuestions(plan.plan_id) : [];
      if (blockers.length) {
        throw new ApiError(400, 'bad_status',
          `a plan doesn't close with open questions — answer or withdraw them first: ${blockers.map((q) => q.title).join('; ')}`);
      }
      if (body.superseded_by) plan.superseded_by = body.superseded_by;
      setMockPlanStatus(plan, body.status);
    }
    if (Number.isInteger(body?.importance)) {
      if (body.importance < 0 || body.importance > 3) throw new ApiError(400, 'bad_importance', 'importance is 0-3.');
      plan.importance = body.importance;
    }
    // {goal_id, stage_id} in one body binds a plan into a stage of the NEW goal — the stage is
    // validated before anything is stored, so a refusal changes nothing (the store's update_plan is one transaction).
    if (body && 'goal_id' in body && 'stage_id' in body && body.stage_id !== null) {
      const next = body.goal_id ? d.workGoals.find((g) => g.goal_id === body.goal_id) : null;
      if (body.goal_id && !next) throw new ApiError(400, 'bad_goal', 'No such goal.');
      if (!next?.stages?.some((s) => s.stage_id === body.stage_id)) throw new ApiError(400, 'bad_stage', 'No such stage in this plan\'s goal.');
    }
    if (body && 'goal_id' in body) {
      if (body.goal_id !== null && !d.workGoals.some((g) => g.goal_id === body.goal_id)) {
        throw new ApiError(400, 'bad_goal', 'No such goal.');
      }
      // A frozen release takes no new member (the store's refusal, a 409).
      if (body.goal_id !== null && body.goal_id !== plan.goal_id && d.workGoals.find((g) => g.goal_id === body.goal_id)?.status === 'frozen') {
        throw new ApiError(409, 'conflict', 'release is frozen — bind to the next release');
      }
      // goalDetail.js's own "Dropped from this goal" card
      // reads this back off the plan's own edit_history — a real recorded
      // change, not a silent disappearance. Only when the value actually
      // moves (not e.g. a re-save of the same goal_id).
      if (body.goal_id !== plan.goal_id) {
        plan.edit_history = plan.edit_history ?? [];
        plan.edit_history.push({
          field: 'goal_id',
          old_value: plan.goal_id,
          new_value: body.goal_id,
          reason: body.goal_reason || null,
          edited_by: null,
          edited_at: nowIso(),
        });
      }
      plan.goal_id = body.goal_id;
    }
    // stage_id, same null-unbinds convention — validated
    // against the SAME goal this plan resolves to (mirrors WorkStore's
    // validate_stage_in_goal).
    if (body && 'stage_id' in body) {
      const goalId = 'goal_id' in body ? body.goal_id : plan.goal_id;
      const goal = goalId ? d.workGoals.find((g) => g.goal_id === goalId) : null;
      if (body.stage_id !== null) {
        const stage = goal?.stages?.find((s) => s.stage_id === body.stage_id);
        if (!stage) throw new ApiError(400, 'bad_stage', 'No such stage in this plan\'s goal.');
      }
      plan.stage_id = body.stage_id;
    }
    // `organisation` names one of the plan's workspace's charts; "" clears it back to inheriting (work update).
    if (body && typeof body.organisation === 'string') {
      const store = (d.orgChartsByWs[plan.workspace_id] ??= await loadJson(`org_charts__${plan.workspace_id}`).catch(() => ({ charts: [] })));
      if (body.organisation !== '' && !store.charts.some((c) => c.name === body.organisation)) {
        throw new ApiError(400, 'bad_organisation', `No org chart named ${body.organisation} in this workspace.`);
      }
      plan.organisation = body.organisation;
    }
    plan.updated_at = nowIso();
    return clone(plan);
  }

  // The generated Status Ledger successor (dashboard page
  // + optional generated vault file, both consuming this one aggregation).
  if (method === 'GET' && p === '/api/work/ledger') {
    if (!d.workLedger) throw new ApiError(404, 'not_found', 'mock/work_ledger.json not found');
    // The fixture is the tooling workspace's ledger; another workspace's is empty.
    const ws = q.get('workspace');
    if (ws && d.workLedger.workspace_id && ws !== d.workLedger.workspace_id) {
      return { generated_at: d.workLedger.generated_at, workspace_id: ws, plans: [], punch_list: [], todos: [], recently_closed: [], open_loose_questions: [] };
    }
    return clone(d.workLedger);
  }

  // ---- Inbox routes —
  // mirrors ApiRoutes.cpp's GET /api/inbox, PATCH /api/inbox/:thread,
  // and its two small routes, GET /api/inbox/:thread/
  // messages + POST /api/inbox/:thread/read (see their comments
  // in ApiRoutes.cpp, right after PATCH /api/inbox/:thread, for why those
  // two exist). One shared
  // fixture — see db.inboxThreads/db.inboxMessagesByThread's own comment in
  // mockDb() above for why this isn't per-workspace/per-user like most of
  // this file's other lazy fixtures.

  async function loadBaseInboxThreads() {
    if (d.inboxThreads == null) {
      d.inboxThreads = await loadJson('inbox').catch(() => []);
    }
    return d.inboxThreads;
  }
  async function loadDemoInboxThreads() {
    if (d.inboxDemoThreads == null) {
      d.inboxDemoThreads = [...(await loadJson('inbox__board-demo').catch(() => [])), ...(d.needsYouThreads ?? [])];
    }
    return d.inboxDemoThreads;
  }
  // Every thread the mock can resolve BY ID (messages / read / PATCH / reply)
  // — the board-demo threads included, for any caller that knows the id. Same
  // thread objects as the two lists above, so a mutation sticks in both.
  async function loadInboxThreads() {
    return [...(await loadBaseInboxThreads()), ...(await loadDemoInboxThreads())];
  }
  async function loadInboxMessages(threadId) {
    if (!d.inboxMessagesByThread[threadId]) {
      d.inboxMessagesByThread[threadId] = await loadJson(`inbox_messages__${threadId}`).catch(() => []);
    }
    return d.inboxMessagesByThread[threadId];
  }
  // Mirrors ApiRoutes.cpp's GET /api/inbox/:thread/participants:
  // rows { principalId, slug, addedBy: origin|reply|mention|backfill, addedAt, addedByPrincipalId|null }
  // in the order they were added. A thread with no fixture has just the caller (origin). The mock
  // principals carry no id of their own, so principalId is the 1-based position in d.principals.
  async function loadInboxParticipants(threadId) {
    if (!d.inboxParticipantsByThread[threadId]) {
      const me = inboxMe();
      d.inboxParticipantsByThread[threadId] = await loadJson(`inbox_participants__${threadId}`).catch(() => [
        { principalId: principalIdOf(me), slug: me, addedBy: 'origin', addedAt: nowIso(), addedByPrincipalId: null },
      ]);
    }
    return d.inboxParticipantsByThread[threadId];
  }
  // (function declarations: the thread reply route above this block reaches them before the block runs)
  function inboxMe() { return d.principals.find((pr) => pr.isAdmin)?.slug ?? 'dev-user'; }
  function principalIdOf(slug) { return d.principals.findIndex((pr) => pr.slug === slug) + 1; }
  // Kept in sync with the messages array (below) rather than trusted as an
  // independent fixture field — same "derive, don't let two numbers drift"
  // discipline computeGoalContributions's own header comment documents.
  function recomputeUnread(thread, messages) {
    thread.unreadCount = messages.filter((m) => m.direction === 'agent_to_user' && !m.readAt).length;
    const last = messages[messages.length - 1];
    if (last) {
      thread.lastMessageText = last.text;
      thread.lastMessageDirection = last.direction;
      thread.lastActivityAt = last.createdAt;
    }
  }

  if (method === 'GET' && p === '/api/inbox') {
    if (!q.get('user')) throw new ApiError(400, 'bad_request', '`user` is required.');
    // The board-demo workspace's two
    // open unread threads (th_bd1, th_bd2, inbox__board-demo.json) are LISTED
    // only to a desktop request (the admin principal token — the board's
    // attention panel at ?focus=board-demo). A paired-device token (the phone,
    // web/m/**) is the one thing the mobile app cannot fake from its side, and
    // its Inbox must keep listing just inbox.json's own fixture threads, so a
    // device request never gets the demo list. (Keying on "board-demo is the
    // loaded workspace" was rejected: GET /api/agent-sessions/:id lazily
    // loads EVERY workspace, and the board's inbox poll races its list fetch.)
    const threads = scope.device
      ? await loadBaseInboxThreads()
      : [...(await loadBaseInboxThreads()), ...(await loadDemoInboxThreads())];
    // Open-first, newest-activity-first within each group — mirrors the real list's
    // own ORDER BY (list_threads_for_workspaces, MessageThreadStore.cpp).
    const sorted = [...threads].sort((a, b) => {
      if (a.state !== b.state) return a.state === 'open' ? -1 : 1;
      return (b.lastActivityAt ?? '').localeCompare(a.lastActivityAt ?? '');
    });
    // The additive `channels` array (ApiRoutes.cpp): every non-archived
    // channel of the target's workspaces; counts only on the ones joined.
    const fx = await loadChannelsFx();
    const channels = fx.rows.filter((r) => !r.archivedAt).map((r) => {
      const c = channelCounts(fx, r, q.get('user'));
      const rowPosts = fx.posts[r.channelId] ?? [];
      const last = [...rowPosts].reverse().find((x) => !x.deleted);
      return {
        channelId: r.channelId, name: r.name, workspaceSlug: r.workspaceSlug, joined: Boolean(c),
        unread: c?.unread ?? 0, mentionUnread: c?.mentionUnread ?? 0,
        lastActivityAt: rowPosts.length ? rowPosts[rowPosts.length - 1].createdAt : r.createdAt,
        preview: last ? last.text.split('\n')[0].slice(0, 140) : '',
      };
    });
    return { threads: clone(sorted).map((t) => ({ iteration: null, lineageHeadSessionId: null, lineageId: null, ...t })), channels };
  }

  if ((m = p.match(/^\/api\/inbox\/([^/]+)\/messages$/)) && method === 'GET') {
    const threads = await loadInboxThreads();
    const thread = threads.find((t) => t.threadId === m[1]);
    if (!thread) throw new ApiError(404, 'not_found', 'No such thread.');
    const messages = await loadInboxMessages(thread.threadId);
    return clone({
      threadId: thread.threadId,
      workspaceId: thread.workspaceId,
      originSessionId: thread.originSessionId,
      originTaskId: thread.originTaskId ?? null,
      state: thread.state,
      // The same sender identity the list row carries.
      senderDeleted: thread.senderDeleted ?? false,
      senderRole: thread.senderRole ?? null,
      senderTitle: thread.senderTitle ?? null,
      senderStatus: thread.senderStatus ?? null,
      origin: thread.origin ?? null,
      depth: thread.depth ?? 0,
      parentChain: thread.parentChain ?? [],
      iteration: thread.iteration ?? null,
      lineageHeadSessionId: thread.lineageHeadSessionId ?? null,
      lineageId: thread.lineageId ?? null,
      messages,
    });
  }

  if ((m = p.match(/^\/api\/inbox\/([^/]+)\/participants$/)) && method === 'GET') {
    const threads = await loadInboxThreads();
    const thread = threads.find((t) => t.threadId === m[1]);
    if (!thread) throw new ApiError(404, 'not_found', 'No such thread.');
    return clone({ threadId: thread.threadId, participants: await loadInboxParticipants(thread.threadId) });
  }

  if ((m = p.match(/^\/api\/inbox\/([^/]+)\/read$/)) && method === 'POST') {
    const threads = await loadInboxThreads();
    const thread = threads.find((t) => t.threadId === m[1]);
    if (!thread) throw new ApiError(404, 'not_found', 'No such thread.');
    const messages = await loadInboxMessages(thread.threadId);
    const now = nowIso();
    let markedRead = 0;
    for (const msg of messages) {
      if (msg.direction === 'agent_to_user' && !msg.readAt) { msg.readAt = now; markedRead++; }
    }
    recomputeUnread(thread, messages);
    return { threadId: thread.threadId, markedRead };
  }

  if ((m = p.match(/^\/api\/inbox\/([^/]+)$/)) && method === 'PATCH') {
    const threads = await loadInboxThreads();
    const thread = threads.find((t) => t.threadId === m[1]);
    if (!thread) throw new ApiError(404, 'not_found', 'No such thread.');
    const state = body?.state;
    if (state !== 'open' && state !== 'resolved') throw new ApiError(400, 'bad_request', '`state` must be "open" or "resolved".');
    thread.state = state;
    // Same shape as the real route's own response (ApiRoutes.cpp) —
    // {threadId, state}, not the whole row.
    return { threadId: thread.threadId, state: thread.state };
  }

  // ---- /api/channels* (ApiRoutes.cpp). The mock keeps the
  // caller's read cursor in the row (`lastReadPostId`, `joined`); unread / mentionUnread are
  // derived from it, never stored (the recomputeUnread discipline above).
  async function loadChannelsFx() {
    if (d.channelsFx == null) {
      const fx = await loadJson('channels').catch(() => ({ channels: [], posts: {} }));
      d.channelsFx = { rows: fx.channels, posts: fx.posts, nextPostId: 1000, nextChannel: 1 };
    }
    return d.channelsFx;
  }
  const channelMe = () => d.principals.find((pr) => pr.isAdmin)?.slug ?? 'dev-user';
  // null for a channel the target has not joined (no counts), else { unread, mentionUnread }.
  function channelCounts(fx, row, user) {
    if (!row.joined) return null;
    const me = user || channelMe();
    const after = (fx.posts[row.channelId] ?? []).filter((x) => x.postId > (row.lastReadPostId ?? 0) && !x.deleted);
    return {
      unread: after.filter((x) => x.author !== me).length,
      mentionUnread: after.filter((x) => (x.mentions ?? []).some((mm) => mm.slug === me)).length,
    };
  }
  const channelJson = (fx, row, user) => {
    const c = channelCounts(fx, row, user);
    return {
      channelId: row.channelId, workspaceId: row.workspaceId, workspaceSlug: row.workspaceSlug, name: row.name,
      topic: row.topic ?? null, createdBy: row.createdBy ?? null, createdAt: row.createdAt, archivedAt: row.archivedAt ?? null,
      joined: Boolean(c), unread: c?.unread ?? 0, mentionUnread: c?.mentionUnread ?? 0,
    };
  };
  const findChannelRow = async (id) => {
    const fx = await loadChannelsFx();
    const row = fx.rows.find((r) => r.channelId === id);
    if (!row) throw new ApiError(404, 'not_found', 'No such channel.');
    return { fx, row };
  };

  if (method === 'GET' && p === '/api/channels') {
    const fx = await loadChannelsFx();
    const user = q.get('user');
    const wantArchived = q.get('archived') === '1' || q.get('archived') === 'true';
    let rows = fx.rows.filter((r) => wantArchived || !r.archivedAt);
    if (q.get('workspace')) rows = rows.filter((r) => r.workspaceSlug === q.get('workspace'));
    return { channels: rows.map((r) => channelJson(fx, r, user)) };
  }

  if (method === 'POST' && p === '/api/channels') {
    const fx = await loadChannelsFx();
    const name = body?.name ?? '';
    if (!body?.workspace) throw new ApiError(400, 'bad_request', '`workspace` (a workspace slug) is required.');
    if (!/^[a-z0-9][a-z0-9-]{0,63}$/.test(name)) {
      throw new ApiError(400, 'bad_request', "`name` must be lowercase letters, digits and '-', starting with a letter or digit, at most 64 characters.");
    }
    const ws = d.workspaces.find((w) => w.slug === body.workspace);
    if (!ws) throw new ApiError(404, 'not_found', 'No such workspace.');
    if (fx.rows.some((r) => r.workspaceSlug === ws.slug && r.name === name)) {
      throw new ApiError(409, 'name_taken', `This workspace already has a channel named "${name}".`);
    }
    const row = {
      channelId: 'chn_' + String(fx.nextChannel++).padStart(32, '0'), workspaceId: ws.workspaceId ?? 0, workspaceSlug: ws.slug,
      name, topic: body.topic ?? null, createdBy: channelMe(), createdAt: nowIso(), archivedAt: null, joined: true, lastReadPostId: 0,
    };
    fx.rows.push(row);
    fx.posts[row.channelId] = [];
    return { channel: channelJson(fx, row) };
  }

  if ((m = p.match(/^\/api\/channels\/([^/]+)$/)) && method === 'PATCH') {
    const { fx, row } = await findChannelRow(m[1]);
    if (body && 'topic' in body) row.topic = body.topic || null;
    if (body && 'archived' in body) {
      if (body.archived !== true) throw new ApiError(400, 'bad_request', 'A channel cannot be un-archived; `archived` may only be true.');
      row.archivedAt = row.archivedAt ?? nowIso();
    }
    return { channel: channelJson(fx, row) };
  }

  if ((m = p.match(/^\/api\/channels\/([^/]+)\/posts$/)) && method === 'GET') {
    const { fx, row } = await findChannelRow(m[1]);
    const all = fx.posts[row.channelId] ?? [];
    const limit = Math.min(Math.max(parseInt(q.get('limit') ?? '50', 10) || 50, 1), 50);
    const after = q.get('after') != null ? parseInt(q.get('after'), 10) : null;
    const before = q.get('before') != null ? parseInt(q.get('before'), 10) : null;
    let rows = all.filter((x) => (after == null || x.postId > after) && (before == null || x.postId < before));
    let more = false;
    if (rows.length > limit) {
      more = true;
      rows = after != null ? rows.slice(0, limit) : rows.slice(rows.length - limit); // oldest first; newest page unless `after`
    }
    return clone({
      channelId: row.channelId, posts: rows, more, joined: Boolean(row.joined), lastReadPostId: row.joined ? (row.lastReadPostId ?? 0) : null,
    });
  }

  if ((m = p.match(/^\/api\/channels\/([^/]+)\/posts$/)) && method === 'POST') {
    const { fx, row } = await findChannelRow(m[1]);
    if (typeof body?.text !== 'string') throw new ApiError(400, 'bad_request', '`text` (a string) is required.');
    if (row.archivedAt) throw new ApiError(409, 'channel_archived', 'This channel is archived.');
    // The ONE mention grammar (MentionResolver.hpp): @<slug> a member, @s:<id prefix> a session.
    const unresolved = [];
    const mentions = [];
    const sessions = [...(await (async () => {
      const key = row.workspaceSlug;
      if (!d.agentSessionsByWs[key]) d.agentSessionsByWs[key] = await loadJson(`agent_sessions__${key}`).catch(() => []);
      return d.agentSessionsByWs[key];
    })())];
    for (const tok of body.text.matchAll(/(?<![\w.@-])@(s:)?([A-Za-z0-9_-]+)/g)) {
      const name = tok[2].replace(/-+$/, '');
      if (tok[1]) {
        const hit = sessions.filter((x) => x.sessionId === name || x.sessionId.startsWith(name));
        // The real delivery states (ChannelStore / ChannelMentionDelivery). The mock has no
        // session-membership table, so a session is a member of the channel once it has posted there:
        // not a member -> 'none' (recorded, never woken); a member that is running -> 'queued'; any other
        // member -> 'no_live_session'.
        if (hit.length === 1) {
          const members = new Set((fx.posts[row.channelId] ?? []).map((x) => x.authorSessionId).filter(Boolean));
          const delivery = !members.has(hit[0].sessionId) ? 'none' : hit[0].status === 'running' ? 'queued' : 'no_live_session';
          mentions.push({ kind: 'session', ref: hit[0].sessionId, delivery });
        } else unresolved.push(`@s:${name}`);
      } else {
        const pr = d.principals.find((x) => x.slug === name && !x.revokedAt
          && (x.isAdmin || (x.memberships ?? []).some((ms) => ms.workspace === row.workspaceSlug)));
        if (pr) mentions.push({ kind: 'principal', ref: String(pr.slug), slug: pr.slug, delivery: 'none' });
        else unresolved.push(`@${name}`);
      }
    }
    const post = {
      postId: fx.nextPostId++, channelId: row.channelId, authorKind: 'principal', author: channelMe(), authorSessionId: null,
      authorRole: null, authorTitle: null, viaDevice: false, text: body.text, replyTo: body.replyTo ?? null,
      createdAt: nowIso(), deleted: false, deletedAt: null, mentions, attachments: [],
    };
    mockPostAttachments(post, body.attachments);
    fx.posts[row.channelId].push(post);
    if (row.joined) row.lastReadPostId = post.postId; // your own post is not unread to you
    // ambiguousMentions / droppedAttachments / joinedSessions / duplicate: the real route's answer always carries them (the mock has no
    // ambiguous @s: prefixes, no oversized image, no session fan-out and no retried post).
    return { post: clone(post), unresolvedMentions: unresolved, ambiguousMentions: [], droppedAttachments: [], joinedSessions: [], duplicate: false };
  }

  if ((m = p.match(/^\/api\/channels\/([^/]+)\/read$/)) && method === 'POST') {
    const { fx, row } = await findChannelRow(m[1]);
    if (!row.joined) throw new ApiError(409, 'not_a_member', 'Join the channel before marking it read.');
    const all = fx.posts[row.channelId] ?? [];
    const through = body?.through ?? (all.length ? all[all.length - 1].postId : 0);
    row.lastReadPostId = Math.max(row.lastReadPostId ?? 0, through);
    const c = channelCounts(fx, row);
    return { channelId: row.channelId, lastReadPostId: row.lastReadPostId, unread: c.unread, mentionUnread: c.mentionUnread };
  }

  if ((m = p.match(/^\/api\/channels\/([^/]+)\/members$/)) && (method === 'POST' || method === 'DELETE')) {
    const { fx, row } = await findChannelRow(m[1]);
    if (method === 'POST') {
      if (row.archivedAt) throw new ApiError(409, 'channel_archived', 'This channel is archived.');
      const changed = !row.joined;
      if (changed) {
        row.joined = true;
        const all = fx.posts[row.channelId] ?? [];
        row.lastReadPostId = all.length ? all[all.length - 1].postId : 0; // a joiner starts caught up
      }
      return { channelId: row.channelId, user: channelMe(), joined: true, changed };
    }
    // A SESSION member is removed with ?session=<id>. The mock treats a session that
    // posted in the channel as its session member; any other session is not a member (404).
    if (q.get('session')) {
      const sid = q.get('session');
      const posted = (fx.posts[row.channelId] ?? []).some((x) => x.authorKind === 'session' && x.authorSessionId === sid);
      if (!posted || (row.removedSessions ?? []).includes(sid)) throw new ApiError(404, 'not_found', 'That session is not a member of this channel.');
      row.removedSessions = [...(row.removedSessions ?? []), sid];
      return { channelId: row.channelId, session: sid, left: true };
    }
    const left = Boolean(row.joined);
    row.joined = false;
    row.lastReadPostId = null;
    return { channelId: row.channelId, user: channelMe(), left };
  }

  // ApiRoutes.cpp DELETE /api/channels/:ch: the admin hard delete. Without confirm=1 a
  // dry run {willDelete, counts}; with it the channel and its posts go. The mock keeps no attachments,
  // so those counts are 0 here.
  if ((m = p.match(/^\/api\/channels\/([^/]+)$/)) && method === 'DELETE') {
    const { fx, row } = await findChannelRow(m[1]);
    const posts = fx.posts[row.channelId] ?? [];
    const sessionMembers = new Set(posts.filter((x) => x.authorKind === 'session' && !(row.removedSessions ?? []).includes(x.authorSessionId)).map((x) => x.authorSessionId));
    const counts = {
      postCount: posts.filter((x) => !x.deleted).length,
      memberCount: (row.joined ? 1 : 0) + sessionMembers.size,
      attachmentCount: 0,
      orphanedBlobs: 0,
    };
    if (!(q.get('confirm') === '1' || q.get('confirm') === 'true' || body?.confirm === true)) {
      return { channelId: row.channelId, name: row.name, archived: Boolean(row.archivedAt), willDelete: true, ...counts };
    }
    fx.rows.splice(fx.rows.indexOf(row), 1);
    delete fx.posts[row.channelId];
    return { channelId: row.channelId, deleted: true, ...counts };
  }

  if (method === 'GET' && p === '/api/memories') {
    let rows = d.memories;
    for (const key of ['workspace', 'repo', 'visibility', 'author']) {
      const v = q.get(key);
      if (v) rows = rows.filter((r) => r[key] === v);
    }
    // ?scope=global — the legacy-row triage filter (no workspace, no repo).
    if (q.get('scope') === 'global') rows = rows.filter((r) => !r.workspace && !r.repo);
    // `kind` mirrors the MCP search tool's own
    // documented default — session records are excluded unless asked
    // for explicitly (the wire field is `scope`, kind's own name here).
    const kind = q.get('kind');
    rows = kind ? rows.filter((r) => r.scope === kind) : rows.filter((r) => r.scope !== 'session');
    return clone(rows);
  }

  // memory rescope — PATCH one row (workspace / repo, null = global) or POST many.
  // Same body and answer shape as ApiRoutes.cpp; the mock keeps no roles (the mock member is an admin).
  const mockRescope = (ids, rescopeBody) => {
    const hasWs = rescopeBody && 'workspace' in rescopeBody;
    const hasRepo = rescopeBody && 'repo' in rescopeBody;
    if (!hasWs && !hasRepo) throw new ApiError(400, 'bad_request', 'Pass `workspace` or `repo` (both null = global).');
    const ws = rescopeBody.workspace ?? null;
    const repoPath = rescopeBody.repo ?? null;
    if (ws && repoPath) throw new ApiError(400, 'bad_request', 'Pass exactly one of `workspace` or `repo` (both null = global), not both.');
    let target = { workspace: null, repo: null };
    if (ws) {
      if (!d.workspaces.some((w) => w.slug === ws)) throw new ApiError(400, 'bad_request', `rescope: no workspace "${ws}"`);
      target = { workspace: ws, repo: null };
    } else if (repoPath) {
      const [wsSlug, key] = repoPath.split('/');
      if (!(d.reposByWs[wsSlug] ?? []).some((r) => r.repoKey === key)) throw new ApiError(400, 'bad_request', `rescope: "${repoPath}" has never been indexed`);
      target = { workspace: wsSlug, repo: key };
    }
    const rows = [...new Set(ids)].map((id) => {
      const row = d.memories.find((m) => m.id === id);
      if (!row) throw new ApiError(404, 'not_found', `rescope: no memory with id \`${id}\``);
      return row;
    });
    const describe = (r) => (r.repo ? `repo:${r.workspace}/${r.repo}` : r.workspace ? `workspace:${r.workspace}` : 'global');
    return rows.map((row) => {
      const from = describe(row);
      const changed = (row.workspace ?? null) !== target.workspace || (row.repo ?? null) !== target.repo;
      if (changed) Object.assign(row, target);
      return { id: row.id, from, to: describe(row), changed };
    });
  };
  let mm;
  if ((mm = p.match(/^\/api\/memories\/([^/]+)$/)) && method === 'PATCH') {
    if (body && ('workspace' in body || 'repo' in body)) {
      const changes = mockRescope([mm[1]], body);
      return { id: mm[1], ok: true, rescoped: changes };
    }
    const row = d.memories.find((m) => m.id === mm[1]);
    if (!row) throw new ApiError(404, 'not_found', 'No such memory.');
    if (body?.importance == null && body?.supersededBy == null) throw new ApiError(400, 'bad_request', 'Nothing to update.');
    if (body.importance != null) row.importance = ['low', 'normal', 'high', 'critical'].indexOf(body.importance);
    if (body.supersededBy != null) row.supersededBy = body.supersededBy;
    return { id: row.id, ok: true };
  }
  if (method === 'POST' && p === '/api/memories/rescope') {
    const ids = Array.isArray(body?.memoryIds) ? body.memoryIds : [];
    if (ids.length === 0) throw new ApiError(400, 'bad_request', '`memoryIds` must be a non-empty array.');
    const changes = mockRescope(ids, body);
    return { ok: true, moved: changes.filter((c) => c.changed).length, rescoped: changes };
  }

  throw new ApiError(404, 'not_found', `Mock has no handler for ${method} ${p}`);
}

// ---------------------------------------------------------------------------
// The phone page's device tokens.
// Mock only, same "design/QA fixture, not a security boundary" tier as the
// rest of this layer. A token that starts with MOCK_DEVICE_PREFIX is a device
// token: it resolves to one member (principals.json), is refused with 403
// device_scope outside the allowlist, is refused with
// 403 forbidden on the admin-only routes when the member is not an admin, and
// narrows the workspace-scoped lists to the member's memberships. Expiry is
// shown but not enforced (a fixture date would otherwise start answering 401
// one day after it passes); revoke and forget are enforced.
// ---------------------------------------------------------------------------

const MOCK_DEVICE_PREFIX = 'kaarne_dev_mock_'; // minted and shipped (fixtures web/mock/devices.json)
export function isMockDeviceToken(token) {
  return typeof token === 'string' && token.startsWith(MOCK_DEVICE_PREFIX);
}
const MOCK_CODE_ALPHABET = 'ABCDEFGHJKMNPQRSTUVWXYZ23456789'; // no look-alikes (0/O, 1/I/L)
const MOCK_PAIR_TTL_MS = 5 * 60 * 1000;
const MOCK_DEVICE_TTL_MS = 30 * 24 * 60 * 60 * 1000; // 30 days, fixed from pairing
const MOCK_PAIR_LOCKOUT_AFTER = 5;

// [method, path pattern, admin-only]
const MOCK_DEVICE_ALLOW = [
  ['GET', /^\/api\/me$/, false],
  ['GET', /^\/api\/version$/, false],
  ['GET', /^\/api\/workspaces$/, false],
  ['GET', /^\/api\/work\/(questions|plans|goals)$/, false],
  ['GET', /^\/api\/work\/plans\/[^/]+(\/doc)?$/, false],
  ['PATCH', /^\/api\/work\/questions\/[^/]+$/, true],
  ['GET', /^\/api\/inbox$/, false],
  // DeviceRoutes.cpp: the channel list, posts, read cursor and join rows.
  ['GET', /^\/api\/channels$/, false],
  ['GET', /^\/api\/channels\/[^/]+\/posts$/, false],
  ['POST', /^\/api\/channels\/[^/]+\/posts$/, false],
  ['POST', /^\/api\/channels\/[^/]+\/read$/, false],
  ['POST', /^\/api\/channels\/[^/]+\/members$/, false],
  ['GET', /^\/api\/inbox\/[^/]+\/messages$/, false],
  ['POST', /^\/api\/inbox\/[^/]+\/read$/, false],
  ['PATCH', /^\/api\/inbox\/[^/]+$/, false],
  ['GET', /^\/api\/workspaces\/[^/]+\/notifications$/, false],
  ['POST', /^\/api\/workspaces\/[^/]+\/notifications\/[^/]+\/dismiss$/, false],
  ['POST', /^\/api\/agent-sessions$/, true],
  ['POST', /^\/api\/agent-sessions\/[^/]+\/messages$/, true],
  ['GET', /^\/api\/agent-sessions\/[^/]+(\/events|\/transcript)?$/, false],
  ['GET', /^\/api\/agent-sessions$/, false], // the session list (narrowed below)
  ['POST', /^\/api\/agent-sessions\/[^/]+\/resume$/, false], // resume the chat this device launched (body dropped below)
  ['GET', /^\/api\/codex\/models$/, false], // The effort pickers' read of each Codex model's advertised levels
  ['GET', /^\/api\/devices\/self$/, false],
  ['POST', /^\/api\/devices\/self\/forget$/, false],
  ['PATCH', /^\/api\/work\/tasks\/[^/]+$/, false], // status + note only (gate below)
];
const MOCK_QUESTION_RULING_KEYS = ['answer', 'chosen_option', 'chosen_proposal_id'];
const MOCK_TASK_DEVICE_KEYS = ['status', 'note'];

async function loadMockDevices(d) {
  if (!d.devicesDoc) {
    const doc = await loadJson('devices').catch(() => ({}));
    // An active fixture row carries `expiresInDays` instead of a fixed instant (a fixed future date is a date bomb):
    // resolve it against the clock once per page load.
    const devices = (doc.devices ?? []).map(({ expiresInDays, ...dev }) =>
      Number.isFinite(expiresInDays) ? { ...dev, expiresAt: new Date(Date.now() + expiresInDays * 86400000).toISOString() } : dev);
    d.devicesDoc = { pairingCodes: doc.pairingCodes ?? [], devices, wrongCodes: 0 };
  }
  return d.devicesDoc;
}

function mockMember(d, slug) {
  return d.principals.find((pr) => pr.slug === slug) ?? null;
}

// The workspace slugs a member may see; null = every workspace (an admin).
function mockMemberWorkspaces(member) {
  if (!member || member.isAdmin) return null;
  return new Set((member.memberships ?? []).map((ms) => ms.workspace));
}

function mockDeviceRow(d, dev) {
  const member = mockMember(d, dev.principal);
  return {
    deviceId: dev.deviceId,
    label: dev.label,
    principal: { slug: dev.principal, label: member?.label ?? dev.principal, isAdmin: member?.isAdmin === true },
    pairedBy: dev.pairedBy,
    createdAt: dev.createdAt,
    expiresAt: dev.expiresAt,
    lastUsedAt: dev.lastUsedAt ?? null,
    lastRemoteAddr: dev.lastRemoteAddr ?? null,
    revokedAt: dev.revokedAt ?? null,
  };
}

function mockMeForDevice(d, dev) {
  const member = mockMember(d, dev.principal);
  const allowed = mockMemberWorkspaces(member);
  return {
    slug: dev.principal,
    label: member?.label ?? dev.principal,
    isAdmin: member?.isAdmin === true,
    workspaces: d.workspaces
      .filter((w) => !allowed || allowed.has(w.slug))
      .map((w) => ({ slug: w.slug, label: w.label, canWrite: true, canMaintain: member?.isAdmin === true })),
    device: { id: dev.deviceId, label: dev.label, expiresAt: dev.expiresAt },
  };
}

function mintDeviceToken() {
  const bytes = new Uint8Array(24);
  crypto.getRandomValues(bytes);
  return MOCK_DEVICE_PREFIX + Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
}

function mintPairingCode() {
  const bytes = new Uint8Array(8);
  crypto.getRandomValues(bytes);
  return Array.from(bytes, (b) => MOCK_CODE_ALPHABET[b % MOCK_CODE_ALPHABET.length]).join('');
}

const MOCK_DEVICE_GONE = ['unauthorized', 'This device was revoked or its pairing expired.'];
// Like the server, a KNOWN device row's 401 names the reason (the mock does not expire tokens,
// so only device_revoked); an unknown or replaced token gets the bare 401.
function mockDeviceGone(dev) {
  const e = new ApiError(401, ...MOCK_DEVICE_GONE);
  if (dev?.revokedAt) { e.reason = 'device_revoked'; e.expiresAt = dev.expiresAt ?? null; }
  return e;
}

async function mockDeviceRoutes(d, method, p, body, token) {
  const doc = await loadMockDevices(d);
  const self = isMockDeviceToken(token) ? doc.devices.find((x) => x.token === token) : null;
  let m;

  // Unauthenticated: the one route a phone calls before it has a token.
  if (method === 'POST' && p === '/api/devices/pair') {
    const label = String(body?.label ?? '').trim();
    const code = String(body?.code ?? '').trim().toUpperCase();
    if (!label || !code) throw new ApiError(400, 'bad_request', 'A code and a device name are required.');
    if (doc.wrongCodes >= MOCK_PAIR_LOCKOUT_AFTER) {
      throw new ApiError(429, 'rate_limited', 'Too many wrong codes — try again in 15 minutes.');
    }
    const i = doc.pairingCodes.findIndex((c) => c.code === code && !(c.expiresAt && Date.parse(c.expiresAt) < Date.now()));
    if (i === -1) {
      doc.wrongCodes++;
      throw new ApiError(400, 'bad_code', 'That code is wrong or has expired.');
    }
    const used = doc.pairingCodes.splice(i, 1)[0]; // single use
    const principal = used.principal;
    doc.wrongCodes = 0;
    const member = mockMember(d, principal);
    if (!member) throw new ApiError(400, 'bad_code', 'That code is wrong or has expired.');
    if (used.repairDeviceId) {
      // A re-pair code hands out the token the repair already rotated, for the SAME row
      // (its label kept); a revoke or delete since then spends it, like the server.
      const same = doc.devices.find((x) => x.deviceId === used.repairDeviceId && x.token === used.repairToken && !x.revokedAt);
      if (!same) throw new ApiError(400, 'bad_code', 'That code is wrong or has expired.');
      return {
        token: same.token,
        device: { id: same.deviceId, label: same.label, expiresAt: same.expiresAt },
        principal: { slug: member.slug, label: member.label, isAdmin: member.isAdmin === true },
        repaired: true,
      };
    }
    const created = new Date();
    const dev = {
      deviceId: 'dev-' + Math.random().toString(16).slice(2, 10),
      principal,
      pairedBy: principal,
      label,
      token: mintDeviceToken(),
      createdAt: created.toISOString(),
      expiresAt: new Date(created.getTime() + MOCK_DEVICE_TTL_MS).toISOString(),
      lastUsedAt: null,
      lastRemoteAddr: null,
      revokedAt: null,
    };
    doc.devices.push(dev);
    return {
      token: dev.token,
      device: { id: dev.deviceId, label: dev.label, expiresAt: dev.expiresAt },
      principal: { slug: member.slug, label: member.label, isAdmin: member.isAdmin === true },
    };
  }

  if (method === 'GET' && p === '/api/devices/self') {
    if (!self || self.revokedAt) throw mockDeviceGone(self);
    return clone(mockDeviceRow(d, self));
  }
  if (method === 'POST' && p === '/api/devices/self/forget') {
    if (!self || self.revokedAt) throw mockDeviceGone(self);
    self.revokedAt = nowIso();
    return { forgotten: true };
  }

  // Desktop side (admin principal token, loopback in the real server).
  if (self) throw new ApiError(403, 'device_scope', 'Not available with a device token.');
  if (method === 'POST' && p === '/api/devices/pairings') {
    const principal = body?.principal;
    if (!mockMember(d, principal)) throw new ApiError(400, 'bad_request', '`principal` must name a member.');
    const code = mintPairingCode();
    const expiresAt = new Date(Date.now() + MOCK_PAIR_TTL_MS).toISOString();
    doc.pairingCodes = [{ code, principal, expiresAt }]; // one active code at a time
    return { code, expiresAt, principal };
  }
  if (method === 'GET' && p === '/api/devices') {
    return { devices: clone(doc.devices.map((x) => mockDeviceRow(d, x))) };
  }
  if ((m = p.match(/^\/api\/devices\/([^/]+)\/revoke$/)) && method === 'POST') {
    const dev = doc.devices.find((x) => x.deviceId === m[1]);
    if (!dev) throw new ApiError(404, 'not_found', 'No such device.');
    dev.revokedAt = dev.revokedAt ?? nowIso();
    return { deviceId: dev.deviceId, revoked: true };
  }
  // re-pair the SAME row (a new token at once, created/expires reset, revoke cleared,
  // pairedBy = the admin) and a pairing code for it in the one code slot; delete a revoked or expired row.
  if ((m = p.match(/^\/api\/devices\/([^/]+)\/repair$/)) && method === 'POST') {
    const dev = doc.devices.find((x) => x.deviceId === m[1]);
    if (!dev) throw new ApiError(404, 'not_found', 'No such device.');
    if (!mockMember(d, dev.principal)) throw new ApiError(409, 'member_revoked', 'This device\'s member is revoked; it cannot be paired again.');
    const created = new Date();
    dev.token = mintDeviceToken();
    dev.createdAt = created.toISOString();
    dev.expiresAt = new Date(created.getTime() + MOCK_DEVICE_TTL_MS).toISOString();
    dev.revokedAt = null;
    dev.pairedBy = d.me?.slug ?? dev.pairedBy;
    const code = mintPairingCode();
    const expiresAt = new Date(Date.now() + MOCK_PAIR_TTL_MS).toISOString();
    doc.pairingCodes = [{ code, principal: dev.principal, expiresAt, repairDeviceId: dev.deviceId, repairToken: dev.token }];
    return { code, expiresAt, principal: dev.principal, deviceId: dev.deviceId, label: dev.label };
  }
  if ((m = p.match(/^\/api\/devices\/([^/]+)$/)) && method === 'DELETE') {
    const i = doc.devices.findIndex((x) => x.deviceId === m[1]);
    if (i === -1) throw new ApiError(404, 'not_found', 'No such device.');
    const dev = doc.devices[i];
    const expired = dev.expiresAt && Date.parse(dev.expiresAt) <= Date.now();
    if (!dev.revokedAt && !expired) throw new ApiError(409, 'device_active', 'This device is still active. Revoke it before deleting it.');
    doc.devices.splice(i, 1);
    return { deviceId: dev.deviceId, deleted: true };
  }
  return undefined;
}

function mockDeviceGate(d, dev, method, p, body) {
  const rule = MOCK_DEVICE_ALLOW.find(([mt, re]) => mt === method && re.test(p));
  if (!rule) throw new ApiError(403, 'device_scope', 'This device may not use that route.');
  if (method === 'PATCH' && p.startsWith('/api/work/questions/') &&
      Object.keys(body ?? {}).some((k) => !MOCK_QUESTION_RULING_KEYS.includes(k))) {
    throw new ApiError(403, 'device_scope', 'This device may only answer a question.');
  }
  if (method === 'PATCH' && p.startsWith('/api/work/tasks/')) {
    const extra = Object.keys(body ?? {}).find((k) => !MOCK_TASK_DEVICE_KEYS.includes(k));
    if (extra) throw new ApiError(400, 'device_body', `A paired device may only change a task's status and add a note (status, note); \`${extra}\` is not accepted.`);
  }
  if (rule[2] && mockMember(d, dev.principal)?.isAdmin !== true) {
    throw new ApiError(403, 'forbidden', 'This action needs an admin account.');
  }
}

// Narrow a reply to the device member's own workspaces (an admin sees all).
function mockScopeForMember(allowed, p, result) {
  if (!allowed) return result;
  const keep = (slug) => !slug || allowed.has(slug);
  if (p === '/api/workspaces') return result.filter((w) => keep(w.slug));
  if (p === '/api/inbox') {
    return { ...result, threads: result.threads.filter((t) => keep(t.workspaceSlug)), channels: (result.channels ?? []).filter((c) => keep(c.workspaceSlug)) };
  }
  if (/^\/api\/workspaces\/[^/]+\/notifications$/.test(p)) {
    // A reap item is the admin's (an admin device never reaches this narrowing).
    return { ...result, notifications: result.notifications.filter((n) => n.kind !== 'reap' && keep(n.workspaceSlug)) };
  }
  if (p === '/api/work/questions' || p === '/api/work/plans') return result.filter((r) => keep(r.workspace_id));
  // The session list and one session (VisibleSession: another workspace's reads as absent).
  if (p === '/api/agent-sessions') return result.filter((r) => keep(r.workspaceSlug));
  if (/^\/api\/agent-sessions\/[^/]+$/.test(p) && !keep(result?.workspaceSlug)) {
    throw new ApiError(404, 'not_found', 'No such agent session.');
  }
  return result;
}

// ---- The mock's per-task deliverables (see the routes in mockRequestInner) ----------------------------------------
export const MOCK_DELIVERABLES_TASK = '00a7c3e900b4d1f0825c6e93a0d7'; // the first ppr-demo task: the one with deliverables
const MOCK_DELIV_DIR = 'C:/Projects/ws/build/evidence/9699909b09674a7c800e80bca3c2fc45/verifier';
const MOCK_DELIV_AT = '2026-11-10T09:00:00Z';
const mockDeliverable = (path, extra = {}) => ({
  path, kind: 'file', ordinal: 0, state: 'present', declared: {}, pathOnly: false,
  declaredBy: 'principal:admin', declaredAt: MOCK_DELIV_AT, source: 'human', ...extra,
});
// The shape of one candidate (see the route comment): a file or folder a session of the task wrote outside its worktree, or its evidence folder.
export const MOCK_CANDIDATE_SHAPE = Object.freeze(['path', 'kind', 'reason', 'sessions', 'bytes', 'entries', 'modifiedAt']);
function mockTaskDeliverables(d, taskId) {
  d.taskDeliverables ??= new Map();
  if (!d.taskDeliverables.has(taskId)) {
    const seed = taskId === MOCK_DELIVERABLES_TASK;
    const at = (name) => `${MOCK_DELIV_DIR}/${name}`;
    d.taskDeliverables.set(taskId, {
      rows: seed ? [
        mockDeliverable(at('findings.md'), { title: 'Verifier findings', ordinal: 0, declared: { bytes: 2210, modifiedAt: MOCK_DELIV_AT }, current: { bytes: 2210, modifiedAt: MOCK_DELIV_AT } }),
        mockDeliverable(at('evidence-shot.png'), { ordinal: 1, state: 'changed', declared: { bytes: 31840, modifiedAt: MOCK_DELIV_AT }, current: { bytes: 48212, modifiedAt: '2026-11-12T10:30:00Z' } }),
        mockDeliverable(at('gate.log'), { title: 'Gate run', ordinal: 2, declared: { bytes: 9120, modifiedAt: MOCK_DELIV_AT }, current: { bytes: 9120, modifiedAt: MOCK_DELIV_AT } }),
      ] : [],
      detected: seed ? [
        { path: `C:/Projects/ws/build/evidence/${MOCK_DELIVERABLES_TASK}`, kind: 'folder', reason: 'evidence', sessions: [], entries: 4, modifiedAt: '2026-11-12T11:05:00Z' },
        { path: 'D:/x/other/docs/report.md', kind: 'file', reason: 'outside_worktree', sessions: ['s-implementer', 's-verifier'], bytes: 1873, modifiedAt: '2026-11-12T11:00:00Z' },
      ] : [],
    });
  }
  return d.taskDeliverables.get(taskId);
}
// POST /api/work/tasks/:id/deliverables on the stored rows: the route's refusals, then removals, then the declarations.
function mockApplyDeliverables(store, taskId, body) {
  const refuse = (msg) => { throw new ApiError(400, 'deliverables_refused', `nothing was written: ${msg}`); };
  const known = ['declare', 'accept', 'remove'];
  const b = body && typeof body === 'object' && !Array.isArray(body) ? body : null;
  if (!b) throw new ApiError(400, 'bad_request', 'The body is a JSON object.');
  const stray = Object.keys(b).find((k) => !known.includes(k));
  if (stray) throw new ApiError(400, 'bad_request', `unknown key \`${stray}\`.`);
  if (!known.some((k) => k in b)) throw new ApiError(400, 'bad_request', 'send declare, accept or remove.');
  if (b.declare && b.accept) throw new ApiError(400, 'bad_request', 'a call stores one source: send declare or accept, not both.');
  const adds = (b.declare ?? b.accept ?? []).map((x) => (typeof x === 'string' ? { path: x } : x));
  const removes = b.remove ?? [];
  if (adds.length + removes.length > 50) refuse(`${adds.length + removes.length} paths in one call; at most 50 per call`);
  const isAbs = (p) => typeof p === 'string' && /^([A-Za-z]:[\\/]|\/)/.test(p);
  const key = (p) => String(p).replace(/\\/g, '/').toLowerCase();
  for (const a of adds) if (!isAbs(a.path)) refuse(`\`${a.path}\` is not an absolute path: declare a deliverable by its absolute path`);
  for (const r of removes) if (!store.rows.some((x) => key(x.path) === key(r))) refuse(`\`${r}\` is not a deliverable of task ${taskId}`);
  const rows = store.rows.filter((x) => !removes.some((r) => key(r) === key(x.path)));
  for (const a of adds) {
    const old = rows.findIndex((x) => key(x.path) === key(a.path));
    const cand = store.detected.find((c) => key(c.path) === key(a.path));
    const title = typeof a.title === 'string' && a.title ? a.title : old >= 0 ? rows[old].title : undefined;
    const row = mockDeliverable(String(a.path).replace(/\\/g, '/'), {
      kind: cand?.kind ?? 'file', ordinal: old >= 0 ? rows[old].ordinal : rows.length, source: b.accept ? 'accepted' : 'human',
      declared: { bytes: cand?.bytes, entries: cand?.entries, modifiedAt: cand?.modifiedAt }, current: { bytes: cand?.bytes, entries: cand?.entries, modifiedAt: cand?.modifiedAt },
      ...(title ? { title } : {}),
    });
    if (old >= 0) rows[old] = row; else rows.push(row);
  }
  if (rows.length > 200) refuse(`task ${taskId} would list ${rows.length} deliverables; at most 200 per task`);
  store.rows = rows.map((x, i) => ({ ...x, ordinal: i }));
}

// The mock half of GET /api/events, so the phone page's
// stream mode runs in mock mode and in tests without a daemon. The real route emits change
// SIGNALS (kind + id, never content) from a server-side watermark tick; the mock emits one when a
// mock mutation touches the Inbox, a question or the Feed, or when a developer calls
// mockEmitEvent(kind) from the console. Same wire shape: `: connected`, a `snapshot` event when
// there is no cursor, `event: inbox|feed|question` with {seq, cursor, id, workspace, at,
// needsYou}, and a `: ping` comment every 25 s. No replay on `since=` (the mock keeps no history).
const mockEventSubs = new Set();
let mockEventSeq = 0;

// The in-memory job rows of /api/jobs/* in mock mode (the routes sit in mockRequestInner). mockJobsUpsert({ id, ...fields })
// adds or merges one row and publishes the "job" event; a new row needs at least kind and source. A page or a test calls it
// (import('./api.js')) to start, move or finish a job, as the daemon's job table would.
const mockJobsStore = { rows: null, ready: null };
export function mockJobsUpsert(fields) {
  const rows = mockJobsStore.rows ?? (mockJobsStore.rows = []);
  const at = rows.findIndex((j) => j.id === fields.id);
  if (at >= 0) rows[at] = { ...rows[at], ...fields };
  else {
    const t = nowIso();
    rows.push({ cursor: null, backupPath: null, error: null, ownerPid: null, holding: false, resumable: false, live: null, phase: null, batches: 0,
      expectedCount: null, finishedAt: null, warningCount: 0, errorCount: 0, description: null, repos: [], createdBy: 'operator', createdAt: t, startedAt: t,
      updatedAt: t, params: {}, report: null, ...fields });
  }
  mockEmitEvent('job', { id: fields.id });
  return rows.find((j) => j.id === fields.id);
}

// A row marked restricted is what the server serves to a reader who is neither the job's creator nor an admin --
// identity, kind, status and timing, with every key that holds or derives from params and report ABSENT (JobRoutes.cpp job_json).
const MOCK_JOB_DETAIL_KEYS = ['params', 'report', 'description', 'repos', 'expectedCount', 'cursor', 'backupPath', 'error', 'ownerPid'];
function mockJobGate(job) {
  if (!job.restricted) return job;
  const out = { ...job };
  for (const k of MOCK_JOB_DETAIL_KEYS) delete out[k];
  if (out.live) { const { currentFile, warnings, errors, ...counts } = out.live; void currentFile; void warnings; void errors; out.live = counts; }
  return out;
}

// Back to the fixture's rows (a test's afterEach).
export function mockJobsReset() { mockJobsStore.rows = null; mockJobsStore.ready = null; }

export function mockEmitEvent(kind, { id = null, workspace = null, needsYou = false } = {}) {
  const seq = ++mockEventSeq;
  const data = { seq, cursor: 'mock-' + seq, id, workspace, at: nowIso(), needsYou };
  for (const fn of [...mockEventSubs]) fn(kind, data);
  return data;
}

// A Response whose body is the SSE text, for net.js's streamed-fetch reader.
export async function mockEventStream({ since = null, signal } = {}) {
  const d = await mockDb();
  const token = getToken() ?? '';
  let allowed = null;
  let gone = !token || token === 'revoked';
  if (isMockDeviceToken(token)) {
    const dev = (await loadMockDevices(d)).devices.find((x) => x.token === token);
    gone = !dev || Boolean(dev.revokedAt);
    if (dev) allowed = mockMemberWorkspaces(mockMember(d, dev.principal));
  }
  if (gone) {
    return new Response(JSON.stringify({ error: { code: MOCK_DEVICE_GONE[0], message: MOCK_DEVICE_GONE[1] } }),
      { status: 401, headers: { 'content-type': 'application/json' } });
  }
  const enc = new TextEncoder();
  let cleanup = null;
  const body = new ReadableStream({
    start(controller) {
      const send = (text) => { try { controller.enqueue(enc.encode(text)); } catch { /* closed */ } };
      send(': connected\n\n');
      if (!since) send('event: snapshot\ndata: ' + JSON.stringify({ seq: 0, cursor: 'mock-' + mockEventSeq, at: nowIso() }) + '\n\n');
      const sub = (kind, data) => {
        if (allowed && data.workspace != null && !allowed.has(data.workspace)) return;
        send('event: ' + kind + '\ndata: ' + JSON.stringify(data) + '\n\n');
      };
      mockEventSubs.add(sub);
      const ping = setInterval(() => send(': ping\n\n'), 25000);
      cleanup = () => {
        mockEventSubs.delete(sub);
        clearInterval(ping);
        try { controller.close(); } catch { /* already closed */ }
      };
      if (signal) {
        if (signal.aborted) cleanup();
        else signal.addEventListener('abort', cleanup, { once: true });
      }
    },
    cancel() { if (cleanup) cleanup(); },
  });
  return new Response(body, { status: 200, headers: { 'content-type': 'text/event-stream' } });
}

// A successful mock mutation tells the stream what changed, as the server's watermark tick would.
function mockPublishFor(method, path, body) {
  if (method === 'GET') return;
  const p = new URL(path, 'http://mock.invalid').pathname;
  let m;
  // The real route's signals carry the workspace (slug) they belong to, when the row has one: the mock reads it off what it holds.
  const threadWs = (id) => [...(db.inboxThreads ?? []), ...(db.inboxDemoThreads ?? [])].find((t) => t.threadId === id)?.workspaceSlug ?? null;
  const channelWs = (id) => db.channelsFx?.rows.find((r) => r.channelId === id)?.workspaceSlug ?? null;
  if ((m = /^\/api\/agent-sessions\/[^/]+\/messages$/.exec(p))) mockEmitEvent('inbox', { id: body?.thread ?? null, workspace: body?.thread ? threadWs(body.thread) : null });
  else if ((m = /^\/api\/inbox\/([^/]+)\/read$/.exec(p))) mockEmitEvent('inbox', { id: m[1], workspace: threadWs(m[1]) });
  else if ((m = /^\/api\/channels(?:\/([^/]+))?(?:\/(?:posts|read|members))?$/.exec(p))) mockEmitEvent('channel', { id: m[1] ?? null, workspace: m[1] ? channelWs(m[1]) : null });
  else if ((m = /^\/api\/work\/questions\/([^/]+)$/.exec(p)) && method === 'PATCH') {
    const workspace = db.workQuestions?.find((x) => x.question_id === m[1])?.workspace_id ?? null;
    mockEmitEvent('question', { id: m[1], workspace });
    mockEmitEvent('feed', { id: m[1], workspace }); // an answered question leaves the Feed too
  } else if ((m = /^\/api\/workspaces\/([^/]+)\/notifications(?:\/([^/]+)\/dismiss)?$/.exec(p))) mockEmitEvent('feed', { id: m[2] ?? null, workspace: m[1] === 'all' ? null : m[1] });
  else if (/\/notifications(\/|$)/.test(p)) mockEmitEvent('feed');
}

async function mockRequest(method, path, body) {
  const result = await mockRequestRouted(method, path, body);
  mockPublishFor(method, path, body);
  return result;
}

async function mockRequestRouted(method, path, body) {
  const token = getToken() ?? '';
  if (!isMockDeviceToken(token)) return mockRequestInner(method, path, body);
  const d = await mockDb();
  const p = new URL(path, 'http://mock.invalid').pathname;
  const dev = (await loadMockDevices(d)).devices.find((x) => x.token === token);
  if (!dev || dev.revokedAt) throw mockDeviceGone(dev);
  mockDeviceGate(d, dev, method, p, body);
  if (method === 'POST' && /\/resume$/.test(p)) body = {}; // A device's resume body is dropped, as on the server
  dev.lastUsedAt = nowIso();
  if (method === 'GET' && p === '/api/me') return clone(mockMeForDevice(d, dev));
  const allowed = mockMemberWorkspaces(mockMember(d, dev.principal));
  const slugMatch = p.match(/^\/api\/workspaces\/([^/]+)\/notifications$/);
  if (allowed && slugMatch && slugMatch[1] !== 'all' && !allowed.has(slugMatch[1])) {
    throw new ApiError(404, 'not_found', 'No such workspace.');
  }
  const listSlug = p === '/api/agent-sessions' ? new URL(path, 'http://mock.invalid').searchParams.get('workspace') : null;
  if (allowed && listSlug && listSlug !== 'all' && !allowed.has(listSlug)) {
    throw new ApiError(404, 'not_found', 'No such workspace.');
  }
  const result = await mockRequestInner(method, path, body, { device: true });
  return clone(mockScopeForMember(allowed, p, result));
}
