// SPDX-License-Identifier: AGPL-3.0-or-later
// Session resume plan — the "this session has nothing
// live behind it, but IS resumable" affordance, shared by the session
// detail page and its standalone pop-out twin (same reuse discipline as
// orchestratorTranscript.js/orchestratorComposer.js — this file knows
// nothing about either host's own DOM, it just needs a container and a
// sessionId). Mounted IN PLACE OF the composer, never alongside it: a
// composer with no live process behind it can only ever 404 or hang, so
// showing both would be actively misleading about which one actually
// works right now.
//
// Two distinct reasons this can be true, both worth telling the user
// apart (ApiRoutes.cpp's own agent_session_row_json comment): `resumable`
// (from GET /api/agent-sessions) means a kaarned restart orphaned a row
// that genuinely WAS running — the conversation didn't end, Kaarne just
// lost track of the process. A plain closed session (exited/killed) with
// a captured externalSessionId is the ordinary case — it really did end,
// but Claude's own conversation state survives on disk and can be picked
// back up.
//
// The `.card.resume-panel`
// below already composes correctly: a plain message + one action + an
// error slot, no header/chips/actions layout the kit's card() would
// change meaningfully. Left as its own bespoke `.card` on purpose, per
// the audit's own finding — this is the REFERENCE pattern for "simple
// enough to stay hand-rolled," not an oversight, and is called out as
// such in the #/kit gallery (kit.js's cardsSection).

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES

// row — the session's own list-route row (status/resumable/externalSessionId).
// onResumed() — fires after a successful POST .../resume; the caller
// decides what "resumed" means (this module has no opinion — reloading
// the whole view is the simplest correct thing, since a freshly resumed
// session needs its composer/transcript pane mounted fresh anyway).
// Resume-or-rotate: POST .../resume
// answers `{rotated: true, successorSessionId, contextTokens,
// thresholdTokens}` instead of resuming when the stopped session's context is
// over its profile's threshold (a resume would replay the whole fat context).
// The old transcript stays where it is; this is the sentence the panel shows,
// DOM-free so web/orchestratorResume.test.mjs can pin it.
export function rotationMessage(out) {
  const fmt = (n) => (Number.isFinite(n) ? n.toLocaleString('en-US') : '?');
  return `This session's context was ${fmt(out?.contextTokens)} tokens, over its profile's ${fmt(out?.thresholdTokens)}-token ` +
    'threshold, so instead of replaying all of it kaarne started a fresh successor from its last report, the board and the ' +
    'same standing rules. This transcript stays here.';
}

// draft: the unsent text of a composer that was swapped out for this panel; the panel says it is
// kept (the host hands it to the composer it mounts after the resume).
export function mountResumeAffordance(container, { sessionId, row, onResumed, draft = '' }) {
  const wasOrphaned = row.status === 'running' && row.resumable;
  const message = el('div', {});
  const resumeBtn = el('button', { class: 'btn btn-primary', type: 'button' }, 'Resume session');

  resumeBtn.addEventListener('click', async () => {
    resumeBtn.disabled = true;
    replace(message);
    try {
      const out = await api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/resume`, {});
      if (out?.rotated && typeof out.successorSessionId === 'string') {
        resumeBtn.remove();
        notify('A fresh successor session was started.', { variant: 'info' }); // UX-NOTICES
        replace(message, notice('info', rotationMessage(out)),
          el('p', {}, el('a', { class: 'btn btn-primary', href: `#/orchestrator/${encodeURIComponent(out.successorSessionId)}` },
            'Open the successor')));
        return;
      }
      notify('Session resumed.', { variant: 'success' }); // UX-NOTICES
      onResumed?.();
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      resumeBtn.disabled = false;
    }
  });

  // An inset row in the composer strip, not
  // a card inside the composer's card (the card system paints .inset: --well, no
  // border; a notice inside it is a glyph line).
  const panel = el('div', { class: 'resume-panel inset' },
    el('p', {}, row.status === 'sleeping'
      ? 'This session is asleep: its events are waiting. Wake it and the scheduler resumes it with them, or resume it yourself now.'
      : wasOrphaned
      ? 'This session was still running, but the server restarted and lost track of its process. Claude\'s own conversation survived — resume to pick it back up.'
      : 'This session has ended, but Claude\'s own conversation survived — resume to continue it.'),
    draft ? el('p', { class: 'resume-draft' }, 'Your unsent message is kept and will be back in the box once the session is resumed.') : null,
    resumeBtn,
    message);
  container.append(panel);
}

// Whether resume is even possible for `row` at all — no live process
// (status isn't 'running', or it is but the registry lost it per
// `resumable`) AND something to resume WITH (externalSessionId was
// captured before the process disappeared). A session that died before
// ever emitting Claude's own init event has nothing to resume — dead is
// just dead, no button to show for it.
export function canResume(row) {
  if (row.status === 'running') return Boolean(row.resumable);
  return Boolean(row.externalSessionId);
}
