// SPDX-License-Identifier: AGPL-3.0-or-later
// The admin / maintainer surface for
// channels, in Settings -> Members, workspaces & devices. WEB ONLY: it offers exactly what the
// merged C3 routes (ApiRoutes.cpp /api/channels*) and C13's participants route allow, nothing more.
//
// What the server allows, and so what is offered here:
//   - GET /api/channels?archived=1 (an admin: every workspace; archived rows included)  -> the list
//   - PATCH /api/channels/:ch {topic}        the creator / a Maintainer / an admin       -> "Edit topic"
//     (the channel NAME has no rename route: the server only changes the topic)
//   - PATCH /api/channels/:ch {archived:true} same gate; irreversible (400 on false)     -> "Archive"
//   - DELETE /api/channels/:ch/members?user=<slug>  a Maintainer / an admin              -> "Remove a member"
//   - DELETE /api/channels/:ch/members?session=<id> same gate -> "Remove a member", Agent session
//     (no route lists a channel's members, so the picker offers the active people, or the workspace's
//     agent sessions, and the answer says whether they were a member at all: a session that is not
//     a member is a 404 the dialog shows)
//   - DELETE /api/channels/:ch  ADMIN only, hard delete -> "Delete"
//     A dry run (no confirm) returns the counts; the confirm dialog shows them and the note that the
//     files' bytes stay in blob storage (no cleanup exists), then DELETE ...?confirm=1.
//   - GET /api/inbox/:thread/participants (C13) read-only                                -> "Thread participants"
//
// NOT offered, because no route exists: un-archive (the server refuses it by design), renaming a
// channel's name, removing a thread participant (no ruling).
//
// Retention (CH-Q7 A): keep forever; archive hides. One line, shown above the list.
//
// CSP: no inline style attributes -- only existing classes (card, chip-row, field-help, mono, badge, btn*).

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, fmtAgo } from '../../dom.js';
import { titledSection } from './subPanel.js'; // Header bar above, one titleless card below
import { field } from '../../ui/form.js';
import { dataTable } from '../../ui/list.js';
import { confirm, modal, toast } from '../../ui/dialog.js';
import { loading, errorNotice, emptyState } from '../../ui/states.js';
import { ADDED_BY_TEXT } from '../participantsStrip.js';

export const RETENTION_TEXT = 'Channels and their posts are kept forever. Archiving a channel hides it from Threads; it deletes nothing, and an archived channel cannot be un-archived. Only an admin can delete a channel for good.';

// The four ways a person becomes a thread participant (C13's addedBy), one short label each.
export const ADDED_BY_LABEL = { origin: 'Origin', reply: 'Reply', mention: 'Mention', backfill: 'Backfill' };

export const addedByLabel = (value) => ADDED_BY_LABEL[value] ?? String(value ?? '—');

// What this surface offers on one channel row. The page is admin-only and an admin passes every
// server gate; an archived channel can no longer be changed (it cannot be un-archived and joining
// it is refused), so it offers only the hard delete -- which the server also allows on an archived
// channel, and only to an admin (`isAdmin` false offers no delete).
export function channelActions(channel, isAdmin = true) {
  const open = !channel?.archivedAt;
  return { editTopic: open, archive: open, removeMember: open, delete: Boolean(isAdmin) };
}

// The confirm text of the hard delete, from the dry-run counts (DELETE /api/channels/:ch without confirm).
const plural = (n, one, many) => `${n} ${n === 1 ? one : many}`;
export function deleteSummary(counts) {
  const posts = plural(counts?.postCount ?? 0, 'post', 'posts');
  const members = plural(counts?.memberCount ?? 0, 'member', 'members');
  const files = plural(counts?.attachmentCount ?? 0, 'attachment', 'attachments');
  return `This permanently deletes the channel with its ${posts}, ${members} and ${files}. It cannot be undone.`;
}
export function orphanNote(counts) {
  const n = counts?.orphanedBlobs ?? 0;
  return n > 0
    ? `${plural(n, 'attached file', 'attached files')} will stay in blob storage: there is no cleanup yet, so the bytes remain on the server unreferenced.`
    : '';
}

// "origin: Took part from the start" -- the label plus the hover sentence C14 already wrote.
export const addedByTitle = (value) => ADDED_BY_TEXT[value] ?? '';

// Rows of the participant table: who, how added (label), by whom (a mention names the adder), when.
export function participantRows(participants) {
  const list = Array.isArray(participants) ? participants : [];
  return list.map((p) => ({
    slug: p.slug,
    how: addedByLabel(p.addedBy),
    title: addedByTitle(p.addedBy),
    by: p.addedByPrincipalId != null ? (list.find((q) => q.principalId === p.addedByPrincipalId)?.slug ?? null) : null,
    addedAt: p.addedAt ?? null,
  }));
}

export const threadLabel = (t) => t?.origin?.title || t?.senderTitle || t?.threadId || '';

function memberName(p) {
  return p.label && p.label !== p.slug ? `${p.label} (${p.slug})` : p.slug;
}

// renderChannelAdmin(container, ctx) -- admin only; renders nothing for anyone else.
export async function renderChannelAdmin(container, ctx) {
  const me = ctx?.state?.me;
  if (!me?.isAdmin) { replace(container); return null; }

  replace(container, loading());
  let channels;
  let threads;
  let principals;
  try {
    [channels, threads, principals] = await Promise.all([
      api.get('/api/channels?archived=1', { fresh: true }).then((r) => r?.channels ?? []),
      // Older servers / a thread feed that fails must not take the channel list down with it.
      api.get(`/api/inbox?user=${encodeURIComponent(me.slug)}`, { fresh: true }).then((r) => r?.threads ?? []).catch(() => []),
      api.get('/api/principals').catch(() => []),
    ]);
  } catch (e) {
    replace(container, errorNotice(e));
    return null;
  }
  const people = principals.filter((p) => !p.revokedAt);
  const message = el('div', {});
  const listHost = el('div', { class: 'channel-admin-list' });

  // ---- Actions ---------------------------------------------------------------

  function replaceRow(updated) {
    const i = channels.findIndex((c) => c.channelId === updated.channelId);
    if (i !== -1) channels[i] = { ...channels[i], ...updated };
    drawList();
  }

  function editTopic(channel) {
    const input = el('input', { type: 'text', class: 'channel-admin-topic', value: channel.topic ?? '', 'aria-label': `Topic of #${channel.name}`, autocomplete: 'off' });
    const err = el('p', { class: 'field-error channel-admin-error' });
    const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save topic');
    const body = el('form', { class: 'channel-admin-form' },
      field('Topic', input, { help: 'Empty clears it. The channel name itself cannot be renamed.' }),
      err,
      el('div', { class: 'composer-actions' }, save));
    let close = () => {};
    body.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      replace(err);
      save.disabled = true;
      try {
        const res = await api.patch(`/api/channels/${encodeURIComponent(channel.channelId)}`, { topic: input.value.trim() });
        close();
        replaceRow(res?.channel ?? { channelId: channel.channelId, topic: input.value.trim() || null });
        toast(`Topic of #${channel.name} saved.`, { kind: 'good' });
      } catch (e) {
        replace(err, friendlyMessage(e));
        save.disabled = false;
      }
    });
    close = modal(`Edit topic — #${channel.name}`, body);
  }

  async function archive(channel) {
    const ok = await confirm({
      title: `Archive #${channel.name}?`,
      body: 'It disappears from Threads for everyone. Nothing is deleted, and an archived channel cannot be un-archived.',
      confirmLabel: 'Archive', danger: true,
    });
    if (!ok) return;
    try {
      const res = await api.patch(`/api/channels/${encodeURIComponent(channel.channelId)}`, { archived: true });
      replaceRow(res?.channel ?? { channelId: channel.channelId, archivedAt: new Date().toISOString() });
      replace(message);
      toast(`#${channel.name} archived.`, { kind: 'good' });
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    }
  }

  const PERSON_HELP = 'Takes the person out of the channel (their unread and mention counts go). They can join again themselves.';
  const SESSION_HELP = 'Takes the agent session (its whole rotation lineage) out of the channel. A session that is not a member is refused.';
  const sessionLabel = (r) => `${r.title || r.sessionId}${r.status ? ` · ${r.status}` : ''}`;

  function removeMember(channel) {
    const kind = el('select', { class: 'channel-admin-member-kind', 'aria-label': 'Kind of member' },
      el('option', { value: 'user' }, 'Person'),
      el('option', { value: 'session' }, 'Agent session'));
    const select = el('select', { class: 'channel-admin-member', 'aria-label': 'Member to remove' },
      people.map((p) => el('option', { value: p.slug }, memberName(p))));
    const help = el('p', { class: 'field-help channel-admin-member-help' }, PERSON_HELP);
    const err = el('p', { class: 'field-error channel-admin-error' });
    const go = el('button', { class: 'btn btn-danger', type: 'submit', disabled: !people.length }, 'Remove from channel');
    const body = el('form', { class: 'channel-admin-form' },
      field('Kind', kind),
      field('Member', select),
      help,
      err,
      el('div', { class: 'composer-actions' }, go));
    let sessions = null; // the workspace's agent sessions, fetched the first time "Agent session" is chosen
    let close = () => {};
    function fillSelect(rows, valueOf, labelOf) {
      replace(select, rows.map((r) => el('option', { value: valueOf(r) }, labelOf(r))));
      select.value = rows.length ? valueOf(rows[0]) : '';
      go.disabled = !rows.length;
    }
    kind.addEventListener('change', async () => {
      replace(err);
      if (kind.value === 'user') {
        replace(help, PERSON_HELP);
        fillSelect(people, (p) => p.slug, memberName);
        return;
      }
      replace(help, SESSION_HELP);
      go.disabled = true;
      if (!sessions) {
        try {
          sessions = await api.get(`/api/agent-sessions?workspace=${encodeURIComponent(channel.workspaceSlug)}&includeQuick=1`, { fresh: true });
        } catch (e) {
          replace(err, friendlyMessage(e));
          return;
        }
      }
      if (kind.value !== 'session') return; // the choice moved on while the list loaded
      fillSelect(sessions, (r) => r.sessionId, sessionLabel);
    });
    body.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      const which = kind.value === 'session' ? 'session' : 'user';
      const value = select.value;
      if (!value) return;
      replace(err);
      go.disabled = true;
      try {
        const res = await api.del(`/api/channels/${encodeURIComponent(channel.channelId)}/members?${which}=${encodeURIComponent(value)}`);
        close();
        const found = which === 'session' ? sessions?.find((r) => r.sessionId === value) : null;
        const name = found ? sessionLabel(found) : value;
        toast(res?.left ? `${name} removed from #${channel.name}.` : `${name} was not a member of #${channel.name}.`, { kind: res?.left ? 'good' : 'info' });
      } catch (e) {
        replace(err, friendlyMessage(e));
        go.disabled = false;
      }
    });
    close = modal(`Remove a member — #${channel.name}`, body);
  }

  // Hard delete (admin only): the dry run first, so the confirm shows what goes.
  async function deleteChannel(channel) {
    const url = `/api/channels/${encodeURIComponent(channel.channelId)}`;
    let counts;
    try {
      counts = await api.del(url);
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      return;
    }
    const note = orphanNote(counts);
    const ok = await confirm({
      title: `Delete #${channel.name}?`,
      body: el('div', {},
        el('p', {}, deleteSummary(counts)),
        note ? el('p', { class: 'field-help channel-admin-orphans' }, note) : null),
      confirmLabel: 'Delete channel', danger: true,
    });
    if (!ok) return;
    try {
      await api.del(`${url}?confirm=1`);
      const i = channels.findIndex((c) => c.channelId === channel.channelId);
      if (i !== -1) channels.splice(i, 1);
      drawList();
      replace(message);
      toast(`#${channel.name} deleted.`, { kind: 'good' });
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    }
  }

  // ---- The channel list --------------------------------------------------------

  function actionsCell(channel) {
    const offered = channelActions(channel, me.isAdmin);
    const del = offered.delete
      ? el('button', { class: 'btn btn-small btn-danger', type: 'button', 'aria-label': `Delete #${channel.name}`, onclick: () => deleteChannel(channel) }, 'Delete')
      : null;
    if (channel.archivedAt) return el('span', { class: 'actions' }, el('span', { class: 'muted' }, 'Archived — read only'), del);
    if (!offered.editTopic) return del ?? '—';
    return el('span', { class: 'actions' },
      el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Edit topic of #${channel.name}`, onclick: () => editTopic(channel) }, 'Edit topic'),
      el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Remove a member of #${channel.name}`, onclick: () => removeMember(channel) }, 'Remove member'),
      el('button', { class: 'btn btn-small btn-danger', type: 'button', 'aria-label': `Archive #${channel.name}`, onclick: () => archive(channel) }, 'Archive'),
      del);
  }

  function drawList() {
    replace(listHost, dataTable({
      rows: channels,
      emptyText: 'No channels yet — create one from Threads.',
      columns: [
        { label: 'Channel', render: (c) => el('span', { class: 'mono' }, `#${c.name}`) },
        { label: 'Workspace', render: (c) => c.workspaceSlug },
        { label: 'Topic', render: (c) => c.topic || el('span', { class: 'muted' }, '—') },
        { label: 'Created by', render: (c) => c.createdBy ?? '—' },
        { label: 'State', render: (c) => (c.archivedAt ? badge('neutral', 'Archived') : badge('good', 'Active')) },
        { label: '', render: actionsCell },
      ],
    }));
  }
  drawList();

  // ---- Thread participants (read-only) -------------------------------------------

  const threadSelect = el('select', { class: 'channel-admin-thread', 'aria-label': 'Thread' },
    el('option', { value: '' }, threads.length ? 'Pick a thread…' : 'No threads'),
    threads.map((t) => el('option', { value: t.threadId }, `${t.workspaceSlug ? `${t.workspaceSlug} · ` : ''}${threadLabel(t)}`)));
  threadSelect.disabled = !threads.length;
  const participantsHost = el('div', { class: 'channel-admin-participants' });

  function drawParticipants(list) {
    const rows = participantRows(list);
    replace(participantsHost, dataTable({
      rows,
      emptyText: 'Nobody is recorded on this thread yet.',
      columns: [
        { label: 'Who sees it', render: (r) => el('span', { class: 'mono' }, r.slug) },
        { label: 'Added how', render: (r) => el('span', { class: 'channel-admin-added-by', title: r.title }, r.how) },
        { label: 'Added by', render: (r) => (r.by ? `@${r.by}` : '—') },
        { label: 'When', render: (r) => (r.addedAt ? fmtAgo(r.addedAt) : '—') },
      ],
    }));
  }

  threadSelect.addEventListener('change', async () => {
    const id = threadSelect.value;
    if (!id) { replace(participantsHost); return; }
    replace(participantsHost, loading());
    try {
      const res = await api.get(`/api/inbox/${encodeURIComponent(id)}/participants`, { fresh: true });
      drawParticipants(res?.participants);
    } catch (e) {
      replace(participantsHost, errorNotice(e));
    }
  });

  replace(container,
    titledSection({
      key: 'channel-admin-channels', title: 'Channels',
      body: el('div', {},
        el('p', { class: 'field-help channel-admin-retention' }, RETENTION_TEXT),
        listHost, message),
    }),
    titledSection({
      key: 'channel-admin-participants', title: 'Thread participants',
      body: el('div', {},
        el('p', { class: 'field-help' }, 'Who sees a thread and how each person was added: Origin, Reply, Mention or Backfill. Read-only.'),
        field('Thread', threadSelect),
        participantsHost,
        threads.length ? null : emptyState({ text: 'There are no threads to look at.' })),
    }));
  return { channels };
}
