// SPDX-License-Identifier: AGPL-3.0-or-later
// The quick-chat surface as a right-rail tenant.
// Moving where it opens from a full page to rightRail.js's tenant is a
// pure presentation change — none of the spawn/mention logic moves.
// quickChat.js's askAI() calls openWithMention() here instead of
// navigating away.
//
// Reuses the same standalone transcript pane + composer mounts
// orchestratorStandalone.js already proves (imported directly, never
// duplicated) — really just a compact orchestrator session.
//
// Mounted ONCE at module scope, unlike orchestratorBar.js's node() (which
// intentionally rebuilds its DOM every repaint — it holds no live input
// state). This rail hosts a real composer textarea, so its container node
// must SURVIVE app.js's shell() repaints the same way tabs.js's own live-
// tab node does (paintShellFromTabs reparents nodes, it never destroys
// them) — node() therefore always returns the same container reference,
// and rightRail.js itself is mounted into it exactly once, right here.
//
// This container's positioning must not be set via
// el(..., {style: '...'}) — dom.js's el() applies an unrecognized `style`
// key with node.setAttribute('style', v), a raw inline-style string, which
// this app's own CSP (style-src 'self') silently blocks. NONE of
// position:fixed/top/right/height/z-index would apply — the rail would
// render stuck in normal document flow (bottom-left of the page) instead
// of docked fixed to the right. All layout is a real CSS class
// (.quick-chat-rail-container, style.css) —
// the only form CSP allows, and the same form every other component in
// this codebase uses. Per-property JS writes (el.style.foo = x)
// are NOT blocked by this CSP and stay fine where already used (e.g.
// rightRail.js's own width-drag) — only whole-string style ASSIGNMENT is.

import { api, friendlyMessage, ApiError } from '../api.js';
import { el, replace, notice, icon } from '../dom.js';
import { mountRightRail } from './rightRail.js';
import { mountTranscriptPane, renderAgentRoster } from './orchestratorTranscript.js';
import { mountComposer } from './orchestratorComposer.js';
import { mountResumeAffordance, canResume } from './orchestratorResume.js';
import { formatMentionToken, insertMentionToken, attachMentionDropdown } from './mentionDropdown.js';
import { recipientChip, recipientLabel, sendToRecipient } from './recipientPicker.js';
import { inboxStore } from '../inboxStore.js';
import { createImageAttachments } from './imageAttachments.js';
import { createFileLinkResolver } from '../render/fileLinks.js';
import { stripScope } from '../ui/scope.js';
import { buildContextPreamble, routeInfo, itemLabel, withPreamble } from './askAiTemplates.js';
import { parseTranscriptEvents, isTurnEndLine } from '../lib/transcriptEvents.js';

const TENANT_ID = 'quick-chat';

// Every Ask-AI spawn below names this roster profile by `role`, so it
// launches scoped to that profile's allowedTools
// (Server::enforce_allowed_tools) instead of the full-trust/no-role
// default. Must match the agent_profile row's own `name` exactly
// (workspace-scoped, case-sensitive lookup) — see AgentProfileStore.hpp
// and Settings' roster editor for that row. An unresolved name (row
// missing/renamed on a given workspace) fails OPEN server-side rather than
// breaking the button — see ApiRoutes.cpp's own comment on why.
const ASK_AI_ROLE = 'Ask AI';

const container = el('div', { class: 'quick-chat-rail-container' });

let railApi = null;
let getState = () => ({});
let renderActive = null; // set while the tenant tab is mounted; re-invoked directly to refresh in place without going through rightRail's own activate() no-op-when-already-active guard
let currentSessionId = null;
let currentWorkspace = null;
// The mounted transcript pane's handle. The rail outlives page navigation, so the
// pane must NOT stop on hashchange (stopOnHashChange:false below); it stops only on
// this tenant's own teardown — a redraw or unmount — via stopActivePane().
let activePane = null;
let pendingMention = null; // { sessionId, kind, id, title, prompt } — consumed once that session's OWN composer exists
let pendingText = null; // { sessionId, text, images } — same handoff shape, for the idle-composer's own spawn-and-send below (images: pasted before the session existed)

// The idle tab is not a dead end pointing the user back OUT to some
// other page's Ask-AI button: it shows a real, usable composer
// (placeholder "Ask AI"), so opening the tab IS the starting point.
// Deliberately NOT reusing orchestratorComposer.js's mountComposer() here —
// that component requires a real sessionId to mount against (it POSTs
// straight to .../messages on submit), and a small, self-contained
// pre-session form here is lower-risk than teaching the shared composer a
// "no session yet" mode. Submitting spawns a fresh session
// (spawnWithText below, mirroring openWithMention's own spawn-and-
// activate shape) and sends the typed text as its first message once
// mounted — no separate "just drafting" state, matching the button
// reading "Send" rather than "Start".
//
// Ask AI has NO options — no harness/model/effort/permission picker here or
// on the session composer below; the server's defaults (the Ask AI role
// profile, then the instance defaults) apply. Composer + transcript only,
// bottom-aligned: the idle form sits at the bottom of the section
// (.quick-chat-idle is a flex column pushed to its end).
//
// Images: this form runs the composer's SAME paste pipeline
// (imageAttachments.js, extracted from mountComposer): paste or
// Attach puts a removable thumbnail in the strip, and the images ride along
// with the typed text — buffered exactly like pendingText — to be sent as the
// first real message once the spawned session's composer exists.
//
// `@` here picks an
// AGENT as the recipient (running agents first, recipientPicker.js) and `#`
// inserts a Kaarne content reference. With a recipient, Send does not spawn an
// Ask AI session: it starts a thread with that agent (POST .../messages
// {newThread:true}) and opens it in the rail's Inbox section, where the
// agent's answer lands. Removing the chip brings back plain Ask AI.
//
// A plain-typed message that goes to Ask AI carries a context preamble
// (askAiTemplates.js buildContextPreamble: workspace, the page the user is on, the focused item when the page has
// one), shown BEFORE send as a removable chip so the user sees it and can drop it. The chip lives only while no
// @-recipient is set (a message to an agent never gets it) and it is derived from the location hash, so it follows
// the user across pages (the rail outlives navigation). Askers that already carry a prompt (the Ask AI badges) never
// reach this form: they open the session through openWithMention() with a template that holds its own facts, so
// there is nothing to de-duplicate - the preamble is added here and only here.
export function idleNode(workspace, { openThread = openThreadInRail } = {}) {
  if (!workspace) {
    return el('div', { class: 'quick-chat-idle' },
      el('p', { class: 'muted' }, 'Pick a workspace to start a chat here.'));
  }

  let recipient = null;
  const textarea = el('textarea', {
    class: 'composer-input', rows: '3', placeholder: 'Ask AI — or @ an agent to message it', 'aria-label': 'Ask AI',
  });
  const sendBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Send');
  const message = el('div', {});
  const recipientSlot = el('div', { class: 'quick-chat-recipient' });
  const contextSlot = el('div', { class: 'quick-chat-recipient quick-chat-context' }); // same chip row styling as the recipient's
  let contextOn = true; // the user dropped the chip: no preamble for this composer
  const imgs = createImageAttachments({ message });
  textarea.addEventListener('paste', imgs.onPaste);
  // The page the user is on right now, or null (no hash = nothing to name: no chip, no preamble).
  const pageContext = () => {
    const route = routeInfo(stripScope(typeof location !== 'undefined' ? location.hash : ''));
    if (!route) return null;
    const item = route.item ? { ...route.item, title: cachedTitle(route.item) } : null;
    return { workspace, route, item };
  };
  const paintContext = () => {
    const ctx = contextOn && !recipient ? pageContext() : null;
    replace(contextSlot, ctx ? contextChip(ctx, () => { contextOn = false; paintContext(); textarea.focus(); }) : null);
  };
  const refreshContext = () => {
    paintContext();
    const ctx = pageContext();
    if (ctx?.item) loadTitle(ctx.item).then((changed) => { if (changed) paintContext(); });
  };
  const onHashChange = () => {
    if (!form.isConnected) { window.removeEventListener?.('hashchange', onHashChange); return; } // the composer was redrawn away
    refreshContext();
  };
  const paintRecipient = () => {
    paintContext(); // a recipient hides the context chip (an agent message never carries the preamble); removing it brings it back
    replace(recipientSlot, recipient ? recipientChip(recipient, () => { recipient = null; paintRecipient(); textarea.focus(); }) : null);
    textarea.placeholder = recipient ? `Message ${recipientLabel(recipient)}` : 'Ask AI — or @ an agent to message it';
    textarea.setAttribute('aria-label', recipient ? `Message ${recipientLabel(recipient)}` : 'Ask AI');
  };
  // Attached BEFORE the Enter-sends binding below, so an open popup's Enter (pick) runs first
  // and marks the event handled.
  attachMentionDropdown(textarea, {
    workspace,
    address: (picked) => { recipient = picked; replace(message); paintRecipient(); },
  });
  const form = el('form', { class: 'composer-form' },
    recipientSlot,
    contextSlot,
    textarea,
    imgs.strip,
    message,
    el('div', { class: 'composer-actions' }, imgs.fileInput, imgs.attachBtn, sendBtn));

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    const text = textarea.value.trim();
    if (!text && !imgs.count()) return;
    if (recipient && !text) {
      replace(message, notice('warning', `Write something for ${recipientLabel(recipient)} first.`));
      return;
    }
    sendBtn.disabled = true;
    replace(message);
    try {
      if (recipient) {
        const res = await sendToRecipient(recipient, text, imgs.images());
        textarea.value = '';
        recipient = null;
        paintRecipient();
        sendBtn.disabled = false;
        inboxStore.refresh();
        if (res?.threadId) openThread(res.threadId);
        return;
      }
      // Ask AI: the preamble goes in front of what was typed (nothing to add when the chip was dropped or no page is known).
      const ctx = contextOn ? pageContext() : null;
      await spawnWithText(workspace, withPreamble(ctx ? buildContextPreamble(ctx) : '', text), imgs.images());
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      sendBtn.disabled = false;
    }
  });
  // Same Enter-sends/Shift+Enter-newlines convention every other composer
  // in this app already uses (orchestratorComposer.js's own binding).
  textarea.addEventListener('keydown', (ev) => {
    if (ev.defaultPrevented) return; // the mention popup took this Enter (a pick)
    if (ev.key === 'Enter' && !ev.shiftKey) { ev.preventDefault(); form.requestSubmit(); }
  });

  window.addEventListener('hashchange', onHashChange);
  refreshContext();
  return el('div', { class: 'quick-chat-idle' }, form);
}

// The context chip: a removable pill in the recipient chip's own look ("Context" in place of "To").
function contextChip(ctx, onRemove) {
  const parts = [ctx.workspace, ctx.route.label];
  if (ctx.item) parts.push(itemLabel(ctx.item));
  return el('span', { class: 'recipient-chip context-chip', title: buildContextPreamble(ctx) },
    el('span', { class: 'recipient-chip-to muted small' }, 'Context'),
    el('span', { class: 'recipient-chip-label' }, parts.filter(Boolean).join(' · ')),
    el('button', {
      class: 'recipient-chip-remove', type: 'button', 'aria-label': 'Remove context from this message',
      onclick: (ev) => { ev.preventDefault(); onRemove(); },
    }, '×'));
}

// Item titles for the chip, from EXISTING reads only (never a new route); '' = looked up, no title. A failed or
// missing read just leaves the chip on "<kind> <id>".
const titleCache = new Map();
const titleKey = (item) => `${item.kind}:${item.id}`;
const cachedTitle = (item) => titleCache.get(titleKey(item)) || '';
async function fetchTitle(item) {
  const id = encodeURIComponent(item.id);
  if (item.kind === 'plan') return (await api.get(`/api/work/plans/${id}`))?.plan?.title;
  if (item.kind === 'goal') return ((await api.get('/api/work/goals')) ?? []).find((g) => g.goal_id === item.id)?.title;
  if (item.kind === 'session') return (await api.get(`/api/agent-sessions/${id}`))?.title;
  return ''; // a change has no title of its own
}
// Resolves to true when the cached title changed.
async function loadTitle(item) {
  const before = cachedTitle(item);
  let title = '';
  try { title = String((await fetchTitle(item)) ?? '').trim(); } catch { /* the chip keeps "<kind> <id>" */ }
  if (title) titleCache.set(titleKey(item), title);
  return title !== '' && title !== before;
}

// The rail's Inbox section shows the new thread (inboxTenant.js imports this
// module, so it is loaded lazily); without a rail the Inbox page opens it.
function openThreadInRail(threadId) {
  import('./inboxTenant.js')
    .then((m) => m.openThread(threadId))
    .catch(() => { location.hash = `#/inbox/${encodeURIComponent(threadId)}`; });
}

// Stop the mounted pane (if any) and forget it, so each pane is stopped exactly once.
function stopActivePane() {
  const pane = activePane;
  activePane = null;
  pane?.stop();
}

async function renderSession(slot, sessionId, workspace) {
  stopActivePane(); // a redraw replaces the slot's pane — never leak the old one's SSE
  let row;
  try {
    // Same as orchestratorSession.js/
    // orchestratorStandalone.js: GET /api/agent-sessions/:id is a direct,
    // indexed lookup by id, immune to the "500+ other sessions got touched
    // meanwhile" staleness of a limit=all list fetch, AND never filtered by
    // includeQuick at all — the server-side quick-chat filter that would
    // hide this tenant's own sessions from a list simply doesn't apply to
    // a by-id lookup.
    row = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}`);
    if (row.workspaceSlug && row.workspaceSlug !== workspace) {
      throw new ApiError(404, 'not_found', 'No such agent session.');
    }
  } catch (e) {
    if (sessionId !== currentSessionId) return; // superseded by a newer Ask-AI click while this fetch was in flight
    if (e instanceof ApiError && e.status === 404) {
      replace(slot, notice('warning', `Session "${sessionId}" not found.`));
    } else {
      replace(slot, notice('critical', friendlyMessage(e)));
    }
    return;
  }
  if (sessionId !== currentSessionId) return; // superseded by a newer Ask-AI click while this fetch was in flight

  const transcriptSlot = el('div', { class: 'card transcript-card' });
  const agentRosterSlot = el('div', { class: 'agent-roster' });
  const composerSlot = el('div', { class: 'card composer-card' });
  replace(slot, el('div', { class: 'quick-chat-session' },
    transcriptSlot, agentRosterSlot, composerSlot));

  let needsInput = row.needsInput;
  let composerApi = null;
  let lastUsage = null;
  let lastPermissionPending = false;
  // Reached only after both superseded checks above, so a late renderSession that
  // lost to a newer one never mounts (and so never leaks) a pane. Two same-session
  // renders both in flight can both get here, so stop whatever the first mounted.
  stopActivePane();
  activePane = mountTranscriptPane(transcriptSlot, sessionId, {
    stopOnHashChange: false, // the rail outlives page navigation; teardown is stopActivePane()
    fileLinks: createFileLinkResolver({ row, api }),
    onTurnCount: (n, meta) => {
      if (meta?.live !== false) { needsInput = true; composerApi?.syncPickerLock(); notifyAnswer(sessionId); }
    },
    onUsage: (usage) => { lastUsage = usage; composerApi?.setContextUsage(usage); },
    onAgentUpdate: (agents) => renderAgentRoster(agentRosterSlot, agents),
    // Same buffer-then-replay shape every
    // other mount site (orchestratorSession.js/orchestratorStandalone.js)
    // uses for onUsage, since the pane mounts before the composer exists.
    onPermissionPending: (pending) => { lastPermissionPending = pending; composerApi?.setPermissionPending(pending); },
  });

  if (canResume(row)) {
    mountResumeAffordance(composerSlot, { sessionId, row, onResumed: () => renderSession(slot, sessionId, workspace) });
    return;
  }

  // "Default provider settings" (the task's own phrase) — no picker, just
  // a locked display of whatever the spawn actually launched with, same
  // as orchestratorStandalone.js's own non-admin/no-providers path.
  composerApi = mountComposer(composerSlot, {
    sessionId, providers: [], getNeedsInput: () => needsInput, workspace,
    // No toolbar (provider picker, mode buttons) in the rail.
    minimal: true,
    sessionSettings: { harness: row.harness, model: row.model, permissionMode: row.permissionMode, effort: row.effort },
    canRestart: false,
    canStop: Boolean(getState().me?.isAdmin),
    onSent: () => { needsInput = false; },
  });
  if (lastUsage) composerApi.setContextUsage(lastUsage);
  if (lastPermissionPending) composerApi.setPermissionPending(lastPermissionPending);

  if (pendingMention && pendingMention.sessionId === sessionId) {
    const textarea = slot.querySelector('.composer-input');
    if (textarea) {
      const token = formatMentionToken(pendingMention.kind, pendingMention.id, pendingMention.title);
      // An optional prompt rides after the token in the SAME
      // insertion (one input event, caret at the end). Prefill only — the
      // human presses Send; without a prompt this is exactly the token alone.
      insertMentionToken(textarea, pendingMention.prompt ? `${token} ${pendingMention.prompt}` : token, 0, 0);
    }
    pendingMention = null;
  }

  // The idle composer already collected the
  // user's typed text before a session existed to send it TO — deliver it
  // now as this session's first real message, the same route the (now
  // mounted) real composer's own Send button posts to. Errors surface on
  // the transcript card itself (prepended) rather than silently vanishing
  // — no other message slot exists at this point in the mount sequence.
  if (pendingText && pendingText.sessionId === sessionId) {
    const body = { text: pendingText.text };
    if (pendingText.images?.length) body.images = pendingText.images;
    pendingText = null;
    api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/messages`, body).catch((e) => {
      transcriptSlot.prepend(notice('critical', friendlyMessage(e)));
    });
  }
}

// workspace/text/images — the idle composer's own collected state. Spawns a fresh
// session (same POST openWithMention already uses — no provider fields:
// there is no picker, so the server's defaults apply), then
// hands the typed text to renderSession above via pendingText once that
// session's real composer exists to actually send it through.
export async function spawnWithText(workspace, text, images = []) {
  // Same noRepo reasoning as openWithMention
  // above — this composer has no repo picker either.
  const body = { workspace, isQuick: true, noRepo: true, role: ASK_AI_ROLE };
  const session = await api.post('/api/agent-sessions', body);
  const wasActive = renderActive != null;
  currentSessionId = session.sessionId;
  currentWorkspace = workspace;
  pendingText = { sessionId: session.sessionId, text, images };
  railApi?.activate(TENANT_ID);
  if (wasActive) renderActive?.(currentSessionId, currentWorkspace);
  return session;
}

function quickChatTenantDef() {
  return {
    id: TENANT_ID,
    label: 'Ask AI',
    // The rail's own tenant contract (rightRail.js) already
    // renders `icon` when present, incl. collapsed (48px, label-less)
    // width; this tenant just never supplied one. Reuses `group`, already
    // this codebase's established sub-agent/agent glyph elsewhere
    // (toolCallBlock.js's Task-call chrome, orchestratorTranscript.js's
    // roster chips) rather than adding a redundant near-duplicate icon.
    icon: icon('group'),
    mount(slot) {
      // renderActive now handles BOTH branches (a real
      // session, or idle) so resetForWorkspaceSwitch() below has one single
      // "redraw whatever's current" seam to call, instead of duplicating
      // this if/else at every call site that wants to force a redraw.
      renderActive = (sessionId, workspace) => {
        stopActivePane(); // idle redraw (workspace switch) drops the session pane too
        return sessionId ? renderSession(slot, sessionId, workspace) : replace(slot, idleNode(getState().workspace));
      };
      renderActive(currentSessionId, currentWorkspace);
      return { unmount: () => { renderActive = null; stopActivePane(); } };
    },
  };
}

// module-state leak: currentSessionId/currentWorkspace were
// never reset, so switching workspaces left this rail silently anchored to
// whichever workspace's chat happened to be open last — reopening the tab
// after a switch kept rendering the OLD workspace's session (or its idle
// composer, if none) instead of a fresh idle composer for the workspace
// actually selected now. app.js's updateContext() (the one place "which
// workspace" itself changes) calls this the instant it detects a real
// switch. A session someone is actively mid-conversation with is still
// workspace-scoped by construction (it launched INTO that workspace) — this
// doesn't try to preserve it across the switch, it just stops presenting it
// as "the current chat" once the workspace it belongs to no longer is.
export function resetForWorkspaceSwitch() {
  currentSessionId = null;
  currentWorkspace = null;
  pendingMention = null;
  pendingText = null;
  renderActive?.(null, null);
}

// container/init/node: app.js's own integration points, same shape as
// orchestratorBar.js's init(stateGetter, repaintFn)/node(state, navigate)
// pair — stateGetter avoids a circular import back into app.js.
// lead: tenant defs drawn BEFORE Ask AI, in the order given.
export function init(stateGetter, { lead = [] } = {}) {
  getState = stateGetter;
  if (railApi) return; // idempotent — a second init() call (e.g. hot reload) must not remount the rail and lose its live session
  railApi = mountRightRail(container, [...lead, quickChatTenantDef()]);
}

export function node() {
  return container;
}

// Thin passthroughs onto the shared rail instance this module owns —
// rightRail.js's registerTenant/updateBadge both work fine called any
// time AFTER mountRightRail's own construction (not just at that call
// site), so a second tenant (the notifications feed)
// can register into the SAME chrome without this module importing that
// one back (whoever builds first builds this chrome, the other mounts
// into it — this is the "mounts into it" seam).
export function registerTenant(tenant) {
  railApi?.registerTenant(tenant);
}

export function updateBadge(id, count) {
  railApi?.updateBadge(id, count);
}

// A tenant's "something new arrived" (rightRail.js's
// autoExpand: opens that section unless the user is typing in another).
export function autoExpand(id) {
  return railApi?.autoExpand(id) ?? false;
}

// The user's own "open this section" (expands a
// collapsed rail), for the Search tenant's top-bar entry. A passthrough only:
// rightRail.js's activate() is unchanged.
export function activate(id) {
  railApi?.activate(id);
}

// mention: { workspace, kind, id, title, originKind?, originId? } — same
// shape quickChat.js's own callers already build. Spawns a FRESH session
// every call (each Ask-AI click is a new question, matching the pre-rail
// behavior this replaces), opens the rail if collapsed, and switches to
// the quick-chat tab. opts.prompt: text pre-filled after the
// mention token in the new session's composer; never auto-sent.
export async function openWithMention(mention, { prompt = null } = {}) {
  // Every quick-chat-tenant spawn is tagged
  // "quick" and filtered from the default board view, regardless of
  // whether it ALSO carries a real origin link below -- "quick" describes
  // the spawning UI surface, not whether a work item is attached.
  // Ask AI has no repo picker at all, so it
  // should never silently land in the workspace's first repo either
  // (ApiRoutes.cpp's own smart-fallback) — always genuinely
  // workspace-scoped, same fix as launchSession.js's own noRepo use.
  const body = { workspace: mention.workspace, isQuick: true, noRepo: true, role: ASK_AI_ROLE };
  if (mention.originKind && mention.originId) {
    body.originKind = mention.originKind;
    body.originId = mention.originId;
  }
  const session = await api.post('/api/agent-sessions', body);
  const wasActive = renderActive != null;
  currentSessionId = session.sessionId;
  currentWorkspace = mention.workspace;
  pendingMention = { sessionId: session.sessionId, kind: mention.kind, id: mention.id, title: mention.title, prompt };
  railApi?.activate(TENANT_ID);
  // activate() above already re-ran mount() (and so renderActive) when the
  // tab WASN'T already active — only a redundant refresh is needed for the
  // "already on the quick-chat tab" case, where activate() is a no-op.
  if (wasActive) renderActive?.(currentSessionId, currentWorkspace);
  return session;
}

// --- answer-back ----------------------------------------------------------------------------------------------------------
// askAI()/openWithMention() only PREFILL the composer; nothing exposed what the assistant answered. These two additive
// exports let a page that opened a thread (the release builder's rail) take the answer back. Neither sends anything:
// the user still presses Send in the thread, and the page decides what to do with the text (a card, an unsaved draft).

// The session this rail is showing right now, or null (idle).
export function currentSession() {
  return currentSessionId;
}

// The assistant's answer to the LAST message of a session: every assistant text since the last user message, joined by a
// blank line. { sessionId, text, complete } — complete is true once that turn has ended — or null (no session, no text).
// Read from the same windowed transcript the pane tails (GET .../transcript), so a fenced block arrives as the model wrote
// it, not as the pane renders it.
export async function lastAssistantAnswer(sessionId = currentSessionId) {
  if (!sessionId) return null;
  const res = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/transcript?limit=400`, { fresh: true });
  const lines = (res?.rows ?? []).map((r) => String(r?.body ?? '')).join('').split('\n').filter((l) => l.trim());
  let parts = [];
  let complete = false;
  let ended = '';
  for (const line of lines) {
    for (const ev of parseTranscriptEvents(line)) {
      if (ev.kind === 'user_message') { parts = []; complete = false; ended = ''; }
      else if (ev.kind === 'text' && ev.text) parts.push(ev.text);
      else if (ev.kind === 'turn_end' && ev.text) ended = ev.text;
    }
    if (isTurnEndLine(line)) complete = true;
  }
  const text = (parts.length ? parts.join('\n\n') : ended).trim();
  return text ? { sessionId, text, complete } : null;
}

// Fires listener(sessionId) each time a turn of any thread in this rail ends live (not replayed history). The listener then
// calls lastAssistantAnswer(). Returns the unsubscribe.
const answerListeners = new Set();
export function onAssistantAnswer(listener) {
  answerListeners.add(listener);
  return () => { answerListeners.delete(listener); };
}
function notifyAnswer(sessionId) {
  for (const fn of [...answerListeners]) {
    try { fn(sessionId); } catch { /* one listener's failure never reaches the pane */ }
  }
}
