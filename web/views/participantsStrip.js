// SPDX-License-Identifier: AGPL-3.0-or-later
// The thread view's participants strip: who
// takes part in an Inbox thread, one chip per person (slug), the hover title saying how each got
// there. ONE helper, mounted by views/inbox.js's mountThreadView (desktop page + rail) and by the
// phone's thread page (C9 wires that).
//
// Source: GET /api/inbox/:thread/participants (ApiRoutes.cpp, C13) —
//   { threadId, participants: [{ principalId, slug, addedBy, addedAt, addedByPrincipalId|null }] }
// in the order they were added; addedBy is origin | reply | mention | backfill.
//
// No timer of its own: the strip loads with the thread view and reloads when the thread does
// (refresh()) and after a reply (a reply may have @mentioned someone in).

import { api } from '../api.js';
import { el, replace, fmtAgo } from '../dom.js';

// How each addedBy value reads in the hover title ("how this person was added").
export const ADDED_BY_TEXT = {
  origin: 'Took part from the start',
  reply: 'Replied in this thread',
  mention: 'Brought in by an @mention',
  backfill: 'Added to the thread automatically',
};

export function emptyStripCopy(agentLabel) {
  return `Only you and ${agentLabel || 'the agent'} so far — @mention a teammate to bring them in.`;
}

// The hover title of one chip: the how, the adder (a mention names who mentioned) and when.
export function participantTitle(p, participants = []) {
  const how = ADDED_BY_TEXT[p.addedBy] ?? p.addedBy ?? 'Participant';
  const by = p.addedBy === 'mention' && p.addedByPrincipalId != null
    ? participants.find((q) => q.principalId === p.addedByPrincipalId)?.slug
    : null;
  const when = p.addedAt ? ` · ${fmtAgo(p.addedAt)}` : '';
  return `${how}${by ? ` (by @${by})` : ''}${when}`;
}

// The strip for a fixed participant list. Fewer than two people (just the viewer) shows the
// invitation copy instead of a lone chip.
export function participantsStripNode(participants, { agentLabel = null } = {}) {
  const rows = Array.isArray(participants) ? participants : [];
  if (rows.length <= 1) {
    return el('div', { class: 'inbox-participants inbox-participants-empty', 'aria-label': 'Participants' },
      el('span', { class: 'inbox-participants-hint' }, emptyStripCopy(agentLabel)));
  }
  return el('div', { class: 'inbox-participants', 'aria-label': 'Participants' },
    el('span', { class: 'inbox-participants-label' }, 'With'),
    rows.map((p) => el('span', { class: 'inbox-participant-chip', title: participantTitle(p, rows) }, p.slug)));
}

// Mounts the strip into `container`; resolves with { refresh(), setAgentLabel(text) }. A thread
// whose participants cannot be read (an older server, a 404) leaves the slot empty — the thread
// itself must never fail on this.
export async function mountParticipantsStrip(container, threadId, { agentLabel = null } = {}) {
  let label = agentLabel;
  let participants = null;
  const draw = () => {
    if (participants == null) { replace(container); return; }
    replace(container, participantsStripNode(participants, { agentLabel: label }));
  };
  async function refresh() {
    try {
      const res = await api.get(`/api/inbox/${encodeURIComponent(threadId)}/participants`, { fresh: true });
      participants = Array.isArray(res?.participants) ? res.participants : [];
      draw();
    } catch { /* keep what is drawn */ }
  }
  await refresh();
  return {
    refresh,
    setAgentLabel(text) { label = text; draw(); },
  };
}
