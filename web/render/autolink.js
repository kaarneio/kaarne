// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE helper that finds a link in free text: an http(s) URL, or an absolute local file path
// (D:/x/y.md, D:\x\y.md, mixed, /D:/x, with a :498 / :498:7 / #L12 suffix). A URL opens in a new tab; a path opens
// in Kaarne's own content viewer through an INJECTED builder (the same contract renderMessageBody uses),
// never as a file:// link. A `file:` URL written in free text (file:///D:/x, file:///etc/x, any case) is NOT linked at all: plain
// text, drive or not (the task rule "javascript:, data: and file: schemes are never linked"); a bare D:/x next to it still links.
//
//   findLinks(text, opts)           pure: [{ start, end, kind: 'url'|'path'|'job'|'plan', text, href?, path?, line?, dir?, id? }]
//   linkifyText(text, { fileLink }) text -> (string | Node)[]   (a text with nothing to link comes back as [text], untouched)
//   linkifyFragment(root, { fileLink })  a text-node post-pass over a built / sanitized tree (render/markdown.js)
//   viewerFileLink(shape)           the builder the desktop surfaces inject (moved here from render/messageBody.js)
//   applyDefaultFileLinks(root)     the default resolver for markdown links to a drive path (callers that pass no `fileLinks`)
//
// Id links (commit 3/3, opt-out with { ids: false }): `bj_<hex 8..32>` -> the job page `#/jobs/<id>`; a plan id (32 hex) directly
// after the word `plan` (`plan 3ab…`, `plan id: 3ab…`, `plan=3ab…`) -> `#/work/plans/<id>`. Never inside a URL or a path (those are
// found first and win the overlap), never inside an existing link (the callers skip those), and a bare 32-hex without the word is
// text. `task` and `question` ids are NOT linked: neither has a page of its own (only a chip with a click-time lookup, see
// ui/mentionChip.js). Callers that already draw an id chip (the two entityNodes sites of the work
// board) pass ids:false so their chip keeps winning; so do the phone surfaces (the phone router has neither a jobs route nor
// #/work/plans/<id>; its plan page is #/plans/<id>, a different shape).
//
// Safety: nodes are built with el() and text nodes only; the text stays text (no HTML is ever interpreted); only http/https
// are ever matched as URLs (javascript:, data:, vbscript:, file: never produce a link), and the href of a URL is the matched
// text, unchanged. A path is linked as a viewer link only. The module imports no viewer code at load (the phone page imports it
// too): the viewer kit is loaded lazily through fileLinks.js, as viewerFileLink always did.
//
// Cost: every pattern below is a single linear scan. No quantifier is nested inside another one and every character class
// excludes the delimiter that ends its run, so a regex attempt never re-reads what an earlier attempt consumed; a 100 kB line
// with no spaces is read a handful of times, not quadratically. The trim loops count brackets once and then only step back.

import { el } from '../dom.js';
import { parseLocalFileHref, loadViewerKit, FILE_ATTR } from './fileLinks.js';

// Nothing to link unless a drive path (X:/ or X:\) or an http(s):// is in the text: the check every caller makes first.
const CANDIDATE = /[A-Za-z]:[\\/]|https?:\/\//i;
const ID_CANDIDATE = /bj_[0-9a-f]{8}|[0-9a-f]{32}/; // a job id or a plan id may be in the text
const MAX_CHARS = 1_000_000; // a text longer than this is left alone (nothing here is ever that long on purpose)

export function mayHaveLinks(text, { ids = true } = {}) {
  if (typeof text !== 'string' || text.length < 4 || text.length > MAX_CHARS) return false;
  return CANDIDATE.test(text) || (ids && ID_CANDIDATE.test(text));
}

// A URL runs to whitespace or one of < > " ' `. Not preceded by a letter/digit (xhttps://...).
const URL_RE = /(?<![A-Za-z0-9_])https?:\/\/[^\s<>"'`]+/gi;
// A path: drive letter + separator, optionally spelled /D:/... (never file:///D:/...: a file: URL in text is
// not linked at all, and the lookbehind keeps its D:/ tail from being read as a bare path); it runs to whitespace, a quote, a
// bracket-free delimiter or one of < > | * ?. Preceded by a char that is not a word char, '/', ':', '.' or '\' (so no UNC, no x/D:/y, no
// "http://host/D:/").
const PATH_RE = /(?<![\w/:.\\])\/?[A-Za-z]:[\\/][^\s\x00-\x1f"'`<>|*?]+/g;
// A quote- or backtick-delimited run that is a path: spaces allowed ("D:/My Docs/x.md").
const QUOTED_RE = /(?<![\w])(["'`])(\/?[A-Za-z]:[\\/][^"'`<>|*?\x00-\x1f]+)\1/g;
// The whole content of an inline code span.
const CODE_WHOLE_RE = /^\/?[A-Za-z]:[\\/][^<>|*?\x00-\x1f]+$/;

// A build job id. Not glued to a word on either side (xbj_…, bj_…_x), so it is never cut out of a longer token.
const JOB_RE = /(?<![A-Za-z0-9_])bj_[0-9a-f]{8,32}(?![A-Za-z0-9_])/g;
// A plan id: the word `plan` (any case), optionally `id`, then ':' / '=' / blanks, then exactly 32 hex. Only the id is the link.
const PLAN_RE = /(?<![A-Za-z0-9_])plan(?:[ \t]{1,8}id)?(?:[ \t]{0,8}[:=][ \t]{0,8}|[ \t]{1,8})([0-9a-f]{32})(?![A-Za-z0-9_])/gi;

const DRIVE_PATH = /^[A-Za-z]:\//;
const TAIL_PUNCT = ',.;:!?';
const CLOSERS = { ')': '(', ']': '[', '}': '{' };

// Length of `s` without its trailing sentence punctuation and any UNBALANCED closing bracket ("(see x.md)" -> "(see x.md",
// "…/Foo_(bar)" keeps its pair). One pass counts, the loop only steps back.
function trimmedLength(s) {
  const count = { '(': 0, ')': 0, '[': 0, ']': 0, '{': 0, '}': 0 };
  for (let i = 0; i < s.length; i++) { const c = s[i]; if (c in count) count[c]++; }
  let end = s.length;
  while (end > 0) {
    const c = s[end - 1];
    if (TAIL_PUNCT.includes(c)) { end--; continue; }
    if (c in CLOSERS && count[c] > count[CLOSERS[c]]) { count[c]--; end--; continue; }
    break;
  }
  return end;
}

// A path-looking run -> { path, line, dir } or null (not a drive path, or it climbs with "..").
function parsePath(raw) {
  // A literal "%" in text is not an escape (the viewer asks for that name as written).
  const parsed = parseLocalFileHref(raw.replace(/%/g, '%25'));
  if (!parsed || !DRIVE_PATH.test(parsed.path)) return null;
  if (parsed.path.split('/').includes('..')) return null;
  return { path: parsed.path, line: parsed.line, dir: isFolder(parsed.path) };
}

// A trailing slash, or no extension in the last segment, is a folder (ui/viewerLink.js pathIsFolder's rule; viewLink applies it
// itself when the builder hands the path over — this is only the answer findLinks reports).
function isFolder(path) {
  if (path.endsWith('/')) return true;
  const last = path.slice(path.lastIndexOf('/') + 1);
  return !/\.[A-Za-z0-9]{1,8}$/.test(last);
}

function pathCandidate(text, start, end) {
  const shown = text.slice(start, end);
  const p = parsePath(shown);
  return p ? { start, end, kind: 'path', text: shown, path: p.path, line: p.line, dir: p.dir } : null;
}

// text -> the links in it, in order, never overlapping. opts.code: the text is the content of an inline code span, so one path
// that fills it is a link even with spaces in it. opts.ids (default true): also find job and plan ids (see the header).
export function findLinks(text, { code = false, ids = true } = {}) {
  if (!mayHaveLinks(text, { ids })) return [];
  const found = [];

  if (code) {
    const whole = text.trim();
    if (CODE_WHOLE_RE.test(whole) && /\s/.test(whole)) {
      const start = text.indexOf(whole);
      const p = parsePath(whole);
      if (p) return [{ start, end: start + whole.length, kind: 'path', text: whole, path: p.path, line: p.line, dir: p.dir }];
    }
  }

  for (const m of text.matchAll(URL_RE)) {
    const end = m.index + trimmedLength(m[0]);
    const href = text.slice(m.index, end);
    if (/^https?:\/\/[^\s/?#]/i.test(href)) found.push({ start: m.index, end, kind: 'url', text: href, href });
  }
  for (const m of text.matchAll(QUOTED_RE)) {
    const start = m.index + 1;
    const c = pathCandidate(text, start, start + m[2].trimEnd().length); // inside quotes only blanks are trimmed
    if (c) found.push(c);
  }
  for (const m of text.matchAll(PATH_RE)) {
    const c = pathCandidate(text, m.index, m.index + trimmedLength(m[0]));
    if (c) found.push(c);
  }

  if (ids) {
    for (const m of text.matchAll(JOB_RE)) {
      found.push({ start: m.index, end: m.index + m[0].length, kind: 'job', text: m[0], id: m[0], href: `#/jobs/${m[0]}` });
    }
    for (const m of text.matchAll(PLAN_RE)) {
      const start = m.index + m[0].length - m[1].length;
      found.push({ start, end: start + m[1].length, kind: 'plan', text: m[1], id: m[1], href: `#/work/plans/${m[1]}` });
    }
  }

  found.sort((a, b) => a.start - b.start || b.end - a.end);
  const out = [];
  let lastEnd = 0;
  for (const f of found) {
    if (f.start < lastEnd) continue;
    out.push(f);
    lastEnd = f.end;
  }
  return out;
}

// fileLink({ path, line, children, auto, dir }) -> Node | null (null = keep the text). `auto: true` marks a path found in free text
// (as opposed to a markdown link the author wrote): it always links, whatever roots the viewer later reports.
function linkNode(link, fileLink) {
  if (link.kind === 'job' || link.kind === 'plan') { // an in-app route: same tab, no viewer
    return el('a', { class: `autolink-id autolink-${link.kind}`, href: link.href, title: link.kind === 'job' ? `Build job ${link.id}` : `Plan ${link.id}` }, link.text);
  }
  if (link.kind === 'url') {
    return el('a', { href: link.href, target: '_blank', rel: 'noopener noreferrer' }, link.text);
  }
  if (typeof fileLink !== 'function') return null;
  return fileLink({ path: link.path, line: link.line, dir: link.dir, auto: true, children: [link.text] }) ?? null;
}

export function linkifyText(text, { fileLink = null, code = false, ids = true } = {}) {
  const str = text == null ? '' : String(text);
  const links = findLinks(str, { code, ids });
  if (!links.length) return [str];
  const out = [];
  let at = 0;
  for (const link of links) {
    const node = linkNode(link, fileLink);
    if (!node) continue; // stays in the text run
    if (link.start > at) out.push(str.slice(at, link.start));
    out.push(node);
    at = link.end;
  }
  if (at < str.length) out.push(str.slice(at));
  return out.length ? out : [str];
}

// A list of strings and nodes (arrays nested any depth) -> the same with adjacent strings joined and each run linkified. A path
// split by marked into several text tokens (`D:/a/_b_/c.md`) is one run again here. Nodes pass through untouched.
export function linkifyPieces(pieces, opts = {}) {
  const flat = [pieces].flat(Infinity).filter((p) => p != null && p !== false);
  const out = [];
  let run = null;
  const flush = () => { if (run !== null) { out.push(...linkifyText(run, opts)); run = null; } };
  for (const p of flat) {
    if (typeof p === 'string') run = run === null ? p : run + p;
    else { flush(); out.push(p); }
  }
  flush();
  return out;
}

// ---- the post-pass over a tree ---------------------------------------------------------------------------------------------

const SKIP_TAGS = new Set(['A', 'PRE', 'SCRIPT', 'STYLE', 'TEXTAREA']);
const SKIP_CLASSES = ['local-file-link-pending', 'local-file-unavailable'];

function skipElement(node) {
  if (SKIP_TAGS.has(node.tagName)) return true;
  if (node.hasAttribute?.('href') || node.hasAttribute?.('data-viewer-ref') || node.hasAttribute?.(FILE_ATTR)) return true;
  return SKIP_CLASSES.some((c) => node.classList?.contains(c));
}

// Replaces, in `root`, each text node that holds a link by the text and link nodes of linkifyText. A text node under an <a>, an
// element carrying href / data-viewer-ref, or a fenced block (<pre>) is left alone, so a link is never nested in a link and an
// existing markdown link is never linked twice. Stateless: run it on a fresh tree every time.
export function linkifyFragment(root, { fileLink = null, ids = true } = {}) {
  if (!root || (root.nodeType === 1 && skipElement(root))) return;
  const work = [];
  const stack = [{ node: root, code: false }];
  while (stack.length) {
    const { node, code } = stack.pop();
    for (const child of [...(node.childNodes ?? [])]) {
      if (child.nodeType === 3) {
        if (mayHaveLinks(child.textContent, { ids })) work.push({ child, code });
      } else if (child.nodeType === 1 && !skipElement(child)) {
        stack.push({ node: child, code: code || child.tagName === 'CODE' });
      }
    }
  }
  for (const { child, code } of work) {
    const parent = child.parentNode;
    if (!parent) continue;
    const pieces = linkifyText(child.textContent, { fileLink, code, ids });
    if (pieces.length === 1 && typeof pieces[0] === 'string') continue;
    for (const p of pieces) parent.insertBefore(typeof p === 'string' ? document.createTextNode(p) : p, child);
    parent.removeChild(child);
  }
}

// ---- the builder the desktop surfaces inject ----------------------------------------------------------------------------------

// fileLink({ path, line, children, auto }) -> a Node. Returns at once with a span holding the link text and swaps in the viewer
// link (ui/viewerLink.js: plain click opens the modal, Ctrl / middle click keeps #/view?src=..., a folder lists its directory)
// once the viewer has loaded; a viewer that cannot be loaded leaves the text. A path an AUTHOR linked with markdown and that
// lies under no root this Kaarne serves is demoted to a non-navigable chip with the reason (watchPathChip, the work link chip's
// rule). A path found in free text (`auto`) always stays a link: the viewer says "Not on this machine" / "Not found" itself.
export function viewerFileLink({ path, line = null, children, auto = false }) {
  const holder = el('span', { class: 'local-file-link-pending', title: path }, children);
  loadViewerKit().then((kit) => {
    if (!kit || !holder.parentNode) return;
    const title = auto && line != null ? `View ${path} in Kaarne (line ${line})` : `View ${path} in Kaarne`;
    const link = kit.viewLink(path, [...holder.childNodes], { className: 'local-file-link', title });
    if (!link) return;
    if (!auto) kit.watchPathChip(link, path);
    holder.parentNode.insertBefore(link, holder);
    holder.parentNode.removeChild(holder);
  }, () => {});
  return holder;
}

// The default resolver for callers of renderMarkdown that pass no `fileLinks`: render/markdown.js parks every drive-path href
// ([x](/D:/a/b.md), D:\a\b.md, file:///D:/a/b.md) on its anchor, and this gives each one the same builder a message body uses
// (the transcript keeps its own repo-aware resolver). Every other href is left to the sanitizer, as before. The viewer is a lazy
// import, so the builder answers at once with the link text and upgrades it; a static caller therefore needs no re-render.
function swap(old, next) {
  old.parentNode.insertBefore(next, old);
  old.parentNode.removeChild(old);
}

export function applyDefaultFileLinks(root, fileLink = viewerFileLink) {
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
    const parsed = parseLocalFileHref(raw);
    const made = parsed && DRIVE_PATH.test(parsed.path)
      ? fileLink({ path: parsed.path, line: parsed.line, children: [...a.childNodes] })
      : null;
    if (made) { swap(a, made); continue; }
    if (parsed && DRIVE_PATH.test(parsed.path)) { // a drive path the builder would not link: its text, no dead href
      swap(a, el('span', { class: 'local-file-unavailable' }, [...a.childNodes]));
      continue;
    }
    a.setAttribute('href', raw); // not a drive path after all: the anchor the sanitizer would have produced
    a.setAttribute('target', '_blank');
    a.setAttribute('rel', 'noopener noreferrer');
  }
}
