// SPDX-License-Identifier: AGPL-3.0-or-later
// The index of every journal in the current workspace, under Knowledge
// alongside Sessions/Memories/Wiki, so users can discover them.
// Titles/entry counts only, via GET /api/journals
// (Storage::list_journals never returns entry body) — this
// list existing doesn't reopen the digest/recall/search exclusion, which
// is an agent-facing content path, unrelated to a human browsing titles
// here. Each row links to journalDetail.js's own read-only entry view.
//
// Workspace-scoped like the journal tool itself (no cross-workspace list) —
// same ctx.state.workspace convention journalDetail.js already uses.
//
// A panelPage (web/ui/page.js) with one panel, Journals — the list
// of journals, 'N journals' as its summary.

import { api } from '../api.js';
import { el, replace, fmtAgo } from '../dom.js';
import { panelPage } from '../ui/page.js';
import { dataTable } from '../ui/list.js';
import { errorNotice } from '../ui/states.js';
import { mountPage } from './workPagePanels.js';
import { pageScope, pickWorkspace } from './codeScope.js';

export async function render(container, ctx) {
  const header = {
    crumbs: [{ label: 'Knowledge', onClick: () => ctx.navigate('#/knowledge') }, { label: 'Journals' }],
    title: 'Journals',
    sub: 'Append-only friction/usability logs — read-only here; entries are written by an agent\'s journal(action="append") call, never this page.',
  };
  // The workspace is the scope's (a repo scope reads its workspace: a journal
  // belongs to a workspace, not a repo). Under All there is none: the page offers one button per workspace.
  const { workspace } = pageScope(ctx);

  // The single panel's body and summary: a workspace missing, a failed read, or the list.
  let rows = null;
  let problem = null;
  if (!workspace) {
    problem = await pickWorkspace(ctx, { text: 'Pick a workspace — a journal belongs to one workspace.' });
  } else {
    try {
      const data = await api.get(`/api/journals?workspace=${encodeURIComponent(workspace)}`);
      rows = data.journals;
    } catch (e) {
      problem = errorNotice(e);
    }
  }

  const href = (r) => `#/journals/${encodeURIComponent(r.journalId)}?workspace=${encodeURIComponent(workspace)}`;
  const columns = [
    {
      label: 'Journal',
      render: (r) => el('span', {},
        el('a', { href: href(r) }, r.title),
        ' ',
        // Opens a journal alongside whatever list/detail page you're
        // already on, rather than navigating away from this list to
        // read it.
        el('button', {
          class: 'btn btn-small', type: 'button', title: 'Open in a new tab',
          onclick: () => ctx.openTab(href(r), r.title),
        }, 'Open in tab')),
    },
    { label: 'Entries', render: (r) => String(r.entryCount) },
    { label: 'Last entry', render: (r) => (r.lastEntryAt ? el('span', { title: r.lastEntryAt }, fmtAgo(r.lastEntryAt)) : el('span', { class: 'muted' }, '—')) },
    { label: 'Created', render: (r) => el('span', { title: r.createdAt ?? '' }, fmtAgo(r.createdAt)) },
  ];

  const page = panelPage({
    ctx, key: 'journals', header,
    panels: [{
      id: 'journals', title: 'Journals', noHide: true,
      mount(body) {
        // The table (or its empty line) sits in the panel's one leaf card
        replace(body, problem ?? el('div', { class: 'surf journals-card' }, dataTable({
          columns, rows, emptyText: 'No journals yet — an agent creates one via journal(action="create").',
        })));
        return undefined;
      },
    }],
    v2: true, // The content card system
  });
  if (rows) page.setSummary('journals', `${rows.length} journal${rows.length === 1 ? '' : 's'}`);
  return mountPage(container, page);
}
