// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/ask.js — the Ask AI tab.
//
// The device's last chat (its session id is kept in localStorage, per device)
// or an empty composer. The first send launches the chat — POST
// /api/agent-sessions with {workspace} and nothing else, the server forces the
// rest — then posts the text to …/messages. The
// transcript is mountTranscriptPane from web/views/orchestratorTranscript.js
// (imported, never edited). The composer is this file's own
// small one (a textarea and Send; Enter is a new line), not mountComposer.
//
// Ask AI right-rail parity: an ended chat shows "Resume" (POST
// .../resume with an empty body: the server drops anything else a phone sends and keeps the chat's
// own settings), a one-line roster of the chat's sub-agents sits under the transcript
// (renderAgentRoster, imported) and a context-usage line sits over the composer (fed by the
// pane's onUsage). Roster and usage come from the pane's stream parse, so the no-stream fallback
// (a plain transcript read) has neither.
//
// Ask AI about an item: "Ask AI" on a question, a plan or a task
// (askAboutButton, used by questions.js and plans.js) calls startAskAbout(), which remembers the
// item and opens this tab on a FRESH chat: the composer holds the mention token (formatMentionToken,
// imported from mentionDropdown.js; the kind is "work" like the desktop's Ask AI) and
// the first send launches with {workspace, originKind, originId} added, so the new chat is born
// from the item (the server checks the item is one this member can see). The launch waits for
// that first send, so a tap on Ask AI that is abandoned leaves no empty chat behind.
//
// A pending permission request of THIS chat is
// decided here. The pane's own permission poll says when the pending set changes
// (onPermissionPending); the phone then reads the same GET …/permission-requests (api.js shares an
// in-flight read; no poll of its own) and shows each pending request as a card — the tool, a short
// summary of its arguments (text only, truncated) and Allow / Deny. Each button opens a
// confirmation sheet (ui/dialog.js confirm, as in the task edit); NOTHING is posted before the
// second tap. The body is {status} only: edit-before-approve stays on the desktop (the server
// refuses updatedInput from a phone, and the pane's edit box is hidden in style.css). A 409
// (already decided), 403 or a network failure says so in one plain line. Without a streamed body
// there is no pane and so no card (the fallback bar owns the slot).
//
// Not here: stop / interrupt. When the member is not an admin there
// is no composer at all — the server would answer 403 — only "Ask AI needs an admin account".
//
// Both phones: mountTranscriptPane reads a streamed fetch body. In a
// browser without one the transcript is read from GET …/transcript on the poll
// tick, with a Refresh button and a line saying live updates are not supported.
//
// Old browsers: no syntax or API newer than api.js and dom.js
// already use; the one optional API (a streamed body) is feature-tested.
// orchestratorTranscript.js and render/markdown.js are loaded with import() when
// the page first needs them, not at module load — see the header of plans.js
// (markdown.js throws at evaluation under the test DOM of web/m/shell.test.mjs,
// and app.js imports this file at start; import() is Gecko 67+, older than the
// `?.` / `??` the page already needs).

import { api, friendlyMessage } from '../api.js';
import { confirm } from '../ui/dialog.js';
import { el, replace, notice, icon, fmtCount } from '../dom.js';
import { canResume, rotationMessage } from '../views/orchestratorResume.js';
import { loading, emptyState } from '../ui/states.js';
import { pref } from '../ui/prefs.js';
import { formatMentionToken } from '../views/mentionDropdown.js';
import { classify } from './net.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js';

export const SESSION_KEY = 'kaarne.m.askSession'; // + '.' + the device id
export const SUMMARY_MAX = 160; // characters of a request's argument summary on its card
export const DECIDED_ELSEWHERE = 'This request was already decided.';
export const DECIDE_REFUSED = 'This phone may not decide this request — decide it on the desktop.';
export const DECIDE_GONE = 'This request is no longer there.';
export const NEEDS_ADMIN = 'Ask AI needs an admin account';
export const NO_STREAM = 'Live updates are not supported by this browser — the chat refreshes every few seconds, or tap Refresh.';

// The unsent text survives leaving the tab and coming back.
let draft = '';
// The item the next fresh chat is about ({workspace, kind, id, title}), until it launches or
// New chat is tapped. Module level like the draft, so leaving the tab and coming back keeps it.
let about = null;
export function resetState() { draft = ''; about = null; }

let heavy = null;
export async function loadHeavy() {
  if (!heavy) {
    const [pane, md] = await Promise.all([import('../views/orchestratorTranscript.js'), import('../render/markdown.js')]);
    heavy = { mountTranscriptPane: pane.mountTranscriptPane, renderAgentRoster: pane.renderAgentRoster, parseTranscriptEvents: pane.parseTranscriptEvents, renderMarkdown: md.renderMarkdown };
  }
  return heavy;
}

// ---------------------------------------------------------------------------
// Pure helpers (tested)
// ---------------------------------------------------------------------------

// The one launch body a phone sends: the workspace, plus the origin item when the chat is
// about one. The server drops every other field.
export function launchBody(workspace, origin) {
  const body = { workspace };
  if (origin && origin.kind && origin.id) {
    body.originKind = origin.kind;
    body.originId = origin.id;
  }
  return body;
}

// The composer's pre-filled text for a chat about an item: the mention token and a space
// (the desktop's openWithMention inserts the same token; every item kind is "work" in the token).
export function mentionPrefill(item) {
  return `${formatMentionToken('work', item.id, item.title)} `;
}

// Remember the item and open the Ask AI tab on a fresh chat about it.
export function startAskAbout(ctx, item) {
  about = { workspace: item.workspace || ctx.workspace, kind: item.kind, id: item.id, title: item.title };
  draft = mentionPrefill(item);
  ctx.navigate('#/ask');
}

// The "Ask AI" action of a question / plan / task page. Ask AI is admin-only on the server, so
// a member gets no button. item: {workspace (slug), kind: question|plan|task, id, title}.
export function askAboutButton(ctx, item) {
  if (!ctx.me || ctx.me.isAdmin !== true) return null;
  return el('button', {
    class: 'btn m-ask-about-btn', type: 'button', dataset: { askAbout: item.kind },
    'aria-label': `Ask AI about this ${item.kind}`,
    onclick: () => { startAskAbout(ctx, item); },
  }, icon('hub', 16), el('span', {}, `Ask AI about this ${item.kind}`));
}

// The options handed to mountTranscriptPane. stopOnHashChange is false because
// this page owns the teardown (the shell disposes the view on every route
// change); onPermissionPending is how the pane reports a permission request.
export function paneOptions({ onPermissionPending, onUsage, onAgentUpdate }) {
  return { onPermissionPending, onUsage, onAgentUpdate, stopOnHashChange: false, ids: false }; // the phone router has no job / plan route
}

// One line saying what a permission request wants to run — a Bash command as itself, any
// other input as "key: value" pairs. Whitespace folded, cut at `max` characters (by code point,
// never inside a surrogate pair) with an ellipsis. The caller sets it as TEXT (never HTML).
export function argsSummary(toolInput, max = SUMMARY_MAX) {
  let text;
  if (toolInput && typeof toolInput === 'object' && !Array.isArray(toolInput)) {
    text = typeof toolInput.command === 'string'
      ? toolInput.command
      : Object.keys(toolInput).map((k) => {
        const v = toolInput[k];
        return `${k}: ${typeof v === 'string' ? v : JSON.stringify(v)}`;
      }).join(', ');
  } else if (toolInput == null) {
    text = '';
  } else {
    text = typeof toolInput === 'string' ? toolInput : JSON.stringify(toolInput);
  }
  text = String(text ?? '').replace(/\s+/g, ' ').trim();
  if (!text) return '(no arguments)';
  const chars = Array.from(text);
  return chars.length > max ? `${chars.slice(0, max - 1).join('')}…` : text;
}

// The one decide body a phone sends — the decision and nothing else.
export function decideBody(decision) {
  return { status: decision === 'allow' ? 'allow' : 'deny' };
}

// A failed decision in one plain line.
export function decideErrorText(e) {
  if (e && e.status === 409) return DECIDED_ELSEWHERE;
  if (e && e.status === 403) return DECIDE_REFUSED;
  if (e && e.status === 404) return DECIDE_GONE;
  return friendlyMessage(e);
}

// The context-usage line over the composer, from the pane's onUsage({tokens, contextWindow}).
// Same wording as the desktop composer's gauge (orchestratorComposer.js setContextUsage, which
// lives inside mountComposer and cannot be imported alone); '' = nothing to show yet.
export function usageLine(usage) {
  if (!usage || !Number.isFinite(usage.tokens)) return '';
  const cw = usage.contextWindow;
  return Number.isFinite(cw) && cw > 0
    ? `Context: ${fmtCount(usage.tokens)} / ${fmtCount(cw)} (${Math.min(100, Math.round((usage.tokens / cw) * 100))}%)`
    : `Context: ${fmtCount(usage.tokens)}`;
}

// A chat the composer cannot talk to: its process ended, or the server lost track of it
// (a running row with resumable set: the same two cases the desktop rail shows Resume for).
export function isEnded(row) {
  return Boolean(row && ((row.status && row.status !== 'running') || canResume(row)));
}

// A streamed fetch body needs ReadableStream (ctx.features.streamBody) and a
// Response that exposes `.body`.
export function canStreamBody(features, ResponseCtor = globalThis.Response) {
  if (!features || !features.streamBody) return false;
  return typeof ResponseCtor === 'function' && Boolean(ResponseCtor.prototype) && 'body' in ResponseCtor.prototype;
}

export function sessionKey(me) {
  return `${SESSION_KEY}.${me && me.device && me.device.id ? me.device.id : 'self'}`;
}

// GET …/transcript rows (raw stdout chunks, oldest first) → plain lines. A window
// that starts mid-line (hasMore) drops its first, partial line.
export function transcriptLines(rows, hasMore) {
  const text = (rows ?? []).map((r) => r.body ?? '').join('');
  const lines = text.split('\n');
  if (hasMore && lines.length > 0) lines.shift();
  return lines;
}

const norm = (s) => String(s ?? '').replace(/\s+/g, ' ').trim();

// The fallback's renderer (only used where the stream cannot be): the user's
// turns as bubbles, the agent's text as markdown, a tool call as a one-line chip.
// The final "result" line repeats the last text of its turn, so it is skipped
// when the turn already showed it.
export function renderTranscriptRows(rows, hasMore, H) {
  const { parseTranscriptEvents, renderMarkdown } = H;
  const out = [];
  let turnText = '';
  for (const line of transcriptLines(rows, hasMore)) {
    for (const ev of parseTranscriptEvents(line)) {
      if (ev.kind === 'user_message') {
        turnText = '';
        out.push(el('div', { class: 'transcript-user-message m-ask-bubble' },
          ev.text ? el('div', { class: 'transcript-user-text' }, linkifyText(ev.text, { fileLink: viewerFileLink, ids: false })) : null));
      } else if (ev.kind === 'text') {
        turnText += ' ' + ev.text;
        out.push(renderMarkdown(ev.text, { ids: false }));
      } else if (ev.kind === 'tool_use') {
        out.push(el('div', { class: 'm-ask-tool' }, icon('hub', 13), el('span', { class: 'mono' }, ev.name || 'tool')));
      } else if (ev.kind === 'turn_end') {
        if (!norm(turnText).includes(norm(ev.text))) out.push(renderMarkdown(ev.text, { ids: false }));
        turnText = '';
      } else if (ev.kind === 'relay_gap') {
        out.push(el('div', { class: 'muted small' }, ev.message));
      }
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// The view
// ---------------------------------------------------------------------------

export function render(container, ctx) {
  if (!ctx.me || ctx.me.isAdmin !== true) {
    replace(container, notice('info', NEEDS_ADMIN));
    return undefined;
  }

  const store = pref(sessionKey(ctx.me));
  // A chat about an item starts fresh: the stored chat stays stored until the new one launches.
  let sessionId = about ? null : store.get();
  let disposed = false;
  let sending = false;
  let ended = false;
  let row = null; // the last GET of this chat's row: Resume is offered from it (canResume)
  let resuming = false;
  let chatGen = 0; // bumped by New chat: a first send still launching belongs to the chat that was left
  let pane = null;
  let unsubscribePoll = null;
  let fallbackBody = null;
  const stream = canStreamBody(ctx.features);

  const host = el('div', { class: 'card transcript-card m-ask-transcript' });
  const slot = el('div', { class: 'm-ask-slot' }); // the permission cards, the no-stream bar
  const rosterSlot = el('div', { class: 'agent-roster m-ask-roster' }); // one line, scrolls sideways
  const usageSlot = el('div', { class: 'muted small m-ask-usage' });
  const composerSlot = el('div', { class: 'm-ask-composer-slot' });
  const wrap = el('div', { class: 'm-ask' }, host, slot, rosterSlot, usageSlot, composerSlot);
  container.classList.add('m-ask-page');
  replace(container, wrap);

  // --- the transcript --------------------------------------------------------
  let mountSeq = 0; // a mount still waiting for the code to load is cancelled by any stop
  function stopTranscript() {
    mountSeq += 1;
    resetDecisions();
    if (pane && typeof pane.stop === 'function') pane.stop();
    pane = null;
    if (unsubscribePoll) { unsubscribePoll(); unsubscribePoll = null; }
    fallbackBody = null;
    replace(slot);
    replace(rosterSlot);
    replace(usageSlot);
  }

  function showUsage(usage) {
    if (disposed) return;
    const line = usageLine(usage);
    replace(usageSlot, line ? el('span', {}, line) : null);
  }
  function showRoster(agents) {
    if (disposed || !heavy) return;
    heavy.renderAgentRoster(rosterSlot, agents);
  }

  function showEmpty() {
    replace(host, about
      ? emptyState({ icon: 'hub', text: `Ask about “${about.title}”. Your chat shows here.` })
      : emptyState({ icon: 'hub', text: 'Ask a question. Your chat shows here.' }));
  }

  // --- permission decisions --------------------------------------------
  let pendingRequests = []; // this chat's pending requests, as last read
  let permSeq = 0; // a read that lands after a newer read, a chat switch or New chat is dropped
  let permNote = null; // {kind, text}: the outcome of the last decision tapped here
  const deciding = new Set(); // request ids with a confirmation up or a POST in flight (double-tap guard)
  const decided = new Set(); // request ids this phone decided: never offered again

  function resetDecisions() {
    permSeq += 1;
    pendingRequests = [];
    permNote = null;
    deciding.clear();
    decided.clear();
  }

  function paintDecisions() {
    if (disposed || fallbackBody) return; // the no-stream bar owns the slot
    const shown = pendingRequests.filter((r) => !decided.has(r.requestId));
    replace(slot, shown.length || permNote
      ? el('div', { class: 'm-perm' },
        permNote ? el('div', { class: `notice notice-${permNote.kind} m-perm-note`, role: 'status' }, permNote.text) : null,
        shown.map(decisionCard))
      : null);
  }

  function decisionCard(req) {
    const tool = req.toolName || '(unnamed tool)';
    const busy = deciding.has(req.requestId);
    const button = (decision, label, cls) => el('button', {
      class: `btn ${cls} m-perm-btn`, type: 'button', disabled: busy,
      dataset: { permDecision: decision, permRequest: req.requestId },
      onclick: () => { decide(req, decision).catch((e) => { if (!disposed) ctx.report(e); }); },
    }, label);
    return el('div', { class: 'm-perm-card', dataset: { permCard: req.requestId } },
      el('div', { class: 'm-perm-head' }, icon('warning', 16),
        el('span', { class: 'm-perm-label' }, 'Permission requested'),
        el('span', { class: 'mono m-perm-tool' }, tool)),
      el('div', { class: 'mono m-perm-args' }, argsSummary(req.toolInput)),
      el('div', { class: 'm-perm-actions' }, button('allow', 'Allow', 'btn-primary'), button('deny', 'Deny', 'btn-danger')));
  }

  async function loadPending() {
    const id = sessionId;
    if (!id) return;
    const seq = ++permSeq;
    let res;
    try {
      // the pane's own poll URL: shares its in-flight read
      res = await api.get(`/api/agent-sessions/${encodeURIComponent(id)}/permission-requests`, { fresh: true });
    } catch (e) {
      if (!disposed && seq === permSeq && classify(e) === 'unauthorized') ctx.report(e);
      return; // the pane's next change tries again
    }
    if (disposed || seq !== permSeq || id !== sessionId) return;
    pendingRequests = ((res && res.permissionRequests) || []).filter((r) => r && r.status === 'pending');
    paintDecisions();
  }

  function permissionPending(pending) {
    if (disposed) return;
    if (!pending) {
      permSeq += 1; // a read still in flight is older than this
      pendingRequests = [];
      permNote = null;
      paintDecisions();
      return;
    }
    loadPending().catch(() => { /* the pane's next change tries again */ });
  }

  // Allow / Deny: a confirmation sheet first; only its confirm posts, once.
  async function decide(req, decision) {
    if (!sessionId || deciding.has(req.requestId) || decided.has(req.requestId)) return;
    const id = sessionId;
    const tool = req.toolName || '(unnamed tool)';
    deciding.add(req.requestId);
    paintDecisions();
    const allow = decision === 'allow';
    const ok = await confirm({
      title: allow ? 'Allow this tool?' : 'Deny this tool?',
      body: el('span', { class: 'm-confirm' },
        el('span', { class: 'm-confirm-line m-confirm-q mono' }, tool),
        el('span', { class: 'm-confirm-line m-confirm-text mono' }, argsSummary(req.toolInput)),
        el('span', { class: 'm-confirm-line' }, allow ? 'The agent runs it as shown.' : 'The agent is told no and carries on.')),
      confirmLabel: allow ? 'Allow' : 'Deny',
      danger: !allow,
    });
    if (!ok || disposed || id !== sessionId) {
      deciding.delete(req.requestId);
      paintDecisions();
      return;
    }
    try {
      await api.post(`/api/agent-sessions/${encodeURIComponent(id)}/permission-requests/${encodeURIComponent(req.requestId)}/decide`,
        decideBody(decision));
      if (disposed || id !== sessionId) return;
      decided.add(req.requestId);
      permNote = { kind: 'good', text: allow ? `Allowed ${tool}.` : `Denied ${tool}.` };
    } catch (e) {
      if (disposed || id !== sessionId) return;
      if (e && e.status === 409) decided.add(req.requestId); // gone: never offered again
      permNote = { kind: 'critical', text: decideErrorText(e) };
      if (classify(e) === 'unauthorized') ctx.report(e);
    } finally {
      deciding.delete(req.requestId);
    }
    paintDecisions();
    loadPending().catch(() => { /* the pane's next change tries again */ });
  }

  async function refreshFallback() {
    if (disposed || !sessionId || !fallbackBody) return;
    const body = fallbackBody;
    const res = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/transcript?limit=200`, { fresh: true });
    if (disposed || body !== fallbackBody) return;
    const nodes = renderTranscriptRows(res && res.rows, res && res.hasMore === true, heavy);
    const atBottom = host.scrollHeight - host.scrollTop - host.clientHeight < 80;
    replace(body, nodes.length ? nodes : el('p', { class: 'muted' }, 'Nothing yet — waiting for the agent…'));
    if (atBottom) host.scrollTop = host.scrollHeight;
  }

  async function mountTranscript() {
    stopTranscript();
    const seq = mountSeq;
    if (!sessionId) { showEmpty(); return; }
    replace(host, loading('Opening your chat…'));
    let H;
    try {
      H = await loadHeavy();
    } catch (e) {
      if (!disposed && seq === mountSeq) { replace(host); ctx.report(e); }
      return;
    }
    if (disposed || seq !== mountSeq) return; // New chat or another page while the code was loading
    if (stream) {
      replace(host);
      pane = H.mountTranscriptPane(host, sessionId, paneOptions({ onPermissionPending: permissionPending, onUsage: showUsage, onAgentUpdate: showRoster }));
      return;
    }
    fallbackBody = el('div', { class: 'm-ask-fallback-body' }, loading('Loading chat…'));
    // the line and Refresh sit outside the scrolling transcript box
    replace(slot, el('div', { class: 'm-ask-fallback-bar' },
      el('span', { class: 'muted small' }, NO_STREAM),
      el('button', {
        class: 'btn btn-small', type: 'button',
        onclick: () => { refreshFallback().catch((e) => ctx.report(e)); },
      }, 'Refresh')));
    replace(host, fallbackBody);
    unsubscribePoll = ctx.onPoll(refreshFallback);
    refreshFallback().catch((e) => { if (!disposed) ctx.report(e); });
  }

  // --- the composer ----------------------------------------------------------
  const input = el('textarea', {
    class: 'm-ask-input', rows: '2', placeholder: 'Ask a question…', 'aria-label': 'Message', enterkeyhint: 'enter',
  });
  input.value = draft;
  input.addEventListener('input', () => { draft = input.value; });
  const sendBtn = el('button', { class: 'btn btn-primary m-ask-send', type: 'submit' }, 'Send');
  const composer = el('form', { class: 'm-ask-composer' }, input, sendBtn);

  // An ended chat: Resume when the row says it can be resumed, else only the New chat pointer.
  const resumeMsg = el('div', { class: 'm-ask-resume-msg' });
  const resumeBtn = el('button', { class: 'btn btn-primary m-ask-resume', type: 'button' }, 'Resume');
  resumeBtn.addEventListener('click', () => { resume().catch((e) => { if (!disposed) ctx.report(e); }); });
  function endedPanel() {
    if (!(row && canResume(row))) {
      return el('p', { class: 'muted m-ask-ended' }, 'This chat has ended. Use New chat to start another.');
    }
    return el('div', { class: 'm-ask-ended-panel' },
      el('p', { class: 'muted m-ask-ended' }, 'This chat has ended. Resume it, or use New chat to start another.'),
      resumeBtn, resumeMsg);
  }

  // POST .../resume with an empty body: the server keeps the chat's own model / mode / profile
  // and drops anything else. A context-heavy chat comes back {rotated:true, successorSessionId}:
  // the successor is not this device's chat (its transcript is not readable from the phone),
  // so the phone says so instead of linking to a desktop route.
  async function resume() {
    if (resuming || !sessionId) return;
    resuming = true;
    resumeBtn.disabled = true;
    replace(resumeMsg);
    const id = sessionId;
    const gen = chatGen;
    try {
      const out = await api.post(`/api/agent-sessions/${encodeURIComponent(id)}/resume`, {});
      if (disposed || gen !== chatGen) return; // New chat while it was resuming
      if (out && out.rotated && typeof out.successorSessionId === 'string') {
        replace(resumeMsg, notice('info', `${rotationMessage(out)} It continues on the desktop; use New chat here.`));
        return;
      }
      let fresh = null;
      try {
        fresh = await api.get(`/api/agent-sessions/${encodeURIComponent(id)}`, { fresh: true });
      } catch (e) { /* the pane below shows its own state */ }
      if (disposed || gen !== chatGen) return;
      row = fresh;
      ended = fresh ? isEnded(fresh) : false;
      paintComposer();
      mountTranscript();
    } catch (e) {
      if (disposed || gen !== chatGen) return;
      replace(resumeMsg, notice('critical', friendlyMessage(e)));
      resumeBtn.disabled = false;
    } finally {
      resuming = false;
    }
  }

  function paintComposer() {
    if (ended) {
      replace(composerSlot, endedPanel());
    } else {
      replace(composerSlot, composer);
    }
  }

  async function send() {
    if (sending) return;
    const text = input.value.trim();
    if (!text) return;
    const origin = !sessionId && about ? about : null; // only the first send of a chat about an item
    const workspace = origin && origin.workspace ? origin.workspace : ctx.workspace;
    if (!workspace) { ctx.report(new Error('No workspace to ask in.')); return; }
    sending = true;
    sendBtn.disabled = true;
    input.disabled = true;
    const gen = chatGen;
    try {
      if (!sessionId) {
        const launched = await api.post('/api/agent-sessions', launchBody(workspace, origin));
        // New chat was tapped while the launch was in flight: that chat is abandoned — not stored,
        // not shown, nothing posted; the text stays in the box for the new chat.
        if (gen !== chatGen) return;
        sessionId = launched.sessionId;
        if (origin) about = null; // the chat is born from the item; the next New chat is plain
        store.set(sessionId); // kept before the message goes, so a failed send never orphans the chat
        if (!disposed) mountTranscript();
      }
      await api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/messages`, { text });
      draft = '';
      input.value = '';
      if (fallbackBody) refreshFallback().catch(() => { /* the next poll tick tries again */ });
    } catch (e) {
      if (!disposed) ctx.report(e); // the text stays in the box
    } finally {
      sending = false;
      sendBtn.disabled = false;
      input.disabled = false;
    }
  }
  composer.addEventListener('submit', (ev) => { if (ev && ev.preventDefault) ev.preventDefault(); send(); });
  sendBtn.addEventListener('click', (ev) => { if (ev && ev.preventDefault) ev.preventDefault(); send(); });

  // --- New chat (top bar) ----------------------------------------------------
  function newChat() {
    chatGen += 1;
    about = null; // a plain chat from here; the text in the box stays, as it always did
    store.set(null);
    sessionId = null;
    ended = false;
    row = null;
    resuming = false;
    replace(resumeMsg);
    stopTranscript();
    showEmpty();
    paintComposer();
  }
  ctx.setActions(el('button', { class: 'btn btn-small m-new-chat', type: 'button', onclick: newChat }, 'New chat'));

  // --- start -----------------------------------------------------------------
  paintComposer();
  if (!sessionId) {
    showEmpty();
  } else {
    replace(host, loading('Opening your last chat…'));
    api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}`, { fresh: true }).then((got) => {
      if (disposed) return;
      row = got;
      ended = isEnded(got);
      paintComposer();
      mountTranscript();
    }, (e) => {
      if (disposed) return;
      if (e && e.status === 404) { store.set(null); sessionId = null; showEmpty(); return; } // that chat is gone
      if (classify(e) === 'unauthorized') { ctx.report(e); return; }
      ctx.report(e);
      mountTranscript(); // the pane shows its own state
    });
  }

  return () => {
    disposed = true;
    stopTranscript();
    container.classList.remove('m-ask-page');
  };
}
