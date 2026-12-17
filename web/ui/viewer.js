// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/viewer.js — the one content viewer.
//
// One reference shape, one component, two hosts.
//
//   ContentRef = { kind: 'attachment' | 'local' | 'repo' | 'url',
//                  url?,              attachment: the /api/... url its row carries; url: an http(s) link
//                  path?, dir?,       local: an absolute path on the DAEMON's machine (dir: a folder)
//                  repoId?, repoPath?,repo: an indexed file
//                  name, mediaType?, bytes? }
//   viewerRef(shape) / attachmentRef / localRef / repoRef / urlRef   today's shapes -> a ContentRef
//   openViewer(ref, { set, index, folder })   the viewer as a large modal (ui/dialog.js modal(), class viewer-modal)
//   render(container, ctx)             the same viewer as the route  #/view?src=<kind:target>[&name=&type=&bytes=]
//   renderStandalone(container, ctx)   the same viewer with nothing around it: the route #/view/standalone?src=… (a window)
//   openViewerWindow(hash, title)      "Open in window": window.open of that twin, under a name and the size the window remembered
//
// createViewer() is the ONLY implementation of the header bar, the state panels, the folder table
// and the renderers (written once, shared by the modal and the tab; no
// second copy). openViewer() and render() are thin hosts: they mount that component and wire what
// differs — who closes it, where a link goes, what carries the title.
//
// READS. Everything goes through api.js so it carries the Bearer header: JSON answers (a text
// range, a folder listing, the roots) through api.get, bytes through attachmentBlob (a Blob). No
// element ever points at an /api url. A picture, a PDF, an HTML document and audio / video are drawn from an
// object URL (blob:) made from the Blob (objectUrl(), revoked when the view is replaced); the page CSP names
// exactly those three sources (`img-src … blob:; frame-src 'self' blob:; media-src blob:`; index.html, m.html and
// HttpServer.cpp say the same string). SVG is only ever an <img>; an HTML document is only ever an
// <iframe sandbox=""> (no script, no same origin, no form); the PDF frame has no sandbox (Chromium refuses its PDF
// viewer inside one), so a PDF is drawn only where navigator.pdfViewerEnabled says the page has a viewer.
//
// Server contract (src/kaarne/Mcp/ContentRoutes.cpp):
//   GET /api/content/roots                          {evidence, buildLogs: [..], repos: [{repoId, localRoot}]}
//   GET /api/content/file?path&since&maxBytes       text: {since,next,size,text,done,mediaType}, <= 64 KiB a time;
//                                                   binary: the bytes whole; 413 too_large / 415 unsupported_type
//   GET /api/content/dir?path                       {entries: [{name, kind, bytes, modifiedAt}], truncated}
//   every refusal is one identical 404 (unknown, denied, outside every root).
//
// Kit-only: dom.js, api.js (a leaf, as in ui/states.js), other ui/ modules and render/. Nothing from a view.

import { el, replace, fmtBytes, fmtDateTime, copyButton, breadcrumb } from '../dom.js';
import { api, attachmentBlob, friendlyMessage, getToken } from '../api.js';
import { modal, notify } from './dialog.js';
import { dataTable } from './list.js';
import { withScopeInHash } from './scope.js';
import { viewerStandaloneHash, viewerWindowName, viewerWindowFeatures, saveViewerWindowRect } from './popout.js';
import { pinnedScope } from './tabRoute.js';
import { renderPatch, parsePatch } from '../render/patch.js';
import { parseLocalFileHref, resolveLocalFile } from '../render/fileLinks.js';
import { createWikiResolver } from '../render/wikilinks.js';
import { readKey, writeKey, removeKey } from './prefs.js';

// ---- limits -------------------------------------------------------------------------------

// One text range, the route's own ceiling (Tools::kBuildLogRangeMaxBytes) and its floor (kContentTextMinBytes).
export const TEXT_RANGE_BYTES = 64 * 1024;
const TEXT_MIN_BYTES = 4;
// A document that must be read from its first byte to be drawn (markdown, a patch) is read forward up to this much.
export const DOCUMENT_MAX_BYTES = 1024 * 1024;
// Download of a text file is put together from ranges; past this it is the path that is offered.
const DOWNLOAD_TEXT_MAX_BYTES = 32 * 1024 * 1024;
// kContentBinaryMaxBytes (ContentRoutes.hpp). The 413 body carries `size` and `maxBytes` and api.js's ApiError
// passes them on (err.size, err.maxBytes); this copy is only for an error that carries none.
const BINARY_CAP_BYTES = 25 * 1024 * 1024;
const ROOTS_TTL_MS = 30000;

// ---- the reference --------------------------------------------------------------------------

// The two attachment routes (ApiRoutes.cpp): an attachment ref never names any other /api url, so a
// hand-written #/view address cannot make the viewer read an arbitrary route.
const ATTACHMENT_URL_RE = /^\/api\/(?:inbox\/[A-Za-z0-9_-]+\/messages|channels\/[A-Za-z0-9_-]+\/posts)\/[A-Za-z0-9_-]+\/attachments\/\d+$|^\/api\/work\/questions\/[A-Za-z0-9_-]+(?:\/answer|\/proposals\/[A-Za-z0-9_-]+)?\/attachments\/\d+$/; // + a question's own, its ruling's and a proposal's pictures
const MEDIA_TYPE_RE = /^[a-z0-9][a-z0-9.+-]*\/[a-z0-9][a-z0-9.+-]*$/;

function baseName(path) {
  const parts = String(path).split('/').filter(Boolean);
  return parts.length ? parts[parts.length - 1] : String(path);
}

function extensionOf(name) {
  const base = baseName(String(name ?? ''));
  const dot = base.lastIndexOf('.');
  return dot > 0 ? base.slice(dot + 1).toLowerCase() : '';
}

// An absolute path as the content routes take it: forward slashes, no `.` or empty segment, "D:/…" (never
// "/D:/…" or file:///D:/…). null: not absolute, a UNC / device path, or a `..` segment (the route refuses
// all three; nothing is ever resolved on the client). A trailing slash says "a folder".
function normalizeLocalPath(raw) {
  if (typeof raw !== 'string') return null;
  let s = raw.trim().replace(/\\/g, '/');
  if (!s || /[\u0000-\u001f]/.test(s)) return null;
  if (/^file:/i.test(s)) s = s.replace(/^file:(\/\/(localhost)?)?/i, '');
  if (/^\/[A-Za-z]:(\/|$)/.test(s)) s = s.slice(1);
  if (s.startsWith('//')) return null;
  const drive = /^[A-Za-z]:(?=\/)/.exec(s); // "D:" alone is drive-relative: not absolute
  if (!drive && !s.startsWith('/')) return null;
  const head = drive ? drive[0] : '';
  const dir = s.endsWith('/');
  const segments = [];
  for (const part of s.slice(head.length).split('/')) {
    if (!part || part === '.') continue;
    if (part === '..') return null;
    segments.push(part);
  }
  return { path: `${head}/${segments.join('/')}`, dir, root: segments.length === 0 };
}

function normalizeRepoPath(raw) {
  if (typeof raw !== 'string') return null;
  const segments = [];
  for (const part of raw.trim().replace(/\\/g, '/').split('/')) {
    if (!part || part === '.') continue;
    if (part === '..') return null;
    segments.push(part);
  }
  return segments.length ? segments.join('/') : null;
}

// Anything -> a ContentRef with every field in its one spelling, or null when it names nothing the viewer
// may read. Unknown keys are dropped; `name` always ends up set.
export function normalizeRef(input) {
  if (!input || typeof input !== 'object') return null;
  const ref = { kind: input.kind };
  let fallbackName = '';
  if (input.kind === 'attachment') {
    const url = String(input.url ?? '');
    if (!ATTACHMENT_URL_RE.test(url)) return null;
    ref.url = url;
    fallbackName = `attachment ${Number(url.slice(url.lastIndexOf('/') + 1)) + 1}`;
  } else if (input.kind === 'local') {
    const p = normalizeLocalPath(input.path);
    if (!p) return null;
    ref.path = p.path;
    if (input.dir === true || p.dir || p.root) ref.dir = true;
    fallbackName = p.root ? p.path : baseName(p.path);
  } else if (input.kind === 'repo') {
    const repoId = Number(input.repoId);
    const repoPath = normalizeRepoPath(input.repoPath);
    if (!Number.isInteger(repoId) || repoId <= 0 || !repoPath) return null;
    ref.repoId = repoId;
    ref.repoPath = repoPath;
    fallbackName = baseName(repoPath);
  } else if (input.kind === 'url') {
    const url = String(input.url ?? '').trim();
    if (!/^https?:\/\/[^\s/]+/i.test(url) || /\s/.test(url)) return null;
    ref.url = url;
    fallbackName = url.replace(/^https?:\/\//i, '');
  } else {
    return null;
  }
  const name = typeof input.name === 'string' ? input.name.trim() : '';
  ref.name = name || fallbackName;
  const media = typeof input.mediaType === 'string' ? input.mediaType.split(';')[0].trim().toLowerCase() : '';
  if (MEDIA_TYPE_RE.test(media)) ref.mediaType = media;
  const bytes = Number(input.bytes);
  if (input.bytes != null && input.bytes !== '' && Number.isFinite(bytes) && bytes >= 0) ref.bytes = Math.floor(bytes);
  return ref;
}

// An attachment row of a thread message or a channel post: { n, name, mediaType, bytes, url }.
export const attachmentRef = (row) => normalizeRef({ kind: 'attachment', url: row?.url, name: row?.name, mediaType: row?.mediaType, bytes: row?.bytes });
// A path on the daemon's machine: a report's evidence path, a build job's logPath, a screenshots folder ({ dir: true }).
export const localRef = (path, extra = {}) => normalizeRef({ ...extra, kind: 'local', path });
// An indexed file: a plan's doc ({ repo_id, path }), a `file` link with a repo.
export const repoRef = (repoId, repoPath, extra = {}) => normalizeRef({ ...extra, kind: 'repo', repoId, repoPath });
// An http(s) link.
export const urlRef = (url, extra = {}) => normalizeRef({ ...extra, kind: 'url', url });

// Today's shapes -> a ContentRef: a ready ref, a string (an http(s) link, an attachment url, else a local
// path) or one of the rows the dashboard already holds. null when the shape names nothing viewable.
export function viewerRef(shape, extra = {}) {
  if (typeof shape === 'string') {
    const s = shape.trim();
    if (/^https?:\/\//i.test(s)) return urlRef(s, extra);
    if (ATTACHMENT_URL_RE.test(s)) return normalizeRef({ ...extra, kind: 'attachment', url: s });
    return localRef(s, extra);
  }
  if (!shape || typeof shape !== 'object') return null;
  if (typeof shape.kind === 'string') return normalizeRef({ ...shape, ...extra });
  if (typeof shape.url === 'string' && ATTACHMENT_URL_RE.test(shape.url)) return attachmentRef({ ...shape, ...extra });
  if (typeof shape.url === 'string') return urlRef(shape.url, { name: shape.name, ...extra });
  const repoId = shape.repoId ?? shape.repo_id;
  if (repoId != null) return repoRef(repoId, shape.repoPath ?? shape.path, { name: shape.name, ...extra });
  if (typeof shape.logPath === 'string') return localRef(shape.logPath, extra);
  if (typeof shape.screenshotDir === 'string') return localRef(shape.screenshotDir, { dir: true, ...extra });
  if (typeof shape.path === 'string') return localRef(shape.path, { name: shape.name, dir: shape.dir === true || shape.kind === 'dir', bytes: shape.bytes, ...extra });
  return null;
}

// A folder a reference was opened from (show()'s `folder`): a local path, read as a folder whatever its spelling.
function folderRef(shape) {
  const ref = viewerRef(shape);
  return ref?.kind === 'local' ? normalizeRef({ ...ref, dir: true }) : null;
}

export const displayName = (ref) => (ref ? (ref.dir && !ref.name.endsWith('/') ? `${ref.name}/` : ref.name) : 'Nothing to show');

// ---- the address ----------------------------------------------------------------------------

// ref -> "kind:target" (the value of src=). A folder keeps its trailing slash.
export function encodeRef(ref) {
  if (!ref) return '';
  if (ref.kind === 'local') return `local:${ref.path}${ref.dir && !ref.path.endsWith('/') ? '/' : ''}`;
  if (ref.kind === 'repo') return `repo:${ref.repoId}:${ref.repoPath}`;
  return `${ref.kind}:${ref.url}`;
}

export function decodeRef(src, extra = {}) {
  const s = String(src ?? '');
  const colon = s.indexOf(':');
  if (colon <= 0) return null;
  const kind = s.slice(0, colon);
  const target = s.slice(colon + 1);
  if (kind === 'local') return normalizeRef({ ...extra, kind, path: target });
  if (kind === 'repo') {
    const m = /^(\d+):(.+)$/s.exec(target);
    return m ? normalizeRef({ ...extra, kind, repoId: Number(m[1]), repoPath: m[2] }) : null;
  }
  if (kind === 'attachment' || kind === 'url') return normalizeRef({ ...extra, kind, url: target });
  return null;
}

// The route that shows `ref`. name / type / bytes ride along only when the target does not already say
// them (an attachment url has neither a file name nor an extension). `scope` (a ui/scope.js scope) is
// stamped as ?scope= when given; a caller that goes through ctx.openTab gets it stamped there.
export function viewHash(ref, scope = null) {
  if (!ref) return '#/view';
  const bare = decodeRef(encodeRef(ref));
  let hash = `#/view?src=${encodeURIComponent(encodeRef(ref))}`;
  if (bare && bare.name !== ref.name) hash += `&name=${encodeURIComponent(ref.name)}`;
  if (ref.mediaType) hash += `&type=${encodeURIComponent(ref.mediaType)}`;
  if (ref.bytes != null) hash += `&bytes=${ref.bytes}`;
  return scope ? withScopeInHash(hash, scope) : hash;
}

export function refFromHash(hash) {
  const h = String(hash ?? '');
  const q = h.indexOf('?');
  if (!/^#\/view(\/standalone)?(\?|$)/.test(h) || q < 0) return null;
  const params = new URLSearchParams(h.slice(q + 1));
  const src = params.get('src');
  if (!src) return null;
  return decodeRef(src, { name: params.get('name') ?? undefined, mediaType: params.get('type') ?? undefined, bytes: params.get('bytes') ?? undefined });
}

// ---- the type table ---------------------------------------------------------------------------

// ONE table: what a reference is and which renderer shows it. The media type decides when the server (or
// the attachment row) says one; the extension decides otherwise, and names the row more exactly when
// both agree on the renderer (a .log is served as text/plain and still reads "Log").
//   renderer: image | pdf | video | audio        drawn from the file's bytes (BINARY_VIEWS below)
//             markdown | text | patch | html       drawn from its text (html: a sandboxed frame, with its source one click away)
//   text:     the content route answers it as ranged JSON text; false = its bytes, whole
const TYPE_ROWS = [
  { id: 'png', label: 'PNG image', renderer: 'image', text: false, ext: ['png'], media: ['image/png'] },
  { id: 'jpeg', label: 'JPEG image', renderer: 'image', text: false, ext: ['jpg', 'jpeg'], media: ['image/jpeg'] },
  { id: 'gif', label: 'GIF image', renderer: 'image', text: false, ext: ['gif'], media: ['image/gif'] },
  { id: 'webp', label: 'WebP image', renderer: 'image', text: false, ext: ['webp'], media: ['image/webp'] },
  { id: 'svg', label: 'SVG image', renderer: 'image', text: false, ext: ['svg'], media: ['image/svg+xml'] },
  { id: 'markdown', label: 'Markdown', renderer: 'markdown', text: true, ext: ['md', 'markdown'], media: ['text/markdown'] },
  { id: 'log', label: 'Log', renderer: 'text', text: true, ext: ['log'], media: [] },
  { id: 'text', label: 'Text', renderer: 'text', text: true, ext: ['txt'], media: ['text/plain'] },
  { id: 'json', label: 'JSON', renderer: 'text', text: true, ext: ['json'], media: ['application/json'] },
  { id: 'csv', label: 'CSV', renderer: 'text', text: true, ext: ['csv'], media: ['text/csv'] },
  { id: 'patch', label: 'Patch', renderer: 'patch', text: true, ext: ['diff', 'patch'], media: ['text/x-diff', 'text/x-patch'] },
  { id: 'html', label: 'HTML', renderer: 'html', text: true, ext: ['html', 'htm'], media: ['text/html'] },
  { id: 'pdf', label: 'PDF', renderer: 'pdf', text: false, ext: ['pdf'], media: ['application/pdf'] },
  // ext[i] <-> media[i] for these two: the extension names the media type the player is given.
  { id: 'video', label: 'Video', renderer: 'video', text: false, ext: ['mp4', 'webm'], media: ['video/mp4', 'video/webm'] },
  { id: 'audio', label: 'Audio', renderer: 'audio', text: false, ext: ['mp3', 'wav'], media: ['audio/mpeg', 'audio/wav'] },
];
const TYPE_DIR = Object.freeze({ id: 'dir', label: 'Folder', renderer: 'dir', text: false, known: true });
const TYPE_URL = Object.freeze({ id: 'url', label: 'Link', renderer: 'external', text: false, known: true });

// ref -> { id, label, renderer, text, known, ext, mediaType }. renderer 'none' = a type the table does not list.
export function typeOf(ref) {
  if (!ref) return { id: 'unknown', label: 'File', renderer: 'none', text: false, known: false, ext: '' };
  if (ref.kind === 'url') return TYPE_URL;
  if (ref.dir) return TYPE_DIR;
  const ext = extensionOf(ref.kind === 'repo' ? ref.repoPath : ref.kind === 'local' ? ref.path : ref.name);
  const byExt = TYPE_ROWS.find((row) => row.ext.includes(ext)) ?? null;
  const media = ref.mediaType && ref.mediaType !== 'application/octet-stream' ? ref.mediaType : '';
  const byMedia = media ? TYPE_ROWS.find((row) => row.media.includes(media)) ?? null : null;
  const row = byMedia && byExt && byMedia.renderer === byExt.renderer ? byExt : byMedia ?? byExt;
  if (!row) return { id: 'unknown', label: ext ? `.${ext} file` : 'File', renderer: 'none', text: false, known: false, ext };
  const at = row.ext.indexOf(ext);
  const mediaType = row.media.includes(media) ? media : row.ext.length === row.media.length && at >= 0 ? row.media[at] : row.media[0] ?? 'text/plain';
  return { id: row.id, label: row.label, renderer: row.renderer, text: row.text, known: true, ext, mediaType };
}

// ---- the states -------------------------------------------------------------------------------

// Every state the viewer can be in when it shows no content, its words and its one mapping from an HTTP
// status — all in this block and nowhere else. A 404 is ONE text, because the
// content routes answer one identical 404 for "gone" and "not yours"; "denied" is a real 401 / 403 only.
const NOT_FOUND_TEXT = 'Not found — removed, never written, or not yours to read';
const DENIED_TEXT = 'You cannot read this';
export const VIEWER_STATES = Object.freeze({
  loading: { tone: '', icon: null, title: () => 'Loading…', text: () => null },
  missing: { tone: '', icon: 'missing', title: () => NOT_FOUND_TEXT, text: () => null },
  denied: {
    tone: 'crit', icon: 'lock', title: () => DENIED_TEXT,
    text: () => 'Kaarne refused to serve this to your sign-in. Nothing was loaded. An admin of the workspace can open it, or can give you access.',
  },
  // A paired device (the phone page) is refused every content route by the server's device allow-list
  // (it stays refused, and the viewer says why). Told apart from "denied" by the refusal's own code.
  device_refused: {
    tone: 'crit', icon: 'lock', title: () => 'A paired phone cannot read files',
    text: () => 'Open this path on the desktop:',
  },
  too_large: {
    tone: 'warn', icon: 'warn',
    title: (d) => (d.size != null ? `${fmtBytes(d.size)} — over the ${fmtBytes(d.cap)} cap` : `Over the ${fmtBytes(d.cap)} cap`),
    text: (d) => `Kaarne loads a file whole only up to ${fmtBytes(d.cap)}. This one is ${d.size != null ? fmtBytes(d.size) : 'larger'}, so nothing was loaded.${d.path ? ' It is on the machine Kaarne runs on, at this path:' : ''}`,
  },
  unsupported: {
    tone: '', icon: 'box', title: () => 'No preview for this type',
    text: (d) => `Kaarne shows pictures, PDFs, audio and video, markdown, HTML, text and logs, JSON, patches and folders. This ${d.noun} is none of these.`,
  },
  // A type Kaarne draws, in a window that cannot draw it (no PDF viewer in this web view): the file is real, Download works.
  no_inline: {
    tone: '', icon: 'box', title: (d) => `This window cannot show a ${d.noun} inside the page`,
    text: (d) => `It has no built-in ${d.noun} viewer, so nothing was drawn. Download the file and open it in a ${d.noun} reader.`,
  },
  elsewhere: {
    tone: 'info', icon: 'monitor', title: () => 'Not on this machine',
    text: (d) => `This path is not inside anything this Kaarne serves: its evidence folder${d.evidence ? ` (${d.evidence})` : ''}, its build logs, or a repository you can see. It was most likely recorded on another machine.`,
  },
  external: {
    tone: 'info', icon: 'external', title: () => 'A link to another site',
    text: () => 'Kaarne does not load other sites inside the dashboard. The link opens in your browser.',
  },
  failed: {
    tone: 'crit', icon: 'warn', title: () => 'Could not be loaded',
    text: (d) => d.message || 'The request did not complete. Nothing was loaded.',
  },
});

// What to say about a request that failed for a reason that is none of the states above: the status and the
// server's own sentence when there is one, never a raw exception.
function failureWords(err) {
  if (typeof err?.status === 'number' && err.status > 0) {
    const said = typeof err.message === 'string' && !/^HTTP \d+$/.test(err.message) ? ` (${err.message})` : '';
    return `Kaarne answered ${err.status}${said}.`;
  }
  return friendlyMessage(err);
}

// The state for a failed read: stateForStatus, except that the server's `device_scope` 403 (a paired device's token
// asked for a route off its allow-list — api.js's ApiError carries the body's code) is told as device_refused.
export function stateForError(err) {
  const state = stateForStatus(err?.status);
  return state === 'denied' && err?.code === 'device_scope' ? 'device_refused' : state;
}

export function stateForStatus(status) {
  if (status === 404) return 'missing';
  if (status === 401 || status === 403) return 'denied';
  if (status === 413) return 'too_large';
  if (status === 415) return 'unsupported';
  return 'failed';
}

// ---- reads ------------------------------------------------------------------------------------

export const CONTENT_ROOTS_URL = '/api/content/roots';
export function contentFileUrl(path, since = null, maxBytes = null) {
  let url = `/api/content/file?path=${encodeURIComponent(path)}`;
  if (since != null) url += `&since=${since}`;
  if (maxBytes != null) url += `&maxBytes=${maxBytes}`;
  return url;
}
export const CONTENT_VIEWS_URL = '/api/content/views';
export const CONTENT_RESOLVE_URL = '/api/content/resolve'; // Where a note's [[links]] and pictures point
export const contentDirUrl = (path) => `/api/content/dir?path=${encodeURIComponent(path)}`;
const repoFileUrl = (ref) => `/api/repos/${ref.repoId}/file?path=${encodeURIComponent(ref.repoPath)}`;

// The viewer's one door to the daemon. fresh: a file on disk can change between two looks.
const apiTransport = Object.freeze({
  json: (url) => api.get(url, { fresh: true }),
  blob: (url) => attachmentBlob(url),
  // WIKILINKS: POST /api/content/resolve. A unit test's `io` without it is a daemon without the route: no wikilinks.
  resolve: (from, targets) => api.post(CONTENT_RESOLVE_URL, { from, targets }),
  // A Balanced view of an HTML file (POST /api/content/views) and its drop (DELETE, the id in the query,
  // never in the path). A unit test's `io` without these is a daemon without the route. `mode` 'interactive' too.
  createView: (path, mode = 'balanced') => api.post(CONTENT_VIEWS_URL, { path, mode }),
  // `opts.keepalive`: the drop the page sends as it goes away (pagehide), which the browser lets finish after the page is gone.
  dropView: (viewId, opts) => api.del(`${CONTENT_VIEWS_URL}?viewId=${encodeURIComponent(viewId)}`, opts),
});
let rootsCache = null;

// Interactive is remembered per folder, in this browser: the
// folders whose HTML files open in Interactive, kept in this browser's localStorage (never the daemon, never another
// browser). A folder is the exact folder of the file ('/'-separated, no trailing slash): its sub-folders are not included.
export const INTERACTIVE_FOLDERS_KEY = 'kaarne.viewer.interactiveFolders.v1';
const INTERACTIVE_FOLDERS_MAX = 200; // newest kept
export function htmlFolderOf(path) {
  const p = String(path ?? '').replace(/\\/g, '/');
  const i = p.lastIndexOf('/');
  return i > 0 ? p.slice(0, i) : null;
}
function rememberedFolders(store) {
  try {
    const v = JSON.parse(readKey(INTERACTIVE_FOLDERS_KEY, { storage: store }) ?? '[]');
    return Array.isArray(v) ? v.filter((x) => typeof x === 'string') : [];
  } catch { return []; }
}
export function interactiveRemembered(store, folder) { return Boolean(folder) && rememberedFolders(store).includes(folder); }
// -> true when it is kept (false: no storage here, or the browser refused the write)
export function rememberInteractive(store, folder) {
  if (!store || !folder) return false;
  try {
    const list = rememberedFolders(store).filter((f) => f !== folder);
    list.push(folder);
    writeKey(INTERACTIVE_FOLDERS_KEY, JSON.stringify(list.slice(-INTERACTIVE_FOLDERS_MAX)), { storage: store });
    return interactiveRemembered(store, folder);
  } catch { return false; }
}
export function forgetInteractive(store, folder) {
  if (!store || !folder) return;
  try {
    const list = rememberedFolders(store).filter((f) => f !== folder);
    if (list.length) writeKey(INTERACTIVE_FOLDERS_KEY, JSON.stringify(list), { storage: store }); else removeKey(INTERACTIVE_FOLDERS_KEY, { storage: store });
  } catch { /* nothing kept to forget */ }
}
// Why this browser cannot run Interactive, or null. Under the promise "isolated, cannot read Kaarne or
// the token, may still signal out" every engine of WebView2, Edge, Chromium and Firefox holds, so no engine
// is listed by name; an engine without the iframe sandbox (the lock that is mandatory) is refused.
// A browser sends Sec-Fetch-Dest (which the daemon needs to answer a page to an
// iframe) only to a potentially trustworthy origin: https, localhost, 127.0.0.1. Over plain http to a LAN address or a host
// name the frame's request carries none and the daemon's answer is a 404 the viewer cannot see. No window (a unit test): secure.
export function pageIsSecureContext(win = typeof window === 'undefined' ? null : window) {
  return typeof win?.isSecureContext === 'boolean' ? win.isSecureContext : true;
}

export function interactiveEngineBlock(win = typeof window === 'undefined' ? null : window) {
  const Frame = win?.HTMLIFrameElement;
  if (typeof Frame === 'function' && !('sandbox' in Frame.prototype)) return 'this browser has no iframe sandbox, so a page\'s scripts cannot be shut off from Kaarne';
  return null;
}

const trimRoot = (p) => String(p ?? '').replace(/\\/g, '/').replace(/\/+$/, '');

// /api/content/roots -> { complete, evidence, list: [{ repoId, localRoot }] }, or null when it could not be read.
// complete = the answer names the evidence root; without it (a caller in no workspace gets `evidence: null`)
// a path under no known root may still be an evidence path, so nothing is concluded from it.
function loadRoots(io) {
  const now = Date.now();
  if (!rootsCache || rootsCache.io !== io || now - rootsCache.at > ROOTS_TTL_MS) {
    const promise = Promise.resolve().then(() => io.json(CONTENT_ROOTS_URL)).then((res) => {
      const list = [];
      if (typeof res?.evidence === 'string' && res.evidence) list.push({ repoId: 'evidence', localRoot: trimRoot(res.evidence) });
      for (const p of Array.isArray(res?.buildLogs) ? res.buildLogs : []) if (typeof p === 'string' && p) list.push({ repoId: 'buildLogs', localRoot: trimRoot(p) });
      for (const r of Array.isArray(res?.repos) ? res.repos : []) if (r?.localRoot) list.push({ repoId: r.repoId, localRoot: trimRoot(r.localRoot) });
      return { complete: typeof res?.evidence === 'string' && res.evidence !== '', evidence: typeof res?.evidence === 'string' ? trimRoot(res.evidence) : null, list };
    }, () => null);
    rootsCache = { at: now, io, promise };
  }
  return rootsCache.promise;
}

const sameRoot = (a, b) => (/^[A-Za-z]:/.test(a) ? a.toLowerCase() === b.toLowerCase() : a === b);

// Is `path` inside what this Kaarne serves?  'inside' | 'outside' | 'unknown' (roots unread or incomplete).
// The containment walk is render/fileLinks.js's own (case-insensitive on a drive path, the deepest root wins).
export function locatePath(path, roots) {
  if (!roots) return 'unknown';
  const p = trimRoot(path);
  if (roots.list.some((r) => sameRoot(r.localRoot, p))) return 'inside';
  if (resolveLocalFile({ path: p, line: null, endLine: null }, { roots: roots.list }).ok) return 'inside';
  return roots.complete ? 'outside' : 'unknown';
}

// A repository file -> its path on this machine: the checkout's root, then the path the index stored. The index
// CLI stores a file's ABSOLUTE spelling (it is given no local_root); a stored path that already lies under the root
// (case-insensitive on a drive path, any slashes) is that file, so the root is not put in front of it a second time.
// Nothing else changes: a path under no root, under a look-alike root or on another drive is joined
// as before, names nothing, and the content route's containment check answers its one 404.
export function repoLocalPath(localRoot, repoPath) {
  const root = trimRoot(localRoot);
  const p = String(repoPath ?? '');
  const key = /^[A-Za-z]:/.test(root) ? (s) => s.toLowerCase() : (s) => s;
  const bare = root.replace(/^\/+/, ''); // a repo path carries no leading "/" (normalizeRepoPath): a POSIX root is compared without its own
  if (bare && key(p) === key(bare)) return root;
  if (bare && key(p).startsWith(`${key(bare)}/`)) return `${root}${p.slice(bare.length)}`;
  return `${root}/${p}`;
}

const utf8 = new TextEncoder();
const utf8Length = (s) => utf8.encode(s).length;
function utf8Prefix(text, bytes) {
  return new TextDecoder('utf-8').decode(utf8.encode(text).subarray(0, Math.max(0, bytes)));
}

// A text file read in ranges — the build-log reader (views/buildJobLog.js: since / next / size) made general:
// it opens at the END of a large file and steps backwards.
//   read(since, maxBytes?) -> { since, next, size, text }   one range (the content route's answer)
//   open('tail')      the first range; when the file is larger than one range, its LAST range instead
//   open('document')  from byte 0 forward until the end or DOCUMENT_MAX_BYTES (markdown, a patch)
//   earlier()         one more range before what is loaded
//   later()           the next documentMax after what is loaded (a document that is larger than one document read)
// Each returns view(): { text, from, to, size, whole, hasEarlier, hasLater, cutFirstLine }. `text` is what to draw: when
// the loaded part starts mid-file its first, partial line is left out (cutFirstLine) until an earlier range
// completes it.
// A range boundary can fall inside a multi-byte character: the route then holds the character's first bytes
// back (next < the boundary) and the later range starts with one U+FFFD per orphaned byte. earlier() reads
// that character alone and puts it back, so stepping through a log never garbles a ✔.
export function createTextPager(read, { range = TEXT_RANGE_BYTES, documentMax = DOCUMENT_MAX_BYTES } = {}) {
  const s = { raw: '', from: 0, to: 0, size: 0 };

  function view() {
    const partial = s.from > 0 && s.raw.includes('\n');
    return {
      text: partial ? s.raw.slice(s.raw.indexOf('\n') + 1) : s.raw,
      from: s.from, to: s.to, size: s.size,
      whole: s.from === 0 && s.to >= s.size,
      hasEarlier: s.from > 0,
      hasLater: s.to < s.size,
      cutFirstLine: partial,
    };
  }

  async function forward(limit) {
    while (s.to < s.size && s.to < limit) {
      const r = await read(s.to);
      if (!(r.next > s.to)) break; // no progress: never spin
      s.raw += r.text;
      s.to = r.next;
      s.size = r.size;
    }
  }

  async function open(mode = 'tail') {
    const head = await read(0);
    s.raw = head.text ?? '';
    s.from = 0;
    s.to = head.next;
    s.size = head.size;
    if (s.to >= s.size) return view();
    if (mode === 'document') { await forward(documentMax); return view(); }
    const tail = await read(s.size - range);
    s.raw = tail.text ?? '';
    s.from = tail.since;
    s.to = tail.next;
    s.size = tail.size;
    return view();
  }

  async function earlier() {
    if (s.from <= 0) return view();
    const since = Math.max(0, s.from - range);
    const want = s.from - since;
    const r = await read(since, Math.max(want, TEXT_MIN_BYTES));
    let text = r.text ?? '';
    let later = s.raw;
    if (r.next > s.from) {
      text = utf8Prefix(text, want); // fewer than 4 bytes were left: the route read past the boundary
    } else if (r.next < s.from && s.from - r.next < TEXT_MIN_BYTES) {
      const held = s.from - r.next;
      const fix = await read(r.next, TEXT_MIN_BYTES);
      const code = (fix.text ?? '').codePointAt(0);
      if (code != null && code !== 0xfffd) {
        const ch = String.fromCodePoint(code);
        const orphans = utf8Length(ch) - held;
        if (orphans > 0 && later.startsWith('\ufffd'.repeat(orphans))) {
          later = later.slice(orphans);
          text += ch;
        }
      }
    }
    s.raw = text + later;
    s.from = r.since;
    return view();
  }

  // A read that fails part of the way leaves what was read before it in place: view() then says how far it got.
  async function later() {
    await forward(s.to + documentMax);
    return view();
  }

  return { open, earlier, later, view };
}

// ---- small pieces -----------------------------------------------------------------------------

const SVG_NS = 'http://www.w3.org/2000/svg';
// The viewer's own 16 px line icons (dom.js's set has no picture, lock or
// download). Shape data only: [tag, attributes].
const ICONS = {
  image: [['rect', { x: 2, y: 3, width: 12, height: 10, rx: 1.5 }], ['circle', { cx: 5.6, cy: 6.4, r: 1 }], ['path', { d: 'M2.5 11.5l3.4-3 2.4 2 2.2-1.6 3 2.6' }]],
  file: [['path', { d: 'M4 1.5h5l3 3v10H4zM9 1.5v3h3M6 8h4M6 10.5h4' }]],
  folder: [['path', { d: 'M1.5 4v8.5h13v-7H8L6.5 3.5h-5z' }]],
  json: [['path', { d: 'M6 2.5c-1.5 0-2 .7-2 2v2c0 .8-.5 1.5-1.5 1.5C3.5 8 4 8.7 4 9.5v2c0 1.3.5 2 2 2M10 2.5c1.5 0 2 .7 2 2v2c0 .8.5 1.5 1.5 1.5-1 0-1.5.7-1.5 1.5v2c0 1.3-.5 2-2 2' }]],
  patch: [['path', { d: 'M4.5 2.5v5M2 5h5M9 11.5h5M11.5 2.5l-7 11' }]],
  markdown: [['rect', { x: 1.5, y: 3.5, width: 13, height: 9, rx: 1.5 }], ['path', { d: 'M4 10.5v-5l2 2.5 2-2.5v5M11.5 5.5v4.5M10 8.5l1.5 1.5L13 8.5' }]],
  log: [['rect', { x: 1.5, y: 2.5, width: 13, height: 11, rx: 1.5 }], ['path', { d: 'M4.5 6l2 2-2 2M8.5 10.5h3' }]],
  copy: [['rect', { x: 5.5, y: 5.5, width: 8, height: 8, rx: 1 }], ['path', { d: 'M3.5 10.5h-1v-8h8v1' }]],
  external: [['path', { d: 'M9 2.5h4.5V7M13.5 2.5l-6 6M11.5 9.5v4h-9v-9h4' }]],
  download: [['path', { d: 'M8 2v8M4.5 7L8 10.5 11.5 7M2.5 13.5h11' }]],
  left: [['path', { d: 'M10 3L5 8l5 5' }]],
  right: [['path', { d: 'M6 3l5 5-5 5' }]],
  up: [['path', { d: 'M8 13V3M4 7l4-4 4 4' }]],
  down: [['path', { d: 'M8 3v10M4 9l4 4 4-4' }]],
  list: [['path', { d: 'M5.5 4h8M5.5 8h8M5.5 12h8M2.5 4h.01M2.5 8h.01M2.5 12h.01' }]],
  missing: [['circle', { cx: 8, cy: 8, r: 6 }], ['path', { d: 'M6.3 6.2a1.8 1.8 0 1 1 2.6 1.6c-.6.4-.9.8-.9 1.5M8 11.6h.01' }]],
  warn: [['path', { d: 'M8 2L1.5 13.5h13zM8 6.5V10M8 12h.01' }]],
  lock: [['rect', { x: 3.5, y: 7.5, width: 9, height: 6.5, rx: 1 }], ['path', { d: 'M5.5 7.5v-2a2.5 2.5 0 0 1 5 0v2' }]],
  box: [['path', { d: 'M2.5 5L8 2l5.5 3v6L8 14l-5.5-3zM2.5 5L8 8l5.5-3M8 8v6' }]],
  monitor: [['rect', { x: 1.5, y: 2.5, width: 13, height: 8.5, rx: 1 }], ['path', { d: 'M5.5 14h5M8 11v3' }]],
};
const TYPE_ICON = { dir: 'folder', url: 'external', markdown: 'markdown', log: 'log', json: 'json', patch: 'patch', unknown: 'box', pdf: 'file', text: 'file', csv: 'file', html: 'file', video: 'box', audio: 'box' };

function ic(name) {
  const svg = document.createElementNS(SVG_NS, 'svg');
  svg.setAttribute('viewBox', '0 0 16 16');
  svg.setAttribute('aria-hidden', 'true');
  svg.setAttribute('class', 'viewer-ic');
  for (const [tag, attrs] of ICONS[name] ?? ICONS.file) {
    const shape = document.createElementNS(SVG_NS, tag);
    for (const [k, v] of Object.entries(attrs)) shape.setAttribute(k, String(v));
    svg.append(shape);
  }
  return svg;
}

const typeIcon = (type) => ic(TYPE_ROWS.some((r) => r.id === type.id && r.renderer === 'image') ? 'image' : TYPE_ICON[type.id] ?? 'file');
const fmtInt = (n) => Math.round(n).toLocaleString('en-US').replace(/,/g, '\u00a0');
const plural = (n, one, many = `${one}s`) => `${fmtInt(n)} ${n === 1 ? one : many}`;

// Where an attachment came from, read off its url (it has no path to show).
function attachmentOrigin(url) {
  const m = /^\/api\/(inbox|channels)\/([^/]+)\/(?:messages|posts)\/[^/]+\/attachments\/(\d+)$/.exec(url);
  if (!m) return 'Attachment';
  return `${m[1] === 'inbox' ? 'Thread' : 'Channel'} ${m[2]} · attachment ${Number(m[3]) + 1}`;
}

// Can this page draw a PDF in a frame? navigator.pdfViewerEnabled is the browsers' own answer (Chromium, WebView2); a
// browser that predates it is asked for the application/pdf plug-in entry. Anything else: no, and the viewer says so.
export function pdfInlineSupported() {
  const nav = typeof navigator === 'undefined' ? null : navigator;
  if (!nav) return false;
  if (typeof nav.pdfViewerEnabled === 'boolean') return nav.pdfViewerEnabled;
  return Boolean(nav.mimeTypes?.['application/pdf']);
}

// "Open in browser" on an HTML file. The desktop shell marks every document it loads with
// window.__kaarneShellOpenHtml = 1 (desktop/src-tauri/src/main.rs shell_guard_js); a plain browser tab has no such mark,
// so the button is never offered there. The mark is only a hint: the shell itself decides what it opens.
const SHELL_NAMES = { mark: '__kaarneShellOpenHtml', path: '/__kaarne-shell/open-html', event: 'kaarne-shell-open-html' };
export function shellOpenHtmlNames() {
  if (typeof window === 'undefined') return null;
  return window?.[SHELL_NAMES.mark] === 1 ? SHELL_NAMES : null;
}
export function shellCanOpenHtml() {
  return shellOpenHtmlNames() !== null;
}
// The page has no IPC to the shell; it asks the way the shell's own scripts do (a same-origin navigation to a
// shell pseudo-path that the shell cancels before it reaches the daemon). The token goes with it because the
// shell checks the path against /api/content/file itself, as this user, and holds no credential of its own.
// The answer comes back as the shell's window event ({ ok, reason }).
export function askShellToOpenHtml(path) {
  const query = `path=${encodeURIComponent(path)}&token=${encodeURIComponent(getToken() ?? '')}`;
  location.assign(`${location.origin}${(shellOpenHtmlNames() ?? SHELL_NAMES).path}?${query}`);
}
export const isHtmlPath = (path) => typeof path === 'string' && /\.html?$/i.test(path);

// 75.4 s -> "1:15", 3725 s -> "1:02:05": the length of a clip in the header.
function fmtClock(seconds) {
  const total = Math.max(0, Math.round(seconds));
  const h = Math.floor(total / 3600);
  const m = Math.floor((total % 3600) / 60);
  const sec = String(total % 60).padStart(2, '0');
  return h ? `${h}:${String(m).padStart(2, '0')}:${sec}` : `${m}:${sec}`;
}

// Save bytes the user asked for: an object URL on a detached <a download> (views/attachmentsView.js's way).
function saveBlob(blob, name) {
  const objectUrl = URL.createObjectURL(blob);
  const a = el('a', { href: objectUrl, download: name });
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(objectUrl), 60000);
}

const JSON_TOKEN_RE = /("(?:[^"\\]|\\.)*")(\s*:)?|(-?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)|\b(true|false|null)\b|([{}[\],:])/g;
// One line of JSON -> text and token spans (the dashboard's .tok-* colours; a key is a string followed by ':').
function jsonLineNodes(line) {
  const out = [];
  let last = 0;
  for (const m of line.matchAll(JSON_TOKEN_RE)) {
    if (m.index > last) out.push(line.slice(last, m.index));
    if (m[1] != null) {
      out.push(el('span', { class: m[2] != null ? 'viewer-tok-key' : 'tok-str' }, m[1]));
      if (m[2] != null) out.push(el('span', { class: 'tok-punct' }, m[2]));
    } else if (m[3] != null) out.push(el('span', { class: 'tok-num' }, m[3]));
    else if (m[4] != null) out.push(el('span', { class: 'tok-kw' }, m[4]));
    else out.push(el('span', { class: 'tok-punct' }, m[5]));
    last = m.index + m[0].length;
  }
  if (last < line.length) out.push(line.slice(last));
  return out;
}

function splitLines(text) {
  const lines = String(text).split('\n');
  if (lines.length > 1 && lines[lines.length - 1] === '') lines.pop();
  return lines;
}

const isTyping = (target) => ['INPUT', 'TEXTAREA', 'SELECT'].includes(target?.tagName) || target?.isContentEditable === true;
const isPlainClick = (ev) => !(ev.defaultPrevented || ev.button > 0 || ev.ctrlKey || ev.metaKey || ev.shiftKey || ev.altKey);

// app.js hands in its openInTab once at boot (as ui/notifyTab.js's setNotifyOpener): "Open in tab" then works
// for every caller of openViewer(), with or without a ctx.
let tabOpener = null;
export function setViewerTabOpener(fn) { tabOpener = typeof fn === 'function' ? fn : null; }

// ---- the component ----------------------------------------------------------------------------

// createViewer({ inPlace, openTab, onShow, io }) -> { node, show(ref, { set, index, folder }), step(delta), handleKey(ev), current(), destroy() }
//   inPlace   true (the modal): a folder entry or a #/view link inside the content is shown in THIS viewer;
//             false (the route): they are plain links, and the tab or the address navigates
//   openTab   (hash, title) -> void; given, the header offers "Open in tab"
//   openWindow (hash, title) -> void; given, the header offers "Open in window" beside it
//   onShow    ({ ref, type }) -> void, each time another reference is shown (the host's title)
//   io        { json(url), blob(url) } — a unit test's stand-in for states the mock does not have; default api.js itself
//   openHtml  (path) -> void: "Open in browser" on an HTML file with a local path; default askShellToOpenHtml when the
//             desktop shell marks the page (shellCanOpenHtml), else none — null turns it off
//   store     the Storage the Interactive folders are remembered in; default this browser's localStorage
//   interactiveBlock () -> reason | null: why this browser cannot run Interactive; default interactiveEngineBlock
//   secureContext () -> boolean: whether this page is a secure context; default the browser's isSecureContext
//             (true where there is none: a unit test, so a test says false to try the other side)
export function createViewer({ inPlace = false, openTab = null, openWindow = null, onShow = null, io = null, openHtml = undefined, store = undefined, interactiveBlock = interactiveEngineBlock, secureContext = pageIsSecureContext } = {}) {
  const tx = () => io ?? apiTransport;
  const folderStore = () => {
    if (store !== undefined) return store;
    try { return typeof localStorage === 'undefined' ? null : localStorage; } catch { return null; }
  };
  let seq = 0;
  let cleanup = null; // the current renderer's own teardown
  // Object URLs made for the view on screen; revoked when it is replaced or the viewer is destroyed. The media type
  // comes from the type table, not from the response: an attachment's svg is served as opaque bytes.
  const urls = new Set();
  function objectUrl(part, mediaType) {
    const url = URL.createObjectURL(new Blob([part], { type: mediaType }));
    urls.add(url);
    return url;
  }
  function revokeUrls() {
    for (const url of urls) URL.revokeObjectURL(url);
    urls.clear();
  }
  // The Balanced view the frame on screen is pointed at (an id the daemon holds in memory). Dropped when the
  // viewer shows something else, leaves Balanced or closes; a drop that fails is of no consequence (it idles out).
  let liveView = null;
  function dropView(id = liveView, opts = undefined) {
    if (!id) return;
    if (id === liveView) liveView = null;
    try { Promise.resolve(tx().dropView?.(id, opts)).catch(() => {}); } catch { /* no way to drop it */ }
  }
  // Chromium keeps a frame's address in its session-restore file, so the view's id outlives the viewer
  // there. It cannot be kept out of it from a page, so the address is made worthless instead: when the page goes away (tab or
  // window closed, a reload, a navigation to another site) the view is dropped, and a restored address lands on the 404 an
  // ended view gets. A page going into the back/forward cache (event.persisted) is coming back as it was: its view stays.
  // The drop is a keepalive DELETE (api.js sends it, with the same headers as every call), which the browser lets finish
  // after the page is gone. Should it still not arrive (a crash), the idle window and the absolute lifetime end the view.
  const onPageHide = (e) => {
    if (e?.persisted || !liveView) return;
    dropView(liveView, { keepalive: true });
  };
  const hasWindow = typeof window !== 'undefined' && typeof window.addEventListener === 'function';
  if (hasWindow) window.addEventListener('pagehide', onPageHide);
  // folders: the folder listings the reference was reached through, outermost first — the way back (show()'s `folder`).
  const cur = { ref: null, type: typeOf(null), set: [], index: -1, folders: [], state: 'loading', path: null, size: null, extra: '', roots: null, text: null, wiki: null };

  // -- header (two lines; built once, so a button keeps the focus while the content changes) --
  const icoSlot = el('span', { class: 'viewer-ico' });
  const nameEl = el('h2', { class: 'viewer-name' });
  const toolsSlot = el('div', { class: 'viewer-tools' });
  const prevBtn = el('button', { class: 'btn btn-small viewer-btn viewer-btn-icon', type: 'button', 'aria-label': 'Previous', title: 'Previous (←)', onclick: () => step(-1) }, ic('left'));
  const nextBtn = el('button', { class: 'btn btn-small viewer-btn viewer-btn-icon', type: 'button', 'aria-label': 'Next', title: 'Next (→)', onclick: () => step(1) }, ic('right'));
  // Back to the folder listing a file (or a sub-folder) was opened from: left of ‹ ›, there only when there is one.
  const folderBtn = el('button', { class: 'btn btn-small viewer-btn viewer-btn-icon viewer-folder-btn', type: 'button', 'aria-label': 'Back to the folder', onclick: () => backToFolder() }, ic('list'));
  folderBtn.hidden = true;
  const countEl = el('span', { class: 'viewer-set-count', 'aria-live': 'polite' });
  const setBox = el('div', { class: 'viewer-set', role: 'group', 'aria-label': 'Position in the set' }, prevBtn, countEl, nextBtn);
  const tabBtn = openTab
    ? el('button', { class: 'btn btn-small viewer-btn', type: 'button', onclick: () => { if (cur.ref) openTab(viewHash(cur.ref), displayName(cur.ref)); } }, ic('external'), el('span', { class: 'viewer-btn-label' }, 'Open in tab'))
    : null;
  const windowBtn = openWindow
    ? el('button', { class: 'btn btn-small viewer-btn viewer-window-btn', type: 'button', title: 'Open this in its own window', onclick: () => { if (cur.ref) openWindow(viewHash(cur.ref), displayName(cur.ref)); } }, ic('monitor'), el('span', { class: 'viewer-btn-label' }, 'Open in window'))
    : null;
  const downloadBtn = el('button', { class: 'btn btn-small viewer-btn', type: 'button', onclick: () => download() }, ic('download'), el('span', { class: 'viewer-btn-label' }, 'Download'));
  const metaEl = el('span', { class: 'viewer-meta' });
  const pathEl = el('span', { class: 'viewer-path' });
  const copyPathBtn = copyButton(() => cur.path ?? '', 'Copy path');
  const copyLinkBtn = copyButton(() => cur.ref?.url ?? '', 'Copy link');
  for (const b of [copyPathBtn, copyLinkBtn]) b.classList.add('viewer-btn', 'viewer-copy');
  const head = el('header', { class: 'viewer-head' },
    el('div', { class: 'viewer-head-main' }, icoSlot, nameEl, toolsSlot, folderBtn, setBox, tabBtn, windowBtn, downloadBtn),
    el('div', { class: 'viewer-head-where' }, metaEl, pathEl, copyPathBtn, copyLinkBtn));
  const body = el('div', { class: 'viewer-body', tabindex: '-1' });
  const footLeft = el('span', { class: 'viewer-foot-left' });
  const footRight = el('span', { class: 'viewer-foot-right' });
  const footAct = el('span', { class: 'viewer-foot-act' }); // a control that goes with the right side's words (Forget)
  const foot = el('footer', { class: 'viewer-foot' }, footLeft, footRight, footAct);
  const node = el('div', { class: 'viewer', 'data-state': 'loading' }, head, body, foot);

  // A header button that cannot act is aria-disabled, never `disabled`: a disabled button that holds the focus drops
  // it to <body> (outside the dialog) and swallows the next key press. Each handler checks for itself.
  const setOff = (btn, off) => btn.setAttribute('aria-disabled', off ? 'true' : 'false');

  function canDownload() {
    const { ref, type, state } = cur;
    if (!ref || ref.kind === 'url' || ref.dir || type.id === 'dir') return false;
    if (state === 'missing' || state === 'denied' || state === 'device_refused' || state === 'elsewhere' || state === 'too_large' || state === 'loading') return false;
    if (ref.kind === 'attachment') return true;
    if (cur.text) return true;
    return Boolean(cur.path) && type.known; // the content route serves the types of the table and nothing else
  }

  function paintHeader() {
    const { ref, type } = cur;
    // Which header control holds the focus — read BEFORE any of them is hidden: a browser stops naming a control as the
    // active element the moment it is hidden (it answers <body>), so asking afterwards finds nothing to move.
    const held = head.contains(document.activeElement) ? document.activeElement : null;
    replace(icoSlot, typeIcon(type));
    const name = displayName(ref);
    nameEl.textContent = name;
    nameEl.setAttribute('title', name);
    const size = cur.size ?? ref?.bytes ?? null;
    const parts = [type.label];
    if (size != null && type.id !== 'dir') parts.push(fmtBytes(size));
    if (cur.extra) parts.push(cur.extra);
    metaEl.textContent = ref ? parts.join(' · ') : '';
    metaEl.classList.toggle('viewer-meta-warn', cur.state === 'too_large');
    let where = '';
    if (ref?.kind === 'attachment') where = attachmentOrigin(ref.url);
    else if (ref?.kind === 'url') where = ref.url;
    else if (cur.path) where = cur.path;
    else if (ref?.kind === 'repo') where = `repository ${ref.repoId} · ${ref.repoPath}`;
    pathEl.textContent = where;
    pathEl.setAttribute('title', where);
    pathEl.classList.toggle('viewer-path-source', ref?.kind === 'attachment');
    copyPathBtn.hidden = !cur.path;
    copyLinkBtn.hidden = ref?.kind !== 'url';
    const folder = cur.folders[cur.folders.length - 1] ?? null;
    folderBtn.hidden = !folder;
    folderBtn.setAttribute('title', folder ? `Back to ${displayName(folder)} (the folder listing)` : '');
    const total = cur.set.length;
    setBox.hidden = total < 2;
    if (total >= 2) {
      replace(countEl, el('b', {}, String(cur.index + 1)), ` / ${total}`);
      setOff(prevBtn, cur.index <= 0);
      setOff(nextBtn, cur.index >= total - 1);
    }
    if (tabBtn) setOff(tabBtn, !ref);
    if (windowBtn) setOff(windowBtn, !ref);
    setOff(downloadBtn, !canDownload());
    // A header control that was just hidden (Copy path on a reference with no path, ‹ › when the set is gone, the way
    // back at the listing it led to) must not keep the focus: a hidden element drops it to <body>.
    if (held && (held.hidden || held.parentNode?.hidden)) body.focus({ preventScroll: true });
  }

  function setFoot(left = '', right = '', ...actions) {
    footLeft.textContent = left;
    footRight.textContent = right;
    if (right) footRight.setAttribute('title', right); else footRight.removeAttribute('title');
    swap(footAct, ...actions);
    footAct.hidden = actions.length === 0;
    foot.hidden = !left && !right && actions.length === 0;
  }

  // What is drawn under the header is replaced on every step, and a control that goes with it (Fit / 1:1, a
  // folder entry, Try again) may be holding the focus. The focus then moves to the content area — never to
  // <body>, which in the modal is outside the dialog: Esc and ← → would no longer be heard.
  function swap(slot, ...nodes) {
    const held = slot.contains(document.activeElement);
    replace(slot, ...nodes);
    if (held && !node.contains(document.activeElement)) body.focus({ preventScroll: true });
  }

  function setTools(...nodes) { swap(toolsSlot, ...nodes); }

  function setBody(state, content) {
    cur.state = state;
    node.setAttribute('data-state', state);
    node.setAttribute('data-type', cur.type.id);
    swap(body, content);
    paintHeader();
  }

  // -- the state panel: the one drawing of every non-content state --
  function showState(state, detail = {}) {
    const def = VIEWER_STATES[state];
    const t = cur.type;
    const noun = t.id === 'pdf' ? 'PDF' : t.known ? `${t.label.toLowerCase()} file` : t.ext ? `.${t.ext} file` : 'file';
    const d = { path: cur.path, noun, evidence: cur.roots?.evidence ?? null, ...detail };
    setTools();
    setFoot();
    cur.state = state; // canDownload() below reads it
    const actions = [];
    if ((state === 'unsupported' || state === 'no_inline') && canDownload()) {
      const size = cur.size ?? cur.ref?.bytes ?? null;
      actions.push(el('button', { class: 'btn btn-primary viewer-btn', type: 'button', onclick: () => download() }, ic('download'), size != null ? `Download · ${fmtBytes(size)}` : 'Download'));
    }
    if (state === 'failed') actions.push(el('button', { class: 'btn viewer-btn', type: 'button', onclick: () => show(cur.ref, { set: cur.set, index: cur.index, folder: cur.folders }) }, 'Try again'));
    if (state === 'external') {
      actions.push(el('a', { class: 'btn btn-primary viewer-btn', href: cur.ref.url, target: '_blank', rel: 'noopener noreferrer' }, ic('external'), 'Open the link'));
      actions.push(copyButton(() => cur.ref?.url ?? '', 'Copy link'));
    } else if (cur.path && state !== 'loading') {
      actions.push(copyButton(() => cur.path ?? '', 'Copy path'));
    }
    const text = def.text(d);
    const shownPath = state === 'external' ? cur.ref.url : state === 'loading' ? null : cur.path;
    setBody(state, el('div', { class: `viewer-state${def.tone ? ` viewer-state-${def.tone}` : ''}`, role: state === 'loading' ? 'status' : null },
      def.icon ? el('span', { class: 'viewer-state-glyph' }, ic(def.icon)) : null,
      el('h3', { class: 'viewer-state-title' }, def.title(d)),
      text ? el('p', { class: 'viewer-state-text' }, text) : null,
      shownPath ? el('div', { class: 'viewer-state-path' }, shownPath) : null,
      actions.length ? el('div', { class: 'viewer-state-actions' }, actions) : null));
  }

  // -- renderers --------------------------------------------------------------------------------

  function showImage(my, blob) {
    if (my !== seq) return;
    const src = objectUrl(blob, cur.type.mediaType);
    cur.size = blob.size;
    const img = el('img', { class: 'viewer-image-img', alt: displayName(cur.ref) });
    const well = el('div', { class: 'viewer-image', 'data-zoom': 'fit' }, img);
    const fitBtn = el('button', { type: 'button', role: 'radio', 'aria-checked': 'true', onclick: () => zoom('fit') }, 'Fit');
    const fullBtn = el('button', { type: 'button', role: 'radio', 'aria-checked': 'false', onclick: () => zoom('full') }, '1:1');
    function fitLabel() {
      const pct = img.naturalWidth ? Math.round((img.clientWidth / img.naturalWidth) * 100) : 100;
      fitBtn.textContent = well.getAttribute('data-zoom') === 'fit' && pct > 0 && pct < 100 ? `Fit · ${pct} %` : 'Fit';
    }
    function zoom(mode) {
      well.setAttribute('data-zoom', mode);
      fitBtn.setAttribute('aria-checked', mode === 'fit' ? 'true' : 'false');
      fullBtn.setAttribute('aria-checked', mode === 'full' ? 'true' : 'false');
      fitLabel();
    }
    img.addEventListener('load', () => {
      if (my !== seq) return;
      cur.extra = `${img.naturalWidth} × ${img.naturalHeight}`;
      paintHeader();
      fitLabel();
    });
    img.addEventListener('error', () => {
      if (my === seq) showState('failed', { message: 'The file was read, but it could not be drawn as a picture.' });
    });
    const observer = typeof ResizeObserver === 'function' ? new ResizeObserver(fitLabel) : null;
    observer?.observe(well);
    cleanup = () => observer?.disconnect();
    setTools(el('div', { class: 'viewer-seg', role: 'radiogroup', 'aria-label': 'Zoom' }, fitBtn, fullBtn));
    setFoot();
    setBody('ready', well);
    img.setAttribute('src', src);
  }

  // A PDF is drawn by the browser's own viewer in a frame WITHOUT a sandbox attribute (Chromium refuses its PDF viewer in
  // a sandboxed frame). It is an object URL of the file's own bytes: the page CSP's `frame-src 'self' blob:` allows it.
  function showPdf(my, blob) {
    if (my !== seq) return;
    cur.size = blob.size;
    const frame = el('iframe', { class: 'viewer-frame viewer-frame-pdf', title: displayName(cur.ref), src: objectUrl(blob, 'application/pdf') });
    setTools();
    setFoot();
    setBody('ready', frame);
  }

  // Audio and video: the browser's own controls over an object URL (`media-src blob:`). A file the browser cannot play
  // (a codec or container it lacks) is said so, not left as a dead player.
  function showMedia(my, blob) {
    if (my !== seq) return;
    cur.size = blob.size;
    const kind = cur.type.renderer; // 'video' | 'audio'
    const player = el(kind, { class: `viewer-${kind}`, controls: true, preload: 'metadata', 'aria-label': displayName(cur.ref) });
    player.addEventListener('loadedmetadata', () => {
      if (my !== seq) return;
      const parts = [];
      if (Number.isFinite(player.duration) && player.duration > 0) parts.push(fmtClock(player.duration));
      if (kind === 'video' && player.videoWidth) parts.push(`${player.videoWidth} × ${player.videoHeight}`);
      cur.extra = parts.join(' · ');
      paintHeader();
    });
    player.addEventListener('error', () => {
      if (my === seq) showState('failed', { message: 'The file was read, but this window could not play it (the codec or container is one it does not have).' });
    });
    setTools();
    setFoot();
    setBody('ready', el('div', { class: 'viewer-media' }, player));
    player.setAttribute('src', objectUrl(blob, cur.type.mediaType));
  }

  // "Open in browser": only for a file with a local path whose last extension is .html / .htm, and only
  // where the host can do it (the desktop shell). The shell answers with the window event below.
  function openInBrowserButton(my) {
    const opener = openHtml !== undefined ? openHtml : (shellCanOpenHtml() ? askShellToOpenHtml : null);
    const path = cur.path;
    if (typeof opener !== 'function' || !path || !isHtmlPath(path)) return null;
    return el('button', {
      class: 'btn btn-small viewer-btn viewer-open-browser', type: 'button',
      title: 'Open this file in your default browser, with its own styles and scripts',
      onclick: () => {
        const target = typeof window !== 'undefined' ? window : null;
        const answerEvent = (shellOpenHtmlNames() ?? SHELL_NAMES).event;
        const onAnswer = (ev) => {
          target?.removeEventListener?.(answerEvent, onAnswer);
          if (my !== seq) return;
          const ok = ev?.detail?.ok === true;
          const reason = typeof ev?.detail?.reason === 'string' ? ev.detail.reason : '';
          footRight.textContent = ok ? 'opened in your default browser' : `not opened: ${reason || 'the desktop app refused it'}`;
        };
        target?.addEventListener?.(answerEvent, onAnswer);
        opener(path);
      },
    }, ic('external'), el('span', { class: 'viewer-btn-label' }, 'Open in browser'));
  }

  // HTML: drawn in <iframe sandbox=""> — an empty sandbox is every restriction at once: no script, no same origin, no
  // form, no popup, no navigation out. The page CSP applies to the frame as well (a blob: document inherits it). The
  // source is one click away; a document larger than a document read loads is shown as source only, and says so — it is
  // drawn once "Load more" has read it whole. A blob: document has no folder, so the file's sibling styles and scripts
  // are never loaded; the foot says so, and the desktop app offers the whole page in the browser (openInBrowserButton).
  //
  // Three modes, Source | Balanced | Interactive. Balanced opens first, for a file with a local path: the
  // viewer asks the daemon for a view of it (POST /api/content/views) and points the frame at the view's url, so the page
  // finds its sibling styles, pictures and fonts in its own folder; scripts are never run (the sandbox) and the daemon's
  // own header set decides what else loads. The view's address goes to the frame ONLY: the daemon answers a page just to an
  // iframe, and "Open in browser" never hands it out. Where there is no view to have — an attachment (no local path) or a
  // daemon without the route — the frame is the bare one over a blob: document, as before, and the foot says why.
  //
  // INTERACTIVE: the page's scripts
  // run, entered by a click, never by default. The view is made with mode 'interactive' (the daemon's Interactive policy on
  // the page: scripts and styles of its own folder, no connection, no form, popup, frame or worker) and the frame is
  // <iframe sandbox="allow-scripts"> — NEVER allow-same-origin: the page has an origin of its own and cannot read Kaarne or
  // the token (the attribute is mandatory, the header alone is not enough). It may still signal out (WebRTC,
  // script-made connection hints: no engine closes them), and the foot says so in those words. The click remembers the
  // file's folder in this browser; a file of a remembered folder opens in Interactive and the foot says why, with
  // Forget. Interactive is shown disabled, with the reason, where it cannot be had: a browser interactiveBlock() refuses, or
  // a Kaarne that makes no Interactive view (no view route, or one that knows Balanced only).
  const HTML_VIEW_PATH = /\.(?:html?|xhtml)$/i;
  const INTERACTIVE_FOOT = 'isolated, cannot read Kaarne or the token, may still signal out';
  const HINTS_FOOT = 'external connection hints in the page are not blocked';
  // The daemon serves a view only to peers of the class
  // that made it and for 30 minutes at most, so what the page signals out cannot reach the folder from the network; it can
  // from this computer. The foot says so, in Interactive (the one mode whose page can signal).
  const RESIDUAL_FOOT = 'a program on this computer that learns the view address can read this folder and its sub-folders until the view ends (30 minutes at most)';
  // A view ends 30 minutes after it was made, or after 10 minutes with no request; the frame is then pointed at a new one.
  const RENEWED_FOOT = 'a new view: the last one ended (a view lasts 30 minutes at most, 10 without use)';
  // Said in the foot when an Interactive view ended and Balanced took its place.
  const ENDED_INTERACTIVE = 'the Interactive view ended (a view lasts 30 minutes at most): click Interactive to run the page again';
  // The Interactive frame's sandbox: scripts, nothing else -- never allow-same-origin.
  const INTERACTIVE_SANDBOX = 'allow-scripts';
  const NO_INTERACTIVE_VIEW = 'this Kaarne makes no Interactive view';
  const BARE_HTML_FOOT = 'drawn in a sandbox: sibling styles and scripts are not loaded; no scripts, no forms, no links out';
  const NO_VIEW_ROUTE = 'Balanced is not available from this Kaarne (it has no view route)';
  // Over plain http to a LAN address or a host name the browser sends no Sec-Fetch-Dest, so a view's frame would show
  // the daemon's 404. No view is made; the bare frame is drawn and the foot says why.
  const INSECURE_ORIGIN = 'Balanced and Interactive need a secure page (https or localhost); this address is plain http';
  const scriptsIn = (text) => /<script[\s>/]/i.test(text);
  // A view url the frame may be pointed at: an address on this origin, never another site's and never a script.
  const safeViewUrl = (u) => typeof u === 'string' && /^\/(?![/\\])[^\s\\]*$/.test(u);

  function showHtml(my, doc, pager = null) {
    if (!doc.whole) {
      cur.extra = 'too large to draw';
      showDocument(my, pager, doc, (v) => listing(v.text), {
        partial: (v) => [`The first ${fmtBytes(v.to)} of ${fmtBytes(v.size)} · source only`, 'a document is drawn only when it is loaded whole'],
        whenWhole: (v) => { cur.extra = ''; showHtml(my, v); },
      });
      return;
    }
    const lines = plural(splitLines(doc.text).length, 'line');
    const wholeFoot = `${lines} · whole file`;
    const bareFrame = () => el('iframe', { class: 'viewer-frame viewer-frame-html', sandbox: '', title: displayName(cur.ref), referrerpolicy: 'no-referrer', src: objectUrl(doc.text, 'text/html;charset=utf-8') });
    const open = openInBrowserButton(my);
    const withOpen = (seg) => (open ? setTools(seg, open) : setTools(seg));

    // No local path (an attachment, a repository with no checkout here): there is no folder to give a view of. The bare
    // frame, as before: Rendered | Source.
    if (!cur.path || !HTML_VIEW_PATH.test(cur.path)) {
      const buttons = {
        rendered: el('button', { type: 'button', role: 'radio', 'aria-checked': 'true', onclick: () => pickBare('rendered') }, 'Rendered'),
        source: el('button', { type: 'button', role: 'radio', 'aria-checked': 'false', onclick: () => pickBare('source') }, 'Source'),
      };
      const pickBare = (mode) => {
        for (const [m, b] of Object.entries(buttons)) b.setAttribute('aria-checked', m === mode ? 'true' : 'false');
        if (mode === 'source') showText(my, null, doc, { keepTools: true });
        else {
          setFoot(wholeFoot, BARE_HTML_FOOT);
          setBody('ready', bareFrame());
        }
      };
      withOpen(el('div', { class: 'viewer-seg', role: 'radiogroup', 'aria-label': 'View' }, buttons.rendered, buttons.source));
      pickBare('rendered');
      return;
    }

    const folder = htmlFolderOf(cur.path);
    const buttons = {
      source: el('button', { type: 'button', role: 'radio', 'aria-checked': 'false', onclick: () => pick('source') }, 'Source'),
      balanced: el('button', { type: 'button', role: 'radio', 'aria-checked': 'false', onclick: () => pick('balanced') }, 'Balanced'),
      // aria-disabled (not `disabled`, which would drop the focus) when it cannot be had, the reason in its title.
      interactive: el('button', {
        type: 'button', role: 'radio', 'aria-checked': 'false',
        onclick: () => {
          if (interactiveOff) { footRight.textContent = `Interactive is not available: ${interactiveOff}`; return; }
          pick('interactive', { clicked: true });
        },
      }, 'Interactive'),
    };
    let interactiveOff = null; // why Interactive cannot be had here, or null
    const offInteractive = (why) => {
      interactiveOff = why;
      const b = buttons.interactive;
      b.setAttribute('aria-disabled', why ? 'true' : 'false');
      b.classList.toggle('viewer-seg-off', Boolean(why));
      b.setAttribute('title', why ? `Interactive is not available: ${why}` : `Run the page's scripts: ${INTERACTIVE_FOOT}`);
    };
    let engineOff = null;
    try { engineOff = interactiveBlock ? interactiveBlock() : null; } catch { engineOff = null; }
    let secure = true;
    try { secure = secureContext ? secureContext() !== false : true; } catch { secure = true; }
    offInteractive(secure ? engineOff : (engineOff || INSECURE_ORIGIN));
    const forgetBtn = () => el('button', {
      type: 'button', class: 'btn btn-small viewer-btn viewer-forget',
      title: 'Forget Interactive for this folder in this browser: its pages open in Balanced again',
      onclick: () => { forgetInteractive(folderStore(), folder); pick('balanced'); },
    }, 'Forget');
    const remembered = () => interactiveRemembered(folderStore(), folder);

    let picked = 0; // each pick supersedes the one before it, whatever its request is still doing
    // The daemon answers an ended view (endsAt, or the idle window -- expiresAt minus now when it was
    // made -- since the frame's last load) with the 404 an unknown id gets, and the frame would show it. A frame that loads a
    // document after its view ended is showing that 404: the viewer asks for a new view of the same file in the same mode,
    // ONCE (the new frame's own first load is never checked), and points a new frame at it. The first load of a frame is
    // its page, made while the view was live.
    const renewWhenEnded = (view, mode, opts, mine) => {
      const ends = Date.parse(view?.endsAt);
      const idle = Date.parse(view?.expiresAt) - Date.now();
      let last = null;
      return () => {
        const now = Date.now();
        const ended = last !== null && ((Number.isFinite(ends) && now >= ends) || (idle > 0 && now - last >= idle));
        last = now;
        if (!ended || mine !== picked || my !== seq) return;
        // An Interactive page can make this load itself, so an ended Interactive
        // view is never renewed by it: Balanced (no script runs) takes its place and the person clicks to run the page again.
        if (mode === 'interactive') pick('balanced', { renewed: true, because: ENDED_INTERACTIVE });
        else pick(mode, { ...opts, renewed: true });
      };
    };
    // opts: clicked (the person chose Interactive now), because (why Balanced is shown instead of a remembered Interactive),
    // renewed (the view before this one ended: renewWhenEnded)
    async function pick(mode, { clicked = false, because = '', renewed = false } = {}) {
      const mine = ++picked;
      for (const m of ['source', 'balanced', 'interactive']) buttons[m].setAttribute('aria-checked', m === mode ? 'true' : 'false');
      dropView(); // leaving a view, or choosing one again, drops the view the frame was on
      if (mode === 'source') { showText(my, null, doc, { keepTools: true }); return; }
      if (!secure) { // No view can be had from here; the bare frame, and the foot says why
        setFoot(wholeFoot, `${INSECURE_ORIGIN}: ${BARE_HTML_FOOT}`);
        setBody('ready', bareFrame());
        return;
      }
      const interactive = mode === 'interactive';
      const label = interactive ? 'Interactive' : 'Balanced';
      let view = null;
      let why = '';
      let status = null;
      try {
        const create = tx().createView;
        if (typeof create === 'function') view = await create(cur.path, mode);
        else why = NO_VIEW_ROUTE;
      } catch (err) {
        status = err?.status ?? null;
        why = stateForStatus(status) === 'missing' ? NO_VIEW_ROUTE : `${label} could not be made (${failureWords(err).replace(/\.$/, '')})`;
      }
      const id = typeof view?.viewId === 'string' && view.viewId ? view.viewId : null;
      if (mine !== picked || my !== seq) { dropView(id); return; }
      if (interactive && (!id || !safeViewUrl(view.url) || view.mode !== 'interactive')) {
        // No Interactive view from this Kaarne: say why, keep the folder's choice, and show Balanced instead.
        dropView(id);
        // 404 / no call: no view route; 400: a Kaarne that makes Balanced views only; a view of another mode: the same.
        const none = why === NO_VIEW_ROUTE || status === 400 || Boolean(id && view.mode !== 'interactive');
        if (none) offInteractive(NO_INTERACTIVE_VIEW);
        pick('balanced', { because: none ? `Interactive is not available: ${NO_INTERACTIVE_VIEW}` : (why || 'Interactive is not available from this Kaarne (its answer named no view)') });
        return;
      }
      if (!id || !safeViewUrl(view.url)) {
        dropView(id);
        if (why === NO_VIEW_ROUTE) offInteractive('this Kaarne has no view route');
        setFoot(wholeFoot, `${why || 'Balanced is not available from this Kaarne (its answer named no view)'}: ${BARE_HTML_FOOT}`);
        setBody('ready', bareFrame());
        return;
      }
      liveView = id;
      if (interactive) {
        const kept = clicked ? rememberInteractive(folderStore(), folder) : remembered();
        const said = [clicked ? `Interactive: ${INTERACTIVE_FOOT}` : `Interactive, as chosen for this folder in this browser: ${INTERACTIVE_FOOT}`, HINTS_FOOT, RESIDUAL_FOOT];
        if (clicked) said.push(kept ? 'remembered for this folder in this browser' : 'not remembered (this browser keeps no storage here)');
        if (renewed) said.unshift(RENEWED_FOOT);
        setFoot(wholeFoot, said.join(' · '), ...(kept ? [forgetBtn()] : []));
        setBody('ready', el('iframe', { class: 'viewer-frame viewer-frame-html', 'data-mode': 'interactive', sandbox: INTERACTIVE_SANDBOX, title: displayName(cur.ref), referrerpolicy: 'no-referrer', src: view.url, onload: renewWhenEnded(view, mode, { clicked, because }, mine) }));
        return;
      }
      const said = ['Balanced: the page with the styles, pictures and fonts of its own folder', HINTS_FOOT];
      if (scriptsIn(doc.text)) said.push('scripts were not run (Interactive runs them)');
      if (because) said.unshift(because);
      if (renewed) said.unshift(RENEWED_FOOT);
      const keep = remembered();
      if (keep && !because) said.push('Interactive is remembered for this folder in this browser');
      setFoot(wholeFoot, said.join(' · '), ...(keep ? [forgetBtn()] : []));
      setBody('ready', el('iframe', { class: 'viewer-frame viewer-frame-html', 'data-mode': 'balanced', sandbox: '', title: displayName(cur.ref), referrerpolicy: 'no-referrer', src: view.url, onload: renewWhenEnded(view, mode, { clicked, because }, mine) }));
    }
    withOpen(el('div', { class: 'viewer-seg', role: 'radiogroup', 'aria-label': 'View' }, buttons.source, buttons.balanced, buttons.interactive));
    if (!secure || !remembered()) pick('balanced');
    else if (engineOff) pick('balanced', { because: `Interactive is remembered for this folder, but ${engineOff}` });
    else pick('interactive');
  }

  // A local link inside a markdown document -> a link to the viewer when the target is inside what this
  // Kaarne serves (a relative link is read against the document's own folder), else plain text with the reason.
  function documentLinks() {
    const base = cur.path ? cur.path.slice(0, cur.path.lastIndexOf('/')) : null;
    return {
      resolve(rawHref) {
        const parsed = parseLocalFileHref(rawHref);
        if (!parsed) return null;
        if (!parsed.absolute && !base) return { unavailable: true, title: 'Not linked: this document has no folder to read a relative path against.' };
        const target = normalizeRef({ kind: 'local', path: parsed.absolute ? parsed.path : `${base}/${parsed.path}` });
        if (!target || locatePath(target.path, cur.roots) === 'outside') {
          // "/api/x", "/docs": a site-relative URL, not a file (render/fileLinks.js keeps the same exception).
          if (parsed.absolute && parsed.path.startsWith('/')) return null;
          return { unavailable: true, title: 'Not linked: this file is outside the folders this Kaarne serves.' };
        }
        return { href: viewHash(target), title: `Open ${target.name} in the viewer` };
      },
    };
  }

  // WIKILINKS: `[[Name]]` and picture embeds in the document on screen. One resolver per document shown (its answers are the
  // daemon's, asked once); the pictures are object URLs of the file's bytes, owned (and revoked) by objectUrl()/revokeUrls() like every
  // other blob here. null for a document with no local path (there is nothing to resolve against) or an `io` without the route.
  function documentWikilinks() {
    const io = tx();
    const from = cur.path;
    if (!from || typeof io.resolve !== 'function') return null;
    if (cur.wiki?.from !== from) {
      cur.wiki = {
        from,
        resolver: createWikiResolver({
          from,
          resolveTargets: (f, targets) => io.resolve(f, targets),
          hrefFor: (path) => { const t = normalizeRef({ kind: 'local', path }); return t ? viewHash(t) : null; },
          pictureUrl: async (path) => {
            const blob = await io.blob(contentFileUrl(path));
            return objectUrl(blob, typeOf({ kind: 'local', path }).mediaType);
          },
        }),
      };
    }
    return cur.wiki.resolver;
  }

  // A drawer: doc -> { node: the element that scrolls, left: what the footer counts }. One per kind of document.
  async function markdownDrawer() {
    const { renderMarkdown } = await import('../render/markdown.js');
    return (doc) => ({
      node: el('div', { class: 'viewer-md' }, renderMarkdown(doc.text, { fileLinks: documentLinks(), wikilinks: documentWikilinks() })),
      left: plural(splitLines(doc.text).length, 'line'),
    });
  }

  function patchDrawer(doc) {
    const parsed = parsePatch(doc.text);
    return {
      node: el('div', { class: 'viewer-scroll' }, renderPatch(parsed)),
      left: `${plural(parsed.lines.length, 'line')} · ${plural(parsed.files, 'file')} · +${fmtInt(parsed.added)} −${fmtInt(parsed.removed)}`,
    };
  }

  // A numbered listing from line 1 (JSON in the dashboard's token colours).
  function listing(text) {
    const lines = splitLines(text);
    const json = cur.type.id === 'json';
    return {
      node: el('div', { class: 'viewer-scroll' },
        el('div', { class: 'viewer-code', role: 'group', 'aria-label': `${cur.type.label} text` }, lines.map((line, i) => el('div', { class: 'viewer-code-line' },
          el('span', { class: 'viewer-code-n', 'aria-hidden': 'true' }, String(i + 1)),
          el('span', { class: 'viewer-code-c' }, json ? jsonLineNodes(line) : line))))),
      left: plural(lines.length, 'line'),
    };
  }

  // A document (markdown, a patch, the source of an HTML document) is drawn from its first byte. One that is larger than
  // a document read (DOCUMENT_MAX_BYTES) is never cut short in silence: what is loaded is drawn, the footer says how
  // much that is, and "Load more" stays in view under it. Each press reads the next DOCUMENT_MAX_BYTES through the
  // 64 KiB ranges and draws the document again from its start, with the reader where they were.
  // opts: partial(v, drawn) -> [left, right] (the footer while it is not whole), whenWhole(v) (takes over once it is).
  function showDocument(my, pager, doc, draw, opts = {}) {
    const partial = opts.partial ?? ((v, drawn) => [`The first ${fmtBytes(v.to)} of ${fmtBytes(v.size)} · ${drawn.left}`, `read in ${fmtBytes(DOCUMENT_MAX_BYTES)} steps`]);
    setTools();
    if (doc.whole || !pager) {
      const drawn = draw(doc);
      setFoot(...(doc.whole ? [drawn.left] : partial(doc, drawn)));
      setBody('ready', drawn.node);
      return;
    }
    const slot = el('div', { class: 'viewer-doc' });
    const note = el('span', { class: 'viewer-earlier-note' });
    const moreBtn = el('button', { class: 'btn btn-small viewer-btn', type: 'button' }, ic('down'), 'Load more');
    const bar = el('div', { class: 'viewer-earlier viewer-more' }, moreBtn, note, el('span', { class: 'viewer-earlier-side' }, 'read from the start'));
    let scroller = null;
    function paint(v) {
      const top = scroller?.scrollTop ?? 0;
      const drawn = draw(v);
      scroller = drawn.node;
      swap(slot, scroller);
      scroller.scrollTop = top; // the text above did not change: the reader stays where they were
      if (!v.hasLater && bar.contains(document.activeElement)) body.focus({ preventScroll: true }); // the bar goes: the focus stays in the viewer
      bar.hidden = !v.hasLater;
      if (v.hasLater) {
        replace(note, 'Showing the first ', el('b', {}, fmtBytes(v.to)), ` of ${fmtBytes(v.size)} — bytes 0 to ${fmtInt(v.to)}. `,
          el('b', {}, fmtBytes(v.size - v.to)), ' after this are not loaded yet.');
      }
      setFoot(...(v.whole ? [drawn.left, 'whole file'] : partial(v, drawn)));
    }
    let busy = false; // a flag, not `disabled`: the button keeps the focus while its requests are out
    moreBtn.addEventListener('click', async () => {
      if (busy) return;
      busy = true;
      moreBtn.setAttribute('aria-busy', 'true');
      const before = pager.view().to;
      let failed = null;
      try {
        await pager.later();
      } catch (e) {
        failed = e;
      } finally {
        busy = false;
        moreBtn.removeAttribute('aria-busy');
      }
      if (my !== seq) return;
      const v = pager.view();
      if (failed) notify(`The rest of ${cur.ref.name} could not be loaded: ${friendlyMessage(failed)}`, { variant: 'warning' });
      else if (v.to === before) notify(`Nothing more of ${cur.ref.name} came back — the file may have changed. Close it and open it again.`, { variant: 'warning' });
      if (v.to === before) return;
      cur.text = v;
      cur.size = v.size;
      if (v.whole && opts.whenWhole) { opts.whenWhole(v); return; }
      paint(v);
      paintHeader();
    });
    setBody('ready', el('div', { class: 'viewer-text' }, slot, bar));
    paint(doc);
  }

  // Text, log, JSON, CSV, HTML source. A whole file that is not a log is a numbered listing from line 1; a log,
  // and any file larger than what is loaded, is drawn tail-first with "Load earlier" kept in view above it.
  // opts: keepTools (the caller's own tools stay).
  function showText(my, pager, doc, opts = {}) {
    if (!opts.keepTools) setTools();
    if (doc.whole && cur.type.id !== 'log') {
      const drawn = listing(doc.text);
      setFoot(`${drawn.left} · whole file`);
      setBody('ready', drawn.node);
      return;
    }
    const pre = el('pre', { class: 'viewer-log', tabindex: '0', 'aria-label': `${cur.type.label} text` });
    const note = el('span', { class: 'viewer-earlier-note' });
    const earlierBtn = el('button', { class: 'btn btn-small viewer-btn', type: 'button' }, ic('up'), 'Load earlier');
    const bar = el('div', { class: 'viewer-earlier' }, earlierBtn, note, el('span', { class: 'viewer-earlier-side' }, 'opened at the end'));
    function paint(v) {
      pre.textContent = v.text;
      bar.hidden = !v.hasEarlier;
      if (v.hasEarlier) {
        replace(note, 'Showing the last ', el('b', {}, fmtBytes(v.to - v.from)), ` of ${fmtBytes(v.size)} — bytes ${fmtInt(v.from)} to ${fmtInt(v.to)}. `,
          el('b', {}, fmtBytes(v.from)), ' before this are not loaded yet.');
      }
      setFoot(`End of file · ${fmtInt(v.size)} bytes`, v.whole ? 'whole file' : `read in ${fmtBytes(TEXT_RANGE_BYTES)} steps, never whole`);
    }
    let busy = false; // a flag, not `disabled`: the button keeps the focus while its request is out
    earlierBtn.addEventListener('click', async () => {
      if (!pager || busy) return;
      busy = true;
      earlierBtn.setAttribute('aria-busy', 'true');
      try {
        const v = await pager.earlier();
        if (my !== seq) return;
        cur.text = v;
        paint(v);
        paintHeader();
        if (!v.hasEarlier) pre.focus?.(); // the bar is gone: keep the focus inside the viewer
      } catch (e) {
        if (my === seq) notify(`Earlier text could not be loaded: ${friendlyMessage(e)}`, { variant: 'warning' });
      } finally {
        busy = false;
        earlierBtn.removeAttribute('aria-busy');
      }
    });
    // column-reverse: the scroller rests at its END, and text added above stays where the reader left it.
    setBody('ready', el('div', { class: 'viewer-text' }, bar, el('div', { class: 'viewer-scroll viewer-scroll-end' }, pre)));
    paint(doc);
  }

  function showDir(listing) {
    const entries = (Array.isArray(listing?.entries) ? listing.entries : []).filter((e) => e && typeof e.name === 'string');
    const refs = entries
      .map((e) => ({ entry: e, ref: normalizeRef({ kind: 'local', path: `${cur.path}/${e.name}`, dir: e.kind === 'dir', bytes: e.kind === 'dir' ? null : e.bytes }) }))
      .filter((row) => row.ref)
      .sort((a, b) => Number(Boolean(b.ref.dir)) - Number(Boolean(a.ref.dir)) || a.entry.name.localeCompare(b.entry.name));
    const files = refs.filter((row) => !row.ref.dir).map((row) => row.ref);
    const folders = refs.length - files.length;
    cur.extra = plural(refs.length, 'entry', 'entries');
    setTools();
    setFoot(`${plural(refs.length, 'entry', 'entries')} · ${plural(folders, 'folder')}, ${plural(files.length, 'file')}`,
      listing?.truncated ? 'the listing stops here: the folder holds more than Kaarne lists' : '');
    const open = (ev, row) => {
      if (!inPlace || !isPlainClick(ev)) return; // the route: a plain link; a modified click: app.js opens a tab
      ev.preventDefault();
      const folder = [...cur.folders, cur.ref]; // this listing is where the entry was opened from
      if (row.ref.dir) show(row.ref, { folder });
      else show(row.ref, { set: files, index: files.indexOf(row.ref), folder });
    };
    const table = dataTable({
      emptyText: 'This folder is empty.',
      rows: refs,
      columns: [
        { label: 'Name', className: 'viewer-dir-name', render: (row) => el('a', { class: row.ref.dir ? 'viewer-dir-link viewer-dir-folder' : 'viewer-dir-link', href: viewHash(row.ref), onclick: (ev) => open(ev, row) }, typeIcon(typeOf(row.ref)), displayName(row.ref)) },
        { label: 'Type', className: 'viewer-dir-sub', render: (row) => typeOf(row.ref).label },
        { label: 'Size', className: 'num', headerClassName: 'num', render: (row) => (row.ref.dir ? '—' : fmtBytes(row.entry.bytes)) },
        { label: 'Modified', className: 'num viewer-dir-sub', headerClassName: 'num', render: (row) => fmtDateTime(row.entry.modifiedAt) },
      ],
    });
    setBody('ready', el('div', { class: 'viewer-dir' }, table));
  }

  // -- loading ----------------------------------------------------------------------------------

  async function sizeFromListing(path) {
    const cut = path.lastIndexOf('/');
    if (cut <= 0) return null;
    const listing = await Promise.resolve().then(() => tx().json(contentDirUrl(path.slice(0, cut)))).catch(() => null);
    const hit = (listing?.entries ?? []).find((e) => e?.name === path.slice(cut + 1));
    return typeof hit?.bytes === 'number' ? hit.bytes : null;
  }

  async function showFailure(my, err) {
    const state = stateForError(err);
    if (state === 'too_large') {
      let size = typeof err.size === 'number' ? err.size : cur.ref?.bytes ?? null;
      if (size == null && cur.path) size = await sizeFromListing(cur.path);
      if (my !== seq) return;
      cur.size = size;
      showState('too_large', { size, cap: typeof err.maxBytes === 'number' ? err.maxBytes : BINARY_CAP_BYTES });
      return;
    }
    if (state === 'unsupported' && typeof err?.size === 'number') cur.size = err.size;
    showState(state, state === 'failed' ? { message: `${failureWords(err)} Nothing was loaded.` } : {});
  }

  // pager: the reader `doc` came from, when there may be more of the file to read (a document larger than one document read).
  async function textFrom(my, doc, pager = null) {
    cur.text = doc;
    cur.size = doc.size;
    if (cur.type.renderer === 'markdown') {
      const draw = await markdownDrawer();
      if (my === seq) showDocument(my, pager, doc, draw);
      return;
    }
    if (cur.type.renderer === 'patch') { showDocument(my, pager, doc, patchDrawer); return; }
    if (cur.type.renderer === 'html') { showHtml(my, doc, pager); return; }
    showText(my, null, doc);
  }
  const wholeText = (text) => { const size = utf8Length(text); return { text, from: 0, to: size, size, whole: true, hasEarlier: false, hasLater: false, cutFirstLine: false }; };

  // The renderers that draw a file's bytes: one table, a row each (the content route serves them whole, up to its cap).
  const BINARY_VIEWS = { image: showImage, pdf: showPdf, video: showMedia, audio: showMedia };
  // A type this window cannot draw although Kaarne serves it: the state to show instead of fetching the bytes.
  const cannotDraw = (type) => (type.renderer === 'pdf' && !pdfInlineSupported() ? 'no_inline' : null);

  async function load(my) {
    const { ref, type } = cur;
    if (!ref) { showState('missing'); return; }
    if (ref.kind === 'url') { showState('external'); return; }
    const io = tx();

    if (ref.kind === 'attachment') {
      if (type.renderer === 'none') { showState('unsupported'); return; }
      const blind = cannotDraw(type);
      if (blind) { showState(blind); return; }
      const blob = await io.blob(ref.url);
      if (my !== seq) return;
      if (BINARY_VIEWS[type.renderer]) { BINARY_VIEWS[type.renderer](my, blob); return; }
      const text = await blob.text();
      if (my !== seq) return;
      await textFrom(my, wholeText(text));
      return;
    }

    cur.roots = await loadRoots(io);
    if (my !== seq) return;
    if (ref.kind === 'repo') {
      const root = cur.roots?.list.find((r) => r.repoId === ref.repoId);
      if (root) cur.path = repoLocalPath(root.localRoot, ref.repoPath);
    } else {
      cur.path = ref.path;
      if (locatePath(ref.path, cur.roots) === 'outside') { showState('elsewhere'); return; }
    }
    paintHeader();

    if (!cur.path) {
      // A repository this Kaarne holds no checkout of (or the roots could not be read): its stored text, whole.
      if (!type.text) { showState('unsupported'); return; }
      const file = await io.json(repoFileUrl(ref));
      if (my !== seq) return;
      await textFrom(my, wholeText(String(file?.content ?? '')));
      return;
    }

    if (type.renderer === 'dir') {
      const listing = await io.json(contentDirUrl(cur.path));
      if (my === seq) showDir(listing);
      return;
    }
    if (type.renderer === 'none') {
      // No extension the table knows: a folder that was not marked as one, or a file Kaarne does not serve.
      const listing = await Promise.resolve().then(() => io.json(contentDirUrl(cur.path))).catch((e) => { if (e?.status === 404) return null; throw e; });
      if (my !== seq) return;
      if (listing) {
        cur.ref = { ...ref, dir: true };
        cur.type = TYPE_DIR;
        onShow?.({ ref: cur.ref, type: cur.type });
        showDir(listing);
        return;
      }
      // Not a folder. The file route says which: 404 (nothing there), 415 (there, not served), or text after all.
      const answer = await io.json(contentFileUrl(cur.path));
      if (my !== seq) return;
      if (typeof answer?.text === 'string') {
        const pager = createTextPager((since, maxBytes) => io.json(contentFileUrl(cur.path, since, maxBytes)));
        const doc = await pager.open('tail');
        if (my !== seq) return;
        cur.text = doc;
        cur.size = doc.size;
        showText(my, pager, doc);
        return;
      }
      showState('unsupported');
      return;
    }
    if (BINARY_VIEWS[type.renderer]) {
      const blind = cannotDraw(type);
      if (blind) { showState(blind); return; }
      const blob = await io.blob(contentFileUrl(cur.path));
      if (my === seq) BINARY_VIEWS[type.renderer](my, blob);
      return;
    }
    const pager = createTextPager((since, maxBytes) => io.json(contentFileUrl(cur.path, since, maxBytes)));
    const doc = await pager.open(type.renderer === 'text' ? 'tail' : 'document');
    if (my !== seq) return;
    cur.text = doc;
    cur.size = doc.size;
    if (type.renderer === 'text') showText(my, pager, doc);
    else await textFrom(my, doc, pager);
  }

  // show(ref, { set, index, folder }) — `set`: the references ‹ › and ← → step through (an evidence list, a post's
  // attachments, a folder's files); `index`: where `ref` is in it (found by address when omitted); `folder`: the folder
  // listing `ref` was opened from — one reference, or the listings it was reached through, outermost first. With one,
  // the header offers the way back to it.
  async function show(input, { set = null, index = null, folder = null } = {}) {
    const my = ++seq;
    cleanup?.();
    cleanup = null;
    revokeUrls();
    dropView();
    const ref = viewerRef(input);
    const given = Array.isArray(set) ? set : [];
    const members = given.map((m) => viewerRef(m)).filter(Boolean);
    // `index` counts in the set as given; a member that is no reference was dropped, so then the address decides.
    let at = Number.isInteger(index) && members.length === given.length ? index : members.findIndex((m) => ref && encodeRef(m) === encodeRef(ref));
    if (!(at >= 0 && at < members.length)) at = -1;
    const folders = (Array.isArray(folder) ? folder : folder ? [folder] : []).map(folderRef).filter(Boolean);
    Object.assign(cur, { ref, type: typeOf(ref), set: at >= 0 ? members : [], index: at, folders, path: null, size: null, extra: '', roots: null, text: null, wiki: null });
    showState('loading');
    onShow?.({ ref, type: cur.type });
    try {
      await load(my);
    } catch (err) {
      if (my === seq) await showFailure(my, err);
    }
  }

  function step(delta) {
    const next = cur.index + delta;
    if (cur.set.length < 2 || next < 0 || next >= cur.set.length) return false;
    show(cur.set[next], { set: cur.set, index: next, folder: cur.folders });
    return true;
  }

  // The folder listing this was opened from, again — with the listings before it still behind it.
  function backToFolder() {
    const trail = cur.folders;
    if (!trail.length) return false;
    show(trail[trail.length - 1], { folder: trail.slice(0, -1) });
    return true;
  }

  // ← / → over a set. Esc belongs to the host (the modal closes on it).
  function handleKey(ev) {
    if (ev.defaultPrevented || ev.altKey || ev.ctrlKey || ev.metaKey || ev.shiftKey || isTyping(ev.target)) return;
    if (cur.set.length < 2 || (ev.key !== 'ArrowLeft' && ev.key !== 'ArrowRight')) return;
    ev.preventDefault();
    step(ev.key === 'ArrowLeft' ? -1 : 1);
  }

  async function assembleText(path) {
    const io = tx();
    const parts = [];
    let since = 0;
    for (;;) {
      const r = await io.json(contentFileUrl(path, since));
      if (r.size > DOWNLOAD_TEXT_MAX_BYTES) throw new Error(`it is ${fmtBytes(r.size)}; copy the path and open it on the machine Kaarne runs on`);
      parts.push(r.text ?? '');
      if (!(r.next > since) || r.next >= r.size) break;
      since = r.next;
    }
    return new Blob(parts, { type: 'text/plain' });
  }

  let downloading = false;
  async function download() {
    const { ref, type } = cur;
    if (!canDownload() || downloading) return;
    downloading = true;
    downloadBtn.setAttribute('aria-busy', 'true');
    try {
      let blob;
      if (ref.kind === 'attachment') blob = await tx().blob(ref.url);
      else if (cur.text?.whole) blob = new Blob([cur.text.text], { type: 'text/plain' });
      else if (type.text || cur.text) blob = await assembleText(cur.path);
      else blob = await tx().blob(contentFileUrl(cur.path));
      saveBlob(blob, ref.name);
    } catch (e) {
      const why = { missing: `${NOT_FOUND_TEXT}.`, denied: `${DENIED_TEXT}.`, too_large: 'It is larger than Kaarne serves whole — copy the path instead.' }[stateForStatus(e?.status)]
        ?? (e?.status == null && e?.message ? `${e.message}.` : failureWords(e));
      notify(`${ref.name} was not downloaded. ${why}`, { variant: 'warning' });
    } finally {
      downloading = false;
      downloadBtn.removeAttribute('aria-busy');
    }
  }

  // A #/view link inside the content (a markdown document's local links) opens in this viewer when it is
  // the modal; anywhere else it is a plain in-app link.
  body.addEventListener('click', (ev) => {
    if (!inPlace || !isPlainClick(ev)) return;
    const a = ev.target?.closest?.('a[href^="#/view?"]');
    if (!a || a.classList.contains('viewer-dir-link')) return;
    const target = refFromHash(a.getAttribute('href'));
    if (!target) return;
    ev.preventDefault();
    show(target);
  });
  node.addEventListener('keydown', handleKey);

  return {
    node,
    show,
    step,
    handleKey,
    current: () => ({ ref: cur.ref, type: cur.type, state: cur.state, index: cur.index, total: cur.set.length, folder: cur.folders[cur.folders.length - 1] ?? null, path: cur.path, size: cur.size, text: cur.text }),
    destroy() { seq += 1; cleanup?.(); cleanup = null; revokeUrls(); dropView(); if (hasWindow) window.removeEventListener?.('pagehide', onPageHide); },
  };
}

// ---- host 1: the modal --------------------------------------------------------------------------

// openViewer(ref, { set, index, folder, openTab }) -> close(). `ref`: a ContentRef or anything viewerRef() reads;
// set / index / folder are show()'s.
// A lone external link is not shown in a dialog: it opens in the browser (the desktop shell
// hands it to the OS browser).
export function openViewer(input, { set = null, index = null, folder = null, openTab = tabOpener, openWindow = openViewerWindow } = {}) {
  const ref = viewerRef(input);
  if (ref?.kind === 'url' && !(Array.isArray(set) && set.length > 1)) {
    window.open(ref.url, '_blank', 'noopener');
    return () => {};
  }
  // The scope of the pinned tab the click came from (null: the live tab — the opener stamps the live scope).
  const scope = pinnedScope()?.scope ?? null;
  let close = () => {};
  let dialog = null;
  const viewer = createViewer({
    inPlace: true,
    openTab: openTab ? (hash, title) => { close(); openTab(scope ? withScopeInHash(hash, scope) : hash, title); } : null,
    openWindow: openWindow ? (hash, title) => { close(); openWindow(scope ? withScopeInHash(hash, scope) : hash, title); } : null,
    onShow: ({ ref: shown }) => dialog?.setAttribute('aria-label', `Viewer: ${displayName(shown)}`),
  });
  const onHashChange = () => close(); // the page under the dialog went somewhere else
  close = modal(`Viewer: ${displayName(ref)}`, viewer.node, {
    className: 'viewer-modal',
    onClose: () => {
      viewer.destroy();
      dialog?.removeEventListener('keydown', viewer.handleKey);
      window.removeEventListener?.('hashchange', onHashChange);
    },
  });
  // The dialog, not the viewer's own node, hears the keys: the × button sits beside the viewer, not inside it.
  dialog = viewer.node.parentNode ?? null;
  viewer.node.removeEventListener('keydown', viewer.handleKey);
  dialog?.addEventListener('keydown', viewer.handleKey);
  window.addEventListener?.('hashchange', onHashChange);
  viewer.show(ref, { set, index, folder });
  return close;
}

// ---- host 2: the route #/view?src=… ---------------------------------------------------------------

// The same component as a page: a pinned tab (ctx.openTab, Ctrl / middle-click) or the desktop shell's second
// window. The address carries ONE reference, so there is no set here; a folder entry is a link to its own
// #/view address.
export async function render(container, ctx) {
  const viewer = createViewer({
    inPlace: false,
    onShow: ({ ref }) => { if (ctx?.crumbSlot) replace(ctx.crumbSlot, breadcrumb([{ label: displayName(ref) }])); },
  });
  viewer.node.classList.add('viewer-page');
  replace(container, viewer.node);
  viewer.show(refFromHash(ctx?.hash ?? ''));
  return () => viewer.destroy();
}

// ---- host 3: the window — #/view/standalone?src=… -------------------------------------------------
// The same component with nothing around it (app.js
// mounts the route bare: no side menu, no content bar, no rails, no tab strip) and no "Open in tab" / "Open in window": it
// IS the window. A folder entry or a document link is a plain #/view?… link; ui/popout.js turns every one of them into its
// #/view/standalone?… twin in place, so the window stays this viewer. The address carries ONE reference, as on #/view.

// Written once per document: the window's size and place are saved when it closes, for the next "Open in window".
let rectSaverInstalled = false;
function rememberWindowRect() {
  if (rectSaverInstalled || typeof window === 'undefined' || typeof window.addEventListener !== 'function') return;
  rectSaverInstalled = true;
  window.addEventListener('beforeunload', () => saveViewerWindowRect(window, typeof localStorage === 'undefined' ? null : localStorage));
}

export async function renderStandalone(container, ctx) {
  const viewer = createViewer({
    inPlace: false,
    onShow: ({ ref }) => { if (typeof document !== 'undefined') document.title = `${displayName(ref)} — Kaarne`; },
  });
  viewer.node.classList.add('viewer-standalone');
  replace(container, viewer.node);
  rememberWindowRect();
  viewer.show(refFromHash(ctx?.hash ?? ''));
  return () => viewer.destroy();
}

// "Open in window": `hash` is the #/view?src=… address of what is shown (modal and page both hand it over). The window is
// opened from the page's own script, never a link: the shell denies a noopener request and re-issues a script one, which
// keeps the opener's sessionStorage (and with it the token; desktop/src-tauri/src/new_window.rs). The name is per
// document and begins kaarne-viewer- (ui/popout.js), so a second click finds the window it made and ui/popout.js knows a window of that
// name is a pop-out whatever route it is on.
export function openViewerWindow(hash, _title) {
  const twin = viewerStandaloneHash(hash);
  if (!twin || typeof window === 'undefined' || typeof window.open !== 'function') return null;
  const url = `${location.origin}${location.pathname}${twin}`;
  return window.open(url, viewerWindowName(twin), viewerWindowFeatures(typeof localStorage === 'undefined' ? null : localStorage));
}
