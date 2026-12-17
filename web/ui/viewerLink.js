// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE way an entry point of the dashboard reaches the content viewer.
//
// Every surface that shows "a thing you can look at" (the session's report evidence, an attachment, a work link chip, a
// plan's doc, a build log's marker, a path in a note or a reply) builds its link and its click through this module and
// nowhere else, so none of them carries a copy of the reference building. The reference itself, its address
// (#/view?src=…) and the viewer are ui/viewer.js's: this file only adds the two things a surface needs on top —
// an <a> that opens the modal on a plain click and keeps its #/view address for Ctrl / middle click ("Open in tab", the
// desktop shell's second window), and a plain function to open the modal from a button.
//
//   viewRef(shape, extra)            shape -> ContentRef | null   (viewer.js's viewerRef: a path, an attachment row, a repo file, an url…)
//   viewHref(shape, extra)           shape -> '#/view?src=…' | null  (null for an external url: it has no viewer address)
//   openView(shape, { set, index })  open the modal now; false when `shape` names nothing viewable
//   viewLink(shape, children, opts)  <a class href onclick> -> Element | null
//        opts: { set, index, extra, className, title, label, shiftHref }
//        shiftHref: where Shift-click goes instead (a chip's other door, e.g. the Explorer route of a repo file)
//        a url ref is a plain external <a target=_blank>; every other kind opens the modal on a plain click
import { el } from '../dom.js';
import { api as defaultApi } from '../api.js';
import { classifyServedPath, loadContentRoots, peekContentRoots } from '../render/fileLinks.js';
import { openViewer, viewerRef, viewHash, typeOf } from './viewer.js';

// The shapes a report's evidence list and a log marker hand in are bare path strings: a folder is a path with a trailing
// slash or no extension in its last segment ("C:/Projects/ws/build/evidence/abc", "…/bj_1-screenshots/"); a file has one.
// Anything else that is known to be a folder says so with { dir: true } in `extra`.
export function pathIsFolder(path) {
  const p = String(path ?? '').trim().replace(/\\/g, '/');
  if (!p) return false;
  if (p.endsWith('/')) return true;
  const last = p.slice(p.lastIndexOf('/') + 1);
  return !/\.[A-Za-z0-9]{1,8}$/.test(last);
}

export function viewRef(shape, extra = {}) {
  if (typeof shape === 'string' && !/^https?:\/\//i.test(shape.trim()) && !/^\/api\//.test(shape.trim()) && extra.dir === undefined && pathIsFolder(shape)) {
    return viewerRef(shape, { ...extra, dir: true });
  }
  return viewerRef(shape, extra);
}

export function viewHref(shape, extra = {}) {
  const ref = viewRef(shape, extra);
  return ref && ref.kind !== 'url' ? viewHash(ref) : null;
}

export function openView(shape, { set = null, index = null, extra = {} } = {}) {
  const ref = viewRef(shape, extra);
  if (!ref) return false;
  openViewer(ref, { set, index });
  return true;
}

const isPlainClick = (ev) => !(ev.defaultPrevented || ev.button > 0 || ev.ctrlKey || ev.metaKey || ev.shiftKey || ev.altKey);

export function viewLink(shape, children, { set = null, index = null, extra = {}, className = '', title = null, label = null, shiftHref = null } = {}) {
  const ref = viewRef(shape, extra);
  if (!ref) return null;
  const attrs = { class: className };
  if (title != null) attrs.title = title;
  if (label != null) attrs['aria-label'] = label;
  if (ref.kind === 'url') {
    return el('a', { ...attrs, href: ref.url, target: '_blank', rel: 'noopener noreferrer' }, children);
  }
  return el('a', {
    ...attrs,
    href: viewHash(ref),
    'data-viewer-ref': ref.kind,
    onclick: (ev) => {
      if (shiftHref && ev.shiftKey && !ev.defaultPrevented && !(ev.ctrlKey || ev.metaKey || ev.altKey)) { ev.preventDefault(); window.location.hash = shiftHref; return; }
      if (ev.currentTarget?.hasAttribute?.('data-unavailable')) { ev.preventDefault(); return; } // demoted by watchPathChip
      if (!isPlainClick(ev)) return; // Ctrl / middle click: the browser (app.js) follows the #/view address into a tab
      ev.preventDefault();
      openViewer(ref, { set, index });
    },
  }, children);
}

// An attachment strip's click (views/attachmentsView.js): the viewer over the message's / post's attachments — the ones the
// viewer has a view for, in their order — opened at `row`. false when the viewer has none for `row` (a .zip, a .exe): the
// strip then does what it always did (save the file).
export function openAttachments(rows, row) {
  const refs = [];
  let index = -1;
  for (const candidate of Array.isArray(rows) ? rows : []) {
    const ref = viewRef(candidate);
    if (!ref || typeOf(ref).renderer === 'none') continue;
    if (candidate === row) index = refs.length;
    refs.push(ref);
  }
  if (index < 0) return false;
  openViewer(refs[index], { set: refs, index });
  return true;
}

// A shape whose type only the viewer can show (a picture, a PDF, audio, video: not text the Explorer's browse route reads).
export function viewerOnly(shape) {
  const ref = viewRef(shape);
  if (!ref) return false;
  const type = typeOf(ref);
  return type.known && !type.text && type.renderer !== 'dir';
}

// ---- a path inside a sentence (a task note, a plan note: "Evidence: C:/Projects/ws/build/evidence/<id>/gate.log") ----------------
//
// marked links a bare path in no markdown, and the work notes are plain text with id chips (views/workHistory.js entityNodes),
// so the path was text. pathPieces(text) -> [string | Node]: each absolute drive path in `text` as a span that becomes a viewer
// link once /api/content/roots says the path is under the evidence or build-log root (a path under no such root stays text --
// the viewer would only say "not on this machine"). Roots already in hand decide at once, so a re-drawn note links without a flash.
// A path ends at whitespace or a quote/bracket; trailing . , ; : ! ? are not part of it. Paths with spaces are not matched.
const PATH_RE = /(?<![\w/\:.])[A-Za-z]:[\/][^\s"'`<>|*?()[\]{}]*[^\s"'`<>|*?()[\]{}.,;:!]/g;

function servedKind(path, roots) {
  const kind = classifyServedPath(path, roots);
  return kind === 'evidence' || kind === 'buildLogs';
}

function upgrade(holder, path) {
  const link = viewLink(path, path, { className: 'mono local-path', title: 'View in Kaarne' });
  const parent = holder.parentNode;
  if (link && parent) { parent.insertBefore(link, holder); parent.removeChild(holder); }
  return link;
}

// [start, end) of every path pathPieces() would link, so a caller that also chips ids (a 32-hex task id sits INSIDE an evidence
// path) leaves those ids alone.
export function pathSpans(text) {
  return [...String(text ?? '').matchAll(PATH_RE)].map((m) => [m.index, m.index + m[0].length]);
}

export function pathPieces(text, { api = defaultApi } = {}) {
  const s = String(text ?? '');
  const out = [];
  let at = 0;
  for (const m of s.matchAll(PATH_RE)) {
    const path = m[0];
    if (m.index > at) out.push(s.slice(at, m.index));
    at = m.index + path.length;
    const known = peekContentRoots(api);
    if (known) {
      out.push((servedKind(path, known) ? viewLink(path, path, { className: 'mono local-path', title: 'View in Kaarne' }) : null) ?? path);
      continue;
    }
    const holder = el('span', { class: 'mono local-path-pending' }, path);
    out.push(holder);
    loadContentRoots(api).then((roots) => { if (roots && servedKind(path, roots)) upgrade(holder, path); });
  }
  if (at < s.length) out.push(s.slice(at));
  return out;
}

// A `path` link chip is drawn as a viewer link at once; when the roots then say no root of this Kaarne holds it, it turns into
// the non-navigable chip it should have been, with the reason. (Roots in hand decide before the first paint.)
export function watchPathChip(chip, path, { api = defaultApi } = {}) {
  const demote = () => {
    chip.removeAttribute?.('href');
    chip.setAttribute?.('title', 'Not under the evidence folder, the build logs or a repository you can see — not viewable from Kaarne. Copy the path from the chip.');
    chip.setAttribute?.('data-unavailable', '');
  };
  const check = (roots) => { if (roots && classifyServedPath(path, roots) === 'none') demote(); };
  const known = peekContentRoots(api);
  if (known) check(known);
  else if (known === undefined) loadContentRoots(api).then(check);
  return chip;
}
