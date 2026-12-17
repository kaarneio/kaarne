// SPDX-License-Identifier: AGPL-3.0-or-later
// The transcript pane: streaming markdown fed by
// the SSE relay (Mcp/ApiRoutes.cpp's GET /api/agent-sessions/:id/events),
// built as a standalone, independently-mountable function so the
// pop-out can reuse it — this file knows nothing about the board's
// own DOM, it just needs a container and a session id.
//
// Native EventSource can't carry a custom Authorization header (the
// browser API has no such hook), and every /api/* route on this dashboard
// requires one — so this reads the SSE response body itself via
// fetch()'s ReadableStream instead of EventSource, replaying the exact
// "id: N\ndata: ...\n\n" framing ApiRoutes.cpp's relay writes.
//
// The relay's own body is raw Claude Code stream-json (NDJSON) — one JSON
// value per line, not markdown. parseTranscriptEvents (lib/transcriptEvents.js,
// which also reads the harness-neutral kaarne_event lines) is a
// best-effort reader of that shape: assistant text deltas, tool_use /
// tool_result content blocks, and the final result
// line; anything else (system events, unrecognized block types) is skipped
// rather than dumped as raw JSON noise into a transcript meant to read as
// prose. This mirrors ClaudeHarness.hpp's own honesty flag: the stream-json
// shape is documented, not independently verified against a live `claude`
// run in this task (spawning one is off-limits — see the safety
// constraint).
//
// tool_use/tool_result specifically: inferred from the Messages API's
// content-block shape (an assistant message's `content` array can hold
// `{type:"tool_use", id, name, input}`; a later user-role message can hold
// `{type:"tool_result", tool_use_id, content, is_error?}` matching by id) —
// NOT independently verified against a live run, same honesty flag as the
// text-only shapes this file already carried before this task.

import { MOCK, getToken, isSignedOut, api, friendlyMessage } from '../api.js';
import { createStreamingMarkdown } from '../render/markdown.js';
import { renderMentionText } from '../ui/mentionChip.js';
import { linkifyPieces, viewerFileLink } from '../render/autolink.js';
import { el, replace, icon, fmtDateTime, fmtBytes } from '../dom.js';
import { createToolCallBlock, createPermissionRequestBlock, AGENT_TOOL_NAMES, agentLabel, formatResultContent } from './toolCallBlock.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { createClaudeFamily, splitPending } from '../lib/permissionFamilies.js';
import { parseTranscriptEvents, isTurnEndLine, unknownEventMessage } from '../lib/transcriptEvents.js';

// The roster's chips are compact: a full
// statusBadge() pill next to the label reads as too heavy for a strip
// meant to sit quietly above the composer, so they match the
// orchestrator bar's own compact-tab language (.orchbar-tab: small
// bordered box, a plain dot instead of a badge) rather than inventing a
// third visual weight. The agent ('group') icon leads each chip so it
// reads as "a sub-agent," the same glyph toolCallBlock.js already uses
// for a Task/Agent call's distinct in-transcript chrome.
const ROSTER_STATUS_WORD = { pending: 'working…', completed: 'done', error: 'error', no_result: 'no result' };

// Renders the onAgentUpdate list (see mountTranscriptPane
// below) as a compact chip strip. A plain function rather than its own
// mount()/update() pair: the caller already owns the container and already
// gets a fresh list on every change, so there's no state to hide behind an
// API — just redraw. Exported so both orchestratorSession.js and its
// pop-out twin orchestratorStandalone.js can share one rendering (roster
// data and its badge vocabulary belong with the parser that produces them).
export function renderAgentRoster(container, agents) {
  if (!agents.length) { replace(container); return; }
  replace(container, agents.map((a) => el('span', { class: 'agent-roster-chip', title: a.label },
    icon('group', 13),
    el('span', { class: 'agent-roster-label' }, a.label),
    el('span', { class: `agent-roster-dot agent-roster-dot-${a.status}`, 'aria-hidden': 'true' }),
    el('span', { class: 'agent-roster-status-word' }, ROSTER_STATUS_WORD[a.status] ?? a.status))));
}

// The line reader (parseTranscriptEvents, isTurnEndLine)
// lives in lib/transcriptEvents.js, shared with every other web consumer;
// re-exported here so the pane's importers (m/ask.js, the tests) are unchanged.
export { parseTranscriptEvents, isTurnEndLine } from '../lib/transcriptEvents.js';

// What each compaction/rotation event
// renders as, DOM-free so a unit test can pin the wording: { modifier,
// label, linkId?, suffix?, note?, summary? } or null for any other event.
function fmtTokens(n) {
  return Number.isFinite(n) ? n.toLocaleString('en-US') : '?';
}
// The phases of those notes, by tone (warning = an error / a resume waiting, critical = gave up, good = recovered).
export const AUTO_RESUME_NOTE_TONES = Object.freeze({
  api_error: 'warning', auto_resume_scheduled: 'warning', auto_resume_sent: 'info',
  auto_resume_gave_up: 'critical', auto_resume_recovered: 'good', auto_resume_cancelled: 'neutral',
});

export function contextMarkerParts(ev) {
  if (!ev) return null;
  if (ev.kind === 'compact_boundary') {
    const how = ev.trigger === 'auto' ? 'Auto-compacted here' : 'Compacted here';
    const sizes = ev.preTokens != null || ev.postTokens != null
      ? ` (${fmtTokens(ev.preTokens)} → ${fmtTokens(ev.postTokens)} tokens)` : '';
    return { modifier: 'compact', label: `${how}${sizes}` };
  }
  if (ev.kind === 'compact_summary') {
    return { modifier: 'compact', label: 'Compaction summary the agent continues from', summary: ev.text ?? '' };
  }
  if (ev.kind === 'context_rotated') {
    const tokens = ev.contextTokens != null ? ` at ${fmtTokens(ev.contextTokens)} tokens` : '';
    return ev.successorSessionId
      ? { modifier: 'rotated', label: `Rotated here${tokens} — continues in `, linkId: ev.successorSessionId }
      : { modifier: 'rotated', label: `Rotated here${tokens}` };
  }
  if (ev.kind === 'context_rotated_from') {
    const tokens = ev.contextTokens != null ? ` (rotated at ${fmtTokens(ev.contextTokens)} tokens)` : '';
    return ev.predecessorSessionId
      ? { modifier: 'rotated-from', label: 'Continues session ', linkId: ev.predecessorSessionId, suffix: tokens }
      : { modifier: 'rotated-from', label: `Continues a rotated session${tokens}` };
  }
  if (ev.kind === 'context_note') {
    // The daemon's own notes about a model API error and its auto-resume (ApiErrorResume.cpp
    // `note`) keep the info line and add a tone, so a give-up reads red and a recovery green in the middle of a transcript.
    const tone = AUTO_RESUME_NOTE_TONES[ev.phase];
    return tone
      ? { modifier: 'note', label: ev.text || ev.phase, note: true, phase: ev.phase, tone }
      : { modifier: 'note', label: ev.text || ev.phase || 'context step', note: true };
  }
  // A harness's own note (a kaarne_event `note`:
  // a Codex plan / web search / approval outcome, a turn Codex started itself,
  // the Kaarne MCP server recovering) -- the same info line as a context note.
  if (ev.kind === 'harness_note') {
    return { modifier: 'note', label: ev.message || ev.subtype || 'harness note', note: true };
  }
  return null;
}

// Transcript stitch — DOM-free wording for the lineage
// seams, exported so a unit test can pin it.
//
// rotationBoundaryParts: the ONE divider drawn per rotation boundary when the
// pane back-fills across it. `atTokens` is the successor row's
// rotatedAtTokens (the predecessor's context size when it was rotated), with
// the caller's fallback being a rotation marker's own contextTokens. The chip
// names the iteration that CONTINUES below the divider (the successor) and
// links to it.
export function rotationBoundaryParts({ atTokens, iteration, successorId }) {
  const tokens = Number.isFinite(atTokens) ? ` at ${fmtTokens(atTokens)} tokens` : '';
  return {
    label: `Rotated here${tokens}`,
    chip: Number.isFinite(iteration) ? `iteration ${iteration}` : 'next iteration',
    chipId: successorId || '',
  };
}

// lineageFooterParts: for a NON-head iteration (its row names a
// rotatedToSessionId), the "continues in iteration k" footer. The link target
// is always the lineage HEAD (the newest member of the row's bounded lineage
// block), never the immediate successor and never a resume call:
// resuming a non-head iteration is a 409. null for a head / never-rotated row.
export function lineageFooterParts(row) {
  if (!row || !row.rotatedToSessionId) return null;
  const members = Array.isArray(row.lineage?.sessions) ? row.lineage.sessions : [];
  const newest = members.length ? members[members.length - 1] : null;
  const myIteration = Number.isFinite(row.rotationIteration) ? row.rotationIteration : null;
  const newestIsLater = newest?.sessionId && newest.sessionId !== row.sessionId
    && (!Number.isFinite(newest.rotationIteration) || myIteration == null || newest.rotationIteration > myIteration);
  const headId = newestIsLater ? newest.sessionId : row.rotatedToSessionId;
  const iteration = newestIsLater && Number.isFinite(newest.rotationIteration)
    ? newest.rotationIteration
    : (myIteration != null ? myIteration + 1 : null);
  return {
    headId,
    iteration,
    label: iteration != null ? `continues in iteration ${iteration}` : 'continues in a later iteration',
  };
}

// The successor's first prompt (ContextRotation.cpp assemble_successor_brief):
// long, machine-written, identical in shape every rotation — collapsed.
const HANDOFF_BRIEF_PREFIX = 'CONTEXT ROTATION SUCCESSOR.';
export function isHandoffBrief(text) {
  return typeof text === 'string' && text.startsWith(HANDOFF_BRIEF_PREFIX);
}

// Given a resolved tool_use's own name/input
// plus its matching tool_result's content and (if the CLI supplied one)
// raw toolUseResult sibling, works out whether this was an
// `orchestrator(action:"wait")` call that came back with reason=="message"
// (the interrupt-and-send delivery) — and if so, the
// array of delivered message strings, else null. Tries `rawResult` (and
// its own `.structuredContent`, the MCP CallToolResult field
// ToolHelpers.cpp's tool_result() actually attaches the JSON to) first,
// then falls back to parsing the ordinary text content as JSON in case a
// future/different relay path puts it there instead — never throws on a
// non-JSON or truncated result, same "skip, don't guess" posture the rest
// of this file's stream-json reading already has.
// `messages[]`
// changed shape from plain strings to {text, attachments} objects (see
// ToolsOrchestrator.cpp's own wait handler comment for why the PUBLIC
// take_wait_messages() stayed string-shaped while this one JSON result grew
// richer). Every entry is normalized to {text, attachments} here so callers
// never need to know which shape a given transcript row happens to be:
// OLD, already-persisted rows (recorded before this task shipped) still
// carry plain strings forever — this file replays raw stream-json exactly
// as it was written, never rewrites history — and normalizing once here
// means every downstream renderer only ever sees one shape.
function normalizeWaitMessage(entry) {
  if (typeof entry === 'string') return { text: entry, attachments: [] };
  if (entry && typeof entry.text === 'string') {
    return { text: entry.text, attachments: Array.isArray(entry.attachments) ? entry.attachments : [] };
  }
  return null;
}

function extractWaitMessages(name, input, content, rawResult) {
  if (name !== 'orchestrator' || !input || input.action !== 'wait') return null;
  const asObject = (value) => {
    if (value == null) return null;
    if (typeof value === 'object') return value;
    if (typeof value !== 'string') return null;
    try { return JSON.parse(value); } catch { return null; }
  };
  const parsed = asObject(rawResult)
    ?? asObject(rawResult?.structuredContent)
    ?? asObject(formatResultContent(content));
  if (!parsed || parsed.reason !== 'message' || !Array.isArray(parsed.messages)) return null;
  return parsed.messages.map(normalizeWaitMessage).filter(Boolean);
}

// Parses one SSE frame's worth of "data: " lines back into the raw body
// (the relay splits a multi-line body across several "data: " lines —
// ApiRoutes.cpp's own comment on why). Ignores the "id: " line here;
// callers that need the cursor read it separately.
function frameBody(rawFrame) {
  return rawFrame
    .split('\n')
    .filter((l) => l.startsWith('data: ') || l === 'data:')
    .map((l) => l.slice(l.startsWith('data: ') ? 6 : 5))
    .join('\n');
}

function frameId(rawFrame) {
  const line = rawFrame.split('\n').find((l) => l.startsWith('id: '));
  return line ? Number(line.slice(4)) : null;
}

// container — where the pane mounts. sessionId — which session to tail.
// onTurnCount(n, meta) — fired every time a new turn boundary is detected,
// so a caller (the breadcrumb) can show a live count without
// re-implementing the same "type":"result" scan. meta:
// { live, hasMore } — see the comment on tailLoaded below for
// what each half means and why a historical marker must not impersonate
// a live turn ending. onAgentUpdate(list) — the
// composer roster: fired whenever a Task/Agent-named tool call starts,
// resolves, or goes dangling, with the CURRENT full list of
// { id, label, status } — same status vocabulary toolCallBlock.js already
// uses ('pending'|'completed'|'error'|'no_result'). onPermissionPending(bool):
// fired whenever the session's set of
// STILL-pending permission requests goes from empty to non-empty or back,
// so a caller CAN grey the composer's send the way needsInput already
// does (mirroring that gate is this task's own stated intent) — wiring
// that gate itself is left to whichever caller adopts this option, not
// done here (orchestratorSession.js/orchestratorComposer.js are a
// concurrent session's active working files this cycle). Returns
// { stop(), getTurnCount(), updateToolCallAnnotations(rows) } — the caller's
// job to call stop() when the pane should stop tailing (session switched,
// pop-out closed), and to feed updateToolCallAnnotations
// the rows from its OWN periodic GET .../tool-calls fetch (the same one
// the collapsed panel already makes — no new route, no new poll cadence)
// so each rendered tool_use block can show its exact started_at/duration
// once ToolCallStore.tool_use_id resolves it, joined by tool_use id — see
// updateToolCallAnnotations's own comment below for the full join shape.
//
// Two additions for a pane that lives in a
// collapsible/hideable panel: the returned API also has notifyVisible()
// (call it when the container becomes visible again: re-pins to the bottom
// unless the user had scrolled up — a scrollTop write while the container is
// display:none is a no-op, see maybeScrollToBottom), and the option
// stopOnHashChange (default true, every existing caller unchanged) — a caller
// that owns a real teardown passes false, because tabs.js keeps a pinned
// tab's view mounted while the LIVE tab navigates, and the self-stop below
// would otherwise kill that pinned session's stream on any navigation.
//
// fileLinks (optional) — a render/fileLinks.js resolver for the
// session being shown: local file links in the agent's text become links to the
// in-app file viewer. Absent, links render as they always did.
//
// ids (optional, default true) — a `bj_<hex>` job id and `plan <32 hex>` in the text link to their pages
// (#/jobs/<id>, #/work/plans/<id>). The phone's Ask AI page passes false: the phone router has neither route.
export function mountTranscriptPane(container, sessionId, { onTurnCount, onUsage, onAgentUpdate, onPermissionPending, permissionFamilies = null, stopOnHashChange = true, fileLinks = null, onSessionClosed = null, ids = true } = {}) {
  // The transcript is rendered as an ORDERED sequence of segments, each
  // either a prose run (its own createStreamingMarkdown instance) or a
  // tool-call block — appended to transcriptBody in arrival order and never
  // reordered. A tool call opens a new segment (finalizing whatever text
  // run preceded it isn't required for correctness, since insertion order
  // already fixes layout order, but it does mean the prose immediately
  // before a tool call always renders before that tool call's pending
  // header appears, rather than depending on the next rAF). `toolCalls`
  // (id -> state) is the actual source of truth for pending/resolved status
  // — it's a plain object graph untouched by any markdown re-flush, unlike
  // DOM state, which is exactly the "survive re-flush" requirement this
  // task exists for.
  const toolCalls = new Map();
  // tool_use id -> the
  // matching tool_call row's { startedAt, durationMs }, joined EXACTLY
  // (schema v70's tool_use_id column, not a nearest-timestamp guess) by
  // the caller (orchestratorSession.js's updateToolCallAnnotations below)
  // feeding rows from the SAME per-session GET .../tool-calls fetch the
  // collapsed panel already makes -- no new route, no new poll. Kept
  // independent of `toolCalls` (rather than folded into ToolCallEntry)
  // because an annotation can arrive for an id BEFORE that block has
  // rendered yet (a poll tick landing between the tool_use event and the
  // next dispatch), same "remember it, apply it the moment it CAN apply"
  // shape unmatchedResults already uses for a split tool_result.
  const toolCallAnnotations = new Map();
  const segments = [];
  const transcriptBody = el('div', { class: 'transcript-body' });
  const statusLine = el('p', { class: 'muted transcript-status' }, 'Connecting…');
  const pane = el('div', { class: 'transcript-pane' }, statusLine, transcriptBody);
  container.append(pane);

  // Opening a session should always land at
  // its LATEST message, not wherever an empty pane's scrollTop happened to
  // start (the top). A naive approach computes "am I near the bottom"
  // ONCE, from scrollHeight/scrollTop measured BEFORE this dispatch's own
  // DOM mutations, then defers the actual scroll to the next animation
  // frame. That snapshot goes stale the moment a session with real history
  // replays in a tight burst (a live `fetch` can hand back its whole
  // backlog across several synchronous reader.read() chunks before the
  // browser ever paints, and .append() updates scrollHeight synchronously
  // even though the scrollTop catch-up hasn't run yet) — each successive
  // call in that burst sees a growing gap versus a still-zero scrollTop,
  // "near bottom" flips false partway through, and the pin gives up
  // somewhere in the middle instead of the true end.
  //
  // Fixed by tracking actual user intent instead of a pre-mutation
  // snapshot: `userScrolledUp` starts false (nothing to preserve on a
  // freshly opened pane — pin to the bottom by default), and only a real,
  // non-programmatic scroll flips it. Every dispatch then unconditionally
  // (re-)schedules a scroll to whatever scrollHeight actually is by the
  // time that frame paints — correct regardless of how bursty the replay
  // was, since it's computed fresh at execution time, never off a captured
  // value. `programmaticScroll` distinguishes our own scrollTop writes
  // (which fire a native 'scroll' event synchronously, same as a user
  // scroll) from the real thing.
  let userScrolledUp = false;
  let programmaticScroll = false;
  container.addEventListener('scroll', () => {
    if (programmaticScroll) { programmaticScroll = false; return; }
    // Scrolling back down near the tail resumes auto-follow, same as any
    // ordinary chat UI — not just a one-way "you touched it, it's yours" trap.
    userScrolledUp = container.scrollHeight - container.scrollTop - container.clientHeight >= 80;
    // Nearing the top is the backfill trigger.
    // Only a REAL scroll gets here (the programmatic early-return above),
    // so pin-to-bottom writes can never fetch history by accident;
    // backfillOlder() itself no-ops while a fetch is in flight or once
    // hasMoreHistory says the beginning was reached.
    if (container.scrollTop < BACKFILL_TRIGGER_PX) backfillOlder();
  });
  function maybeScrollToBottom() {
    if (userScrolledUp) return;
    requestAnimationFrame(() => {
      if (userScrolledUp) return; // a real scroll could have landed between schedule and paint
      programmaticScroll = true;
      container.scrollTop = container.scrollHeight;
    });
  }

  // Without an indicator that the agent is doing
  // anything between "message sent" and its first visible output — the
  // pane just sits static. Shown right after a user turn (echoed via SSE,
  // same as any other event) renders with nothing after it yet; hidden the
  // instant any real content event arrives. Always kept as transcriptBody's
  // LAST child (never mid-stream) so it never has to itself be scroll-safe
  // the way a real segment does.
  const thinkingIndicator = el('div', { class: 'transcript-thinking' },
    el('span', { class: 'transcript-thinking-dot' }),
    el('span', { class: 'transcript-thinking-dot' }),
    el('span', { class: 'transcript-thinking-dot' }));
  function showThinking() {
    // append() on an already-connected node MOVES it rather than
    // duplicating it — always re-append so it stays the last child even if
    // it was already visible (e.g. two user turns land with nothing
    // in between).
    transcriptBody.append(thinkingIndicator);
  }
  function hideThinking() {
    if (thinkingIndicator.isConnected) thinkingIndicator.remove();
  }

  let stopped = false;
  let turnCount = 0;
  let controller = null;

  // Each transcript event
  // is a RAW stdout chunk (TranscriptStore's own "one row per drained
  // chunk"), so a chunk is not exactly one NDJSON line. A chunk carrying
  // SEVERAL lines (the common case — a 200ms drain easily catches a text
  // event plus a tool_use) fails JSON.parse, and a line SPLIT across two
  // chunks fails the same way; feeding each chunk's whole body to
  // JSON.parse would silently drop whole assistant replies. ingest() is
  // a line buffer that spans chunks, parsing only complete lines
  // and holding the remainder until its other half arrives. The turn
  // marker scan lives here too — it has the same split-across-chunks
  // blind spot.
  // onTurnCount's second argument, born with
  // tail-first loading: `{ live, hasMore }`. `live: false` marks a turn
  // boundary REPLAYED from history (the tail window, a backfilled older
  // window, mock replay) as opposed to one that just happened on the
  // stream — consumers flip needsInput on a turn completing, and a
  // historical marker replayed during a scroll-up must never assert
  // "a turn just finished" over the live state. `hasMore` says older
  // history is still unloaded, i.e. the count is turns LOADED, not the
  // session's total — consumers label it "N+" while true. tailLoaded
  // flips once the initial window is in, after which every marker
  // ingest() sees comes off the live SSE tail. (In the degraded
  // tail-fetch-failed path the full since=0 replay runs with
  // tailLoaded already true — indistinguishable from live, exactly the
  // pre-plan-55 behavior, degraded honestly rather than guessed at.)
  let tailLoaded = false;
  let ndjsonBuf = '';
  function ingest(chunk) {
    ndjsonBuf += chunk;
    const events = [];
    let nl;
    while ((nl = ndjsonBuf.indexOf('\n')) !== -1) {
      const line = ndjsonBuf.slice(0, nl);
      ndjsonBuf = ndjsonBuf.slice(nl + 1);
      if (isTurnEndLine(line)) {
        turnCount += 1;
        onTurnCount?.(turnCount, { live: tailLoaded, hasMore: moreHistory() });
      }
      events.push(...parseTranscriptEvents(line));
    }
    dispatchEvents(events);
  }
  // A final line with no trailing newline (a process dying mid-write, or
  // a harness that doesn't newline-terminate its last event) would sit in
  // the buffer forever — flushed once at stream end, never mid-stream.
  function flushIngest() {
    const rest = ndjsonBuf;
    ndjsonBuf = '';
    if (rest.trim()) dispatchEvents(parseTranscriptEvents(rest));
  }

  function currentTextStream() {
    const last = segments[segments.length - 1];
    if (last?.kind === 'text') return last.stream;
    const stream = createStreamingMarkdown(container, { fileLinks, ids });
    segments.push({ kind: 'text', stream });
    transcriptBody.append(stream.element);
    return stream;
  }

  // Wraps a synchronous DOM mutation (e.g. patching an EARLIER tool-call
  // block's output in place — resolveToolCall can resolve any pending id,
  // not just the most recent one) so it can't silently push the reader's
  // current view around. Growing a node above the visible area changes
  // scrollHeight without changing scrollTop, which shifts what's on screen
  // even though no scroll actually happened — the fix is the same
  // distance-from-bottom preservation createStreamingMarkdown's flush()
  // uses for its own replaceChildren.
  function preserveScrollAcross(mutate) {
    const distanceFromBottom = container.scrollHeight - container.scrollTop;
    mutate();
    // Without this flag, this write's own
    // native 'scroll' event reads as a genuine user scroll to the listener
    // above -- and if the corrective scrollTop lands below
    // BACKFILL_TRIGGER_PX (common early in a session, when there isn't
    // much scrolled distance to begin with), it SPURIOUSLY calls
    // backfillOlder(), which prepends content and visibly shifts the view
    // toward the top -- with nobody having actually scrolled at all. Same
    // convention maybeScrollToBottom already uses for its own writes.
    programmaticScroll = true;
    container.scrollTop = container.scrollHeight - distanceFromBottom;
  }

  // Claude Code's
  // final `"type":"result"` line's own `result` field carries the SAME
  // text as the turn's LAST assistant text block — confirmed
  // against decoded transcripts (text events each
  // followed by a byte-identical result event). Comparing
  // the result against the WHOLE turn's concatenated text with strict
  // equality is wrong the moment a turn streams more than one text block
  // (text, tool call, more text: the buffer holds A+B, the result is
  // just B, equality fails, B renders twice). Containment on
  // whitespace-normalized text is the honest test: if everything the
  // result says was already streamed somewhere in this turn, it's a
  // repeat — while a genuinely new result (an error/max-turns message
  // never streamed as assistant content) still renders.
  let turnSinceBoundary = '';
  const normalizeForDedupe = (s) => s.replace(/\s+/g, ' ').trim();

  function appendText(text) {
    currentTextStream().append(text);
    turnSinceBoundary += text;
  }

  // A user turn renders as its own right-aligned chat bubble — plain text
  // (textContent, never markdown-rendered: the user typed literal text,
  // and rendering it would also be an injection surface). Pushed as its
  // own segment so the NEXT assistant text opens a fresh markdown stream
  // below it instead of appending into the one above. Images
  // render above the text as data: URLs built from the echo's
  // own base64 — a data: image src carries no script execution surface,
  // unlike rendering agent-authored markup would.
  // `tag`: an optional small label rendered next
  // to the author line — used for a message that reached this session via
  // the `orchestrator wait` tool_result path rather
  // than an ordinary kaarne_user_message echo, so it reads as "delivered"
  // rather than looking indistinguishable from a normal dashboard send.
  // `attachments` — one chip per
  // entry, rendered whether or not the attachment itself was delivered:
  // a dropped (oversize) one has no `bytes`/`kind` (ApiRoutes.cpp's own
  // echo never decoded it) and is marked visibly so the transcript shows
  // what the Chief actually saw — or, honestly, DIDN'T — rather than
  // silently matching the "[image dropped: too large]" text alone.
  function attachmentChip(a) {
    const dropped = a.delivered === false;
    const label = [a.name || 'attachment', Number.isFinite(a.bytes) ? fmtBytes(a.bytes) : null]
      .filter(Boolean).join(' · ');
    return el('span', { class: `transcript-attachment-chip${dropped ? ' transcript-attachment-dropped' : ''}` },
      dropped ? `⚠ ${label} (dropped)` : `📎 ${label}`);
  }

  function buildUserBubble(text, author, images = [], tag = null, attachments = []) {
    // The successor's machine-written handoff brief
    // is collapsed by default (same chrome as the compaction summary).
    if (isHandoffBrief(text)) {
      return el('details', { class: 'transcript-handoff-brief' },
        el('summary', {}, 'Handoff brief from the previous iteration'),
        el('pre', { class: 'transcript-compact-summary-body' }, text));
    }
    return el('div', { class: 'transcript-user-message' },
      (author || tag) ? el('div', { class: 'transcript-user-author' },
        author || null,
        tag ? el('span', { class: 'transcript-user-tag' }, tag) : null) : null,
      images.map((im) => el('img', {
        class: 'transcript-user-image',
        src: `data:${im.mediaType};base64,${im.data}`,
        alt: 'image the user sent',
      })),
      attachments.length ? el('div', { class: 'transcript-user-attachments' }, attachments.map(attachmentChip)) : null,
      text ? el('div', { class: 'transcript-user-text' }, linkifyPieces(renderMentionText(text), { fileLink: viewerFileLink, ids })) : null);
  }

  function appendUserMessage(text, author, images = [], attachments = []) {
    segments.push({ kind: 'user' });
    transcriptBody.append(buildUserBubble(text, author, images, null, attachments));
  }

  // A message sent to a session that is inside
  // `orchestrator wait` is delivered as that call's own tool_result
  // ({"reason":"message","message":…,"messages":[…]}, ToolsOrchestrator.cpp
  // WaitRegistrationGuard/registry_take_wait_messages), never as its own
  // kaarne_user_message turn — the ONLY place it shows up in the raw
  // stream-json is inside a `orchestrator`/action="wait" tool_use's own
  // tool_result. Rendered as ordinary user bubbles (same styling/class as
  // an owner chat message) tagged "delivered via wait", one per entry of
  // `messages[]` (plural — see this comment on WaitRegistrationGuard: more
  // than one can land in the same poll tick) — the raw tool_result stays
  // collapsible in the block above exactly as before, this is purely
  // additive.
  const WAIT_DELIVERED_TAG = 'delivered via wait';
  // An image-bearing message sent to a
  // waiting session can't put its attachment bytes into `messages[]`
  // (AgentSessionRegistry::queue_message's own comment on why
  // pending_messages stays a plain string queue), so instead it pushes a
  // POINTER string (AgentSessionRegistry.cpp's make_attachment_pointer())
  // alongside the real message, which is still delivered exactly once as
  // an ordinary follow-up next turn. isAttachmentPointer() recognizes that
  // marker by its fixed prefix (kept byte-for-byte in sync with the C++
  // side) so this renders it with a DIFFERENT tag than a genuine
  // wait-delivered message — it is a notice that something is queued, not
  // the message itself, and must never be mistaken for one.
  const ATTACHMENT_POINTER_PREFIX = '[attachment message queued for your next turn: ';
  const ATTACHMENT_QUEUED_TAG = 'attachment queued — see next turn';
  function isAttachmentPointer(text) {
    return typeof text === 'string' && text.startsWith(ATTACHMENT_POINTER_PREFIX);
  }
  function tagForWaitMessage(text) {
    return isAttachmentPointer(text) ? ATTACHMENT_QUEUED_TAG : WAIT_DELIVERED_TAG;
  }
  function appendWaitDeliveredMessages(messages) {
    for (const { text, attachments } of messages) {
      segments.push({ kind: 'user' });
      transcriptBody.append(buildUserBubble(text, '', [], tagForWaitMessage(text), attachments));
    }
  }

  // The relay-gap marker's own in-transcript
  // chrome: a plain inline notice, not a chat bubble (nobody "said" this,
  // it's Kaarne reporting on the relay channel itself), placed exactly
  // where the gap occurred in the ordered stream.
  function appendRelayGapNotice(message) {
    segments.push({ kind: 'relay_gap' });
    transcriptBody.append(el('div', { class: 'transcript-relay-gap' }, icon('warning', 13), ' ', message));
  }

  // A daemon-restart reconcile-
  // then-resume boundary would otherwise be a completely silent seam in the
  // transcript — the old process's last line and the new one's first just
  // sit back to back, indistinguishable from one continuous run. Rendered
  // as its own centered divider (not a chat bubble, not a warning — nobody
  // "said" this and nothing went wrong) so the boundary is visible in BOTH
  // the live tail and a scroll-up backfill window (this function is called
  // from dispatchEvents below AND renderHistoryWindow, the exact same
  // shared-component reasoning appendRelayGapNotice already established).
  // `resumedAt` can be null (an older marker line, or a malformed one) —
  // degrades to a bare "Session resumed" rather than hiding the divider
  // outright, same "absence is a normal answer, not a reason to omit the
  // whole element" posture as the rest of this file.
  function buildResumeDivider(resumedAt) {
    return el('div', { class: 'transcript-resume-divider' },
      el('span', { class: 'transcript-resume-divider-line' }),
      el('span', { class: 'transcript-resume-divider-label' },
        resumedAt ? `Resumed at ${fmtDateTime(resumedAt)}` : 'Session resumed'),
      el('span', { class: 'transcript-resume-divider-line' }));
  }

  // The compaction / rotation seams, same
  // centered-divider chrome as the resume divider above (nobody "said"
  // this; it marks where the model's context was cut). Shared by the live
  // path (dispatchEvents) and the scroll-up backfill (renderHistoryWindow).
  function contextDivider(modifier, ...label) {
    return el('div', { class: `transcript-resume-divider transcript-context-divider transcript-context-divider-${modifier}` },
      el('span', { class: 'transcript-resume-divider-line' }),
      el('span', { class: 'transcript-resume-divider-label' }, ...label),
      el('span', { class: 'transcript-resume-divider-line' }));
  }
  function sessionLink(id) {
    return el('a', { class: 'mono', href: `#/orchestrator/${encodeURIComponent(id)}` }, id.slice(0, 8));
  }
  // One place maps a context event to its element, so the live and the
  // backfill paths can never render the same line two different ways.
  // null = not a context event.
  function buildContextElement(ev) {
    const parts = contextMarkerParts(ev);
    if (!parts) return null;
    if (parts.summary != null) {
      return el('details', { class: 'transcript-compact-summary' },
        el('summary', {}, parts.label),
        el('pre', { class: 'transcript-compact-summary-body' }, parts.summary));
    }
    if (parts.note && parts.tone) {
      return el('div', { class: `transcript-context-note transcript-context-note-auto-resume transcript-context-note-${parts.tone}`, 'data-phase': parts.phase },
        icon('info', 13), ' ', parts.label);
    }
    if (parts.note) return el('div', { class: 'transcript-context-note' }, icon('info', 13), ' ', parts.label);
    const label = parts.linkId ? [parts.label, sessionLink(parts.linkId), parts.suffix ?? ''] : [parts.label];
    return contextDivider(parts.modifier, ...label);
  }

  // Transcript stitch (dashboard-only). The pane reads
  // the opened session's own row (GET /api/agent-sessions/:id: lineage keys
  // + the bounded `lineage` block) and, once its own history is exhausted,
  // keeps back-filling through the PREDECESSOR's own /transcript windows —
  // one divider per boundary, no server-side stitching. The live tail stays
  // this session's own SSE.
  //  - headRow: the opened session's row (null when the read failed — the
  //    pane then behaves exactly as before the lineage existed).
  //  - cursorId / cursorRow: the iteration the backfill cursor is currently
  //    walking (starts at the opened session; steps to rotatedFromSessionId).
  //    cursorRow becomes null at a deleted predecessor: the chain ends.
  //  - rotation hints: contextTokens read off the (suppressed) rotation
  //    markers, the fallback for a boundary whose row has no rotatedAtTokens.
  let headRow = null;
  let cursorId = sessionId;
  let cursorRow = null;
  const hintsFrom = new Map();    // session id -> contextTokens of its kaarne_context_rotated_from line
  const hintsRotated = new Map(); // session id -> contextTokens of its kaarne_context_rotated line

  // The divider + chip replace the daemon's own marker pair (the
  // predecessor's "rotated here" and the successor's "continues session"):
  // a view with the chain to draw would otherwise show the same boundary
  // twice. Only suppressed where the lineage view really covers it — the
  // opened session's own rotated_from line needs a predecessor to step to,
  // its own rotated line needs the footer; any iteration reached by
  // stepping back is always inside the chain.
  function suppressRotationMarker(ev, ownerId) {
    if (ev.kind !== 'context_rotated' && ev.kind !== 'context_rotated_from') return false;
    const fromChain = ownerId !== sessionId;
    if (ev.kind === 'context_rotated_from') return fromChain || !!headRow?.rotatedFromSessionId;
    return fromChain || !!headRow?.rotatedToSessionId;
  }
  function noteRotationHint(ev, ownerId) {
    if (ev.contextTokens == null) return;
    (ev.kind === 'context_rotated_from' ? hintsFrom : hintsRotated).set(ownerId, ev.contextTokens);
  }
  function chainPending() {
    return !!cursorRow?.rotatedFromSessionId;
  }
  // "Older content exists": more windows of the iteration being walked, OR a
  // predecessor iteration still to step into. The turn-count label's "N+".
  function moreHistory() {
    return hasMoreHistory || chainPending();
  }

  function buildRotationBoundary(parts) {
    const chip = parts.chipId
      ? el('a', { class: 'transcript-iteration-chip', href: `#/orchestrator/${encodeURIComponent(parts.chipId)}` }, parts.chip)
      : el('span', { class: 'transcript-iteration-chip' }, parts.chip);
    const node = contextDivider('rotated', parts.label, ' ', chip);
    node.classList.add('transcript-rotation-boundary');
    return node;
  }
  function buildDeletedIterationNotice() {
    return el('div', { class: 'transcript-context-note transcript-iteration-deleted' },
      icon('info', 13), ' ', 'earlier iteration deleted');
  }
  function mountLineageFooter(row) {
    const parts = lineageFooterParts(row);
    if (!parts) return;
    pane.append(el('div', { class: 'transcript-lineage-footer' },
      el('a', { class: 'transcript-iteration-chip', href: `#/orchestrator/${encodeURIComponent(parts.headId)}` }, parts.label)));
  }

  // The context gauge's data feed: the latest assistant
  // message's usage is the live context size; the result event's
  // modelUsage supplies the window. Re-emitted whenever either updates.
  let lastUsage = null;
  let contextWindow = null;
  function emitUsage() {
    if (!lastUsage || !onUsage) return;
    const input = lastUsage.input_tokens ?? 0;
    const cacheRead = lastUsage.cache_read_input_tokens ?? 0;
    const cacheCreation = lastUsage.cache_creation_input_tokens ?? 0;
    const output = lastUsage.output_tokens ?? 0;
    onUsage({
      tokens: input + cacheRead + cacheCreation + output,
      contextWindow,
      breakdown: { input, cacheRead, cacheCreation, output },
    });
  }

  // The composer's sub-agent roster reads presence +
  // status only (not what an agent is doing) off exactly the same Task
  // tool_use/tool_result pairs toolCallBlock.js already renders generically
  // in-transcript (the distinct block chrome, same
  // AGENT_TOOL_NAMES/agentLabel import above) — this is a second, filtered
  // view of the same data, not a separate tracking mechanism.
  //
  // rosterDismissed (entries must not dangle above the
  // composer long after the work was done): a Set of tool_use ids hidden
  // from the ROSTER specifically, cleared at the start of the next user
  // prompt (see clearAgentRoster below, wired off the user_message event).
  // Deliberately NOT deleting from `toolCalls` itself — that Map is also
  // the single source of truth for the in-transcript tool-call BLOCK a
  // dismissed entry still owns; a late tool_result for a dismissed agent
  // call must still be able to resolve that block correctly, it just no
  // longer shows up in this compact strip.
  const rosterDismissed = new Set();
  function emitAgentRoster() {
    if (!onAgentUpdate) return;
    onAgentUpdate([...toolCalls.entries()]
      .filter(([id, entry]) => AGENT_TOOL_NAMES.has(entry.name) && !rosterDismissed.has(id))
      .map(([id, entry]) => ({ id, label: agentLabel(entry.input), status: entry.status })));
  }
  function clearAgentRoster() {
    let changed = false;
    for (const [id, entry] of toolCalls) {
      if (AGENT_TOOL_NAMES.has(entry.name) && !rosterDismissed.has(id)) { rosterDismissed.add(id); changed = true; }
    }
    if (changed) emitAgentRoster();
  }

  // The permission_prompt MCP tool
  // writes its 'pending' row over a completely separate channel
  // (a nested per-session kaarne.exe's own MCP call, sharing this
  // dashboard's DB) than the stream-json NDJSON this pane otherwise
  // tails — nothing about a permission_prompt call appears in the
  // session's own stdout, so it can't be discovered from dispatchEvents
  // the way a real tool_use/tool_result pair is. Polled instead, on the
  // GET route ApiRoutes.cpp already exposes — the same
  // "best-effort, tolerate a blip, try again next tick" posture the SSE
  // reconnect loop above already uses. Rendered as its own segment kind,
  // appended at DISCOVERY time rather than interleaved into the NDJSON's
  // own ordering — an honest v1 limitation of polling a side channel
  // that has no position in that stream to interleave at.
  //
  // The SAME poll, block and count serve every
  // FAMILY of request that waits for a human (web/lib/permissionFamilies.js):
  // Claude's permission rows and, for a Codex-harness session an admin is
  // looking at, the Codex app-server approvals. `permissionFamilies` (the
  // caller's list of adapters; default Claude only) is polled in this ONE tick —
  // no timer of its own for any family. EXTENSION POINT: a third family
  // (user-input questions) is another adapter in that list.
  // Entries are keyed `family:requestId`.
  const families = permissionFamilies ?? [createClaudeFamily({ api })];
  const permissionRequests = new Map(); // "family:requestId" -> { family, item, status, block, deciding }
  let permissionPollTimer = null;
  const permissionKey = (family, requestId) => `${family.id}:${requestId}`;

  function emitPermissionPending() {
    if (!onPermissionPending) return;
    const split = splitPending([...permissionRequests.values()].map((e) => ({ family: e.family.id, status: e.status })));
    // (pending, split): the second argument is additive — the count and its
    // per-family split for the header badge; quick-chat's one-argument caller ignores it.
    onPermissionPending(split.total > 0, split);
  }

  function renderPermissionRequest(family, item) {
    const key = permissionKey(family, item.requestId);
    const block = createPermissionRequestBlock(item, { onDecide: (decision) => decidePermissionRequest(key, decision) });
    permissionRequests.set(key, { family, item, status: item.status, block, deciding: false });
    segments.push({ kind: 'permission', id: key });
    transcriptBody.append(block.element);
    maybeScrollToBottom();
    emitPermissionPending();
  }

  function setEntryStatus(entry, update) {
    entry.status = update.status;
    preserveScrollAcross(() => entry.block.update(update));
    emitPermissionPending();
  }

  async function decidePermissionRequest(key, decision) {
    const entry = permissionRequests.get(key);
    if (!entry || entry.deciding || entry.status !== 'pending') return; // no double submit
    // A family's form may need to say what it wants sent (Codex grants, form
    // content) — or refuse (nothing ticked) without any request.
    const built = entry.item.form?.collect ? entry.item.form.collect(decision) : { extra: {} };
    if (built.error) {
      preserveScrollAcross(() => entry.block.update({ status: 'pending', message: built.error }));
      return;
    }
    entry.deciding = true;
    let result;
    try {
      result = await entry.family.decide(sessionId, entry.item, decision, built.extra);
    } catch (e) {
      result = { ok: false, message: friendlyMessage(e) };
    }
    entry.deciding = false;
    if (result.ok) {
      // The decided row's updatedInput (an edited allow) rides into
      // the block, which shows it next to the original input.
      setEntryStatus(entry, { status: result.status, message: result.row?.message ?? null, updatedInput: result.row?.updatedInput ?? null });
      notify(result.status === 'allow' ? 'Request allowed.' : 'Request denied.', { variant: 'success', id: 'permission-decision' }); // UX-NOTICES
    } else if (result.stale) {
      // A 409: the request is gone (answered elsewhere, new process, exited).
      // Say so in one line, refresh the feed NOW and never send it again.
      setEntryStatus(entry, { status: 'gone', message: result.message });
      pollPermissionRequests();
    } else {
      // Restores the buttons rather than leaving them permanently disabled
      // after a failed attempt (e.g. a non-admin clicking) — the error
      // message rides the block itself, same "state lives in the caller" split
      // this file already follows.
      setEntryStatus(entry, { status: 'pending', message: result.message });
    }
  }

  // One family's reading of its requests into the blocks. A pending Codex request
  // that is no longer listed (decided in another tab, the process replaced or
  // gone) turns into "no longer pending" rather than offering a button that can
  // only 409; Claude rows never vanish from the list, so this is a no-op for them.
  function applyFamilyItems(family, items) {
    const listed = new Set();
    for (const item of items) {
      const key = permissionKey(family, item.requestId);
      listed.add(key);
      const existing = permissionRequests.get(key);
      if (!existing) {
        renderPermissionRequest(family, item);
      } else if (existing.family.id === 'claude' && existing.status !== item.status) {
        existing.item = item;
        setEntryStatus(existing, item);
      }
    }
    if (family.id === 'claude') return;
    for (const [key, entry] of permissionRequests) {
      if (entry.family === family && entry.status === 'pending' && !entry.deciding && !listed.has(key)) {
        setEntryStatus(entry, { status: 'gone', message: 'This request is no longer pending.' });
      }
    }
  }

  async function pollPermissionRequests() {
    if (stopped) return;
    // Each family reads with fresh:true (its own poll): this 3s
    // cadence is shorter than api.js's ~10s TTL cache window. A family that
    // fails keeps what it showed; the next tick tries again, same tolerance the
    // SSE reconnect loop already has for a blip. The families read side by side.
    await Promise.all(families.map(async (family) => {
      let items;
      try {
        items = await family.poll(sessionId);
      } catch {
        return;
      }
      if (!stopped) applyFamilyItems(family, items);
    }));
  }

  function startToolCall(id, name, input) {
    if (id == null) return; // no id to match a later tool_result against -- skip rather than guess
    const block = createToolCallBlock({ name, input, status: 'pending', annotation: toolCallAnnotations.get(id) ?? null });
    toolCalls.set(id, { name, input, status: 'pending', output: null, block });
    segments.push({ kind: 'tool', id });
    transcriptBody.append(block.element);
    emitAgentRoster();
  }

  // Called by the caller (orchestratorSession.js)
  // with the rows from its own periodic GET .../tool-calls fetch (the
  // existing poll, unchanged cadence). Joins by `toolUseId` (schema v70) --
  // a row with no toolUseId (a pre-v70 row, or a call this session's own
  // ingest never captured one for) is skipped, not guessed at. Updates
  // ALREADY-RENDERED blocks in place (setAnnotation is safe to call
  // repeatedly -- it just replaces the same slot's content) and caches
  // every row for any tool_use id that hasn't rendered yet, same as
  // unmatchedResults' own "remember it, apply the instant it's possible"
  // shape.
  function updateToolCallAnnotations(rows) {
    for (const row of rows ?? []) {
      if (!row.toolUseId) continue;
      const ann = { startedAt: row.startedAt, durationMs: row.durationMs ?? null };
      toolCallAnnotations.set(row.toolUseId, ann);
      const entry = toolCalls.get(row.toolUseId);
      if (entry) entry.block.setAnnotation(ann);
    }
  }

  // Under tail-first loading, a tool pair split
  // across the window edge is COMMON, not exceptional: the tail window
  // opens mid-history, so its first tool_result's tool_use may be one
  // backfill fetch away. The old "skip, don't guess" is still right for
  // rendering (nothing to update yet), but the result is now REMEMBERED
  // so the backfilled tool_use can resolve the instant it renders,
  // instead of sitting 'pending' forever over a block that finished long
  // ago. Chronology makes one direction sufficient: a result always
  // streams AFTER its use, so a use rendered during backfill can only
  // ever find its result among ALREADY-PARSED (newer) content — exactly
  // this map — never in the still-unparsed older remainder.
  const unmatchedResults = new Map(); // tool_use id -> { isError, content, rawResult }

  function resolveToolCall(id, { isError, content, rawResult }) {
    const entry = toolCalls.get(id);
    if (!entry) {
      if (id != null) unmatchedResults.set(id, { isError, content, rawResult });
      return;
    }
    entry.status = isError ? 'error' : 'completed';
    entry.output = content;
    preserveScrollAcross(() => entry.block.update(entry));
    emitAgentRoster();
    // Additive: the tool_result block above
    // still renders exactly as before (collapsible raw OUTPUT included),
    // this just also surfaces any wait-delivered message(s) as their own
    // bubbles right after it, in stream order.
    const waitMessages = extractWaitMessages(entry.name, entry.input, content, rawResult);
    if (waitMessages && waitMessages.length) appendWaitDeliveredMessages(waitMessages);
  }

  // Fallback for a block that opens pending and never gets its matching
  // tool_result — a turn ending (or the whole tail ending) is the honest
  // signal that it never will. Idempotent: only touches entries still
  // 'pending', so calling it at both turn_end and stream-close is safe.
  function resolveDangling() {
    const pending = [...toolCalls.values()].filter((entry) => entry.status === 'pending');
    if (!pending.length) return;
    preserveScrollAcross(() => {
      for (const entry of pending) {
        entry.status = 'no_result';
        entry.block.update(entry);
      }
    });
    emitAgentRoster();
  }

  function finalizeAllText() {
    for (const seg of segments) {
      if (seg.kind === 'text') seg.stream.finalize();
    }
  }

  function dispatchEvents(events) {
    if (!events.length) return;
    if (statusLine.isConnected) statusLine.remove();
    for (const ev of events) {
      if (ev.kind === 'text') { hideThinking(); appendText(ev.text); }
      else if (ev.kind === 'user_message') {
        appendUserMessage(ev.text, ev.author, ev.images, ev.attachments);
        showThinking();
        // Roster entries must not dangle above the
        // composer long after their turn ended. Cleared at the START of
        // the next prompt (not at the turn's own end) — a deliberate
        // choice over the alternative (clear at turn_end): this way the
        // roster still shows "what ran during the turn you're currently
        // reading" right up until you move on, rather than blanking out
        // the instant the response finishes while you're still reading it.
        clearAgentRoster();
      }
      else if (ev.kind === 'tool_use') { hideThinking(); startToolCall(ev.id, ev.name, ev.input); }
      else if (ev.kind === 'tool_result') { hideThinking(); resolveToolCall(ev.id, ev); }
      else if (ev.kind === 'usage') { lastUsage = ev.usage; emitUsage(); }
      else if (ev.kind === 'context_window') { contextWindow = ev.contextWindow; emitUsage(); }
      else if (ev.kind === 'relay_gap') { appendRelayGapNotice(ev.message); }
      // A kaarne_event line this reader will not
      // interpret (newer version, unknown kind, missing field) — raw, never guessed.
      else if (ev.kind === 'unknown_event') { appendRelayGapNotice(unknownEventMessage(ev)); }
      else if (ev.kind === 'session_resumed') {
        hideThinking();
        segments.push({ kind: 'session_resumed' });
        transcriptBody.append(buildResumeDivider(ev.resumedAt));
      }
      else if (ev.kind === 'local_command_end') { hideThinking(); resolveDangling(); }
      // A harness note is an info line; it arrives mid-turn (an
      // approval, a plan update), so a visible thinking indicator stays,
      // moved back to the last child.
      else if (ev.kind === 'harness_note') {
        const thinking = thinkingIndicator.isConnected;
        segments.push({ kind: 'context_marker' });
        transcriptBody.append(buildContextElement(ev));
        if (thinking) showThinking();
      }
      else if (suppressRotationMarker(ev, sessionId)) { noteRotationHint(ev, sessionId); }
      else if (contextMarkerParts(ev)) {
        // compaction/rotation seams. A compaction also
        // resets the context gauge to the post-compaction size now,
        // rather than leaving the pre-compaction figure up until the next
        // assistant message.
        hideThinking();
        if (ev.kind === 'compact_boundary' && ev.postTokens != null) {
          lastUsage = { input_tokens: ev.postTokens, cache_read_input_tokens: 0, cache_creation_input_tokens: 0, output_tokens: 0 };
          emitUsage();
        }
        segments.push({ kind: 'context_marker' });
        transcriptBody.append(buildContextElement(ev));
      }
      else if (ev.kind === 'turn_end') {
        hideThinking();
        const resultNorm = normalizeForDedupe(ev.text);
        if (resultNorm && !normalizeForDedupe(turnSinceBoundary).includes(resultNorm)) {
          appendText('\n\n' + ev.text);
        }
        turnSinceBoundary = '';
        resolveDangling();
      }
    }
    maybeScrollToBottom();
  }

  async function runMock() {
    const { api } = await import('../api.js');
    const rows = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/events`).catch(() => []);
    if (!rows.length) {
      statusLine.textContent = 'No transcript recorded for this session yet.';
      return;
    }
    statusLine.remove();
    for (const row of rows) {
      if (stopped) return;
      // Mock rows may not be newline-terminated (fixture JSON strings) —
      // normalize so ingest()'s line splitter sees a complete line.
      ingest(row.body.endsWith('\n') ? row.body : row.body + '\n');
      // A small stagger so the streaming render is actually visible to a
      // human watching mock mode, not just a functional formality.
      await new Promise((resolve) => setTimeout(resolve, 220));
    }
    flushIngest();
    finalizeAllText();
    resolveDangling();
    hideThinking();
  }

  // Re-inserts statusLine (dispatchEvents above removes
  // it the moment real content lands) so a reconnect attempt has
  // somewhere honest to report to, even deep into an otherwise-silent
  // transcript.
  function showStatus(text) {
    pane.prepend(statusLine);
    statusLine.textContent = text;
  }

  // `since` lives OUTSIDE connectOnce (bug 2) so a
  // reconnect resumes exactly where the dropped connection left off,
  // rather than replaying the whole persisted transcript from 0 every
  // retry — connectOnce only ever advances it forward as frames arrive.
  let since = 0;

  // Tail-first: opening a session does not
  // replay its whole persisted history through the SSE route. Instead the newest window comes
  // from the windowed JSON read (GET .../transcript),
  // and the SSE tail opens at ?since=<the window's newest id>, so it
  // only ever streams what's genuinely new. State for the scroll-up
  // backfill rides here too:
  //  - earliestEventId / hasMoreHistory — the backfill cursor and its
  //    stop condition, straight from the route's own contract.
  //  - headRemainder — the loaded window's leading PARTIAL line (rows
  //    are raw stdout chunks, so a window boundary can fall mid-line;
  //    TranscriptStore.hpp documents why the store won't compensate).
  //    Not dropped, DEFERRED: it's the tail end of the line that
  //    completes inside the next older window, so the backfill fetch
  //    appends it to that window's bytes before parsing — the exact
  //    mirror of what ndjsonBuf does for lines split across chunks in
  //    the forward direction. Nothing is ever lost; a boundary that
  //    happens to be line-aligned just defers one complete line the
  //    same way.
  const TAIL_WINDOW_LIMIT = 200;
  let earliestEventId = 0;
  let hasMoreHistory = false;
  let headRemainder = '';

  // Fetches and renders the newest window, advancing `since` past it so
  // the SSE connection never re-replays what's already on screen. Any
  // failure (route missing, transient network) degrades to since=0 —
  // the pre-plan-55 full replay — rather than an empty pane: slower,
  // never wronger.
  // One session-row read (404 -> null: the row is
  // gone). Any other failure throws, so a transient blip never reads as
  // "deleted".
  async function fetchSessionRow(id) {
    try {
      return await api.get(`/api/agent-sessions/${encodeURIComponent(id)}`, { fresh: true });
    } catch (e) {
      if (e?.status === 404) return null;
      throw e;
    }
  }

  async function loadInitialTail() {
    let res;
    // The opened session's own row rides alongside the tail window: its
    // lineage keys decide whether the backfill may cross into a predecessor
    // and whether the rotation markers are drawn as lineage seams. A failed
    // row read degrades to the pre-lineage pane, never an error.
    const rowPromise = fetchSessionRow(sessionId).catch(() => null);
    try {
      res = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/transcript?limit=${TAIL_WINDOW_LIMIT}`);
    } catch {
      res = null;
    }
    headRow = await rowPromise;
    cursorRow = headRow;
    if (headRow) mountLineageFooter(headRow);
    if (!res) return;
    const rows = res?.rows ?? [];
    if (!rows.length) return;
    earliestEventId = rows[0].eventId;
    hasMoreHistory = res.hasMore === true;
    since = rows[rows.length - 1].eventId;
    let bytes = rows.map((r) => r.body).join('');
    if (hasMoreHistory) {
      const nl = bytes.indexOf('\n');
      if (nl === -1) {
        headRemainder = bytes;
        bytes = '';
      } else {
        headRemainder = bytes.slice(0, nl + 1); // newline included — the completed line must still terminate when reassembled
        bytes = bytes.slice(nl + 1);
      }
    }
    // Through the SAME ingest() the live stream uses: a window whose
    // last chunk ends mid-line leaves that partial sitting in ndjsonBuf,
    // where the SSE tail's next frame completes it — the seam between
    // history and live needs no special handling at all.
    if (bytes) ingest(bytes);
  }

  // scroll-up lazy backfill. Everything below
  // renders into a DETACHED fragment and prepends it in one mutation:
  // the live dispatch path (dispatchEvents and friends) is append-only
  // by design and shares mutable cursor state (currentTextStream,
  // turnSinceBoundary, the thinking indicator) with the streaming tail,
  // so history rendering gets its own window-local pass instead of
  // threading "are we prepending?" flags through the live one.
  const BACKFILL_WINDOW_LIMIT = 200;
  const BACKFILL_TRIGGER_PX = 600;
  let backfillInFlight = false;
  const historySentinel = el('p', { class: 'muted transcript-status' }, 'Loading earlier history…');

  function renderHistoryWindow(bytes, ownerId = sessionId) {
    const frag = document.createDocumentFragment();
    let textStream = null;
    const finalizers = [];
    let windowText = '';
    const windowToolIds = [];
    const openText = () => {
      if (!textStream) {
        textStream = createStreamingMarkdown(container, { fileLinks, ids });
        finalizers.push(textStream);
        segments.push({ kind: 'text', stream: textStream });
        frag.append(textStream.element);
      }
      return textStream;
    };

    const lines = bytes.split('\n');
    // The seam invariant (headRemainder always carries its terminating
    // newline) makes the final element '' — anything else is the
    // degenerate one-NDJSON-line-spanning-a-whole-window case, where the
    // stray partial is skipped under the file's standing skip-don't-guess
    // policy rather than glued to content it doesn't adjoin.
    lines.pop();
    for (const line of lines) {
      if (isTurnEndLine(line)) {
        turnCount += 1;
      }
      for (const ev of parseTranscriptEvents(line)) {
        if (ev.kind === 'text') {
          openText().append(ev.text);
          windowText += ev.text;
        } else if (ev.kind === 'user_message') {
          segments.push({ kind: 'user' });
          frag.append(buildUserBubble(ev.text, ev.author, ev.images, null, ev.attachments));
          textStream = null;
        } else if (ev.kind === 'tool_use') {
          if (ev.id == null) continue;
          const block = createToolCallBlock({
            name: ev.name, input: ev.input, status: 'pending', annotation: toolCallAnnotations.get(ev.id) ?? null,
          });
          toolCalls.set(ev.id, { name: ev.name, input: ev.input, status: 'pending', output: null, block });
          // Scroll-up backfill loads PAST turns' tool calls — an agent
          // call from history is never part of the live roster (it's
          // already been superseded by whatever prompt came after it),
          // so it's pre-dismissed the same way clearAgentRoster marks a
          // live one once its turn is over.
          if (AGENT_TOOL_NAMES.has(ev.name)) rosterDismissed.add(ev.id);
          windowToolIds.push(ev.id);
          segments.push({ kind: 'tool', id: ev.id });
          frag.append(block.element);
          textStream = null;
        } else if (ev.kind === 'tool_result') {
          const entry = toolCalls.get(ev.id);
          if (entry) {
            // Its use rendered earlier in this same window — the block
            // is still detached, so no scroll preservation needed yet.
            entry.status = ev.isError ? 'error' : 'completed';
            entry.output = ev.content;
            entry.block.update(entry);
            // Same additive wait-message
            // surfacing dispatchEvents' resolveToolCall does for the live
            // path; appended to this window's own frag right after the
            // block, matching stream order for the common case (a split
            // wait tool_use/tool_result pair is the only case where this
            // can land a position or two later than ideal — see the
            // dangling-resolution loop below for that path's own note).
            for (const { text, attachments } of extractWaitMessages(entry.name, entry.input, ev.content, ev.rawResult) ?? []) {
              segments.push({ kind: 'user' });
              frag.append(buildUserBubble(text, '', [], tagForWaitMessage(text), attachments));
            }
            textStream = null;
          } else if (ev.id != null) {
            // Use is in an even older window — remember, same as live.
            unmatchedResults.set(ev.id, { isError: ev.isError, content: ev.content, rawResult: ev.rawResult });
          }
        } else if (ev.kind === 'relay_gap' || ev.kind === 'unknown_event') {
          const message = ev.kind === 'unknown_event' ? unknownEventMessage(ev) : ev.message;
          frag.append(el('div', { class: 'transcript-relay-gap' }, icon('warning', 13), ' ', message));
          textStream = null;
        } else if (ev.kind === 'session_resumed') {
          segments.push({ kind: 'session_resumed' });
          frag.append(buildResumeDivider(ev.resumedAt));
          textStream = null;
        } else if (suppressRotationMarker(ev, ownerId)) {
          noteRotationHint(ev, ownerId);
        } else if (contextMarkerParts(ev)) {
          segments.push({ kind: 'context_marker' });
          frag.append(buildContextElement(ev));
          textStream = null;
        } else if (ev.kind === 'turn_end') {
          const resultNorm = normalizeForDedupe(ev.text);
          if (resultNorm && !normalizeForDedupe(windowText).includes(resultNorm)) {
            openText().append('\n\n' + ev.text);
          }
          windowText = '';
        }
        // usage / context_window: deliberately ignored — this window is
        // OLDER than everything already rendered, and the gauge must
        // only ever reflect the latest turn (the tail window's job).
      }
    }

    // A use still pending after the whole window: its result is either
    // among already-parsed newer content (the unmatchedResults map — a
    // result always streams after its use, so newer is the only place
    // it can be) or it genuinely never arrived — historical dangling,
    // resolved NOW so a live turn_end's resolveDangling sweep can never
    // misread old history as an in-flight call.
    for (const id of windowToolIds) {
      const entry = toolCalls.get(id);
      if (!entry || entry.status !== 'pending') continue;
      const res = unmatchedResults.get(id);
      if (res) {
        unmatchedResults.delete(id);
        entry.status = res.isError ? 'error' : 'completed';
        entry.output = res.content;
      } else {
        entry.status = 'no_result';
      }
      entry.block.update(entry);
      // The result (from a NEWER, already-
      // parsed window) is only now getting paired with the use's own
      // name/input, so this is the first point extraction is possible for
      // a wait pair split across a backfill boundary. Appended to the
      // TAIL of this (older) window's frag rather than spliced right after
      // this id's own block — acceptable approximation for a rare edge
      // case (a wait call's use and result landing in different 200-line
      // backfill windows); it still lands strictly between this window's
      // content and the newer window it precedes, never out of order
      // relative to OTHER windows, just possibly a few rows later than the
      // ideal spot within this one.
      if (res) {
        for (const { text, attachments } of extractWaitMessages(entry.name, entry.input, res.content, res.rawResult) ?? []) {
          segments.push({ kind: 'user' });
          frag.append(buildUserBubble(text, '', [], tagForWaitMessage(text), attachments));
        }
      }
    }
    for (const stream of finalizers) stream.finalize();
    return frag;
  }

  // Re-arms the backfill when the lineage view is still too short to scroll
  // (a freshly rotated successor is mostly its handoff brief): without this
  // the user has no way to scroll up to the trigger and the chain would stay
  // out of reach. Lineage views only — a plain session keeps scroll-driven
  // loading exactly as before.
  function fillIfShort() {
    if (stopped || !headRow?.rotatedFromSessionId || !moreHistory()) return;
    if (container.clientHeight > 0 && container.scrollHeight <= container.clientHeight) {
      setTimeout(backfillOlder, 0);
    }
  }

  async function backfillOlder() {
    if (backfillInFlight || stopped) return;
    // History of the iteration being walked is exhausted: the next window
    // comes from its predecessor (the seam), if there is one.
    const stepping = !hasMoreHistory;
    if (stepping && !chainPending()) return;
    backfillInFlight = true;
    // Even a LEGITIMATE backfill needs this wrapped -- the
    // sentinel's own insertion grows content above the viewport just like
    // the real history prepend below does, and would visibly shift the
    // view before the fetch even resolves otherwise.
    preserveScrollAcross(() => { transcriptBody.prepend(historySentinel); });
    try {
      let targetId = cursorId;
      let nextRow = cursorRow;
      let deleted = false;
      let boundary = null;
      let res;
      if (stepping) {
        const successorRow = cursorRow;
        boundary = { successorRow, successorId: cursorId };
        targetId = successorRow.rotatedFromSessionId;
        nextRow = await fetchSessionRow(targetId); // throws on a transient failure: nothing below has run yet
        if (!nextRow) {
          deleted = true;
          res = { rows: [], hasMore: false };
        } else {
          try {
            // The seam: the predecessor's own newest window (before=0 is
            // the route's "newest").
            res = await api.get(`/api/agent-sessions/${encodeURIComponent(targetId)}/transcript?before=0&limit=${BACKFILL_WINDOW_LIMIT}`);
          } catch (e) {
            if (e?.status !== 404) throw e;
            res = { rows: [], hasMore: false }; // the row exists but recorded no transcript
          }
        }
        cursorId = targetId;
        cursorRow = nextRow; // null after a deleted predecessor: the chain ends here
        earliestEventId = 0;
        headRemainder = '';
      } else {
        res = await api.get(
          `/api/agent-sessions/${encodeURIComponent(targetId)}/transcript?before=${earliestEventId}&limit=${BACKFILL_WINDOW_LIMIT}`);
      }
      const rows = res?.rows ?? [];
      // The previous stash is the tail end of THIS batch's last line --
      // reassembled here, exactly once, before parsing.
      let bytes = rows.map((r) => r.body).join('') + headRemainder;
      // A finished predecessor's last chunk need not end in a newline; the
      // window renderer drops an unterminated final line, so terminate it.
      if (stepping && bytes && !bytes.endsWith('\n')) bytes += '\n';
      hasMoreHistory = res?.hasMore === true && rows.length > 0;
      if (rows.length) earliestEventId = rows[0].eventId;
      if (hasMoreHistory) {
        const nl = bytes.indexOf('\n');
        if (nl === -1) {
          headRemainder = bytes;
          bytes = '';
        } else {
          headRemainder = bytes.slice(0, nl + 1);
          bytes = bytes.slice(nl + 1);
        }
      } else {
        headRemainder = '';
      }
      if (bytes || stepping) {
        const frag = bytes ? renderHistoryWindow(bytes, targetId) : document.createDocumentFragment();
        if (stepping) {
          if (deleted) frag.append(buildDeletedIterationNotice());
          // Exactly one divider per boundary. It sits at the END of the
          // predecessor's content, directly above the successor's — the
          // window below it (and any older ones, prepended later) stay above.
          const { successorRow, successorId } = boundary;
          frag.append(buildRotationBoundary(rotationBoundaryParts({
            atTokens: successorRow?.rotatedAtTokens ?? hintsFrom.get(successorId) ?? hintsRotated.get(targetId),
            iteration: successorRow?.rotationIteration,
            successorId,
          })));
        }
        preserveScrollAcross(() => {
          historySentinel.remove();
          transcriptBody.prepend(frag);
        });
        onTurnCount?.(turnCount, { live: false, hasMore: moreHistory() });
        emitAgentRoster();
      }
      fillIfShort();
    } catch {
      // Transient — the next scroll near the top simply tries again,
      // same tolerance the SSE reconnect loop has for a blip.
    } finally {
      // The success path above already removed it (inside its own
      // preserveScrollAcross) -- this is the fallback for the catch/
      // no-content paths, where it's still attached and its removal would
      // shrink content above the viewport just as unguarded as the
      // insertion would've been. Node.remove() on an already-detached
      // node is a harmless no-op, so wrapping unconditionally here is safe
      // either way.
      preserveScrollAcross(() => { historySentinel.remove(); });
      backfillInFlight = false;
    }
  }

  // TEMPORARY debug instrumentation for the SSE
  // zombie-connection investigation — matching route in ApiRoutes.cpp.
  // console.log alone only helps if devtools happens to be open at the
  // exact moment a connection that's been dead for hours wakes back up,
  // which is exactly when nobody's watching. The beacon is fire-and-
  // forget (own failure ignored — a debug log that could itself hang the
  // page it's diagnosing would be worse than no log). Remove both this
  // and the server route once the bug is confirmed fixed.
  function reportDebug(event, detail) {
    console.log(`[transcript-sse] ${event}` + (detail ? ` ${detail}` : ''));
    api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/client-log`, { event, detail }).catch(() => {});
  }

  // One connection attempt. Returns whether the caller should retry:
  // true for anything that looks like a transient drop (stream just
  // ended, network error), false for a response that won't fix itself on
  // retry (404 — the session genuinely doesn't exist).
  async function connectOnce() {
    // A window that lost its token asks the daemon for nothing (no stream, no reconnect loop).
    if (isSignedOut()) { statusLine.textContent = 'Signed out — connect again to resume this transcript.'; return false; }
    controller = new AbortController();
    reportDebug('connect-attempt', `since=${since}`);
    const res = await fetch(`/api/agent-sessions/${encodeURIComponent(sessionId)}/events?since=${since}`, {
      headers: { Authorization: 'Bearer ' + (getToken() ?? '') },
      signal: controller.signal,
    });
    if (!res.ok || !res.body) {
      reportDebug('http-error', `status=${res.status}`);
      statusLine.textContent = res.status === 404
        ? 'No such session, or nothing has been recorded for it yet.'
        : `Could not open the transcript (HTTP ${res.status}).`;
      return false;
    }
    reportDebug('connected', `since=${since}`);
    // Connected but possibly nothing to show yet (a fresh session's
    // transcript is empty until the agent's first output) — say so
    // honestly instead of leaving "Connecting…" up; dispatchEvents
    // removes this the moment real content lands.
    statusLine.textContent = 'Connected — waiting for the agent…';
    const reader = res.body.getReader();
    const decoder = new TextDecoder();
    let buf = '';
    // Set by the ": session-closed" marker (ApiRoutes.cpp, sent right
    // before a deliberate sink.done() once the session has genuinely
    // exited) — distinguishes "nothing more will ever come from this
    // session" from an ordinary dropped connection, so the reconnect loop
    // below doesn't spin forever reopening a stream that will always
    // immediately close again.
    let sessionEnded = false;
    // Liveness watchdog: ApiRoutes.cpp writes a ": keepalive" comment
    // roughly every 15s while idle, but that only helps if this side is
    // still actually receiving bytes. A connection that died silently
    // (the machine slept and woke to a stale socket, a NAT/router dropped
    // the idle mapping, VPN/WiFi cycled) delivers neither `done` nor an
    // error to a pending reader.read() -- it just hangs forever, and the
    // reconnect loop in runLive() never runs because it's still parked
    // inside this one await. Racing every read() against a deadline
    // (reset on each chunk that arrives, including a bare keepalive) turns
    // that silent hang into an ordinary retryable drop within one missed
    // beat -- controller.abort() rejects the pending read(), which the
    // caller already treats as retryable (the exact same path a real
    // network error takes), no special-casing needed here.
    const READ_DEADLINE_MS = 40000;
    let watchdogTimer = null;
    const armWatchdog = () => {
      clearTimeout(watchdogTimer);
      watchdogTimer = setTimeout(() => {
        reportDebug('watchdog-fired', `since=${since} deadlineMs=${READ_DEADLINE_MS}`);
        controller.abort();
      }, READ_DEADLINE_MS);
    };
    try {
      armWatchdog();
      while (!stopped) {
        const { done, value } = await reader.read();
        if (done) break;
        armWatchdog();
        buf += decoder.decode(value, { stream: true });
        let idx;
        while ((idx = buf.indexOf('\n\n')) !== -1) {
          const rawFrame = buf.slice(0, idx);
          buf = buf.slice(idx + 2);
          if (rawFrame.startsWith(': session-closed')) { sessionEnded = true; reportDebug('session-closed', `since=${since}`); continue; }
          const id = frameId(rawFrame);
          if (id != null) since = id;
          const body = frameBody(rawFrame);
          if (!body) continue;
          ingest(body);
        }
      }
    } finally {
      clearTimeout(watchdogTimer);
    }
    // The host re-reads the row and swaps its composer for the Resume panel.
    if (sessionEnded && !stopped) { try { onSessionClosed?.(); } catch { /* the host's swap must never break the stream loop */ } }
    return !sessionEnded;
  }

  async function runLive() {
    await loadInitialTail();
    tailLoaded = true;
    if (stopped) return;
    fillIfShort();
    // Capped, non-exponential backoff: a dropped IDLE connection (this
    // task's own reported case) reconnects should feel near-instant, but
    // repeated failures (server genuinely unreachable) shouldn't hammer
    // it in a tight loop either.
    let reconnectDelayMs = 500;
    while (!stopped) {
      let retryable = true;
      try {
        retryable = await connectOnce();
      } catch (e) {
        // Network error or our own controller.abort() from stop() below
        // — only the latter is NOT retryable, distinguished by `stopped`
        // itself rather than inspecting the error (an AbortError from a
        // deliberate stop() and one from, say, the OS dropping the socket
        // look identical otherwise).
        retryable = !stopped;
        reportDebug('connect-threw', `retryable=${retryable} stopped=${stopped} name=${e?.name ?? '?'}`);
      }
      if (stopped || !retryable) break;
      // finalizeAllText/resolveDangling deliberately DON'T run here, only
      // after the loop truly ends below — calling resolveDangling() on
      // every transient reconnect would flip any tool call still
      // genuinely in flight to "no result" mid-turn, just because the
      // connection blipped, then flip it again once the real result
      // arrives after reconnecting. A cosmetic flicker on every blip is
      // worse than the small delay in finalizing state once for real.
      reportDebug('reconnecting', `delayMs=${reconnectDelayMs} since=${since}`);
      showStatus('Transcript stream disconnected — reconnecting…');
      await new Promise((resolve) => { setTimeout(resolve, reconnectDelayMs); });
      reconnectDelayMs = Math.min(reconnectDelayMs * 2, 15000);
    }
    reportDebug('stream-ended', `stopped=${stopped} since=${since}`);
    flushIngest();
    finalizeAllText();
    resolveDangling();
    hideThinking();
  }

  (MOCK ? runMock() : runLive());

  // No mock fixture exists for the Claude route yet (unlike the NDJSON replay
  // above) — skipped in mock mode rather than polling a route that would just
  // 404 every tick; any other family (Codex) has a mock route and is polled.
  if (!MOCK || families.some((f) => f.id !== 'claude')) {
    pollPermissionRequests();
    permissionPollTimer = setInterval(pollPermissionRequests, 3000);
  }

  // Best-effort cleanup on navigation away — this codebase has no formal
  // view-unmount hook (route() in app.js just discards the old DOM), so a
  // hashchange is the only reliable "we're leaving this view" signal
  // available without widening app.js's own router contract.
  function onHashChange() { stop(); }
  if (stopOnHashChange) window.addEventListener('hashchange', onHashChange, { once: true });

  function stop() {
    if (stopped) return;
    stopped = true;
    controller?.abort();
    if (permissionPollTimer != null) clearInterval(permissionPollTimer);
    window.removeEventListener('hashchange', onHashChange);
  }

  // The container was display:none (a collapsed/hidden panel)
  // and is visible again: every pin-to-bottom scheduled meanwhile wrote
  // scrollTop into a box with no layout, a no-op. Pin afresh now that it has
  // one, unless the user had deliberately scrolled up before it was hidden
  // (maybeScrollToBottom's own userScrolledUp check).
  function notifyVisible() {
    if (stopped) return;
    maybeScrollToBottom();
  }

  return { stop, getTurnCount: () => turnCount, updateToolCallAnnotations, notifyVisible };
}
