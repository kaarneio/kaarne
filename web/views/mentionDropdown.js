// SPDX-License-Identifier: AGPL-3.0-or-later
// The two triggers are separate. `#` is the Kaarne CONTENT reference picker (this file's original
// job, below) in every composer that mounts it; `@` is people and agents -- a channel /
// thread composer's member and `@s:<session>` picks -- and does not open the content picker
// any more. A composer that starts a conversation passes `address`:
// there `@` picks the RECIPIENT agent (recipientPicker.js). Any other composer has no `@` popup.
//
// The content-mention dropdown: typing # in a plain
// <textarea> (no contenteditable rewrite) opens a
// small keyboard-navigable popup, searches Kaarne's own content via the
// same GET /api/search backend the dashboard's search page already uses
// (memories + work items + file/doc lines, see
// the note at the bottom of this file for the file-kind's own shape),
// and inserts a compact reference token at the caret on pick. The token is
// NEVER the full content — the /messages route expands it server-side at
// send time, so a mention stays cheap in
// the textarea and fresh (re-resolved, not client-cached) in what the
// agent actually receives.
//
// Standalone and self-contained (same "build it, wire it in later"
// discipline providerPicker.js's own header describes) — attachMention-
// Dropdown() is the only integration point a caller needs; nothing here
// assumes it's mounted inside any particular composer markup, so the
// same call works for orchestratorComposer.js's real composer AND
// a future quick-chat surface without modification.

import { el, replace } from '../dom.js';
import { api } from '../api.js';
import { inboxStore } from '../inboxStore.js';
import {
  fetchAgentRows, orderAgentRecipients, agentHit, agentHitTitle, agentHitSubtitle,
  ADDRESS_MAX_AGENTS, ADDRESS_MAX_MEMBERS,
} from './recipientPicker.js';

// The reference token (formatMentionToken below writes it) — kind is "memory", "work", "file", or
// "thread" / "channel" -- another conversation of the Inbox, id =
// the thread id / the channel id (the server leaves a kind it does not expand as written, so the
// token stays in the post and ui/mentionChip.js renders it), or
// "session" (a work_link's `spawned_by` chain
// wired the delegation graph this same task added to the board — a
// launched worker's own session is now a thing worth @-mentioning back
// to a lead). A work item's OWN kind — goal/plan/task/question — is
// resolved server-side via the existing get-by-id auto-detection, the
// server's own resolve_work_id dispatch; carrying the generic "work"
// here keeps the grammar closed instead of encoding all four separately.
// `title` is a human label ONLY, never trusted as content — the server re-resolves
// the id fresh at expansion time, so a title that's since gone stale
// (renamed, deleted) is the "degrades gracefully" case, not a bug
// here. A literal `"` in a title is escaped to `'` — the token's own
// closing delimiter, not full escaping, since titles are never rendered
// as markup from this string.
export function formatMentionToken(kind, id, title) {
  const safeTitle = String(title ?? '').replace(/"/g, "'");
  return `[kaarne:${kind}/${id} "${safeTitle}"]`;
}

// The programmatic half of the token-insertion API (the composer needs a small
// programmatic token-insertion API, used by the Ask-AI affordance; the
// typed-@ dropdown inserts through the same path). Replaces [start, end) of `textarea`'s value
// with `token`, leaves the caret right after it plus one trailing space
// (so typing continues naturally), and dispatches a real 'input' event —
// setting .value programmatically fires nothing on its own, and any
// caller tracking the textarea's own live value (draft-saving, a
// character counter) needs to see this change the same way a keystroke
// would.
export function insertMentionToken(textarea, token, start, end) {
  const value = textarea.value;
  const insertion = token + ' ';
  textarea.value = value.slice(0, start) + insertion + value.slice(end);
  const caret = start + insertion.length;
  textarea.setSelectionRange(caret, caret);
  textarea.dispatchEvent(new Event('input', { bubbles: true }));
  textarea.focus();
}

const DEBOUNCE_MS = 200;
const MAX_RESULTS = 8;
const THREAD_AGENT_ROWS = 2;
const AGENT_HINT_LINE = '@s: — pick a running agent';

// The channel composer's two extra mention kinds, the
// grammar of the ONE server-side resolver (Storage/MentionResolver.hpp): `@<slug>`
// is a workspace member (a human), `@s:<session-id-prefix>` is an agent session.
// They are PLAIN TEXT in the post (the server resolves them at send time, the
// reference tokens above are expanded by a different route), inserted
// by the same insertMentionToken path. The session prefix is 12 characters: the
// resolver treats an ambiguous prefix as no mention at all, so a short one that
// two sessions share would silently notify nobody.
const SESSION_PREFIX_LEN = 12;

export function formatMemberMention(slug) { return `@${slug}`; }
export function formatSessionMention(sessionId) { return `@s:${String(sessionId).slice(0, SESSION_PREFIX_LEN)}`; }

// The composer's hint BEFORE Post. A bare `@s` (no
// colon) or an `@<name>` that is no member's slug resolves to nobody on the server; saying so while
// the user types is the point (the old footer only said it after the post had gone out). There is
// no role/title form: ids stay the address, the picker is how a person finds one.
const MENTION_RE = /(?<![\w.@-])@(s:)?([A-Za-z0-9_-]+)/g; // the resolver's token shape (api.js's mock parses the same)

// `thread`: a thread reply reaches its own agent already and cannot @-address another, so there the
// advice is the person list only.
export function unmatchedMentionHint(name, thread = false) {
  if (thread) {
    return name === 's'
      ? '“@s” matches nobody — this thread already reaches its agent; @name brings a person in.'
      : `“@${name}” matches nobody — pick a person from the @ list.`;
  }
  return name === 's'
    ? '“@s” matches nobody — type @s: then pick a running agent.'
    : `“@${name}” matches nobody — pick a person from the @ list, or type @s: then pick a running agent.`;
}

// The hint strings (deduplicated) for the tokens in `text` the server would not resolve to a person:
// a bare `@s` and any `@<name>` that is not a member slug. `memberSlugs`: a Set of the workspace's
// slugs, or null when the list is not known (a paired device may not read it) -- then only `@s` can
// be called out. `caret`: the word still being typed is left alone, except `@s`, the very mistake this
// exists for, which is called out at once. `@s:<prefix>` is the server's to resolve (the delivery
// footer, mentionDelivery.js, says what became of it).
export function unmatchedMentionHints(text, { caret = null, memberSlugs = null, thread = false } = {}) {
  const out = [];
  const seen = new Set();
  const source = String(text ?? '');
  for (const m of source.matchAll(MENTION_RE)) {
    if (m[1]) continue;
    const name = m[2].replace(/-+$/, '');
    const end = m.index + m[0].length;
    if (name === 's' && source[end] === ':') continue; // `@s:` typed, nothing after it yet
    if (caret != null && end === caret && name !== 's') continue;
    if (memberSlugs && memberSlugs.has(name.toLowerCase())) continue;
    if (name !== 's' && !memberSlugs) continue;
    if (seen.has(name)) continue;
    seen.add(name);
    out.push(unmatchedMentionHint(name, thread));
  }
  return out;
}

// The workspace's people: GET /api/principals filtered to the not-revoked members of
// `workspace` (an admin is a member of any workspace the route lists them in).
// `anyWorkspace` (address mode with workspace 'all'): every not-revoked principal.
async function fetchMemberHits(workspace, anyWorkspace = false) {
  try {
    const rows = await api.get('/api/principals', { fresh: true });
    const everywhere = anyWorkspace && workspace === 'all';
    return (rows ?? [])
      .filter((p) => !p.revokedAt && (everywhere || (p.memberships ?? []).some((m) => m.workspace === workspace)))
      .map((p) => ({ resultType: 'channel_member', slug: p.slug, label: p.label }));
  } catch {
    return [];
  }
}

function filterMembers(members, query) {
  const q = query.toLowerCase();
  return members
    .filter((m) => !q || m.slug.toLowerCase().includes(q) || (m.label ?? '').toLowerCase().includes(q))
    .sort((a, b) => Number(b.slug.toLowerCase().startsWith(q)) - Number(a.slug.toLowerCase().startsWith(q)))
    .slice(0, MAX_RESULTS);
}

// file_line's own id: percent_decode("<repoRoot>:<path>") server-side
// (ApiRoutes.cpp's expand_mention_tokens) — repoRoot is the FULL
// canonical "workspace_slug/repo_key" (the
// disambiguation fix, GET /api/search's repoRoot field), never the
// workspace-stripped `repo` display key. encodeURIComponent because
// either half can contain a literal space, which the token grammar's
// space-terminated id field can't otherwise carry.
function resultKey(hit) {
  if (hit.resultType === 'channel_member') return hit.slug;
  if (hit.resultType === 'address_agent') return hit.sessionId;
  if (hit.resultType === 'channel_session') return hit.sessionId;
  if (hit.resultType === 'channel_agent_form') return '@s:';
  if (hit.resultType === 'memory') return hit.memoryId;
  if (hit.resultType === 'file_line') return encodeURIComponent(`${hit.repoRoot}:${hit.path}`);
  if (hit.resultType === 'session') return hit.sessionId;
  if (hit.resultType === 'thread') return hit.threadId;
  if (hit.resultType === 'channel') return hit.channelId;
  return hit.workId;
}

function resultTitle(hit) {
  if (hit.resultType === 'channel_member') return `@${hit.slug}`;
  if (hit.resultType === 'address_agent') return agentHitTitle(hit);
  if (hit.resultType === 'channel_session') return hit.title || hit.sessionId;
  if (hit.resultType === 'channel_agent_form') return '@s:';
  if (hit.resultType === 'file_line') return hit.path;
  if (hit.resultType === 'session') return hit.title || hit.sessionId;
  if (hit.resultType === 'channel') return `#${hit.title}`;
  return hit.title || '(untitled)';
}

// An agent offered in a THREAD composer is shown but cannot be picked —
// the server ignores an @s: mention in a thread (one lineage, no fan-out).
export const THREAD_AGENT_NOTE = 'threads reach the agent lineage only';

function resultSubtitle(hit) {
  if (hit.resultType === 'address_agent') return agentHitSubtitle(hit);
  if (hit.resultType === 'channel_session' && hit.disabled) return `agent · ${hit.status} · ${THREAD_AGENT_NOTE}`;
  if (hit.resultType === 'channel_agent_form') return 'agent · pick a running session';
  if (hit.resultType === 'channel_member') return hit.label && hit.label !== hit.slug ? `member · ${hit.label}` : 'member';
  if (hit.resultType === 'channel_session') return `agent · ${hit.status} · @s:${String(hit.sessionId).slice(0, SESSION_PREFIX_LEN)}`;
  if (hit.resultType === 'memory') return hit.kind; // fact | decision | lesson | preference
  if (hit.resultType === 'file_line') return 'file' + (hit.startLine ? ` · line ${hit.startLine}` : '');
  if (hit.resultType === 'session') return `session · ${hit.status}`;
  if (hit.resultType === 'channel') return `channel${hit.workspaceSlug ? ` · ${hit.workspaceSlug}` : ''}`;
  if (hit.resultType === 'thread') return `thread${hit.state ? ` · ${hit.state}` : ''}${hit.workspaceSlug ? ` · ${hit.workspaceSlug}` : ''}`;
  return `${hit.workKind}${hit.workStatus ? ` · ${hit.workStatus}` : ''}`; // goal|plan|task|question
}

// `@session` doesn't ride GET /api/search (that
// route's own resultType enum is memory|work|file_line|symbol; adding
// a fifth kind there would touch shared, heavily-used search
// infrastructure for a narrow autocomplete win). Sessions are few
// enough per workspace that a second, small fetch against the
// already-existing GET /api/agent-sessions list route — filtered
// client-side by title/id substring — is the honest, low-risk fit.
// `workspace` is optional: attachMentionDropdown() has no workspace
// context of its own, a caller passes it in when it has one (every
// composer does); omitted, `@session` simply finds nothing rather than
// guessing which workspace to ask.
//
// Reviewed against the server's
// now-default-bounded list route (Storage::kDefaultAgentSessionListLimit,
// 500 newest-updated rows): this
// call already passes no `limit`, so it already gets exactly that
// default. Confirmed as the right fit, no change needed — this is a
// recency-biased autocomplete (MAX_RESULTS below caps the dropdown to 8
// picks out of however many substring-match), the same "most likely
// what you meant" posture as an `@file`/`@symbol` mention, not an exact
// id lookup that must never miss (contrast orchestratorSession.js/
// orchestratorStandalone.js/quickChatTenant.js's own fixes, this same
// task, which resolve ONE specific known sessionId and so pass an
// explicit `limit=all`).
//
// `ranked` (the `@s:` / thread-agent callers, not the `#` content
// picker): the server's updated_at order buries a long-lived Chief, so the rows are
// ordered like the address picker (running -> idle -> exited, Chief then Overseer
// first, rotated predecessors dropped) BEFORE the MAX_RESULTS slice.
export function selectSessionRows(rows, query, ranked = false) {
  const q = String(query ?? '').toLowerCase();
  if (ranked) return orderAgentRecipients(rows, q).slice(0, MAX_RESULTS);
  return (rows ?? [])
    .filter((r) => !q || (r.title ?? '').toLowerCase().includes(q) || r.sessionId.toLowerCase().includes(q))
    .slice(0, MAX_RESULTS);
}

// The channel composer's `@s:` list offers LIVE agents
// only: a running session (idle included: status running, needsInput). Exited and killed rows are
// hidden here, so a stopped agent can never be picked into a post that would reach nobody. Rotated
// predecessors are already dropped by orderAgentRecipients (the lineage head is the live row).
export function selectLiveSessionRows(rows, query) {
  return selectSessionRows((rows ?? []).filter((r) => r?.status === 'running'), query, true);
}

// The agent query inside a composer's `@` text, or null when the text is not an agent form. `s:` is the
// inserted spelling; `s;` is accepted as a typed search spelling ("@s;Chief" -> query "Chief"). Only the
// picker reads it: a pick always inserts `@s:<12-char id prefix>`, the one form the server resolves.
export function agentQueryOf(query) {
  const q = String(query ?? '');
  return /^s[:;]/i.test(q) ? q.slice(2) : null;
}

async function fetchSessionHits(query, workspace, ranked = false, liveOnly = false) {
  if (!workspace) return [];
  try {
    const rows = await api.get(`/api/agent-sessions?workspace=${encodeURIComponent(workspace)}&includeQuick=1`);
    if (liveOnly) {
      return selectLiveSessionRows(rows, query)
        .map((r) => ({ resultType: 'session', sessionId: r.sessionId, title: r.title, status: r.status }));
    }
    return selectSessionRows(rows, query, ranked)
      .map((r) => ({ resultType: 'session', sessionId: r.sessionId, title: r.title, status: r.status }));
  } catch {
    return []; // degrades to "no session matches" -- memory/work/file hits still come through
  }
}

// threads and channels in the `#` picker. GET /api/search has no
// thread/channel kind (its resultType enum is memory|work|file_line|symbol), and none is needed: the
// Inbox already holds both lists. They come from the page's ONE inbox feed (inboxStore.js: every
// thread of mine + every channel of my workspaces), so the picker sends no request and starts no
// poll of its own; a composer with its own copy of the feed (the phone) passes `conversations`.
// A thread has no title field: its title is the card's -- "<role> · <session title>", or the origin
// work item when the session has no title -- and a query is matched against that, the origin title
// and the last message (title matches first). A channel matches on its name (and topic).
// Same-workspace rows lead (the sessions in the picker are the composer's workspace's too).
const CONVERSATION_ROWS = 4;

// (views/inbox.js's senderLabel, kept here: inbox.js imports this file.)
function threadSender(t) {
  if (t?.senderRole) return t.senderRole;
  if (t?.senderDeleted) return 'Deleted session';
  return 'Agent';
}

export function threadRefTitle(t) {
  if (t?.senderTitle) return `${threadSender(t)} · ${t.senderTitle}`;
  if (t?.origin?.title) return `${threadSender(t)} — ${t.origin.title}`;
  return threadSender(t);
}

export function selectConversationHits(threads, channels, query, workspace = null) {
  const q = String(query ?? '').toLowerCase();
  const has = (v) => String(v ?? '').toLowerCase().includes(q);
  const lead = (a, b) => Number(Boolean(workspace) && b.workspaceSlug === workspace)
    - Number(Boolean(workspace) && a.workspaceSlug === workspace);
  const chans = (channels ?? [])
    .filter((c) => c?.channelId && (!q || has(c.name) || has(c.topic)))
    .sort((a, b) => lead(a, b) || Number(String(b.name ?? '').toLowerCase().startsWith(q)) - Number(String(a.name ?? '').toLowerCase().startsWith(q)))
    .map((c) => ({ resultType: 'channel', channelId: c.channelId, title: c.name || c.channelId, workspaceSlug: c.workspaceSlug ?? null }));
  const thrs = (threads ?? [])
    .filter((t) => t?.threadId)
    .map((t) => ({ t, title: threadRefTitle(t) }))
    .filter(({ t, title }) => !q || has(title) || has(t.origin?.title) || has(t.lastMessageText))
    .sort((a, b) => lead(a.t, b.t) || Number(has(b.title)) - Number(has(a.title)))
    .map(({ t, title }) => ({ resultType: 'thread', threadId: t.threadId, title, state: t.state ?? null, workspaceSlug: t.workspaceSlug ?? null }));
  // Channels first when the query names one; threads fill what is left. Always some of each when both match.
  const room = CONVERSATION_ROWS;
  const takeChans = Math.min(chans.length, Math.max(room - Math.min(thrs.length, 2), 1));
  return [...chans.slice(0, takeChans), ...thrs.slice(0, room - takeChans)];
}

function fetchConversationHits(query, workspace, source) {
  try {
    const feed = typeof source === 'function' ? source() : null;
    const threads = feed?.threads ?? inboxStore.getThreads();
    const channels = feed?.channels ?? inboxStore.getChannels();
    return selectConversationHits(threads, channels, query, workspace);
  } catch {
    return [];
  }
}

// Finds the mention currently being typed at the caret, if any: a trigger
// (`#` Kaarne content, `@` people/agents) at the start of the text or preceded
// by whitespace/newline (so `foo@bar` mid-word never triggers, matching how
// mentions read everywhere else), with no whitespace between it and the caret
// (once a space is typed, that mention attempt is over — closing the dropdown
// is the honest read, not a stale search hanging around). Returns
// { start, query, trigger } or null.
function activeMentionAt(text, caret) {
  const upToCaret = text.slice(0, caret);
  let start = upToCaret.length;
  while (start > 0 && !/\s/.test(upToCaret[start - 1])) start -= 1; // the word under the caret
  const trigger = upToCaret[start];
  if (trigger !== '#' && trigger !== '@') return null;
  const query = upToCaret.slice(start + 1);
  if (/[#@]/.test(query)) return null; // a second trigger inside the word: not a mention attempt
  return { start, query, trigger };
}

// Attaches the mention dropdown to `textarea`. `workspace`?
// the slug the `#` session candidates are fetched from;
// omitted, sessions just never match (see fetchSessionHits).
// `#<text>` (every composer) searches Kaarne's content: sessions, threads and channels (by title),
// memories, work items, files, and inserts the reference token.
// `conversations`? — () => {threads, channels}: where the `#` picker reads the Inbox's
// threads and channels from; the default is the page's shared feed (inboxStore.js). The phone, which
// keeps its own copy of GET /api/inbox, passes it.
// `channel`? — true for a channel composer: `@` alone
// lists the workspace's members, `@<slug>` inserts `@<slug>`, `@s:<text>` lists
// the workspace's agent sessions and inserts `@s:<id prefix>`. Off (the default),
// `@` opens nothing.
// `thread`? — true for an Inbox THREAD reply composer: the same
// member list as `channel`, but the agent sessions (what `@s:` lists) are shown greyed with
// THREAD_AGENT_NOTE and cannot be picked, and a bare `@` appends a couple of them after the
// members so the greying is discoverable.
// `members`? — () => [{slug, label?}] | Promise of the same: the member
// list for `channel` / `thread` mode when the caller has a better source than GET /api/principals
// (the phone: a paired device may not read that route, so it offers the people it has seen).
// `address`? — (recipient) => void, for a composer that STARTS a
// conversation (quick-chat idle, Inbox "New message"): `@` lists the workspace's agent sessions
// (running, then idle, then exited greyed — recipientPicker.js orderAgentRecipients) followed by
// its members. Picking an agent removes the typed `@query` and hands the agent row to `address`
// (the caller shows it as the recipient chip and sends with newThread); picking a member inserts
// `@<slug>` (the server invites them into the new thread). `workspace` 'all' lists every
// workspace's agents. `#` stays the content picker.
// `onHint`? — (string[]) => void, `channel` / `thread`: called on every edit with the
// hints for tokens that match nobody (unmatchedMentionHints), [] when there are none.
// In `channel` mode the list also teaches the agent form: a bare `@` ends with a non-pickable
// "@s: — pick a running agent" line, a typed `@s` offers an "@s:" completion row, and `@s:` with no
// agent says so.
// Returns { detach() }.
export function attachMentionDropdown(textarea, { workspace, channel = false, thread = false, members = null, address = null, onHint = null, conversations = null } = {}) {
  const addressMode = typeof address === 'function';
  const memberMode = channel || thread || addressMode;
  const channelOnly = channel && !thread && !addressMode; // the channel composer proper
  let popup = null;
  let results = [];
  let activeIndex = 0;
  let mention = null; // { start, query, trigger } — the trigger currently open
  let debounceTimer = null;
  let requestSeq = 0;
  let membersPromise = null; // channel mode: the workspace's people, fetched once per attach

  const loadMembers = () => {
    if (typeof members !== 'function') return (membersPromise ??= fetchMemberHits(workspace, addressMode));
    return Promise.resolve(members()).then((rows) => (rows ?? [])
      .map((p) => ({ resultType: 'channel_member', slug: p.slug, label: p.label })), () => []);
  };

  function closePopup() {
    if (popup) { popup.remove(); popup = null; }
    rowsSignature = null;
    mention = null;
    results = [];
    activeIndex = 0;
    if (debounceTimer != null) { clearTimeout(debounceTimer); debounceTimer = null; }
  }

  // ONE popup node lives for the dropdown's whole open
  // life. The old renderPopup() built a brand-new node and replaceWith()'d the old one on every
  // call -- and mouseenter and ArrowUp/Down both called it -- so (1) the new node's scrollTop was
  // 0 (wheel-scrolling moved rows under the pointer, fired mouseenter, rebuilt, snapped to the
  // top), (2) the row under the pointer was swapped between mouseenter and mousedown (the
  // document-level capture handler saw a target no longer inside `popup` and closed the popup
  // before the row's own pick() ran), and (3) nothing ever scrolled the active row into view.
  // Now the rows are rebuilt only when the RESULT SET (or empty-state text) changes; an active-row
  // change just moves the -active class, and only the keyboard follows the active row.
  let rowsSignature = null;

  function emptyText() {
    if (channelOnly && agentQueryOf(mention.query) != null) {
      const aq = agentQueryOf(mention.query);
      return aq ? `No running agent matches “${aq}”.` : 'No agents in this workspace yet.';
    }
    return mention.query ? 'No matches.'
      : mention.trigger === '@' && addressMode ? 'No agents or members here yet.'
      : mention.trigger === '@' ? 'Type a member’s name, or @s: for an agent…'
      : 'Type to search memories, work items, sessions, threads, channels and files…';
  }

  // Non-pickable teaching lines under the rows (never in `results`: arrows and Enter skip them).
  function footLines() {
    return channelOnly && mention.trigger === '@' && !mention.query ? [AGENT_HINT_LINE] : [];
  }

  function buildRows() {
    const foot = footLines().map((line) => el('div', { class: 'mention-dropdown-hint', 'data-mention-hint': 'agent' }, line));
    if (!results.length) return [el('div', { class: 'mention-dropdown-empty' }, emptyText()), ...foot];
    return [...results.map((hit, i) => el('div', {
      class: 'mention-dropdown-row' + (i === activeIndex ? ' mention-dropdown-row-active' : '') + (hit.disabled ? ' mention-dropdown-row-disabled' : ''),
      'aria-disabled': hit.disabled ? 'true' : null,
      onMousedown: (ev) => { ev.preventDefault(); pick(i); },
      onMouseenter: () => setActive(i, false), // hover moves the highlight only: no rebuild, no scroll
    },
      el('div', { class: 'mention-dropdown-title' }, resultTitle(hit)),
      el('div', { class: 'mention-dropdown-subtitle' }, resultSubtitle(hit)))), ...foot];
  }

  function signature(list = results) {
    const foot = footLines().length ? '+hint' : '';
    if (!list.length) return `empty:${emptyText()}${foot}`;
    return list.map((h) => `${h.resultType}:${resultKey(h)}:${h.disabled ? 1 : 0}`).join('|') + foot;
  }

  // A search came back. When it is the list already on screen (a keystroke or poll tick that changed
  // nothing) the highlight stays where the user put it; a different list starts at `firstActive`.
  function setResults(next, firstActive) {
    const same = signature(next) === rowsSignature;
    results = next;
    if (!same) activeIndex = firstActive;
  }

  // Keep the active row inside the popup's own viewport (manual scrollTop: scrollIntoView could
  // also scroll an ancestor, and the DOM stand-ins lack it). Rows are positioned against the popup
  // (position:fixed makes it their offsetParent).
  function followActive() {
    const row = popup?.querySelectorAll('.mention-dropdown-row')[activeIndex];
    if (!row || !popup.clientHeight) return;
    const top = row.offsetTop;
    const bottom = top + row.offsetHeight;
    if (top < popup.scrollTop) popup.scrollTop = top;
    else if (bottom > popup.scrollTop + popup.clientHeight) popup.scrollTop = bottom - popup.clientHeight;
  }

  function anchorPopup() {
    const rect = textarea.getBoundingClientRect();
    popup.style.setProperty('--mention-left', `${rect.left}px`);
    popup.style.setProperty('--mention-top', `${rect.top}px`);
  }

  function setActive(index, follow) {
    activeIndex = index;
    if (!popup) return;
    popup.querySelectorAll('.mention-dropdown-row').forEach((row, i) => {
      row.classList.toggle('mention-dropdown-row-active', i === activeIndex);
    });
    if (follow) { anchorPopup(); followActive(); } // a key press also re-anchors (the composer may have moved)
  }

  function renderPopup() {
    // Position: the page CSP is `style-src 'self'`, which blocks an inline style ATTRIBUTE (the
    // browser drops it, and the popup fell back to in-flow). So the node carries no `style`
    // attribute: the layout (position:fixed, transform:translateY(-100%)) is the .mention-dropdown
    // class in style.css, and only the caret anchor is written — through the CSSOM
    // (style.setProperty, which CSP allows) as two custom properties the class reads. Custom
    // properties rather than style.left/top, so the phone's sheet (.m-app .mention-dropdown, a
    // sheet pinned under the top bar) still wins: an inline left/top would beat it.
    // Fixed + JS-set beats CSS-relative here: .sidebar's overflow would clip it.
    const sig = signature();
    if (!popup) {
      popup = el('div', { class: 'mention-dropdown' }, buildRows());
      document.body.append(popup);
      rowsSignature = sig;
      followActive();
    } else if (sig !== rowsSignature) {
      replace(popup, buildRows());
      popup.scrollTop = 0; // a different list starts at the top (then follows its active row)
      rowsSignature = sig;
      followActive();
    } else {
      setActive(activeIndex, false); // same rows (an input tick): keep the node and its scrollTop
    }
    anchorPopup();
  }

  function pick(index) {
    const hit = results[index];
    if (!hit || !mention || hit.disabled) return;
    if (hit.resultType === 'address_agent') {
      // The recipient, not a token: the typed `@query` goes away and the caller shows the chip.
      const caret = textarea.selectionStart;
      const value = textarea.value;
      textarea.value = value.slice(0, mention.start) + value.slice(caret).replace(/^ /, '');
      textarea.setSelectionRange(mention.start, mention.start);
      textarea.dispatchEvent(new Event('input', { bubbles: true }));
      closePopup();
      address({ ...hit });
      textarea.focus();
      return;
    }
    if (hit.resultType === 'channel_agent_form') {
      // Complete the form and keep typing: the input event re-opens the popup on `@s:` (the agent list).
      const caret = textarea.selectionStart;
      textarea.value = textarea.value.slice(0, mention.start) + '@s:' + textarea.value.slice(caret);
      const next = mention.start + 3;
      textarea.setSelectionRange(next, next);
      textarea.dispatchEvent(new Event('input', { bubbles: true }));
      textarea.focus();
      return;
    }
    if (hit.resultType === 'channel_member' || hit.resultType === 'channel_session') {
      const text = hit.resultType === 'channel_member' ? formatMemberMention(hit.slug) : formatSessionMention(hit.sessionId);
      insertMentionToken(textarea, text, mention.start, textarea.selectionStart);
      closePopup();
      return;
    }
    const kind = hit.resultType === 'memory' ? 'memory'
      : hit.resultType === 'file_line' ? 'file'
      : hit.resultType === 'session' ? 'session'
      : hit.resultType === 'thread' || hit.resultType === 'channel' ? hit.resultType
      : 'work';
    // A channel's row reads "#name"; its token carries the bare name (the chip adds the "#").
    const token = formatMentionToken(kind, resultKey(hit), kind === 'channel' ? hit.title : resultTitle(hit));
    const caret = textarea.selectionStart;
    insertMentionToken(textarea, token, mention.start, caret);
    closePopup();
  }

  async function runSearch(query, trigger) {
    const seq = ++requestSeq;
    try {
      if (trigger === '@') {
        if (!memberMode) { results = []; renderPopup(); return; }
        if (addressMode) {
          const agentsOnly = query.toLowerCase().startsWith('s:');
          const agentQuery = agentsOnly ? query.slice(2) : query;
          const [rows, people] = await Promise.all([fetchAgentRows(workspace), agentsOnly ? [] : loadMembers()]);
          if (seq !== requestSeq || !mention) return;
          const agents = orderAgentRecipients(rows, agentQuery).slice(0, ADDRESS_MAX_AGENTS).map(agentHit);
          const next = [...agents, ...filterMembers(people, agentQuery).slice(0, ADDRESS_MAX_MEMBERS)];
          setResults(next, Math.max(0, next.findIndex((h) => !h.disabled)));
          renderPopup();
          return;
        }
        const agentQuery = channelOnly ? agentQueryOf(query) : (query.toLowerCase().startsWith('s:') ? query.slice(2) : null);
        if (agentQuery != null) {
          const sessionHits = await fetchSessionHits(agentQuery, workspace, true, channelOnly);
          if (seq !== requestSeq || !mention) return;
          setResults(sessionHits.map((h) => ({ ...h, resultType: 'channel_session', disabled: thread })), 0);
          renderPopup();
          return;
        }
        const [members, agents] = await Promise.all([
          loadMembers(),
          thread ? fetchSessionHits(query, workspace, true) : [],
        ]);
        if (seq !== requestSeq || !mention) return;
        // Thread mode: up to THREAD_AGENT_ROWS greyed agents close the list, after the members.
        const greyed = agents.slice(0, THREAD_AGENT_ROWS)
          .map((h) => ({ ...h, resultType: 'channel_session', disabled: true }));
        // A typed `@s` is almost always the start of `@s:`: offer the completion first.
        const form = channelOnly && query.toLowerCase() === 's' ? [{ resultType: 'channel_agent_form' }] : [];
        setResults([...form, ...filterMembers(members, query).slice(0, MAX_RESULTS - greyed.length - form.length), ...greyed], 0);
        renderPopup();
        return;
      }
      // `#`: Kaarne content. Session candidates ride a separate small fetch
      // (fetchSessionHits' own comment) alongside the shared search call —
      // one Promise.all, not two sequential round-trips.
      const [res, sessionHits] = await Promise.all([
        // A search that fails (a paired phone may not read /api/search) leaves the sessions, threads
        // and channels this picker can still offer.
        api.get(`/api/search?q=${encodeURIComponent(query)}&scope=all`).catch(() => null),
        fetchSessionHits(query, workspace),
      ]);
      const conversationHits = fetchConversationHits(query, workspace, conversations);
      if (seq !== requestSeq || !mention) return; // superseded by a later keystroke, or the mention already closed
      // The content picker is scoped to memories + work + file/doc lines; only
      // symbol hits (scope=all's remaining result type) are filtered out
      // here — symbols are excluded in favor of plain file paths
      // the harness already understands natively. Sessions lead:
      // a typed query against a small, per-workspace session
      // list is usually the more specific match a user meant.
      const kaarneHits = (res?.hits ?? [])
        .filter((h) => h.resultType === 'memory' || h.resultType === 'work' || h.resultType === 'file_line');
      // threads and channels (a title match) sit between the sessions and the rest, and
      // keep their rows when sessions or search hits would fill the list.
      const room = MAX_RESULTS - conversationHits.length;
      const head = sessionHits.slice(0, room);
      setResults([...head, ...conversationHits, ...kaarneHits.slice(0, room - head.length)], 0);
      renderPopup();
    } catch {
      if (seq !== requestSeq || !mention) return;
      results = [];
      renderPopup();
    }
  }

  function onInput() {
    const next = activeMentionAt(textarea.value, textarea.selectionStart);
    if (!next) { closePopup(); return; }
    if (next.trigger === '@' && !memberMode) { closePopup(); return; } // `@` is members/agents; this composer has none
    const isNewTrigger = !mention || mention.start !== next.start || mention.trigger !== next.trigger;
    mention = next;
    if (isNewTrigger) { results = []; activeIndex = 0; }
    renderPopup();
    if (debounceTimer != null) clearTimeout(debounceTimer);
    if (!mention.query) {
      results = []; renderPopup();
      if (mention.trigger === '@') runSearch('', '@'); // a bare @ lists the members
      return;
    }
    const { query, trigger } = mention;
    debounceTimer = setTimeout(() => runSearch(query, trigger), DEBOUNCE_MS);
  }

  function onKeydown(ev) {
    if (!popup) return;
    if (ev.key === 'ArrowDown') {
      ev.preventDefault();
      if (results.length) setActive((activeIndex + 1) % results.length, true);
    } else if (ev.key === 'ArrowUp') {
      ev.preventDefault();
      if (results.length) setActive((activeIndex - 1 + results.length) % results.length, true);
    } else if (ev.key === 'Enter' || ev.key === 'Tab') {
      if (results.length) { ev.preventDefault(); pick(activeIndex); }
    } else if (ev.key === 'Escape') {
      ev.preventDefault();
      ev.stopPropagation();
      closePopup();
    }
  }

  // A click/blur outside the textarea AND the popup itself closes it —
  // 'blur' alone would fire before a mousedown-on-a-row's own pick()
  // runs, which is exactly why pick() is wired to mousedown (fires
  // before blur) rather than click.
  function onDocumentMousedown(ev) {
    if (!popup) return;
    if (ev.target === textarea || popup.contains(ev.target)) return;
    closePopup();
  }

  // The hint before Post. The people list is fetched once (loadMembers); until it
  // is there only `@s` is called out.
  let hintSeq = 0;
  function onHintInput() {
    if (!(channelOnly || thread) || typeof onHint !== 'function') return;
    const seq = ++hintSeq;
    const text = textarea.value;
    const caret = textarea.selectionStart;
    if (!text.includes('@')) { onHint([]); return; }
    onHint(unmatchedMentionHints(text, { caret, memberSlugs: null, thread }));
    // A caller-supplied list (the phone: the people seen so far) is not the whole workspace, so it
    // cannot prove a name unknown: only the default GET /api/principals list is authoritative.
    if (typeof members === 'function') return;
    loadMembers().then((people) => {
      if (seq !== hintSeq) return; // a later edit owns the hint
      const slugs = people.length ? new Set(people.map((p) => String(p.slug).toLowerCase())) : null;
      onHint(unmatchedMentionHints(text, { caret, memberSlugs: slugs, thread }));
    }, () => {});
  }

  textarea.addEventListener('input', onInput);
  textarea.addEventListener('input', onHintInput);
  textarea.addEventListener('keydown', onKeydown);
  textarea.addEventListener('blur', () => setTimeout(closePopup, 150)); // deferred: lets a mousedown-triggered pick() run first
  document.addEventListener('mousedown', onDocumentMousedown, true);

  function detach() {
    closePopup();
    textarea.removeEventListener('input', onInput);
    textarea.removeEventListener('input', onHintInput);
    textarea.removeEventListener('keydown', onKeydown);
    document.removeEventListener('mousedown', onDocumentMousedown, true);
  }

  return { detach };
}

// File/doc mentions landed: a file_line hit's own
// `repoRoot` (GET /api/search's addition alongside the pre-existing,
// workspace-stripped `repo` display key) carries the FULL canonical
// "workspace_slug/repo_key" — the unambiguous handle
// expand_mention_tokens' "file" kind resolves server-side, with the
// same visible_repo_ids zero-leak check every other repo-scoped route
// uses.
