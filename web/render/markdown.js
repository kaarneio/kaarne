// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE shared markdown renderer for the
// whole dashboard: plan/question/memory bodies, wiki pages, and orchestrator
// transcripts are all meant to consume this eventually (that retrofit is a
// separate task; this module just needs to be ready for it). Engine
// choice: vendored client-side JS (marked + DOMPurify — web/vendor/), not a
// kaarned-side C++ renderer — partial markdown re-parses cheaply in-browser,
// which is what makes the streaming mode below viable at all.
//
// This intentionally does NOT replace web/markdown.js (the hand-rolled
// renderer, still the only consumer of plan reasoning docs today) — that
// swap is the separate retrofit task. Both currently emit into the same
// `.markdown-body` container class on purpose, so style.css's existing
// rules (and the retrofit, whenever it lands) don't need a rewrite.
//
// Security rule (dom.js's rule, restated because it's core scope here, not
// polish): agent output is untrusted input to the DOM. marked only turns
// text into an HTML STRING — it does no sanitization of its own — so every
// path through this file, static or streaming, is sanitized by DOMPurify
// before anything reaches a live document. Nothing here ever assigns to
// innerHTML directly; DOMPurify's RETURN_DOM_FRAGMENT does that parsing
// behind its own audited boundary and hands back a Node, same shape dom.js
// callers already expect.

import { marked } from '../vendor/marked.js';
import DOMPurify from '../vendor/dompurify.js';
import { el } from '../dom.js';
import { highlightCodeBlocks } from './highlight.js';
import { addCodeCopyButtons } from './codeCopy.js';
import { parseLocalFileHref, applyFileLinks, FILE_ATTR } from './fileLinks.js';
import { linkifyFragment, applyDefaultFileLinks, viewerFileLink, mayHaveLinks } from './autolink.js';
import { applyWikilinks } from './wikilinks.js';

// Explicit allowlist rather than DOMPurify's full default profile — this is
// the untrusted-input boundary, so "what marked's GFM subset can actually
// produce" is the ceiling, not "whatever DOMPurify's general HTML profile
// permits". `class` stays allowed: marked puts `language-xxx` on a fenced
// block's <code> (the syntax highlighting in highlight.js hooks
// in off that class — don't rename or strip it) and `task-list-item` on
// GFM `- [ ]` items. `input` is allowlisted ONLY for the resulting
// disabled/checked checkboxes those task-list items render as.
const ALLOWED_TAGS = [
  'p', 'br', 'h1', 'h2', 'h3', 'h4', 'h5', 'h6',
  'ul', 'ol', 'li', 'blockquote', 'pre', 'code',
  'strong', 'em', 'del', 'a', 'img', 'hr',
  'table', 'thead', 'tbody', 'tr', 'th', 'td', 'input',
];
const ALLOWED_ATTR = ['href', 'title', 'alt', 'src', 'class', 'type', 'checked', 'disabled'];

const SANITIZE_CONFIG = {
  ALLOWED_TAGS,
  ALLOWED_ATTR,
  RETURN_DOM_FRAGMENT: true,
};

// The hand-rolled renderer's own link rule, restated here since marked has no equivalent: an
// agent-authored link opened in-tab could navigate the whole admin session
// away. Every surviving <a href> gets target=_blank + rel=noopener/noreferrer,
// registered once on the shared DOMPurify instance (module singleton — this
// file only evaluates once no matter how many callers import it).
DOMPurify.addHook('afterSanitizeAttributes', (node) => {
  if (node.tagName === 'A' && node.hasAttribute('href')) {
    node.setAttribute('target', '_blank');
    node.setAttribute('rel', 'noopener noreferrer');
  }
});

// Local file links in agent replies: when a caller opts in with
// a `fileLinks` resolver (render/fileLinks.js — the session transcript does),
// an <a href> that names a LOCAL FILE (/D:/x/y.md, a backslash Windows path,
// file:///..., a relative path, each with an optional :line or #L12) must not go
// through the sanitizer as a URL: DOMPurify would keep `/D:/...` as a dead
// site-relative link and strip `D:/...` down to a bare <a>. The hook below parks
// the original href on the anchor (data-kaarne-file) and drops the href;
// applyFileLinks() then gives the anchor its final form on the sanitized
// fragment. A caller that passes no resolver gets the default one
// (render/autolink.js applyDefaultFileLinks), which parks DRIVE paths only
// ([x](/D:/a/b.md), D:\a\b.md, file:///D:/a/b.md) and opens them in the content
// viewer; every other href is the sanitizer's, as before. The flag is false outside
// one synchronous toFragment() call; inside it it is 'any' (a resolver was passed)
// or 'drive' (the default).
let parkLocalFileLinks = false;
DOMPurify.addHook('uponSanitizeAttribute', (node, data) => {
  if (!parkLocalFileLinks || node.tagName !== 'A' || data.attrName !== 'href') return;
  const parsed = parseLocalFileHref(data.attrValue);
  if (!parsed) return;
  if (parkLocalFileLinks === 'drive' && !/^[A-Za-z]:\//.test(parsed.path)) return;
  node.setAttribute(FILE_ATTR, data.attrValue);
  data.keepAttr = false;
});

// source (markdown, untrusted) -> sanitized DocumentFragment. The one place
// parse + sanitize happen; static and streaming modes both funnel through it
// so there is exactly one sanitization boundary to audit, not two.
function toFragment(source, fileLinks = null, ids = true, wikilinks = null, onPending = null) {
  let html;
  try {
    html = marked.parse(String(source ?? ''), { gfm: true, async: false });
  } catch {
    // marked is expected to never throw on arbitrary text, but this is
    // agent-authored input feeding a shared surface — fall back to literal
    // text rather than let a parser edge case blank the whole transcript.
    return DOMPurify.sanitize(String(source ?? ''), { ...SANITIZE_CONFIG, ALLOWED_TAGS: [] });
  }
  parkLocalFileLinks = fileLinks ? 'any' : 'drive';
  try {
    const fragment = DOMPurify.sanitize(html, SANITIZE_CONFIG);
    // A URL or an absolute path in the TEXT becomes a link (render/autolink.js), before the parked markdown
    // links get their final form, so the label of one is never linked again. Stateless (a fresh fragment every flush) and gated
    // on the cheap candidate test: a body with nothing to link costs one regex test.
    const candidate = mayHaveLinks(html, { ids });
    if (candidate) linkifyFragment(fragment, { fileLink: viewerFileLink, ids });
    if (fileLinks) applyFileLinks(fragment, fileLinks.resolve);
    else applyDefaultFileLinks(fragment, viewerFileLink); // a walk over the anchors only, next to a marked parse + a sanitize
    // WIKILINKS (opt-in): `[[Name]]`, `![[pic.png]]` and a relative `![](pic.png)`, on the sanitised fragment (render/wikilinks.js).
    // Gated on the cheap test: no `[[` and no <img> in the html, no walk.
    if (wikilinks && (html.includes('[[') || html.includes('<img'))) {
      const { pending } = applyWikilinks(fragment, wikilinks);
      if (pending && onPending) onPending(pending);
    }
    return fragment;
  } finally {
    parkLocalFileLinks = false;
  }
}

// --- static mode -------------------------------------------------------------
//
// A finished body in, a detached `.markdown-body` DOM subtree out — the same
// shape web/markdown.js's renderMarkdown returns, so a future call site can
// swap one import for the other with no other changes.

// wikilinks (optional) — a render/wikilinks.js resolver. Names it has not been answered for yet show as plain text; once the
// answer is in this container redraws itself once (the resolver then holds every answer, so the second pass has nothing pending).
export function renderMarkdown(source, { fileLinks = null, ids = true, wikilinks = null } = {}) {
  let pending = null;
  const container = el('div', { class: 'markdown-body' }, toFragment(source, fileLinks, ids, wikilinks, (p) => { pending = p; }));
  highlightCodeBlocks(container);
  addCodeCopyButtons(container);
  if (pending) {
    pending.then(() => {
      container.replaceChildren(toFragment(source, fileLinks, ids, wikilinks));
      highlightCodeBlocks(container);
      addCodeCopyButtons(container);
    });
  }
  return container;
}

// --- streaming mode ----------------------------------------------------------
//
// Created once per live transcript, then fed successive text deltas as they
// arrive over SSE. marked has no incremental/streaming parse mode
// (each call re-parses its whole input from scratch), so this keeps the full
// accumulated raw text and re-parses that on every flush — NOT a per-delta
// re-render, though: appends coalesce into at most one re-parse per animation
// frame (rAF), so a burst of small deltas in the same frame costs one parse,
// not N. Documented tradeoff, not hidden: this is "re-render the whole thing"
// per the plan's own allowed v0 fallback, just batched. A truly incremental
// AST-diff renderer would need a parser built for it (marked isn't); revisit
// if transcript re-parse cost ever shows up as a real problem.
//
// DOM churn is also scoped: replaceChildren only touches this stream's own
// container, never anything else on the page.

// scrollContainer (optional) — the ancestor scrolling element (the
// transcript pane's own .transcript-card), if this stream lives inside one.
// replaceChildren below tears out and reinserts this stream's entire
// rendered subtree on every flush, which defeats the browser's scroll
// anchoring: if the element the browser was anchoring the scroll position to
// happens to live inside this subtree (e.g. the user scrolled up to reread
// mid-stream), the anchor is destroyed along with it and the browser can
// fall back to pinning scroll to the top. When scrollContainer is given,
// flush() explicitly preserves its distance-from-bottom across the
// replacement instead of relying on anchoring — this also naturally keeps
// an at-bottom reader pinned to the bottom as the stream grows, with no
// separate "am I near the bottom" check needed here.
//
// fileLinks (optional) — a render/fileLinks.js resolver: local file links in the
// text become links to the in-app file viewer (or plain text with a tooltip when
// out of scope). The resolver loads its repo roots lazily; when they arrive this
// stream re-renders so the links it showed as plain text meanwhile resolve.
export function createStreamingMarkdown(scrollContainer, { fileLinks = null, ids = true } = {}) {
  const container = el('div', { class: 'markdown-body markdown-stream' });
  let raw = '';
  let rafHandle = null;

  function flush() {
    rafHandle = null;
    const distanceFromBottom = scrollContainer
      ? scrollContainer.scrollHeight - scrollContainer.scrollTop
      : null;
    container.replaceChildren(toFragment(raw, fileLinks, ids));
    // Re-runs every flush, same as the re-parse above — the streaming
    // container only ever holds this one stream's own fenced blocks, so
    // this stays O(code so far), not a new quadratic cost on top of the
    // full-buffer re-parse this function already documents accepting.
    highlightCodeBlocks(container);
    addCodeCopyButtons(container); // a flush rebuilds the blocks, so a "Copied" label in flight resets with them
    if (distanceFromBottom != null) {
      scrollContainer.scrollTop = scrollContainer.scrollHeight - distanceFromBottom;
    }
  }

  function scheduleFlush() {
    if (rafHandle == null) rafHandle = requestAnimationFrame(flush);
  }

  fileLinks?.subscribe(() => scheduleFlush());

  return {
    element: container,
    // Append a text delta (e.g. one SSE assistant-text-delta event's worth).
    append(deltaText) {
      raw += String(deltaText ?? '');
      scheduleFlush();
    },
    // Replace the whole buffer outright (e.g. a reconnect resends the full
    // transcript rather than a delta) — same coalesced-flush path as append.
    replaceAll(fullText) {
      raw = String(fullText ?? '');
      scheduleFlush();
    },
    // Force an immediate synchronous re-render (e.g. on turn-end, or right
    // before reading the container back out for a screenshot/test) instead
    // of waiting for the next animation frame.
    finalize() {
      if (rafHandle != null) { cancelAnimationFrame(rafHandle); }
      flush();
    },
  };
}
