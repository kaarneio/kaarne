// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/chips.js — chip(), ageChip(), askAIBadge(), questionChip(). style.css's
// .chip class already backs dom.js's priorityChip and workShared.js's own
// goal/stage chips; chip() here is that same shape opened up to any
// label+dot pairing, not just priority/goal/stage.
//
// Kit-only: imports dom.js and staleness.js (itself prefs.js
// only), nothing from a view.

import { el } from '../dom.js';
import { staleTone, staleDaysPref, ageDaysOf, isOpenItem } from './staleness.js';

// Same status tier badge()/priorityChip() already use — dot color is
// decoration on top of the label text, never the only signal.
const TONE_CLASS = { good: 'chip-p1', warning: 'chip-p2', critical: 'chip-p3', neutral: 'chip-p0', info: 'chip-p0 ui-chip-info', provider: 'chip-p0 ui-chip-provider' }; // provider = the violet (a sleeping session)

export function chip(label, { tone = 'neutral', title = null, dot = true } = {}) {
  return el('span', { class: `chip ${TONE_CLASS[tone] ?? 'chip-p0'}`, title },
    dot ? el('span', { class: 'chip-dot', 'aria-hidden': 'true' }) : null,
    label);
}

// ageChip(updated_at, thresholdDays, {now, kind, status, ageDays}) — the ONE age chip:
// the "Going stale" card's rows (staleCard.js)
// and the task / plan cards across the Work pages all build it here, so the
// two agree by construction. Tone escalates with staleness.js's staleTone():
// neutral below 2x the threshold, warning from 2x, critical from 4x.
//   thresholdDays — defaults to the per-person pref (Settings -> Me).
//   kind, status  — 'task' | 'plan' | 'question' and its status; a closed item
//                   (done / cancelled / superseded ...) keeps its text but is
//                   always neutral, so only OPEN work looks alarming. Without
//                   a kind the item counts as open (the stale card's rows).
//   ageDays       — a caller that already has the whole-day age (the stale
//                   card's rows) passes it instead of re-deriving it.
// Returns null when there is neither a readable stamp nor an ageDays. The
// title keeps the exact timestamp.
export function ageChip(updated_at, thresholdDays = null, { now = null, kind = null, status = null, ageDays = null } = {}) {
  const age = ageDays ?? ageDaysOf(updated_at, now);
  if (!Number.isFinite(age)) return null;
  const days = thresholdDays ?? staleDaysPref.get();
  const exact = updated_at ? ` (${updated_at})` : '';
  return chip(age < 1 ? 'today' : `${age}d`, {
    tone: !kind || isOpenItem(kind, status) ? staleTone(age, days) : 'neutral',
    title: `Last updated ${age < 1 ? 'today' : `${age} day${age === 1 ? '' : 's'} ago`}${exact}`,
  });
}

// askAIBadge(onAsk, {title, disabledReason}) — the button+adjacent-error-
// slot shape search.js's fileAskAIButton() and its memory-row Ask AI button
// each hand-roll separately (quickChat.js's askAI() call itself stays the
// caller's job — it needs a workspace/kind/id/title this component has no
// generic way to know).
export function askAIBadge(onAsk, { title = 'Open a chat pre-filled with this item', disabledReason = null } = {}) {
  const errorSlot = el('div', {});
  const btn = el('button', {
    class: 'btn btn-small', type: 'button',
    title: disabledReason ?? title,
    disabled: Boolean(disabledReason),
  }, 'Ask AI');
  if (!disabledReason) {
    btn.addEventListener('click', () => {
      btn.disabled = true;
      btn.textContent = 'Opening…';
      onAsk(errorSlot);
    });
  }
  return el('span', { class: 'chip-row' }, btn, errorSlot);
}

// questionChip(count, {title}) — the sidebar's open-question pill
// (app.js's sidebar-qbadge), reused verbatim by workPlans.js's plan cards
// today; this is that same look available to any other open-question count.
export function questionChip(count, { title = null } = {}) {
  if (!count) return null;
  return el('span', {
    class: 'sidebar-qbadge',
    title: title ?? `${count} open question${count === 1 ? '' : 's'}`,
  }, String(count));
}
