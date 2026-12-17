// SPDX-License-Identifier: AGPL-3.0-or-later
// One journal's entries. Reached
// from the Knowledge sidebar's Journal entry (journals.js's own list
// page) or a direct URL (#/journals/<id>?workspace=<slug>). Still keeps
// the backend's own discipline (ToolsJournal.cpp/JournalStore.hpp): a
// journal is never surfaced by digest/recall/search — that's an AGENT-
// facing exclusion, unrelated to whether a HUMAN can browse it here.
//
// Read-only: GET /api/journals/:id lists one journal's entries,
// chronological (oldest first, same as the `journal` tool's own
// action="read"), paginated exactly the way that action paginates
// (page/pageSize -> {entries, page, pageSize, total}). There is no
// compose/append UI here — append is an agent/tool action by design
// (JournalStore.hpp: "append is the only write past a journal's own
// creation"), not a human dashboard workflow, so this view doesn't grow
// a write form.
//
// A panelPage (web/ui/page.js) with one panel, Entries — the
// entries and their pager (web/ui/list.js); hashQuery from web/ui/util.js.

import { api } from '../api.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js';
import { el, replace, fmtDateTime } from '../dom.js';
import { panelPage } from '../ui/page.js';
import { pager } from '../ui/list.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { hashQuery } from '../ui/util.js';
import { mountPage } from './workPagePanels.js';
import { pageScope } from './codeScope.js';

function entryRow(entry) {
  return el('li', { class: 'task-row' },
    el('div', { class: 'muted small', title: entry.createdAt ?? '' }, fmtDateTime(entry.createdAt)),
    el('div', { class: 'journal-entry-body' }, linkifyText(entry.body, { fileLink: viewerFileLink })));
}

export async function render(container, ctx) {
  const journalId = ctx.params[0];
  const q = hashQuery();
  const workspace = q.get('workspace') || pageScope(ctx).workspace; // The link names its workspace; else the scope's
  const page = Math.max(1, parseInt(q.get('page') ?? '1', 10) || 1);

  const crumbs = [{ label: 'Knowledge', onClick: () => ctx.navigate('#/knowledge') }, { label: 'Journals', onClick: () => ctx.navigate('#/journals') }];
  const sub = 'An append-only friction log — read-only here; entries are written by an agent\'s journal(action="append") call, never this page.';

  let data = null;
  let problem = null;
  if (!workspace) {
    problem = emptyState({ text: 'No workspace selected — open this page as #/journals/' + encodeURIComponent(journalId) + '?workspace=<slug>.' });
  } else {
    try {
      data = await api.get(`/api/journals/${encodeURIComponent(journalId)}?workspace=${encodeURIComponent(workspace)}&page=${page}`);
    } catch (e) {
      problem = errorNotice(e);
    }
  }

  function goToPage(next) {
    const params = new URLSearchParams(q);
    params.set('workspace', workspace);
    params.set('page', String(next));
    ctx.navigate(`#/journals/${encodeURIComponent(journalId)}?${params.toString()}`);
  }

  const view = panelPage({
    ctx, key: 'journal', header: { crumbs: [...crumbs, { label: data?.title ?? 'Journal' }], title: data?.title ?? 'Journal', sub: data ? sub : null },
    panels: [{
      id: 'entries', title: 'Entries', noHide: true,
      mount(body) {
        if (problem) { replace(body, problem); return undefined; }
        const from = data.total === 0 ? 0 : (data.page - 1) * data.pageSize + 1;
        const to = Math.min(data.page * data.pageSize, data.total);
        const hasMore = data.page * data.pageSize < data.total;
        replace(body,
          data.entries.length
            ? el('ul', { class: 'task-list surf' }, data.entries.map(entryRow)) // The panel's one leaf card of rows
            : emptyState({ text: 'No entries yet.' }),
          data.total > data.pageSize
            ? el('div', { class: 'spacer-top' },
                el('span', { class: 'muted small' }, `${from}–${to} of ${data.total}`),
                pager(data.page, hasMore, goToPage))
            : null);
        return undefined;
      },
    }],
    v2: true, // The content card system
  });
  if (data) view.setSummary('entries', `${data.total} total`);
  return mountPage(container, view);
}
