// SPDX-License-Identifier: AGPL-3.0-or-later
// The composer: text input, image attachments
// (paste or browse), the provider
// picker embedded (its permission select is the one mode control — the
// old Default/Plan buttons were removed), a live context
// gauge, and a send button. Standalone/independently mountable (the
// pop-out reuses it), same as orchestratorTranscript.js — this file only
// needs a container and a sessionId, never the board's own DOM.
//
// Queue semantics are NOT reimplemented here: this
// always POSTs to /api/agent-sessions/:id/messages, exactly what
// AgentSessionRegistry::queue_message already does server-side (write now
// if idle, buffer to flush at the next turn boundary otherwise). The only
// client-side job is honestly LABELING which of those two happened, which
// the endpoint's own response can't say (Mcp/ApiRoutes.cpp's handler
// always answers `{"queued":true}`, immediate-or-buffered alike) — so the
// composer reads `needsInput` (passed in, kept live by the caller off the
// transcript pane's own turn-boundary callback) at send time instead:
// true means the session was idle, so the message went straight in; false
// means it had to wait.
//
// Images: pasted straight into the textarea (a paste previously
// produced a stray "[image.png]" placeholder) or
// picked via the Attach button (a hidden file input — the same pipeline,
// no longer the honest-stub disabled button it was before the /messages
// route grew image support). Base64 in the POST body, same caps as the
// route (6 images, ~5MB each); thumbnails render above the send row and
// each can be removed before sending.
//
// Context gauge: fed by the caller via setContextUsage() (returned from
// mountComposer), sourced from the transcript pane's own parse of the
// stream's per-message `usage` and the result event's contextWindow —
// tokens actually in context, not a fabricated number. "—" until the
// first assistant message reports one.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice, fmtCount } from '../dom.js';
import { providerPicker, permissionModeLockReason } from './providerPicker.js';
import { attachMentionDropdown } from './mentionDropdown.js';
import { renderMentionText } from '../ui/mentionChip.js';
import { linkifyPieces, viewerFileLink } from '../render/autolink.js';
import { createImageAttachments } from './imageAttachments.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { isRotateCommand, requestRotation } from './rotateSession.js';

// The interrupted-
// turn notice has its own × to close, not just the plain notice() box
// that sits there until the next unrelated composer action happens to
// replace() it. Same notice() styling, plus a small dismiss control the
// user actually controls. Scoped to the interrupt-result notice only (not
// every notice() call in this file) — that's the one
// worth a user-dismissed rather than
// next-action-dismissed lifetime; the rest (queued/error/validation
// notices) are already short-lived by nature of what triggers them.
function dismissibleNotice(kind, close, ...children) {
  return el('div', { class: `notice notice-${kind} composer-notice-dismissible` },
    ...children,
    el('button', {
      class: 'composer-notice-close', type: 'button', 'aria-label': 'Dismiss', onclick: close,
    }, '×'));
}

// Queue visibility/management. The backend already ships this: GET
// .../queue (FollowUpQueue::peek()) and DELETE .../queue/:index
// (FollowUpQueue::remove_at()) both exist and work, so this is a pure frontend
// consumer. The combined "Interrupt & send" is safe because the queue survives an
// interrupt: POST .../interrupt tries the child's own stream-json control_request
// first, the process lives, and the existing flush-on-result path delivers whatever
// was queued within about a second, same process, same conversation, no respawn.
// The button below and its copy say what happens; it is the SAME route Escape uses.
function queueRow(item, onRemoved, canManage) {
  return el('li', { class: 'composer-queue-row' },
    el('span', { class: 'composer-queue-text' }, linkifyPieces(renderMentionText(item.text), { fileLink: viewerFileLink })),
    canManage
      ? el('button', {
          class: 'composer-queue-remove', type: 'button', 'aria-label': 'Remove from queue',
          onclick: onRemoved,
        }, '×')
      : null);
}

// The Codex model catalogue (GET /api/codex/models). api.js
// already de-dups in-flight GETs and caches a read ~10 s, so every composer on
// the page shares one request; a failure is simply "nothing known" (the
// picker keeps its static four).
function loadCodexModels() {
  return api.get('/api/codex/models')
    .then((res) => (Array.isArray(res?.models) ? res.models : []))
    .catch(() => []);
}

// container — where the composer mounts. sessionId — target session.
// providers — the instance-level endpoint list (for providerPicker; may
// be empty). getNeedsInput() — a live read of the session's current
// needsInput state (the caller updates its own copy off the transcript
// pane's onTurnCount callback; the composer never guesses this itself).
// sessionSettings — the session's OWN recorded launch settings
// ({harness, model, permissionMode, effort}, nulls for omitted flags),
// from the list route's v30 columns. A
// spawned process's flags are fixed at launch, so the picker is a locked
// display of what this session actually runs with... unless canRestart.
// canRestart — the Kepler-parity "change agent
// mid-session": true when the session has a captured
// externalSessionId AND the caller is admin, meaning the conversation can
// actually be relaunched via --resume under new flags (POST .../resume is
// require_admin-gated server-side). false leaves the picker a permanently
// locked display, same as when there's no sessionSettings at all — there
// is nothing this composer could ever do with an edited value.
//
// There is no manual "Restart with
// new settings…"/"Apply & restart" unlock step (confusing: two clicks
// to change one field). Editability is gated PURELY on
// session turn state via syncPickerLock() below: editable whenever the
// session is idle (between turns) — editing it is inert, just local UI
// state, no network call — and disabled outright the instant a turn is in
// progress (queuing/deferring a mid-turn edit is deliberately not offered).
// The automatic resume-on-send path (see the
// submit handler below) already delivers "changes apply on the next turn"
// with no further logic needed here: it used to be conditioned on "the
// picker was unlocked via the button first", which no longer exists, so
// its guard is now simply "settings differ from what's running".
// canStop — the Esc-interrupt: POST .../interrupt is
// require_admin-gated server-side, so the caller only passes true for an
// admin principal; false leaves Escape as an ordinary no-op keypress.
// onSent() — getNeedsInput() comes from
// the caller's own `needsInput`, which orchestratorSession.js/
// orchestratorStandalone.js set to TRUE (on a turn boundary) and
// must set back to false — otherwise once a session completed its first turn,
// getNeedsInput() would stay stuck true for the rest of the page's life,
// silently breaking both the "Queued…" notice (never shown again) and
// Esc-interrupt (permanently reading the session as idle, "nothing to
// interrupt", even mid-turn). Fired right after a
// message is delivered STRAIGHT to the agent (wasIdle was true) — the
// caller's cue that the session just left the idle state, so its own
// needsInput copy needs resetting. Not fired for a queued send: the
// session was already mid-turn, nothing changes.
export function mountComposer(container, {
  sessionId, providers = [], getNeedsInput = () => false,
  sessionSettings = null, canRestart = false,
  canStop = false, onSent = null, workspace = null,
  // The right rail's Ask AI: no toolbar at all (no provider
  // picker, no permission-mode buttons, no context gauge); just the queue,
  // the message box and its actions. The picker still exists off-DOM so
  // every code path that reads it keeps working unchanged.
  minimal = false,
  // imagesSupported: false when the session's harness lacks the `images` capability (GET
  // /api/harnesses) -- Attach is hidden and a pasted / dropped image is refused with one line. onNotLive(draft): a send
  // answered 409 not_live (the session ended under an open composer) -- the host swaps in the Resume panel and keeps
  // `draft`. initialText: a draft carried over from a composer that was swapped out.
  imagesSupported = true, onNotLive = null, initialText = '',
} = {}) {
  // A pending request blocks/greys the
  // composer's send, mirroring how needsInput
  // already gates the composer. Unlike needsInput (a live-polled getter,
  // read only at the moment of an action — queuing while mid-turn is
  // always valid, so there's nothing to visually grey), a pending
  // permission request genuinely blocks sending, so this is a push, not a
  // poll: the caller drives it via mountTranscriptPane's own
  // onPermissionPending(bool) callback into setPermissionPending() below,
  // the same caller-driven-live-update shape setContextUsage already uses.
  let permissionPending = false;
  function setPermissionPending(pending) {
    permissionPending = pending;
    sendBtn.disabled = pending;
    sendBtn.title = pending ? 'Waiting on a permission decision — approve or deny it in the transcript above.' : '';
  }
  // permissionMode is a Claude CLI flag; a
  // Codex session has no Kaarne mode (approval policy / sandbox come from
  // .codex/config.toml) and the server refuses a mode change on its row. The
  // control stays visible, permanently disabled with the reason, and is never
  // sent on a resume.
  const permissionLockReason = permissionModeLockReason(sessionSettings?.harness);
  let picker = {
    endpointId: '',
    model: sessionSettings?.model ?? '',
    effort: sessionSettings?.effort ?? '',
    permissionMode: sessionSettings?.permissionMode ?? '',
  };
  const pickerNode = providerPicker(providers, picker, (next) => { picker = next; }, { harness: sessionSettings?.harness });
  // A Codex session's effort list is the selected model's
  // ADVERTISED levels (GET /api/codex/models), not a static four -- the static
  // list stays only until/unless the route has something for the model.
  let codexModelList = null;
  if (String(sessionSettings?.harness ?? '').trim().toLowerCase() === 'codex') {
    loadCodexModels().then((models) => {
      if (!models.length) return;
      codexModelList = models;
      pickerNode.setCodexModels?.(models);
    });
  }

  // Per-turn generation knobs. Tracks
  // what the session ACTUALLY last ran with (as opposed to `picker`, which
  // tracks what the picker currently shows — the two only diverge while
  // the session is idle and the picker is editable).
  // Starts equal to sessionSettings and is reassigned after every
  // successful resume (the automatic-on-send path is the only caller
  // now), so repeated sends against the same already-applied settings
  // don't keep re-triggering a resume. Null when there's nothing to
  // compare against (no sessionSettings — e.g. quickChatTenant.js, which
  // also passes canRestart:false, so the comparison below never fires
  // anyway).
  let launchedSettings = sessionSettings
    ? { model: picker.model, effort: picker.effort, permissionMode: picker.permissionMode }
    : null;

  // The only caller now is the automatic detect-on-send path (submit
  // handler below) — removed the manual
  // "Restart with new settings…"/"Apply & restart" button this used to
  // share with. Throws on failure; the caller decides what that means for
  // its own flow.
  //
  // This used to
  // set launchedSettings straight from `picker` right after the POST
  // resolved, trusting that whatever the picker showed was now running.
  // That's false whenever a field is cleared BACK to its blank/"CLI's own
  // default" choice — a first-class option in providerPicker.js, not an
  // edge case — because `picker.field || undefined` turns that blank into
  // an OMITTED key, and ApiRoutes.cpp's resume route (~line 3790) treats
  // an omitted key as "keep the session's existing value", not "clear
  // it" (there is no way to express "unset" over this API today). The
  // server silently kept the old value running while this function told
  // the UI the clear had succeeded — safety-relevant for permissionMode,
  // since the old value can be bypassPermissions. Fix: re-fetch the
  // session's own persisted row after the POST and trust THAT, not the
  // picker's pre-resume guess, for launchedSettings and the picker's own
  // displayed value. This makes both callers honest about what's
  // actually running even when a requested change silently didn't take
  // — and immune to any future contract mismatch here, not just this one
  // field-clearing case.
  async function doResume() {
    // Omitted fields (JSON.stringify drops undefined) keep the row's
    // existing values — the resume route's own default semantics.
    await api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/resume`, {
      model: picker.model || undefined,
      permissionMode: permissionLockReason ? undefined : (picker.permissionMode || undefined),
      effort: picker.effort || undefined,
    });
    const fresh = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}`);
    launchedSettings = {
      model: fresh.model || '',
      effort: fresh.effort || '',
      permissionMode: fresh.permissionMode || '',
    };
    picker = { ...picker, ...launchedSettings };
    pickerNode.querySelector('.picker-model').value = picker.model;
    pickerNode.setCodexModels?.(codexModelList); // the model may have changed: re-derive its advertised levels
    pickerNode.querySelector('.picker-effort').value = picker.effort;
    pickerNode.querySelector('.picker-permission').value = picker.permissionMode;
  }

  // No manual unlock step;
  // editability is a pure function of session turn state. `noRestartTitle`
  // covers the case this composer could never apply an edit at all (no
  // sessionSettings, or canRestart false — no externalSessionId yet, or a
  // non-admin viewer, since POST .../resume is admin-gated); `midTurnTitle`
  // covers a session that COULD accept an edit but not mid-turn.
  const noRestartTitle = 'Set at launch — a running session\'s settings can\'t change mid-session.';
  const midTurnTitle = 'The session is mid-turn — settings can\'t change until it\'s idle.';
  function setSettingsLocked(locked, title) {
    for (const control of pickerNode.querySelectorAll('select, input')) {
      // The harness select stays locked either way — a resume continues
      // the SAME conversation, and only the claude-code harness exists;
      // its placeholder option shows the harness name (see below).
      if (control.classList.contains('picker-harness')) continue;
      if (permissionLockReason && control.classList.contains('picker-permission')) {
        control.disabled = true;
        control.title = permissionLockReason;
        continue;
      }
      control.disabled = locked;
      control.title = locked ? title : '';
    }
  }
  // Called at mount and every time the caller's own turn-state signal
  // (getNeedsInput — the same one already used for Escape-interrupt and
  // the auto-resume-on-send check, never invented fresh for this) might
  // have changed: after a completed-turn boundary (see callers'
  // onTurnCount → composerApi.syncPickerLock()) and right after this
  // composer's own submit handler sends a message straight to an idle
  // session (making it mid-turn). getNeedsInput() true means idle.
  function syncPickerLock() {
    // This queue panel only ever re-fetched
    // .../queue in response to an action THIS composer instance itself
    // took (mount, its own Interrupt/Clear/remove clicks, its own submit
    // handler). A message queued by something else entirely — another
    // dashboard tab, orchestrator(send) from a lead session, and
    // especially the reason="message" wait-delivery path
    // (consumed as the wait tool's own result, never touching this
    // composer's submit handler at all) — left the "N queued" pill
    // showing a stale count with no local trigger to ever correct it.
    // syncPickerLock() already fires on every turn boundary the caller
    // detects (onTurnCount, every mounted composer's own transcript
    // pane) regardless of which of those paths caused it, so piggybacking
    // the refresh here catches all of them for free — no new callback,
    // no new caller wiring, unconditional (ahead of the canRestart
    // early-return below, which is about the PICKER, not the queue).
    refreshQueue();
    if (!canRestart) { setSettingsLocked(true, noRestartTitle); return; }
    const midTurn = !getNeedsInput();
    setSettingsLocked(midTurn, midTurn ? midTurnTitle : '');
  }

  if (sessionSettings) {
    syncPickerLock();
    // The harness select would otherwise show "Choose a
    // harness…" even though the session's harness IS known (the row's own
    // `harness` column, e.g. "claude-code"). The picker's options are
    // provider rows, and no provider id was recorded at launch — so the
    // honest display is the harness name itself on the (already locked)
    // placeholder option, not a fake provider selection.
    const harnessSelect = pickerNode.querySelector('.picker-harness');
    harnessSelect.disabled = true;
    harnessSelect.title = 'A resumed conversation keeps its harness.';
    if (sessionSettings.harness && harnessSelect.options.length) {
      harnessSelect.options[0].textContent = sessionSettings.harness;
    }
  }

  // --- image attachments (paste or browse) ---------------------------------

  const message = el('div', { class: 'composer-message' });
  // Paste/browse image pipeline (shared with the Ask AI idle composer).
  const imgs = createImageAttachments({ message });
  const { strip: attachmentsStrip, fileInput, attachBtn } = imgs;
  let imagesOk = imagesSupported !== false;
  const IMAGES_REFUSED = "This session's harness does not accept images: send the text only.";
  function applyImagesSupport() {
    attachBtn.hidden = !imagesOk;
    fileInput.disabled = !imagesOk;
  }
  applyImagesSupport();
  // Does a clipboard / drag payload carry an image file?
  function carriesImage(dt) {
    if (!dt) return false;
    const items = [...(dt.items ?? [])];
    if (items.length) return items.some((it) => it.kind === 'file' && String(it.type ?? '').startsWith('image/'));
    return [...(dt.files ?? [])].some((f) => String(f.type ?? '').startsWith('image/'));
  }
  function refuseImages() {
    replace(message, notice('warning', IMAGES_REFUSED));
    notify(IMAGES_REFUSED, { variant: 'warning', id: 'attach' }); // UX-NOTICES
  }

  // --- queued-message visibility/management ----------------

  const queueSlot = el('div', { class: 'composer-queue', hidden: true });
  async function refreshQueue() {
    let rows;
    try {
      const res = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/queue`);
      rows = res?.queue ?? [];
    } catch {
      return; // transient failure -- leave whatever was showing, same tolerance the rest of this app's polling already uses
    }
    if (!rows.length) { replace(queueSlot); queueSlot.hidden = true; return; }
    queueSlot.hidden = false;
    async function removeAt(index) {
      try {
        await api.del(`/api/agent-sessions/${encodeURIComponent(sessionId)}/queue/${index}`);
        notify('Removed from the queue.', { variant: 'info', id: 'queue' }); // UX-NOTICES
      } catch { /* stale index (already flushed/removed) is an honest no-op, not an error worth surfacing */ }
      refreshQueue();
    }
    const header = el('div', { class: 'composer-queue-header' },
      // honest copy (see this file's own
      // header comment above): queued until the turn ends is still the
      // truth for the default path, but "Interrupt & send" now really is
      // a same-process, ~1s delivery for claude-code, not an unverified
      // promise — say so instead of the bare count.
      el('span', {}, `${rows.length} queued — sends when the current turn ends, or now via Interrupt & send.`),
      canStop
        ? el('div', { class: 'composer-queue-actions' },
            el('button', {
              class: 'btn btn-small', type: 'button',
              title: 'Interrupts the current turn and delivers everything queued below — usually within a second.',
              onclick: async () => {
                try {
                  await api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/interrupt`);
                  notify('Interrupted — the queue is being delivered.', { variant: 'success', id: 'queue' }); // UX-NOTICES
                } catch (e) {
                  replace(message, notice('critical', friendlyMessage(e)));
                  notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
                }
                refreshQueue();
              },
            }, 'Interrupt & send'),
            el('button', {
              class: 'btn btn-small', type: 'button',
              onclick: async () => {
                // Removals shift every later index down — always taking
                // index 0 (rather than the original snapshot's indices)
                // is what keeps this correct as the list shrinks.
                for (let i = 0; i < rows.length; i++) {
                  try { await api.del(`/api/agent-sessions/${encodeURIComponent(sessionId)}/queue/0`); } catch { /* already gone */ }
                }
                notify('Queue cleared.', { variant: 'info', id: 'queue' }); // UX-NOTICES
                refreshQueue();
              },
            }, 'Clear queue'))
        : null);
    replace(queueSlot, header, el('ul', { class: 'composer-queue-list' },
      rows.map((row) => queueRow(row, () => removeAt(row.index), canStop))));
  }

  // --- context gauge -------------------------------------------------------

  const contextGauge = el('span', {
    class: 'composer-context-gauge muted',
    title: 'Reported by the harness once its first reply arrives.',
  }, 'Context: —');

  // usage — { tokens, contextWindow, breakdown: {input, cacheRead,
  // cacheCreation, output} }, the transcript pane's own parse of the
  // stream's per-message usage (tokens used +
  // percentage, breakdown on hover; cost explicitly deferred).
  function setContextUsage(usage) {
    if (!usage || !Number.isFinite(usage.tokens)) return;
    const cw = usage.contextWindow;
    contextGauge.textContent = Number.isFinite(cw) && cw > 0
      ? `Context: ${fmtCount(usage.tokens)} / ${fmtCount(cw)} (${Math.min(100, Math.round((usage.tokens / cw) * 100))}%)`
      : `Context: ${fmtCount(usage.tokens)}`;
    const b = usage.breakdown ?? {};
    contextGauge.title = [
      `Input: ${fmtCount(b.input ?? 0)}`,
      `Cache read: ${fmtCount(b.cacheRead ?? 0)}`,
      `Cache creation: ${fmtCount(b.cacheCreation ?? 0)}`,
      `Output: ${fmtCount(b.output ?? 0)}`,
      Number.isFinite(cw) && cw > 0 ? `Window: ${fmtCount(cw)}` : null,
    ].filter(Boolean).join('\n');
  }

  // --- input + send --------------------------------------------------------

  const textarea = el('textarea', {
    class: 'composer-input', rows: '3', placeholder: 'Message this session…', 'aria-label': 'Message',
  });

  // The live @-mention dropdown (mentionDropdown.js)
  // is wired into this real composer, so @memory/@work/@file work here,
  // not just @session. `workspace` is
  // whatever the caller's own current workspace is; @session simply finds
  // nothing when it's not passed. No detach() is called anywhere yet
  // (this composer has no unmount hook any caller uses today) — a real,
  // disclosed gap, not a leak nobody noticed: the returned handle's own
  // detach() is exposed below for a future caller that gains one.
  const mentionDropdown = attachMentionDropdown(textarea, { workspace });
  textarea.addEventListener('paste', (ev) => {
    if (imagesOk) { imgs.onPaste(ev); return; }
    if (carriesImage(ev.clipboardData)) { ev.preventDefault(); refuseImages(); }
  });
  // Dropping an image onto a harness without `images` is refused the same way. (With images supported the drop is left
  // to the browser, as before.)
  const onDropRefuse = (ev) => {
    if (imagesOk || !carriesImage(ev.dataTransfer)) return;
    ev.preventDefault();
    if (ev.type === 'drop') refuseImages();
  };
  textarea.addEventListener('dragover', onDropRefuse);
  textarea.addEventListener('drop', onDropRefuse);
  if (initialText) textarea.value = initialText;

  const sendBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Send');

  // --- command palette --------------------------------------
  //
  // Typing '/' shows available commands; Tab/arrows navigate,
  // Tab or Enter-on-highlighted fills in '/name ' rather than sending,
  // leaving room to keep typing an optional parameter. It fires on an actual
  // '/' prefix only: suggestions on a box the user hadn't typed into read as
  // a bug, not a feature. Ships with a couple of harness-native ones (proving
  // the mechanism only — whether Claude Code's -p stream-json mode
  // actually honors a literal "/compact" the same way its interactive
  // REPL does is unverified; this palette just inserts text through the
  // composer's ordinary send path, same as hand-typing it would) —
  // /terminal (the first Kaarne-native command) is its own sibling task.
  const COMMANDS = [
    { name: 'compact', description: 'Compact the conversation history to free up context.' },
    { name: 'clear', description: 'Clear the conversation and start with a fresh context.' },
    // Kaarne-native, never reaches the agent as text (the submit
    // handler below answers it). `/iterate force` is the same command.
    { name: 'rotate', description: 'Rotate this session into a fresh successor at its next safe point.' },
  ];

  let paletteItems = [];
  let paletteIndex = 0;
  const paletteList = el('ul', { class: 'composer-palette-list', role: 'listbox' });
  const paletteNode = el('div', { class: 'composer-palette', role: 'presentation' }, paletteList);
  paletteNode.hidden = true;

  function paletteOpen() { return !paletteNode.hidden; }

  function closePalette() {
    paletteNode.hidden = true;
    paletteItems = [];
  }

  function renderPaletteList() {
    replace(paletteList, paletteItems.map((cmd, i) => el('li', {
      class: 'composer-palette-item' + (i === paletteIndex ? ' active' : ''),
      role: 'option', 'aria-selected': i === paletteIndex ? 'true' : 'false',
      // mousedown (not click) fires BEFORE the textarea's blur, so
      // preventDefault here stops focus ever leaving the textarea —
      // without it blur would close the palette out from under the click.
      onmousedown: (ev) => { ev.preventDefault(); paletteIndex = i; selectPaletteItem(); },
    },
      el('span', { class: 'composer-palette-name mono' }, '/' + cmd.name),
      el('span', { class: 'composer-palette-desc' }, cmd.description))));
  }

  function openPaletteWith(items) {
    paletteItems = items;
    paletteIndex = 0;
    paletteNode.hidden = items.length === 0;
    renderPaletteList();
  }

  // Recomputed on every keystroke (the 'input' event -- typing a letter
  // needs to re-filter same as sending needs to re-render), and after
  // every programmatic textarea.value write elsewhere in this component
  // (history browsing, send-reset, Esc-clear) since none of those fire a
  // real 'input' event on their own.
  function updatePaletteFromInput() {
    const value = textarea.value;
    if (value[0] !== '/' || value.includes(' ')) { closePalette(); return; }
    const q = value.slice(1).toLowerCase();
    openPaletteWith(COMMANDS.filter((c) => c.name.toLowerCase().startsWith(q)));
  }

  function selectPaletteItem() {
    const cmd = paletteItems[paletteIndex];
    if (!cmd) return;
    textarea.value = `/${cmd.name} `;
    closePalette();
    textarea.focus();
    textarea.setSelectionRange(textarea.value.length, textarea.value.length);
  }

  textarea.addEventListener('input', updatePaletteFromInput);
  // Refocusing a box that already reads '/something' (blurred away mid-
  // command, e.g. to click elsewhere, then tabbed back) reopens the list
  // -- updatePaletteFromInput's own '/' gate means this is a no-op on an
  // empty or plain-text box, so it never surfaces suggestions unprompted.
  textarea.addEventListener('focus', updatePaletteFromInput);
  // A real click elsewhere closes it too -- palette-item mousedown above
  // already preventDefault()s to dodge this same blur when the click IS
  // on the palette itself.
  textarea.addEventListener('blur', closePalette);

  // --- sent-message history --------------------------------
  //
  // Up/Down cycles through this session's own previously sent
  // messages, ordinary shell/chat-input convention, only while the
  // textarea is empty so it never fights normal cursor movement inside a
  // draft. Kept as this component's own in-memory array (the simpler of
  // the two sources the task weighed) rather than reading back the
  // transcript pane's rendered user bubbles — no coupling to that
  // module's internals; the cost is that history resets on a fresh
  // mount, same as every other piece of this composer's own local state
  // (attachments, picker).
  const sentHistory = [];
  let sending = false; // a send (or its restart) is in flight: the host must not swap this composer out underneath it
  let historyIndex = -1; // -1 == not currently browsing history
  let historyDraft = ''; // textarea's own content at the moment browsing started

  // There are no manual "Restart with new
  // settings…"/"Apply & restart"/"Cancel" controls here:
  // editability is pure session-state
  // gating (syncPickerLock, above), no unlock step to build UI around.

  const form = el('form', { class: 'composer-form' },
    minimal ? null : el('div', { class: 'composer-toolbar' },
      pickerNode, contextGauge),
    queueSlot,
    textarea,
    paletteNode,
    attachmentsStrip,
    message,
    el('div', { class: 'composer-actions' }, fileInput, attachBtn, sendBtn));
  // A remount (e.g. a page/tab switch back to this session) can land on a
  // session that already had messages queued from before — check once up
  // front rather than only ever discovering the queue via a fresh send.
  refreshQueue();

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    // sendBtn.disabled already blocks a mouse click while a permission
    // decision is pending — this guards the Enter-key path too, since the
    // keydown handler below calls form.requestSubmit() directly rather
    // than going through the (disabled) button itself.
    if (permissionPending) return;
    const text = textarea.value.trim();
    if (!text && !imgs.count()) return;
    // A command for the daemon, not a message for the agent --
    // it must work on a session that is mid-turn or parked in a long wait.
    if (isRotateCommand(text) && !imgs.count()) {
      sendBtn.disabled = true;
      replace(message);
      const outcome = await requestRotation(sessionId);
      const kinds = { accepted: 'info', rotated: 'info', deferred: 'warning', error: 'critical' };
      replace(message, notice(kinds[outcome.kind], outcome.message));
      if (outcome.kind !== 'error') {
        sentHistory.push(text);
        historyIndex = -1;
        textarea.value = '';
        updatePaletteFromInput();
      }
      sendBtn.disabled = false;
      return;
    }
    let wasIdle = getNeedsInput();

    // The automatic half
    // of per-turn generation knobs. With no manual unlock step, the picker is simply editable
    // whenever the session is idle — reaching this branch means the user
    // edited a field during that idle window (picker now differs from
    // launchedSettings) and then just typed a message and hit Send,
    // rather than there being any separate "unlock" precondition to check.
    // Do the same resume the old "Apply & restart" button used to (shared
    // doResume above), all before the message itself goes out — one
    // continuous action from the user's side, not two.
    const needsResume = canRestart && launchedSettings && (
      (picker.model || '') !== (launchedSettings.model || '') ||
      (picker.effort || '') !== (launchedSettings.effort || '') ||
      (picker.permissionMode || '') !== (launchedSettings.permissionMode || '')
    );

    sending = true;
    sendBtn.disabled = true;
    replace(message);
    try {
      if (needsResume) {
        await doResume();
        // The process was just killed and respawned fresh — it is idle by
        // construction, regardless of whatever the pre-resume turn state
        // was (same "ready for your next message" state the interrupt-
        // respawn path already reports elsewhere in this file).
        wasIdle = true;
      }
      const body = { text };
      if (imgs.count()) body.images = imgs.images();
      await api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/messages`, body);
      if (text) sentHistory.push(text);
      historyIndex = -1;
      textarea.value = '';
      updatePaletteFromInput();
      imgs.clear();
      // No "Sent." notice — the message itself
      // appears in the transcript as a chat bubble (the /messages route
      // echoes it into the transcript stream, picked up by the pane's own
      // SSE tail within a poll tick). The only notice left is the one
      // carrying real information the bubble can't: a mid-turn send is
      // queued, not yet delivered to the agent.
      if (!wasIdle) {
        // refreshQueue()'s own panel
        // already shows "N queued" + this exact message as a row -- a
        // separate notice() here would say the same thing twice on screen at
        // once. The panel is the honest single source.
        replace(message);
        refreshQueue();
      } else {
        onSent?.();
        // The send just moved the session from idle to mid-turn (either
        // straight off wasIdle, or via the forced-idle-then-send resume
        // path above) — lock the picker immediately rather than waiting
        // for the next onTurnCount boundary from the caller.
        syncPickerLock();
      }
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      // The session ended under this composer: the typed text stays in the box while the host swaps in Resume.
      if (e?.status === 409 && e?.code === 'not_live') onNotLive?.(textarea.value);
    } finally {
      sending = false;
      sendBtn.disabled = false;
    }
  });
  // Enter sends, Shift+Enter is a newline — the ordinary chat-input
  // convention. Escape (admin-only per canStop above)
  // interrupts the running turn — "I often use when I type something
  // really badly", so it clears the draft too rather than just stopping
  // the agent and leaving the bad text sitting there. Up/Down
  // cycle sentHistory, but only take over from the textarea's
  // normal cursor-movement behavior while it's empty OR already mid-browse
  // (the user hasn't typed anything since the last history keypress —
  // checked by comparing the current value against what browsing itself
  // last set, so a manual edit silently drops back to normal arrow keys).
  // Command palette intercepts first, ahead of all of the
  // above: Escape there just dismisses the suggestion list (a second
  // Escape reaches the interrupt above); Tab/arrows/Enter-on-highlighted
  // navigate and select. paletteOpen() is only ever true once the user has
  // typed '/' (updatePaletteFromInput's own gate), so this never fires on
  // an untouched or plain-text box — an EMPTY box's arrows still mean
  // sent-history below, not palette navigation, which is what keeps this
  // from regressing the sent-history binding.
  textarea.addEventListener('keydown', (ev) => {
    if (paletteOpen()) {
      if (ev.key === 'Escape') { ev.preventDefault(); closePalette(); return; }
      if (ev.key === 'Tab') { ev.preventDefault(); selectPaletteItem(); return; }
      if (ev.key === 'ArrowDown') { ev.preventDefault(); paletteIndex = Math.min(paletteIndex + 1, paletteItems.length - 1); renderPaletteList(); return; }
      if (ev.key === 'ArrowUp') { ev.preventDefault(); paletteIndex = Math.max(paletteIndex - 1, 0); renderPaletteList(); return; }
      if (ev.key === 'Enter' && !ev.shiftKey) { ev.preventDefault(); selectPaletteItem(); return; }
    }
    if (ev.key === 'Enter' && !ev.shiftKey) {
      ev.preventDefault();
      form.requestSubmit();
      return;
    }
    if (ev.key === 'Escape') {
      // Every one of these no-op paths must not `return` completely
      // silently -- no notice, nothing -- or it reads as "Esc did nothing
      // at all" whether the cause was "you can't do this" or "there's
      // nothing to interrupt right now" or a genuine dead keypress. Esc
      // always leaves some visible trace of having been registered.
      if (!canStop) {
        ev.preventDefault();
        replace(message, notice('warning', 'Interrupting a session currently requires admin.'));
        return;
      }
      if (getNeedsInput()) {
        ev.preventDefault();
        replace(message, notice('info', 'Nothing to interrupt — the agent isn\'t generating right now.'));
        return;
      }
      ev.preventDefault();
      textarea.value = '';
      updatePaletteFromInput();
      historyIndex = -1;
      // Does not call .../stop, which
      // closes the process's stdin -- in practice that ENDS the session
      // (AgentProcess::interrupt()'s own comment) rather than pausing it,
      // so a follow-up send right after Esc failed with "process has
      // already exited." .../interrupt
      // (ApiRoutes.cpp) is the real SIGINT-equivalent: SIGINT ends the
      // process the same as /stop does (it does not merely pause the
      // current turn, as Claude Code's own docs suggest). The route does not try to
      // "make it not die" — it
      // auto-respawns, bound to the same provider when it does, so this
      // notice reflects what actually happened (`respawned`) instead of
      // the old blanket "Interrupted." overclaiming a clean in-place pause.
      // `mechanism:"control_request"` is a THIRD outcome alongside
      // respawned true/false: the process never died at all, so it's
      // equally ready for the next message as the respawned case, just
      // without paying a fresh spawn. Same honest wording either way;
      // only the bare "Interrupt sent." fallback (no respawn confirmed,
      // no control_request — the console-helper path for a non-claude-code
      // harness) stays a plain acknowledgement rather than a promise.
      api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/interrupt`)
        .then((result) => {
          const ready = result?.respawned || result?.mechanism === 'control_request';
          replace(message, dismissibleNotice('info', () => replace(message),
            ready ? 'Interrupted — ready for your next message.' : 'Interrupt sent.'));
          notify(ready ? 'Interrupted — ready for your next message.' : 'Interrupt sent.', { variant: 'info' }); // UX-NOTICES
        })
        .catch((e) => {
          replace(message, notice('critical', friendlyMessage(e)));
          notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
        });
      return;
    }
    if (ev.key !== 'ArrowUp' && ev.key !== 'ArrowDown') return;
    // Still "browsing" only if the box still holds exactly what the last
    // history keypress put there -- any manual edit since (including one
    // that happens to be empty again) silently falls back to treating this
    // as a normal, un-browsed textarea.
    if (historyIndex !== -1 && textarea.value !== sentHistory[sentHistory.length - 1 - historyIndex]) {
      historyIndex = -1;
    }
    const browsing = historyIndex !== -1;
    if (!browsing && textarea.value !== '') return; // let a draft keep normal cursor movement
    if (!sentHistory.length) return;
    if (ev.key === 'ArrowUp') {
      if (!browsing) { historyDraft = textarea.value; historyIndex = 0; }
      else if (historyIndex < sentHistory.length - 1) historyIndex += 1;
      else return; // already at the oldest message
    } else {
      if (!browsing) return; // nothing to move forward to
      if (historyIndex > 0) historyIndex -= 1;
      else {
        ev.preventDefault();
        historyIndex = -1;
        textarea.value = historyDraft;
        updatePaletteFromInput();
        return;
      }
    }
    ev.preventDefault();
    textarea.value = sentHistory[sentHistory.length - 1 - historyIndex];
    updatePaletteFromInput();
  });

  container.append(form);
  // syncPickerLock: the caller calls this (guarded, since
  // composerApi may not exist yet — same buffer-then-replay caution as
  // setContextUsage/setPermissionPending) whenever its own turn-state
  // signal flips idle again (mountTranscriptPane's onTurnCount), so the
  // picker re-enables promptly rather than staying locked until some
  // unrelated composer action happens to re-check it.
  return {
    element: form, setContextUsage, setPermissionPending, syncPickerLock, detachMentions: mentionDropdown.detach,
    getDraft: () => textarea.value,
    isSending: () => sending,
    setImagesSupported: (ok) => { imagesOk = ok !== false; applyImagesSupport(); },
  };
}
