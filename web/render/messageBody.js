// SPDX-License-Identifier: AGPL-3.0-or-later
// Renders an Inbox message body (agent report /
// FYI / human reply) as markdown. Used by messageNode() (web/views/inbox.js),
// which the Inbox page, the right rail and the phone page (web/m/inbox.js) all
// build their bubbles with.
//
// Engine: the project's vendored marked (web/vendor/marked.js — the same parser
// render/markdown.js uses), but only its LEXER. This does not go through
// render/markdown.js's marked -> HTML string -> DOMPurify path: that needs a real
// HTML parser at import, and messageNode() is synchronous and statically shared
// by every inbox surface (m/ask.js and m/plans.js lazy-import markdown.js for
// exactly that reason). Here the token tree is walked and nodes are built with
// el()/text nodes only, so there is no HTML string and no innerHTML anywhere:
//   - raw HTML (block or inline) is never an element — it shows as literal text;
//   - images are never fetched — the markdown source stays visible;
//   - links become <a> only for http(s)/mailto, with target=_blank and
//     rel="noopener noreferrer"; any other scheme keeps its source as text;
//   - A link to a local file or folder ([n](/D:/x/y.md), D:\x, file:///...) is
//     handed to an INJECTED builder (opts.fileLink) that returns a content-viewer link;
//     with no builder (the default) it stays literal source, as before. The desktop
//     surfaces inject viewerFileLink() below, which loads the viewer lazily, so the phone
//     page (which never loads viewer.js at import) still imports this module cleanly;
//   - a fence's info string may only add a `language-xxx` class matching
//     [\w+#.-]{1,20}.
//
// "Plain messages look identical": a body whose block structure is nothing but
// paragraphs of plain text (identifiers like snake_case_id, 2*3*4, sha-like
// tokens, backslash paths all count as plain) is returned EXACTLY as before — one
// `.inbox-message-text` div (white-space: pre-wrap) holding the raw string. Only
// a body with real markdown (heading, list, fence, quote, rule, bold/italic,
// code span, link, table...) gets the `.inbox-md` tree. Emphasis markers are
// honoured only when they look intentional (not intraword, not hugging
// whitespace/punctuation), so `src/*/foo*.cpp` stays literal.

import { marked } from '../vendor/marked.js';
import { el } from '../dom.js';
import { mentionSegments, mentionChip, renderMentionText } from '../ui/mentionChip.js';
import { parseLocalFileHref } from './fileLinks.js';
import { wrapCodeBlock } from './codeCopy.js';
import { linkifyPieces, viewerFileLink } from './autolink.js';

// The builder the desktop surfaces inject now lives in render/autolink.js (the shared link finder); the name stays importable here.
export { viewerFileLink };

const MAX_RICH_CHARS = 20000;
const SAFE_HREF = /^(?:https?:|mailto:)/i;
const SAFE_LANG = /^[\w+#.-]{1,20}$/;

// A Kaarne content reference in the text is an inline chip (ui/mentionChip.js);
// text without one is the raw string, exactly as before.
// A URL or an absolute path in the text is a link (render/autolink.js); with nothing to link the container holds
// exactly what it held before.
function plainNode(text) {
  return el('div', { class: 'inbox-message-text' }, linkPieces(renderMentionText(text)));
}

// Reference tokens ride the markdown lexer as private-use placeholders, so a title with `*`, `_` or a
// backtick in it cannot be split into emphasis / code tokens; the chips are put back where the
// placeholder stands (code spans and fences get the literal token back).
const PH_OPEN = '\uE000';
const PH_CLOSE = '\uE001';
const PH_RE = /\uE000(\d+)\uE001/g;
let mentionTable = [];

function protectMentions(source) {
  mentionTable = [];
  if (source.includes(PH_OPEN) || source.includes(PH_CLOSE)) return source;
  return mentionSegments(source).map((seg) => {
    if (!seg.mention) return seg.text;
    mentionTable.push(seg.mention);
    return `${PH_OPEN}${mentionTable.length - 1}${PH_CLOSE}`;
  }).join('');
}

// literal: the token's own source (code); else: strings and chips.
function withMentions(str, literal = false) {
  if (!mentionTable.length || typeof str !== 'string' || !str.includes(PH_OPEN)) return str;
  if (literal) return str.replace(PH_RE, (_, n) => mentionTable[Number(n)]?.raw ?? '');
  const out = [];
  let last = 0;
  for (const m of str.matchAll(PH_RE)) {
    if (m.index > last) out.push(str.slice(last, m.index));
    const mention = mentionTable[Number(m[1])];
    out.push(mention ? mentionChip(mention) : '');
    last = m.index + m[0].length;
  }
  if (last < str.length) out.push(str.slice(last));
  return out;
}

// --- inline ----------------------------------------------------------------

const WORD = /[\p{L}\p{N}]/u;
const EDGE_OK_FIRST = /[\p{L}\p{N}`[]/u;
const EDGE_OK_LAST = /[\p{L}\p{N}`\])]/u;
// A STRONG span may also end in sentence punctuation — `**Bug filed:**`, `**Note.**` —
// the label style agents open messages with. Not for em/del: `src/*/foo.*` must stay literal.
const STRONG_LAST_OK = /[:.,;!?]/u;

function lastChar(token) { return token ? token.raw.slice(-1) : ''; }
function firstChar(token) { return token ? token.raw.charAt(0) : ''; }

// An em/strong/del token is "intentional" when it is not glued to a word on
// either side and its content starts/ends with a word-ish character.
function intentionalMarks(tokens, i) {
  const t = tokens[i];
  const prev = lastChar(tokens[i - 1]);
  const next = firstChar(tokens[i + 1]);
  if ((prev && WORD.test(prev)) || (next && WORD.test(next))) return false;
  const inner = String(t.text ?? '');
  // _x_ / __x__ around a single token is far more often an identifier (__init__)
  // than emphasis in agent prose, which writes bold as **x**: literal unless multi-word.
  if (t.raw.charAt(0) === '_' && !/\s/.test(inner)) return false;
  const last = inner.slice(-1);
  const lastOk = EDGE_OK_LAST.test(last) || (t.type === 'strong' && STRONG_LAST_OK.test(last));
  return EDGE_OK_FIRST.test(inner.charAt(0)) && lastOk;
}

// A link naming a file or folder on this machine: an absolute drive path in any spelling parseLocalFileHref reads
// (/D:/x, D:\x, D:/x, file:///D:/x, with %20, :line, #L12). A site-relative /api/x, a relative path and every other
// scheme are NOT local files here.
const DRIVE_PATH = /^[A-Za-z]:\//;
function localFileOf(t) {
  if (typeof t.href !== 'string') return null;
  const parsed = parseLocalFileHref(t.href);
  return parsed && DRIVE_PATH.test(parsed.path) ? parsed : null;
}

let fileLinkBuilder = null; // set for the duration of one renderMessageBody call
let idLinks = true; // ditto: job / plan ids link (the phone passes ids:false, its router has neither page)

// Strings and nodes -> the same with each run of strings searched for URLs and paths (a path marked split across text tokens
// is one run again). The caller's builder opens a path in the viewer; without one only URLs link.
function linkPieces(pieces, opts = {}) {
  return linkifyPieces(pieces, { fileLink: fileLinkBuilder, ids: idLinks, ...opts });
}

// A link is only ever live for a safe scheme.
function safeLink(t) {
  return typeof t.href === 'string' && SAFE_HREF.test(t.href.trim());
}

// True when every inline token is plain text (or a marker that renders as its own
// literal source), i.e. nothing here needs rich rendering.
function inlinePlain(tokens) {
  return tokens.every((t, i) => {
    if (t.type === 'text' || t.type === 'escape' || t.type === 'br') return !t.tokens || inlinePlain(t.tokens);
    if (t.type === 'em' || t.type === 'strong' || t.type === 'del') return !intentionalMarks(tokens, i);
    return false;
  });
}

// noLink: the tokens sit inside a markdown link (its label), which must not be linked a second time.
function inlineNodes(tokens, noLink = false) {
  const out = [];
  tokens.forEach((t, i) => {
    switch (t.type) {
      case 'text':
        out.push(t.tokens && t.tokens.length ? inlineNodes(t.tokens, noLink) : withMentions(t.raw));
        break;
      case 'escape': out.push(t.raw); break;
      case 'br': out.push(el('br')); break;
      case 'codespan': {
        const literal = withMentions(t.text, true);
        out.push(el('code', { class: 'inbox-md-code' }, noLink ? literal : linkPieces([literal], { code: true })));
        break;
      }
      case 'strong':
      case 'em':
      case 'del':
        if (!intentionalMarks(tokens, i)) { out.push(withMentions(t.raw)); break; }
        out.push(el(t.type, {}, inlineNodes(t.tokens ?? [], noLink)));
        break;
      case 'link':
        if (!safeLink(t)) {
          const file = fileLinkBuilder ? localFileOf(t) : null;
          const made = file ? fileLinkBuilder({ path: file.path, line: file.line, children: inlineNodes(t.tokens ?? [], true) }) : null;
          out.push(made ?? withMentions(t.raw));
          break;
        }
        out.push(el('a', { href: t.href.trim(), target: '_blank', rel: 'noopener noreferrer' }, inlineNodes(t.tokens ?? [], true)));
        break;
      default:
        // html, image, checkbox, anything unknown: the literal source.
        out.push(withMentions(t.raw ?? ''));
    }
  });
  return noLink ? out : linkPieces(out);
}

// --- blocks ----------------------------------------------------------------

function listNode(t) {
  const items = t.items.map((item) => {
    const kids = [];
    if (item.task) kids.push(item.checked ? '[x] ' : '[ ] ');
    for (const k of item.tokens ?? []) if (k.type !== 'checkbox') kids.push(blockNodes([k]));
    return el('li', {}, kids);
  });
  const attrs = { class: 'inbox-md-list' };
  if (t.ordered && t.start !== '' && t.start != null && Number(t.start) !== 1) attrs.start = String(t.start);
  return el(t.ordered ? 'ol' : 'ul', attrs, items);
}

function codeNode(t) {
  const lang = String(t.lang ?? '').split(/\s+/)[0];
  const codeAttrs = SAFE_LANG.test(lang) ? { class: `language-${lang}` } : {};
  // CODE-COPY: a Copy button in the block's top-right corner (render/codeCopy.js)
  return wrapCodeBlock(el('pre', { class: 'inbox-md-pre' }, el('code', codeAttrs, withMentions(String(t.text ?? '').replace(/\n$/, ''), true))));
}

function blockNodes(tokens) {
  const out = [];
  for (const t of tokens) {
    switch (t.type) {
      case 'space': break;
      case 'paragraph': out.push(el('p', {}, inlineNodes(t.tokens ?? []))); break;
      case 'text': out.push(t.tokens && t.tokens.length ? inlineNodes(t.tokens) : linkPieces([withMentions(t.raw)])); break;
      case 'heading': out.push(el(`h${Math.min(Math.max(t.depth | 0, 1), 6)}`, {}, inlineNodes(t.tokens ?? []))); break;
      case 'list': out.push(listNode(t)); break;
      case 'code': out.push(codeNode(t)); break;
      case 'blockquote': out.push(el('blockquote', {}, blockNodes(t.tokens ?? []))); break;
      case 'hr': out.push(el('hr')); break;
      case 'table': out.push(el('pre', { class: 'inbox-md-pre inbox-md-raw' }, withMentions(String(t.raw ?? '').replace(/\n+$/, ''), true))); break;
      default:
        // block html and anything unknown: literal source, never an element.
        out.push(el('p', { class: 'inbox-md-raw' }, withMentions(String(t.raw ?? '').replace(/\n+$/, ''), true)));
    }
  }
  return out;
}

function isPlain(tokens) {
  return tokens.every((t) => t.type === 'space' || (t.type === 'paragraph' && inlinePlain(t.tokens ?? [])));
}

// text (untrusted, any type) -> a detached node for a message bubble's body.
// opts.fileLink: the builder described at viewerFileLink; absent = local file links stay literal source.
// opts.ids (default true): a `bj_<hex>` job id and `plan <32 hex>` link to their pages (render/autolink.js); false = leave them text.
export function renderMessageBody(text, { fileLink = null, ids = true } = {}) {
  const source = text == null ? '' : String(text);
  let tokens;
  try {
    fileLinkBuilder = typeof fileLink === 'function' ? fileLink : null;
    idLinks = ids !== false;
    if (!source || source.length > MAX_RICH_CHARS) return plainNode(source);
    tokens = marked.lexer(protectMentions(source), { gfm: true, breaks: true });
    if (isPlain(tokens)) return plainNode(source);
    return el('div', { class: 'inbox-md' }, blockNodes(tokens));
  } catch {
    // The lexer is not expected to throw on arbitrary text; if it ever does the
    // message still shows, exactly as it did before markdown.
    return plainNode(source);
  } finally {
    fileLinkBuilder = null;
    idLinks = true;
  }
}
