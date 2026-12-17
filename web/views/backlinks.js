// SPDX-License-Identifier: AGPL-3.0-or-later
// The "Linked here" card, the cheap byproduct of the
// backlinks route (item 1) that lands on every existing detail view: plan
// detail, the file browse panel, and later the memory/session/goal pages as
// they land. One shared renderer so all of them draw the same chip, not N
// slightly-different copies.
//
// A forward chip (workShared.js's linkChip) answers "what does this point
// AT"; this answers "what points AT this" — the other half of the weave.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { headedPanel } from '../ui/page.js';

function backlinkHref(row) {
  if (row.owner_kind === 'plan') return `#/work/plans/${encodeURIComponent(row.owner_id)}`;
  if (row.owner_kind === 'task') {
    return row.owner_plan_id
      ? `#/work/plans/${encodeURIComponent(row.owner_plan_id)}`
      : '#/work/tasks';
  }
  // question — owned questions render on their plan's page; loose
  // questions have no page of their own yet but the Questions board lists
  // every one of them.
  return row.owner_plan_id
    ? `#/work/plans/${encodeURIComponent(row.owner_plan_id)}`
    : '#/work/questions';
}

function backlinkChip(row) {
  return el('a', { class: 'chip', href: backlinkHref(row), title: `${row.owner_kind} — ${row.owner_status}` },
    el('span', { class: 'chip-rel' }, row.relation),
    el('span', { class: 'chip-rel' }, row.owner_kind),
    row.owner_title);
}

// `targetKind`/`targetId` name the entity THIS page is about (e.g. the
// plan you're looking at, the file path you're browsing). Renders nothing
// while loading rather than a flashing "0 backlinks" — the common case at
// dogfood scale is a fast answer, and a skeleton for it would be noise.
//
// The title and its caption are the header above the box (ui/page.js headedPanel), the list is the box. `titled:
// false` is for a host that already has the header (a symbol's own, in the Wiki): the list alone, no title, no box.
export function backlinksCard(targetKind, targetId, { titled = true } = {}) {
  const body = el('div', { class: titled ? '' : 'backlinks-card' }, el('p', { class: 'muted' }, 'Loading…'));
  const panel = titled ? headedPanel({ title: 'Linked here', summary: 'what points at this', body, className: 'backlinks-card' }) : null;

  api.get(`/api/wiki/backlinks?target_kind=${encodeURIComponent(targetKind)}&target_id=${encodeURIComponent(targetId)}`)
    .then((rows) => {
      replace(body, rows.length
        ? el('div', { class: 'chip-row' }, rows.map(backlinkChip))
        : el('p', { class: 'muted' }, 'Nothing links here yet.'));
    })
    .catch((e) => replace(body, notice('critical', friendlyMessage(e))));

  return panel ? panel.element : body;
}
