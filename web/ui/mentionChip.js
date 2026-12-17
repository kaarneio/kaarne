// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE renderer that turns Kaarne content
// references in a displayed message into inline chips.
//
// What the composer writes (views/mentionDropdown.js's formatMentionToken):
//     [<token word>:<kind>/<id> "title"] (COMPOSER_TOKEN below)   kind: memory | work | file | session | thread | channel
// stays the plain token while it is typed, stored and sent. What a message SHOWS is
// this chip: a kind icon, the title, for a session its LIVE status, and a click that
// opens the dashboard view of the thing. The agent never sees the chip: the server
// expands the token into a compact typed reference (ApiRoutes.cpp, expand_mention_
// tokens), and the queued-message list / the transcript echo show that expanded text,
// so the no-excerpt expanded forms are chips too:
//     [Kaarne session <id> "title" status=<status>]      [Kaarne plan|task|... <id> "title"]
// (a reference carrying an excerpt, "...\n<excerpt>]", is left as the text it is).
// The header word is Kaarne (the old header word is not read).
//
// Escaping: the chip is built with el()/text nodes only. A title is a text node,
// never HTML, so a title of `<img onerror=...>` shows as those characters.
//
// Routes (no new route; every one already exists in app.js):
//   session -> #/orchestrator/<id>
//   work    -> its plan / goal page; a task or question has no page of its own, so the
//              click looks the item up (search, scope=work) and opens its plan, falling
//              back to the work search for the title
//   memory  -> #/search?tab=memories&q=<title> (there is no per-memory page)
//   thread  -> #/inbox/<thread id>   channel -> #/inbox/<channel id>   (the
//              Inbox page and the phone both open either from that one address; a plain link, no lookup)
//   file    -> #/wiki?repo=<repo id>&path=<path> (the repo id is looked up on click from
//              the "workspace/repoKey" half of the reference), falling back to file search

import { el, icon } from '../dom.js';
import { api } from '../api.js';
import { subscribe as subscribeSessions, getRows } from '../sessionStore.js';
import { routeOfNode, runIn, navigateHash } from './tabRoute.js'; // A pinned tab's own route

// The composer token — the server's own grammar (kind = lowercase letters, id =
// up to the first space, title = up to the next quote on the same line). The opener is [kaarne:.
const COMPOSER_TOKEN = /\[kaarne:([a-z]{1,16})\/(\S+) "([^"\n]*)"\]/;
// [<header word> <kind> <id> "title"( status=|kind=<word>)?] — the compact expansion with no excerpt.
const EXPANDED_TOKEN = /\[Kaarne (session|task|plan|question|goal|memory) (\S+) "([^"\n]*)"(?: (status|kind)=([A-Za-z0-9_-]+))?\]/;
const ANY_TOKEN = new RegExp(`${COMPOSER_TOKEN.source}|${EXPANDED_TOKEN.source}`, 'g');
const COMPOSER_KINDS = new Set(['memory', 'work', 'file', 'session', 'thread', 'channel']);
const WORK_KINDS = new Set(['task', 'plan', 'question', 'goal']);

const KIND_ICON = { session: 'terminal', work: 'check', memory: 'history', file: 'folder', thread: 'mail', channel: 'group' };
const KIND_LABEL = { session: 'Session', work: 'Work item', memory: 'Memory', file: 'File', thread: 'Thread', channel: 'Channel' };

export function hasMention(text) {
  if (typeof text !== 'string' || !text.includes('[')) return false;
  return mentionSegments(text).some((s) => s.mention);
}

// text -> [{ text } | { mention: { raw, kind, id, title, status?, memoryKind?, workKind? } }, …]
// Tokens of an unknown kind stay text.
export function mentionSegments(text) {
  const source = text == null ? '' : String(text);
  const out = [];
  let last = 0;
  ANY_TOKEN.lastIndex = 0;
  for (let m = ANY_TOKEN.exec(source); m; m = ANY_TOKEN.exec(source)) {
    let mention = null;
    if (m[1] !== undefined) {
      if (COMPOSER_KINDS.has(m[1])) mention = { raw: m[0], kind: m[1], id: m[2], title: m[3] };
    } else if (m[4] !== undefined) {
      const kind = m[4] === 'memory' ? 'memory' : m[4] === 'session' ? 'session' : 'work';
      mention = { raw: m[0], kind, id: m[5], title: m[6] };
      if (kind === 'work' && WORK_KINDS.has(m[4])) mention.workKind = m[4];
      if (m[7] === 'status') mention.status = m[8];
      if (m[7] === 'kind') mention.memoryKind = m[8];
    }
    if (!mention) continue;
    if (m.index > last) out.push({ text: source.slice(last, m.index) });
    out.push({ mention });
    last = m.index + m[0].length;
  }
  if (last < source.length) out.push({ text: source.slice(last) });
  return out;
}

function safeDecode(s) {
  try { return decodeURIComponent(s); } catch { return s; }
}

// "ws/repoKey:path" (a file reference's decoded id) -> { root, path }.
function splitFileId(id) {
  const decoded = safeDecode(id);
  const colon = decoded.indexOf(':');
  return colon < 0 ? { root: '', path: decoded } : { root: decoded.slice(0, colon), path: decoded.slice(colon + 1) };
}

// The text a reference reads as (the chip's own label): a title, '#name' for a channel; an
// empty title falls back to the id (a session id is shortened, as the chip does).
export function mentionLabel(mention) {
  const { kind, id } = mention;
  const title = mention.title || (kind === 'session' ? String(id).slice(0, 12) : String(id));
  return kind === 'channel' ? `#${title}` : title;
}

// A reference cut off by a length cap (a token or a header ending inside its id or its title):
// the opener, kind/id, and what is there of the title, with no closing `]`. Only ever the tail.
const TRUNCATED_TAIL = /\[(?:kaarne:([a-z]{1,16})\/[^\s\]"]*|Kaarne (?:session|task|plan|question|goal|memory) [^\s\]"]*)(?: "([^"\n\]…]*))?"?\s*…?$/;

// A symbol reference (the composer token with kind "symbol"). mentionSegments deliberately does not
// make it a chip (no chip kind yet, no producer: the composer filters symbol hits), so the
// preview helper maps it to its label on its own. The contract is explicit: a list preview
// never shows the raw symbol token, even though no composer writes one today.
const SYMBOL_TOKEN = /\[kaarne:symbol\/(\S+) "([^"\n]*)"\]/g;
// The kinds a LIST PREVIEW labels: the chip kinds plus symbol. Used by mentionPlainText only.
const PREVIEW_KINDS = new Set([...COMPOSER_KINDS, 'symbol']);
const PREVIEW_KIND_LABEL = { ...KIND_LABEL, symbol: 'Symbol' };

// text -> the same text with every reference as its label, no markup: for a list PREVIEW
// (a card line, a row) that shows a post's first characters as plain text. One truncated
// reference at the end reads as its kind ("Channel", "Symbol") or its partial title plus an
// ellipsis, never as the raw token. A text without a reference comes back unchanged.
export function mentionPlainText(text) {
  const source = text == null ? '' : String(text);
  if (!source.includes('[')) return source;
  const segments = mentionSegments(source);
  const parts = segments.map((s) => {
    if (s.mention) return mentionLabel(s.mention);
    return s.text.replace(SYMBOL_TOKEN, (_, id, title) => mentionLabel({ kind: 'symbol', id, title }));
  });
  const last = segments.at(-1);
  if (last && last.text !== undefined) {
    const m = TRUNCATED_TAIL.exec(parts[parts.length - 1]);
    if (m && (m[1] === undefined || PREVIEW_KINDS.has(m[1]))) {
      const kindWord = m[1] !== undefined ? (PREVIEW_KIND_LABEL[m[1]] ?? m[1]) : 'Reference';
      const label = m[2] ? `${m[1] === 'channel' ? '#' : ''}${m[2]}…` : `${kindWord}…`;
      parts[parts.length - 1] = parts[parts.length - 1].slice(0, m.index) + label;
    }
  }
  return parts.join('');
}

// The address a chip links to without any lookup (also what a middle-click / "copy link"
// sees); a work item or file may be refined on click, see resolveClickHref.
export function mentionHref(mention) {
  const { kind, id, title } = mention;
  const enc = encodeURIComponent;
  if (kind === 'session') return `#/orchestrator/${enc(id)}`;
  if (kind === 'thread' || kind === 'channel') return `#/inbox/${enc(id)}`;
  if (kind === 'memory') return `#/search?tab=memories&q=${enc(title)}`;
  if (kind === 'file') return `#/search?tab=files&q=${enc(splitFileId(id).path)}`;
  if (mention.workKind === 'goal') return `#/work/goals/${enc(id)}`;
  if (mention.workKind === 'task') return '#/work/tasks';
  if (mention.workKind === 'question') return '#/work/questions';
  return `#/work/plans/${enc(id)}`;
}

function workHitHref(hit) {
  const enc = encodeURIComponent;
  if (hit.workKind === 'plan') return `#/work/plans/${enc(hit.workId)}`;
  if (hit.workKind === 'goal') return `#/work/goals/${enc(hit.workId)}`;
  if (hit.workKind === 'task') return hit.planId ? `#/work/plans/${enc(hit.planId)}` : '#/work/tasks';
  if (hit.workKind === 'question') return hit.planId ? `#/work/plans/${enc(hit.planId)}` : '#/work/questions';
  return null;
}

// The lookups a click may need (a work item's real page; a file's repo id). Resolves to a
// hash; never rejects — a failed lookup falls back to the plain href.
let getJsonOverride = null;
export function _setGetJsonForTests(fn) { getJsonOverride = fn; }

export async function resolveClickHref(mention, getJson = null) {
  const get = getJson ?? getJsonOverride ?? ((path) => api.get(path));
  const fallback = mentionHref(mention);
  try {
    if (mention.kind === 'work' && !(mention.workKind === 'plan' || mention.workKind === 'goal')) {
      const res = await get(`/api/search?q=${encodeURIComponent(mention.title)}&scope=work`);
      const hit = (res?.hits ?? []).find((h) => h.workId === mention.id);
      const href = hit ? workHitHref(hit) : null;
      if (href) return href;
      return mention.workKind ? fallback : `#/search?tab=work&q=${encodeURIComponent(mention.title)}`;
    }
    if (mention.kind === 'file') {
      const { root, path } = splitFileId(mention.id);
      const slash = root.indexOf('/');
      if (slash > 0) {
        const repos = await get(`/api/workspaces/${encodeURIComponent(root.slice(0, slash))}/repos`);
        const repo = (repos ?? []).find((r) => r.repoKey === root.slice(slash + 1));
        if (repo) return `#/wiki?repo=${repo.id}&path=${encodeURIComponent(path)}`;
      }
    }
  } catch { /* fall through */ }
  return fallback;
}

// --- session status (live) ------------------------------------------------------------------

const STATUS_TONE = { running: 'info', exited: 'neutral', killed: 'critical' };

function statusNode(status) {
  const tone = STATUS_TONE[status] ?? 'neutral';
  return el('span', { class: `mention-chip-status mention-chip-status-${tone}`, 'data-status': status, title: `session ${status}` },
    el('span', { class: 'mention-chip-status-dot', 'aria-hidden': 'true' }), status);
}

function paintStatus(chipNode, status) {
  const current = chipNode.querySelector?.('.mention-chip-status');
  if (!status) { current?.remove(); return; }
  if (current?.getAttribute('data-status') === status) return;
  const next = statusNode(status);
  if (current) current.replaceWith(next); else chipNode.append(next);
}

function liveSessionChips() {
  const root = typeof document === 'undefined' ? null : document.body;
  if (!root || typeof root.querySelectorAll !== 'function') return [];
  return [...root.querySelectorAll('a.mention-chip-session')].filter((n) => n.isConnected);
}

let unsubscribe = null;
let checkQueued = false;

// The shared refresher: repaints every session chip on screen from the sessions store's rows.
export function refreshSessionChips(rows) {
  const byId = new Map((rows ?? []).map((r) => [r.sessionId, r]));
  for (const node of liveSessionChips()) {
    const row = byId.get(node.getAttribute('data-mention-id'));
    if (row?.status) paintStatus(node, row.status);
  }
}

// One shared subscription to the sessions store while any session chip is on screen, dropped
// when none is (checked after the chips settle into the document, and at each store tick).
function syncLive() {
  const any = liveSessionChips().length > 0;
  if (any && !unsubscribe) unsubscribe = subscribeSessions((rows) => { refreshSessionChips(rows); if (!liveSessionChips().length) syncLive(); });
  else if (!any && unsubscribe) { unsubscribe(); unsubscribe = null; }
}

function queueLiveCheck() {
  if (checkQueued || typeof setTimeout !== 'function') return;
  checkQueued = true;
  const t = setTimeout(() => { checkQueued = false; syncLive(); }, 0);
  t?.unref?.();
}

// --- the chip ------------------------------------------------------------------------------

function modifiedClick(ev) {
  return ev.defaultPrevented || ev.button > 0 || ev.ctrlKey || ev.metaKey || ev.shiftKey || ev.altKey;
}

// mention -> a detached <a class="mention-chip …">. `status` for a session comes from the
// sessions store when it already knows the row (else the reference's own status=, else none
// until the store reports it).
export function mentionChip(mention) {
  const { kind, id } = mention;
  const title = mention.title || (kind === 'session' ? String(id).slice(0, 12) : String(id));
  const label = mention.workKind ? mention.workKind : (KIND_LABEL[kind] ?? kind).toLowerCase();
  const node = el('a', {
    class: `mention-chip mention-chip-${kind}`,
    href: mentionHref(mention),
    'data-mention-kind': kind,
    'data-mention-id': id,
    title: `${label}: ${title}`,
  },
    el('span', { class: 'mention-chip-icon' }, icon(KIND_ICON[kind] ?? 'hub', 12)),
    el('span', { class: 'mention-chip-title' }, mentionLabel(mention)));
  if (kind === 'memory' && mention.memoryKind) node.append(el('span', { class: 'mention-chip-sub' }, mention.memoryKind));
  if (kind === 'session') {
    const row = getRows().find((r) => r.sessionId === id);
    const status = row?.status ?? mention.status ?? null;
    if (status) node.append(statusNode(status));
    queueLiveCheck();
  }
  if (kind === 'work' || kind === 'file') {
    node.addEventListener('click', async (ev) => {
      if (modifiedClick(ev)) return;
      ev.preventDefault();
      // A chip drawn inside a pinned tab opens its target in THAT tab, not the live address. The tab is read
      // now (synchronously, from the node) because the lookup below awaits past the tab's event window.
      const route = routeOfNode(node);
      const href = await resolveClickHref(mention);
      if (typeof location !== 'undefined') runIn(route, () => navigateHash(href)); // route null: the live address, as before
    });
  }
  return node;
}

// text -> an array of strings and chips (a drop-in for the plain text child of a message
// bubble); a text without a reference comes back as [text] unchanged.
export function renderMentionText(text) {
  const source = text == null ? '' : String(text);
  if (!source.includes('[')) return [source];
  return mentionSegments(source).map((s) => (s.mention ? mentionChip(s.mention) : s.text));
}

// Test seam.
export function _resetLiveForTests() {
  if (unsubscribe) unsubscribe();
  unsubscribe = null;
  checkQueued = false;
}
