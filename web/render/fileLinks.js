// SPDX-License-Identifier: AGPL-3.0-or-later
// local file links in an agent reply.
//
// What an agent emits (a Codex session; the exact Markdown):
//   [orchestrator-market-analysis.md](/C:/Projects/app/src/kaarne/docs/research/orchestrator-market-analysis.md)
//   [The safe-point code](/C:/Projects/app/src/kaarne/Mcp/Tools/ContextRotation.cpp)
// i.e. an ABSOLUTE WINDOWS PATH behind a leading slash. Rendered as-is that is
// `<a href="/D:/...">`: a dead link (it asks the daemon for a URL of that name).
// Without the leading slash (`D:/...`, `D:\...`, `file:///D:/...`) DOMPurify drops
// the href altogether, so the filename shows as plain text.
//
// This module turns such an href into a link to an EXISTING in-app route —
// `#/repos/:id/browse?path=…` (the file / vault viewer) — and never to the
// filesystem. A path is only linked when it falls inside a repository (or the
// vault, which is a repository) that the current viewer can see: the roots come
// from GET /api/freshness?workspace=<slug>, which already refuses a workspace the
// caller may not see and reports each repo's `localRoot`. Anything else renders
// as plain text whose tooltip says why. Nothing here reads a file.
//
// Pure functions first (parseLocalFileHref / resolveLocalFile / fileRouteHref —
// no DOM, no network), then applyFileLinks (a DOM walk), then the per-session
// resolver that owns the one lazy roots fetch.

// ---- parsing ----------------------------------------------------------------

const SCHEME_RE = /^[a-z][a-z0-9+.-]+:/i; // two or more chars: a one-letter "scheme" is a drive letter
const KNOWN_SCHEMES = /^(https?|mailto|tel|sms|callto|javascript|vbscript|data|blob|about|ftps?|wss?|cid|xmpp|matrix):/i;
const NAME_LINE_RE = /^[^/\\:#?]+:\d+(?::\d+)?(?:[#?].*)?$/; // "notes.md:42": a relative file with a line, not a URL scheme
const DRIVE_RE = /^[A-Za-z]:\//;

function safeDecode(s) {
  try { return decodeURIComponent(s); } catch { return s; }
}

// raw href -> null when it is not a local file reference (an external URL, a
// mailto:, an in-page or in-app `#…` link, an empty href, javascript:); else
// { path, line, endLine, column, absolute } with `path` decoded, forward-slashed
// and anchor-free. Accepted spellings of the same file:
//   /D:/a/b.md   D:/a/b.md   D:\a\b.md   file:///D:/a/b.md   a/b.md   ./a/b.md
//   …%20…  (encoded)   …:42   …:42:7   …#L42   …#L42-L50
export function parseLocalFileHref(raw) {
  if (typeof raw !== 'string') return null;
  let s = raw.trim();
  if (!s || s.startsWith('#')) return null;
  if (/^file:/i.test(s)) {
    s = s.replace(/^file:(\/\/(localhost)?)?/i, '');
    if (!s.startsWith('/')) s = '/' + s;
  } else if (KNOWN_SCHEMES.test(s) || s.startsWith('//')) {
    return null; // http(s):, mailto:, tel:, javascript:, protocol-relative …
  } else if (SCHEME_RE.test(s) && !NAME_LINE_RE.test(s)) {
    return null; // any other scheme
  }
  let line = null;
  let endLine = null;
  let column = null;
  const frag = s.match(/#L?(\d+)(?:-L?(\d+))?$/i);
  if (frag) {
    line = Number(frag[1]);
    endLine = frag[2] ? Number(frag[2]) : null;
    s = s.slice(0, frag.index);
  } else if (s.includes('#')) {
    s = s.slice(0, s.indexOf('#')); // some other fragment: not part of the path
  }
  const q = s.indexOf('?');
  if (q !== -1) s = s.slice(0, q);
  s = safeDecode(s).replace(/\\/g, '/');
  if (/^\/[A-Za-z]:(\/|$)/.test(s)) s = s.slice(1); // "/D:/…" -> "D:/…"
  const pos = s.match(/:(\d+)(?::(\d+))?$/);
  if (pos && s.length - pos[0].length > 2 && line == null) {
    line = Number(pos[1]);
    column = pos[2] ? Number(pos[2]) : null;
    s = s.slice(0, pos.index);
  }
  if (!s || /^[A-Za-z]:$/.test(s)) return null;
  return { path: s, line, endLine, column, absolute: DRIVE_RE.test(s) || s.startsWith('/') };
}

// ---- resolving --------------------------------------------------------------

// "D:/a/./b/../c" -> { drive: 'D:', segments: ['a','c'] }; a POSIX-absolute
// path has drive ''; a relative one has drive null. `escapes` is true when ".."
// climbed above the start.
function splitPath(p) {
  let drive = null;
  let rest = p;
  const m = p.match(/^([A-Za-z]:)(\/|$)/);
  if (m) { drive = m[1].toUpperCase(); rest = p.slice(m[1].length); }
  else if (p.startsWith('/')) drive = '';
  const segments = [];
  let escapes = false;
  for (const part of rest.split('/')) {
    if (!part || part === '.') continue;
    if (part === '..') { if (segments.length) segments.pop(); else escapes = true; continue; }
    segments.push(part);
  }
  return { drive, segments, escapes };
}

// Windows paths compare case-insensitively; a POSIX one does not.
function sameSeg(drive, a, b) { return drive ? a.toLowerCase() === b.toLowerCase() : a === b; }

function under(root, target) {
  if (root.drive !== target.drive || root.segments.length >= target.segments.length) return null;
  for (let i = 0; i < root.segments.length; i++) {
    if (!sameSeg(root.drive, root.segments[i], target.segments[i])) return null;
  }
  return target.segments.slice(root.segments.length);
}

const OUT_OF_SCOPE = 'Not linked: this file is outside the repositories and vault visible to you here.';

// parsed (from parseLocalFileHref) + context ->
//   { ok: true, repoId, path, line, endLine } | { ok: false, reason }
// ctx: { workingDir, sessionRepoId, roots: [{ repoId, localRoot }] }
//   - an absolute path is matched against the roots (longest root wins);
//   - a relative path is joined onto the session's working directory first, or,
//     with no working directory, taken as relative to the session's own repo;
//   - an absolute path under the working directory but under no registered root
//     (a worktree of the session's repo) maps onto the session's repo.
export function resolveLocalFile(parsed, { workingDir = null, sessionRepoId = null, roots = [] } = {}) {
  const fail = (reason) => ({ ok: false, reason });
  const done = (repoId, segments) => (segments.length
    ? { ok: true, repoId, path: segments.join('/'), line: parsed.line, endLine: parsed.endLine }
    : fail('Not linked: that is a directory, not a file.'));

  let target = splitPath(parsed.path);
  const wd = workingDir ? splitPath(String(workingDir).replace(/\\/g, '/')) : null;
  if (target.drive === null) {
    if (target.escapes) return fail(OUT_OF_SCOPE);
    if (wd && wd.drive !== null) {
      const joined = splitPath(`${workingDir.replace(/\\/g, '/')}/${parsed.path}`);
      if (joined.escapes) return fail(OUT_OF_SCOPE);
      target = joined;
    } else if (sessionRepoId != null) {
      return done(sessionRepoId, target.segments);
    } else {
      return fail('Not linked: this session has no working directory to resolve a relative path against.');
    }
  }

  let best = null;
  let bestRest = null;
  for (const r of roots) {
    if (!r?.localRoot) continue;
    const root = splitPath(String(r.localRoot).replace(/\\/g, '/'));
    const rest = under(root, target);
    if (rest && (!best || root.segments.length > best.depth)) { best = { repoId: r.repoId, depth: root.segments.length }; bestRest = rest; }
  }
  if (best) return done(best.repoId, bestRest);

  if (wd && sessionRepoId != null) {
    const rest = under(wd, target);
    if (rest) return done(sessionRepoId, rest);
  }
  return fail(OUT_OF_SCOPE);
}

// The in-app route that shows the file. `line` rides along as ?line= (the
// route ignores unknown query keys) so the position survives in the URL.
export function fileRouteHref(repoId, path, line = null) {
  return `#/repos/${repoId}/browse?path=${encodeURIComponent(path)}${line != null ? `&line=${line}` : ''}`;
}

// ---- DOM pass ---------------------------------------------------------------

// markdown.js's sanitizer parks every local-looking href on the anchor as
// `data-kaarne-file` (and drops the href itself); this pass — run on the sanitized
// fragment — gives each such anchor its final form. resolve(rawHref) returns:
//   { href, title }       -> an in-app link
//   { unavailable, title? } -> plain text (a <span>) with the reason as tooltip
//   { pending: true }     -> plain text for now (the roots are still loading)
export const FILE_ATTR = 'data-kaarne-file';

export function applyFileLinks(root, resolve) {
  const anchors = [];
  (function walk(node) {
    for (const child of node.childNodes ?? []) {
      if (child.nodeType !== 1) continue;
      if (child.tagName === 'A' && child.hasAttribute(FILE_ATTR)) anchors.push(child);
      walk(child);
    }
  })(root);
  for (const a of anchors) {
    const raw = a.getAttribute(FILE_ATTR);
    a.removeAttribute(FILE_ATTR);
    const r = resolve(raw);
    if (!r) {
      // Not a file after all (a site-relative URL like /api/x): exactly the
      // anchor the sanitizer would have produced without this pass.
      a.setAttribute('href', raw);
      a.setAttribute('target', '_blank');
      a.setAttribute('rel', 'noopener noreferrer');
      continue;
    }
    if (r.href) {
      a.setAttribute('href', r.href);
      if (r.title && !a.hasAttribute('title')) a.setAttribute('title', r.title);
      continue;
    }
    // A <span>, not an <a> without href: the accent link colour is for links.
    const span = a.ownerDocument.createElement('span');
    span.className = 'local-file-unavailable';
    if (r.title) span.setAttribute('title', r.title);
    while (a.firstChild) span.appendChild(a.firstChild);
    a.parentNode.replaceChild(span, a);
  }
}

// ---- what this Kaarne serves --------------------------------------

// GET /api/content/roots -> { complete, evidence, served: [{ kind, localRoot }], repos: [{ repoId, localRoot }] }.
//   complete: the answer names the evidence root (a caller in no workspace gets `evidence: null`); without it a path
//   under no known root may still be an evidence path, so nothing is concluded from "not found in the list".
export const CONTENT_ROOTS_URL = '/api/content/roots';
const trimRoot = (p) => String(p ?? '').replace(/\\/g, '/').replace(/\/+$/, '');

export function parseContentRoots(res) {
  const served = [];
  const evidence = typeof res?.evidence === 'string' && res.evidence ? trimRoot(res.evidence) : null;
  if (evidence) served.push({ kind: 'evidence', localRoot: evidence });
  for (const p of Array.isArray(res?.buildLogs) ? res.buildLogs : []) if (typeof p === 'string' && p) served.push({ kind: 'buildLogs', localRoot: trimRoot(p) });
  const repos = (Array.isArray(res?.repos) ? res.repos : []).filter((r) => r?.localRoot).map((r) => ({ repoId: r.repoId, localRoot: r.localRoot }));
  return { complete: evidence != null, evidence, served, repos };
}

// One read per 30 s for the whole page (the resolvers of every session pane, the notes' path links, a link chip). null when
// the request failed -- the next call asks again.
const ROOTS_TTL_MS = 30000;
let sharedRoots = null; // { api, at, promise, value }
export function loadContentRoots(api) {
  const now = Date.now();
  if (!sharedRoots || sharedRoots.api !== api || now - sharedRoots.at > ROOTS_TTL_MS) {
    const entry = { api, at: now, value: undefined, promise: null };
    entry.promise = Promise.resolve().then(() => api.get(CONTENT_ROOTS_URL)).then((res) => parseContentRoots(res), () => null).then((value) => {
      entry.value = value;
      if (value === null && sharedRoots === entry) sharedRoots = null;
      return value;
    });
    sharedRoots = entry;
  }
  return sharedRoots.promise;
}
// The roots when they are already in hand (the answer of loadContentRoots), else undefined: a sync caller decides at once.
export function peekContentRoots(api) {
  return sharedRoots && sharedRoots.api === api && Date.now() - sharedRoots.at <= ROOTS_TTL_MS ? sharedRoots.value : undefined;
}
export function forgetContentRoots() { sharedRoots = null; }

function insideRoot(rootPath, target) {
  const root = splitPath(rootPath.replace(/\\/g, '/'));
  return root.drive === target.drive && root.segments.length <= target.segments.length
    && root.segments.every((seg, i) => sameSeg(root.drive, seg, target.segments[i]));
}

// Where does an absolute path sit?  'evidence' | 'buildLogs' (served by the content routes; the viewer shows it) | 'repo' (inside
// a visible repository) | 'none' (the roots are complete and name no such place) | 'unknown' (roots unread or incomplete).
export function classifyServedPath(path, roots) {
  if (!roots) return 'unknown';
  const target = splitPath(String(path ?? '').replace(/\\/g, '/'));
  if (target.drive === null || target.escapes) return 'none';
  for (const r of roots.served) if (insideRoot(r.localRoot, target)) return r.kind;
  for (const r of roots.repos) if (insideRoot(String(r.localRoot), target)) return 'repo';
  return roots.complete ? 'none' : 'unknown';
}

// ui/viewerLink.js (the one door to the content viewer) is loaded lazily: this module stays pure and DOM-free for its tests and
// for every page that only wants parseLocalFileHref. null when it cannot be loaded -- the browse route is then all there is.
let kitPromise = null;
export function loadViewerKit() {
  if (!kitPromise) kitPromise = import('../ui/viewerLink.js').catch(() => null);
  return kitPromise;
}

// ---- the per-session resolver -------------------------------------------------

// row: the session row (workingDir, workspaceSlug, repo.id); api: { get }.
// resolve(rawHref) -> null when the href is not a local file (the renderer then
// leaves it exactly as before). The workspace's repo roots are fetched ONCE,
// lazily — on the first local-looking link — and subscribers (the streaming
// markdown instances) are told when they arrive so they can re-render.
export function createFileLinkResolver({ row, api }) {
  let state = 'idle'; // idle | loading | ready | failed
  let roots = [];
  let served = null; // parseContentRoots(...)
  let kit = null;
  const listeners = new Set();
  const notify = () => { for (const fn of [...listeners]) fn(); };

  function load() {
    state = 'loading';
    Promise.all([loadContentRoots(api), loadViewerKit()]).then(([res, viewerKit]) => {
      if (!res) throw new Error('no roots');
      served = res;
      roots = res.repos;
      kit = viewerKit;
      state = 'ready';
    }).catch(() => { state = 'failed'; }).then(notify);
  }

  return {
    resolve(rawHref) {
      const parsed = parseLocalFileHref(rawHref);
      if (!parsed) return null;
      if (state === 'idle') load();
      if (state === 'loading') return { pending: true };
      if (state === 'failed') return { unavailable: true, title: 'Not linked: the folders and repositories you can see could not be loaded.' };
      // The evidence and build-log folders are not repositories: the content viewer is their only door.
      if (kit && parsed.absolute) {
        const where = classifyServedPath(parsed.path, served);
        if (where === 'evidence' || where === 'buildLogs') {
          const href = kit.viewHref(parsed.path);
          if (href) return { href, title: `View ${parsed.path.split('/').filter(Boolean).pop() ?? parsed.path} in the viewer` };
        }
      }
      const hit = resolveLocalFile(parsed, { workingDir: row?.workingDir ?? null, sessionRepoId: row?.repo?.id ?? null, roots });
      if (!hit.ok) {
        // An absolute POSIX-looking path nothing claims ("/api/…", "/docs") may
        // just be a site-relative URL: keep today's behaviour for it.
        if (parsed.path.startsWith('/') && !DRIVE_RE.test(parsed.path) && hit.reason === OUT_OF_SCOPE) return null;
        return { unavailable: true, title: hit.reason };
      }
      // A type the browse route cannot show (a picture, a PDF) opens in the viewer, which reads it through the content routes.
      if (kit?.viewerOnly({ kind: 'repo', repoId: hit.repoId, repoPath: hit.path })) {
        const href = kit.viewHref({ kind: 'repo', repoId: hit.repoId, repoPath: hit.path });
        if (href) return { href, title: `View ${hit.path} in the viewer` };
      }
      const shown = hit.line != null ? `${hit.path}:${hit.line}${hit.endLine ? `-${hit.endLine}` : ''}` : hit.path;
      return { href: fileRouteHref(hit.repoId, hit.path, hit.line), title: `Open ${shown} in kaarne` };
    },
    subscribe(fn) { listeners.add(fn); return () => listeners.delete(fn); },
    // Test seam: how far the roots fetch has got.
    state: () => state,
  };
}
