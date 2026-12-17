// SPDX-License-Identifier: AGPL-3.0-or-later
// The session page: "an ordinary detail view, not wiki
// content" (second-pass ruling). The map's provenance chips route here
// (a task's `worked_in` backlink resolves to this page); this page itself
// upgrades sessions.js's titles-only list with what a session actually did.
//
// A session record IS a memory row of kind="session" — touch_session
// (ToolsMemory.cpp) deliberately makes the session_id double as the
// memory_id, so the id in the URL, the id sessions.js already links with,
// and the id every `worked_in` work_link names are all the same string —
// no correlation hack needed.
//
// What's real vs. honestly scoped out (Headline 1: absence is information,
// not a gap to paper over): tasks worked_in it and the commits linked to
// those tasks both come from existing work_link edges. "Memories created
// during this session" is NOT queryable — no edge records a memory's
// originating session — so this page says that plainly rather than
// guessing from a time window.

import { api, friendlyMessage } from '../api.js';
import { el, replace, breadcrumb, notice, fmtDateTime } from '../dom.js';
import { pageHeader, panelPage } from '../ui/page.js';
import { mountPage } from './workPagePanels.js';
import { taskStatusBadge, linkChip } from './workShared.js';

export async function render(container, ctx) {
  const sessionId = ctx.params[0];

  replace(ctx.crumbSlot, breadcrumb([
    { label: 'Knowledge' },
    { label: 'Sittings', onClick: () => ctx.navigate('#/sessions') }, // The list page is Sittings
    { label: sessionId },
  ]));

  let sessions, backlinks, tasks;
  try {
    [sessions, backlinks, tasks] = await Promise.all([
      api.get('/api/memories?kind=session'),
      api.get(`/api/wiki/backlinks?target_kind=session&target_id=${encodeURIComponent(sessionId)}`),
      api.get('/api/work/tasks'),
    ]);
  } catch (e) {
    replace(container, pageHeader(ctx, { title: 'Session' }), notice('critical', friendlyMessage(e)));
    return;
  }

  const session = sessions.find((r) => r.id === sessionId);
  if (!session) {
    replace(container, pageHeader(ctx, { title: 'Session' }), notice('critical', `No session record for ${sessionId}.`));
    return;
  }

  const workedInTasks = backlinks.filter((r) => r.owner_kind === 'task' && r.relation === 'worked_in');
  const byId = new Map(tasks.map((t) => [t.task_id, t]));
  const commitChips = [];
  for (const wt of workedInTasks) {
    const full = byId.get(wt.owner_id);
    for (const l of full?.links ?? []) {
      if (l.target_kind === 'commit') commitChips.push(linkChip(l));
    }
  }

  // UX-UPLIFT-V2 S5: a panelPage on the content card system — one L1 section per fact group, each holding ONE leaf
  // card of rows (the key/value list, the task rows, the commit chips, the honest absence). The ids are the page's own.
  const factsCard = el('div', { class: 'card' },
    el('dl', { class: 'kv' },
      el('dt', {}, 'Workspace'),
      el('dd', {}, session.workspace ? el('span', { class: 'mono' }, session.workspace) : el('span', { class: 'muted' }, '—')),
      el('dt', {}, 'Author'),
      el('dd', {}, el('span', { class: 'mono' }, session.author ?? '—')),
      el('dt', {}, 'Started'),
      el('dd', { title: session.createdAt ?? '' }, fmtDateTime(session.createdAt))));
  const tasksCard = el('div', { class: 'card' },
    workedInTasks.length
      ? el('ul', { class: 'task-list' }, workedInTasks.map((wt) => el('li', { class: 'task-row' },
          el('div', { class: 'task-row-head' },
            el('span', { class: 'task-title' },
              wt.owner_plan_id
                ? el('a', { href: `#/work/plans/${encodeURIComponent(wt.owner_plan_id)}` }, wt.owner_title)
                : wt.owner_title),
            taskStatusBadge(wt.owner_status)))))
      : el('p', { class: 'muted' }, 'No tasks are linked to this session yet.'));
  const commitsCard = el('div', { class: 'card' },
    commitChips.length
      ? el('div', { class: 'chip-row' }, commitChips)
      : el('p', { class: 'muted' }, "No commits linked to this session's tasks."));
  const memoriesCard = el('div', { class: 'card' },
    el('p', { class: 'muted' },
      'Not derivable yet — no edge records which memories a session produced. Honestly absent rather than guessed from a time window.'));

  const page = panelPage({
    ctx, key: 'session-detail', v2: true,
    header: { title: session.title, sub: session.body || 'No cwd recorded for this session.' },
    panels: [
      { id: 'facts', title: 'Session', noHide: true, mount(body) { replace(body, factsCard); return undefined; } },
      { id: 'tasks', title: 'Tasks worked in this session', noHide: true, mount(body) { replace(body, tasksCard); return undefined; } },
      { id: 'commits', title: 'Commits', noHide: true, mount(body) { replace(body, commitsCard); return undefined; } },
      { id: 'memories', title: 'Memories created here', noHide: true, mount(body) { replace(body, memoriesCard); return undefined; } },
    ],
  });
  page.element.classList.add('session-detail-page');
  page.setSummary('tasks', String(workedInTasks.length));
  page.setSummary('commits', String(commitChips.length));
  return mountPage(container, page);
}
