// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/staleCard.js — the "Going stale" card and its Settings -> Me field.
// Rows come from staleness.js's
// staleItems(); this file only draws them.
//
// NOT mounted anywhere yet: the instance Overview and the Work overview are its
// planned mounts. Today it is reachable
// from the #/kit gallery only. Dashboard only, for humans — never agents.
//
//   const card = staleCard({ data: {tasks, plans, questions}, onAsk, limit: 5 });
//   card.setData(nextData);   // one place polls the feeds, many consumers read
//
// `limit` (default none) bounds the list: the oldest `limit` un-snoozed rows show, and a "Show all N" button under
// them opens the rest in place ("Show fewer" closes it again). The chip and the button count un-snoozed items, so
// a snooze brings the next-oldest row up. The choice survives setData() and snoozes. The landing and the Work
// overview both use it - neither keeps a cap of its own.
//
// `bare: true` (the Overview's Going stale panel): no card() frame, no head, no count chip - the host holds
// the rows, the "Show all" toggle and the snooze note themselves, and the page puts them on its own leaf card. The default
// (a card with its head) is what the Work overview and #/kit draw; both are unchanged.
//
// `days` defaults to the per-person pref (Settings -> Me), `now` to the clock
// and `storage` to localStorage; all three are injectable for tests and the
// gallery. `onAsk(mention, errorSlot, {prompt})` opens the rail chat with the
// item @-mentioned and the triage question (staleness.js's stalePrompt) pre-
// filled — never sent, and the card itself issues no work update; left out, it lazily loads views/quickChat.js's askAI() (a
// dynamic import, so this kit file keeps no static dependency on a view).

import { el, replace, notice } from '../dom.js';
import { friendlyMessage } from '../api.js';
import { card } from './card.js';
import { chip, ageChip, askAIBadge } from './chips.js';
import { emptyState } from './states.js';
import {
  staleItems, stalePrompt, snoozeItem, isSnoozed, clearSnoozes, staleDaysPref, SNOOZE_DAYS,
} from './staleness.js';

async function defaultAsk(mention, errorSlot, opts) {
  try {
    const { askAI } = await import('../views/quickChat.js');
    await askAI(mention, errorSlot, opts);
  } catch (e) {
    if (errorSlot) replace(errorSlot, notice('critical', friendlyMessage(e)));
  }
}

function staleRow(item, days, { onAsk, onSnooze }) {
  return el('li', { class: 'stale-row' },
    el('div', { class: 'stale-main' },
      el('span', { class: 'stale-age' },
        ageChip(null, days, { ageDays: item.ageDays })),
      el('span', { class: 'stale-kind' }, chip(item.kind, { tone: 'neutral', dot: false })),
      el('a', { class: 'stale-title', href: item.href }, item.title)),
    el('div', { class: 'stale-meta' },
      el('span', { class: 'stale-ws muted small' }, item.workspace),
      el('span', { class: 'stale-ask' },
        askAIBadge((errorSlot) => onAsk({ workspace: item.workspace, kind: 'work', id: item.id, title: item.title }, errorSlot, { prompt: stalePrompt(item) }))),
      el('button', {
        class: 'btn btn-small stale-snooze', type: 'button', title: `Hide this for ${SNOOZE_DAYS} days (this browser only)`, onclick: onSnooze,
      }, `Snooze ${SNOOZE_DAYS}d`)));
}

export function staleCard({ data = {}, days = null, now = null, storage = null, onAsk = null, limit = null, bare = false } = {}) {
  const host = el('div', { class: 'stale-card' });
  let current = data;
  let showAll = false;
  const cap = Number.isInteger(limit) && limit > 0 ? limit : null;

  function draw() {
    const threshold = days ?? staleDaysPref.get();
    const at = now ?? Date.now();
    const store = storage ?? localStorage;
    const items = staleItems(current, { days: threshold, now: at });
    const visible = items.filter((it) => !isSnoozed(store, it, at));
    const snoozed = items.length - visible.length;
    const ask = onAsk ?? defaultAsk;
    const capped = cap != null && !showAll && visible.length > cap;
    const shown = capped ? visible.slice(0, cap) : visible;
    const body = visible.length
      ? el('ul', { class: 'stale-list' }, shown.map((it) => staleRow(it, threshold, {
        onAsk: ask,
        onSnooze: () => { snoozeItem(store, it, at); draw(); },
      })))
      : emptyState({ icon: 'check', text: `Nothing older than ${threshold} days — nice.` });
    const more = cap != null && visible.length > cap
      ? el('div', { class: 'stale-more' },
        el('button', {
          class: 'btn btn-small stale-more-btn', type: 'button', 'aria-expanded': String(!capped),
          onclick: () => { showAll = !showAll; draw(); },
        }, capped ? `Show all ${visible.length}` : 'Show fewer'))
      : null;
    const note = snoozed
      ? el('div', { class: 'stale-snoozed-note muted small' },
        `${snoozed} snoozed for ${SNOOZE_DAYS} days (this browser only) · `,
        el('button', { class: 'btn btn-small', type: 'button', onclick: () => { clearSnoozes(store); draw(); } }, 'Show again'))
      : null;
    const foot = more && note ? [more, note] : (more ?? note);
    if (bare) { replace(host, body, foot); return; }
    replace(host, card({
      icon: 'history',
      title: 'Going stale',
      chips: visible.length ? [chip(String(visible.length), { tone: 'neutral', dot: false, title: `Open items not touched for more than ${threshold} days` })] : [],
      body,
      foot,
    }));
  }

  host.setData = (next) => { current = next ?? {}; draw(); };
  draw();
  return host;
}

// The Settings -> Me control: how many days of silence make an item "stale".
// Per person, this browser (a localStorage preference, like the theme).
export function staleThresholdField() {
  const input = el('input', {
    type: 'number', min: '1', max: '365', step: '1', value: String(staleDaysPref.get()), 'aria-label': 'Days before an item counts as going stale',
  });
  input.addEventListener('change', () => {
    const n = parseInt(input.value, 10);
    staleDaysPref.set(Number.isFinite(n) ? n : null);
    input.value = String(staleDaysPref.get());
  });
  return el('div', { class: 'stale-threshold-field' }, input, el('span', { class: 'muted small' }, ' days'));
}
