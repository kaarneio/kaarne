// SPDX-License-Identifier: AGPL-3.0-or-later
// The freshness surface: stale detection, the dirty set, and per-repo
// auto-repair have no way for a HUMAN to see them without an agent saying
// so. A passive digest nudge is read and not acted on. This page is the
// direct answer — stale/missing/dirty counts per repo, the auto-repair
// toggle (otherwise CLI-only), and an honest "re-index" note.
//
// v1 scope, stated plainly (matches ApiRoutes.cpp's own comment): there
// is no one-click "re-index everything" button. A full repo re-index is
// one directory-index job PER extension the repo tracks, and concurrent
// indexing jobs can break things — that orchestration is real, separate
// work, not silently implied here. The affordance is an honest instruction
// pointing at the agent/tool instead.
//
// Page header: pageHeader() replaces the hand-rolled
// h1.page-title/p.page-sub pair (crumbs travel through it too, instead of
// a direct breadcrumb() call), the repos table rides ui/list.js's
// dataTable() (its own emptyText covers the "No repos
// tracked" fallback), and the catch-block error render is ui/states.js's
// errorNotice() rather than a hand-built notice('critical', ...) — the
// exact ternary states.js's own file comment names.

import { api, friendlyMessage } from '../api.js';
import { el, replace, badge, copyButton, fmtCount, notice } from '../dom.js';
import { card, statTile } from '../ui/card.js';
import { pageHeader, panelPage, CARDS_V2_CLASSES } from '../ui/page.js';
import { errorNotice } from '../ui/states.js';
import { dataTable } from '../ui/list.js';
import { mountPage } from './workPagePanels.js';
import { pageScope, pickWorkspace } from './codeScope.js';

// The page is a panelPage({ v2: true }) — the tiles stand on the page (L2 on L0) between the
// (hidden, one noHide panel) toolbar and the panel host, and Repos is a transparent L1 panel holding ONE leaf card with
// the table, whose rows are the L4 rows. The pick-a-workspace and error states are not on panelPage:
// their own root carries the card-system classes (CARDS_V2_CLASSES).
// GET /api/freshness is read by Maintainers and administrators of the workspace; a viewer
// or contributor is answered 403. That is the member's answer, not an error of the page (codeOverview.js says the same).
export const FRESHNESS_MAINTAINERS_TEXT = 'Freshness is shown to Maintainers and administrators of this workspace.';
export const isRefused = (e) => e?.status === 403;

const bare = (...children) => el('div', { class: `${CARDS_V2_CLASSES} freshness-page-bare` }, ...children);

export async function render(container, ctx) {
  const crumbs = [{ label: 'Code', onClick: () => ctx.navigate('#/code') }, { label: 'Freshness' }];
  // The workspace comes from the scope. Under All there is none: the page
  // offers one button per workspace instead of guessing. A repo scope narrows the table to that repo.
  const { workspace, repoPath } = pageScope(ctx);
  if (!workspace) {
    replace(container, bare(
      pageHeader(ctx, { crumbs, title: 'Freshness' }),
      await pickWorkspace(ctx, { text: 'Pick a workspace — freshness is per workspace.' })));
    return undefined;
  }

  const isAdmin = !!ctx.state.me?.isAdmin;
  let data;
  try {
    data = await api.get(`/api/freshness?workspace=${encodeURIComponent(workspace)}`);
  } catch (e) {
    // Only a 403 takes the plain state; any other failure keeps the error notice.
    replace(container, bare(pageHeader(ctx, { crumbs, title: 'Freshness' }),
      isRefused(e) ? notice('info', FRESHNESS_MAINTAINERS_TEXT) : errorNotice(e)));
    return undefined;
  }
  // /api/freshness answers a workspace; a repo scope is that answer cut to the one repo (totals re-added).
  if (repoPath) {
    const repos = (data.repos ?? []).filter((r) => r.repo === repoPath);
    const sum = (k) => repos.reduce((n, r) => n + (r[k] ?? 0), 0);
    data = { ...data, repos, totals: { changedCount: sum('changedCount'), missingCount: sum('missingCount'), dirtyCount: sum('dirtyCount') } };
  }

  function autoRepairControl(row) {
    if (!isAdmin) {
      return row.autoRepair ? badge('good', 'auto-repair on') : badge('neutral', 'auto-repair off');
    }
    const btn = el('button', {
      class: 'btn btn-small' + (row.autoRepair ? ' btn-primary' : ''),
      type: 'button',
    }, row.autoRepair ? 'Auto-repair: On' : 'Auto-repair: Off');
    btn.addEventListener('click', async () => {
      btn.disabled = true;
      try {
        await api.patch(`/api/repos/${row.repoId}`, { autoRepair: !row.autoRepair });
        row.autoRepair = !row.autoRepair;
        draw();
      } catch (e) {
        alert(friendlyMessage(e));
        btn.disabled = false;
      }
    });
    return btn;
  }

  function reindexHint(row) {
    if (!row.localRoot) {
      return el('span', { class: 'muted' }, 'not indexed locally on this machine — no re-index possible from here');
    }
    if (row.changedCount === 0 && row.missingCount === 0 && row.dirtyCount === 0) {
      return el('span', { class: 'muted' }, 'up to date');
    }
    const instruction = `index(action="directory", repo="${row.repo}", extension="<ext>")`;
    return el('span', {},
      el('span', { class: 'muted' }, 'ask your agent: '),
      el('span', { class: 'mono' }, instruction), ' ',
      copyButton(instruction, 'Copy'));
  }

  const REPO_COLUMNS = [
    { label: 'Repo', render: (row) => el('div', {}, el('a', { href: `#/repos/${row.repoId}/browse` }, row.label || row.repo), el('div', { class: 'muted mono' }, row.repo)) },
    { label: 'Tracked', render: (row) => String(row.tracked) },
    { label: 'Changed', render: (row) => row.changedCount > 0 ? badge('warning', String(row.changedCount)) : el('span', { class: 'muted' }, '0') },
    { label: 'Missing', render: (row) => row.missingCount > 0 ? badge('serious', String(row.missingCount)) : el('span', { class: 'muted' }, '0') },
    { label: 'Unknown', render: (row) => el('span', { class: 'muted' }, String(row.unknownCount)) },
    { label: 'Dirty', render: (row) => row.dirtyCount > 0 ? badge('info', String(row.dirtyCount)) : el('span', { class: 'muted' }, '0') },
    { label: 'Auto-repair', render: autoRepairControl },
    { label: 'Re-index', render: reindexHint },
  ];

  // The Repos panel's body: redrawn in place by the repair switch (the tiles do not change with it).
  let reposBody = null;
  function draw() {
    if (!reposBody) return;
    const rows = data.repos ?? [];
    replace(reposBody, card({
      body: dataTable({ columns: REPO_COLUMNS, rows, emptyText: 'No repos tracked in this workspace yet.' }),
    }));
  }

  const rows = data.repos ?? [];
  const page = panelPage({
    ctx, key: 'freshness', v2: true,
    header: {
      crumbs, title: 'Freshness',
      sub: 'What has changed on disk since it was last indexed — the digest-nudge story, visible without an agent telling you.',
    },
    panels: [{
      id: 'repos', title: 'Repos', icon: 'folder', noHide: true,
      mount(body) {
        reposBody = body;
        draw();
        return { unmount() { if (reposBody === body) reposBody = null; } };
      },
    }],
  });
  page.element.classList.add('freshness-page');
  page.element.insertBefore(el('div', { class: 'grid-tiles' },
    statTile('Changed', fmtCount(data.totals?.changedCount ?? 0)),
    statTile('Missing', fmtCount(data.totals?.missingCount ?? 0)),
    statTile('Dirty (unindexed edits)', fmtCount(data.totals?.dirtyCount ?? 0))), page.host.element);
  page.setSummary('repos', rows.length ? `${rows.length} tracked` : 'none tracked');
  return mountPage(container, page);
}
