// SPDX-License-Identifier: AGPL-3.0-or-later
// Screen 5 — Server status. "Build this one first."
// Read-only, no new schema; the screen that tells you the deployment is
// healthy — and the cheapest possible place to make the journal-mode answer
// impossible to ignore.
//
// The page header is pageHeader(), the two tables (row counts, live jobs)
// ride ui/list.js's dataTable(), and numbers go through fmtCount.
// No live subscription/timer here — a
// straight read-and-render.
//
// panelPage({ v2: true }) (style.css V2-BASE) — the four tiles are leaf cards on the page, every
// block is an L1 panel (heading, collapsible) holding ONE leaf card whose key/value pairs are rows (hairline rules, no
// frames); the badges keep their own frame. Row counts and Denied requests start collapsed (a reference table, and a
// counter that is 0 on a healthy server); Health, Embedding provider and Live jobs start open.

import { api } from '../api.js';
import { el, replace, badge, notice, fmtCount, fmtBytes, fmtDuration, fmtAgo } from '../dom.js';
import { statTile } from '../ui/card.js';
import { panelPage } from '../ui/page.js';
import { dataTable } from '../ui/list.js';
import { mountPage } from './workPagePanels.js';
import { describeDatabase } from './statusDatabase.js';
import { versionName } from '../buildInfo.js';

const ROW_COUNT_COLUMNS = [
  { label: 'Table', render: ([table]) => el('span', { class: 'mono' }, table) },
  { label: 'Rows', className: 'num', render: ([, n]) => fmtCount(n) },
];

// denied.byReason is a plain object keyed by
// reason class ("missing-token", "bad-token", "daemon_proxy_token_mismatch",
// "role-denied", ...) -- same Object.entries(...) shape ROW_COUNT_COLUMNS
// already renders above, reused rather than inventing a second table shape.
const DENIED_COLUMNS = [
  { label: 'Reason', render: ([reason]) => el('span', { class: 'mono' }, reason) },
  { label: 'Count (last minute)', className: 'num', render: ([, n]) => fmtCount(n) },
];

const JOB_COLUMNS = [
  { label: 'Task', render: (t) => el('span', { class: 'mono' }, t.id) },
  { label: 'Kind', render: (t) => t.kind },
  { label: 'Repo', render: (t) => el('span', { class: 'mono' }, t.repo ?? '—') },
  { label: 'Started', render: (t) => fmtAgo(t.startedAt) },
  {
    label: 'Progress',
    render: (t) => {
      const pct = Math.round((t.progress ?? 0) * 100);
      const fill = el('div', { class: 'meter-fill' });
      fill.style.width = pct + '%';
      return el('div', { class: 'meter-row' }, el('div', { class: 'meter' }, fill), el('span', {}, pct + '%'));
    },
  },
];

// The collapsed Health panel's one-line summary: version · schema · storage.
export function healthSummary(status, dbInfo) {
  return `${versionName(status.version) ?? '—'} · schema ${status.version?.schema ?? '—'} · ${dbInfo.summaryTail}`;
}

export async function render(container, ctx) {
  const [status, jobs] = await Promise.all([
    api.get('/api/status'),
    api.get('/api/jobs').catch(() => []),
  ]);

  const rc = status.rowCounts ?? {};

  // The storage half is read BY TYPE: on SQLite journal mode WAL is the only
  // good answer (anything else on a network share is the silent-corruption path); a
  // server backend has no journal mode and gets its own rows. See statusDatabase.js.
  const dbInfo = describeDatabase(status);
  const dbRow = (r) => [
    el('dt', {}, r.label),
    el('dd', {}, r.value == null
      ? el('span', { class: 'muted', title: r.title }, '—')
      : r.badge ? badge(r.tone, r.value)
      : r.mono ? el('span', { class: 'mono' }, r.value) : r.value),
  ];

  const migrations = status.version?.migrationsPending
    ? badge('warning', 'migrations pending')
    : badge('good', 'up to date');

  const emb = status.embedding ?? {};

  // A denied request would otherwise leave no trace anywhere but
  // tool_call.error -- this is the dashboard
  // half, alongside server.log's own rate-limited `http-denied`
  // lines (ApiRoutes.cpp's log_http_denied). `denied` is always present on
  // a build that has this field (an empty {byReason:{}, lastMinute:0} on a
  // quiet server, never missing/null), but `?? {}` covers a stale/mock
  // response from before this field existed.
  const denied = status.denied ?? {};
  const deniedLastMinute = denied.lastMinute ?? 0;
  const deniedByReason = Object.entries(denied.byReason ?? {});

  const leaf = (...children) => el('div', { class: 'surf status-card' }, ...children);

  const panels = [
    {
      id: 'health', title: 'Health', icon: 'dashboard', noHide: true,
      mount(body) {
        replace(body, leaf(
          el('dl', { class: 'kv' },
            el('dt', {}, 'Kaarne version'), el('dd', {}, el('span', { class: 'mono' }, versionName(status.version) ?? '—')),
            el('dt', {}, 'Schema version'), el('dd', {}, el('span', { class: 'mono' }, String(status.version?.schema ?? '—')), ' ', migrations),
            ...dbInfo.rows.flatMap(dbRow),
            el('dt', {}, 'Uptime'), el('dd', {}, fmtDuration(status.uptimeSeconds)),
            // Which daemon process answered.
            // Two daemons on one port show up here as a pid that changes
            // between refreshes.
            el('dt', {}, 'Daemon pid'), el('dd', {}, el('span', { class: 'mono' }, status.pid != null ? String(status.pid) : '—'))),
          ...dbInfo.warnings.map((w) => notice(w.tone, w.text))));
      },
    },
    {
      id: 'embedding', title: 'Embedding provider', icon: 'hub', noHide: true,
      mount(body) {
        replace(body, leaf(emb.configured
          ? el('dl', { class: 'kv' },
              el('dt', {}, 'Provider'), el('dd', {}, badge('good', 'configured')),
              el('dt', {}, 'Base URL'), el('dd', {}, el('span', { class: 'mono' }, emb.baseUrl ?? '—')),
              el('dt', {}, 'KAARNE_EMBEDDING_ALLOW_REMOTE'),
              el('dd', {}, emb.allowRemote
                ? [badge('warning', 'set'), ' ',
                   el('span', { class: 'muted' }, '— you have asserted that this endpoint is not a third party. Source code goes there.')]
                : badge('neutral', 'not set')))
          : el('p', { class: 'muted' }, 'No embedding provider configured. Semantic search is unavailable; symbol and text search still work.')));
      },
    },
    {
      id: 'rows', title: 'Row counts', icon: 'history', noHide: true,
      mount(body) { replace(body, leaf(dataTable({ columns: ROW_COUNT_COLUMNS, rows: Object.entries(rc) }))); },
    },
    {
      id: 'denied', title: 'Denied requests', icon: 'warning', noHide: true,
      mount(body) {
        replace(body, leaf(
          el('dl', { class: 'kv' },
            el('dt', {}, 'Last minute'),
            el('dd', {}, deniedLastMinute > 0 ? badge('warning', fmtCount(deniedLastMinute)) : badge('good', '0'))),
          dataTable({
            columns: DENIED_COLUMNS,
            rows: deniedByReason,
            emptyText: 'No denied requests in the last minute.',
          })));
      },
    },
    {
      id: 'jobs', title: 'Live jobs', icon: 'terminal', noHide: true,
      mount(body) {
        replace(body, leaf(dataTable({ columns: JOB_COLUMNS, rows: jobs, emptyText: 'No jobs running.' }),
          // The history, the warnings and the migration jobs live on the Jobs page.
          el('p', { class: 'muted small jobs-page-link' }, el('a', { href: '#/jobs' }, 'All jobs, with their history and warnings →'))));
      },
    },
  ];

  const page = panelPage({
    ctx,
    key: 'status',
    header: {
      crumbs: [{ label: 'Server status' }],
      title: 'Server status',
      sub: status.bind ? ['Serving at ', el('span', { class: 'mono' }, status.bind)] : 'Server health at a glance.',
    },
    panels,
    defaults: { rows: 'collapsed', denied: deniedLastMinute > 0 ? 'expanded' : 'collapsed' },
    v2: true,
  });
  page.element.classList.add('status-page');
  // The tiles sit between the page header and the (empty, hidden) panel strip: children are header, bar, host.
  page.element.insertBefore(el('div', { class: 'grid-tiles' },
    statTile('Files indexed', fmtCount(rc.file)),
    statTile('Symbols', fmtCount(rc.symbol_current)),
    statTile('Memories', fmtCount(rc.memory)),
    statTile('Database size', fmtBytes(dbInfo.sizeBytes), dbInfo.sizeSub || undefined)), page.element.childNodes[1] ?? null);

  page.setSummary('health', healthSummary(status, dbInfo));
  page.setSummary('embedding', emb.configured ? 'configured' : 'not configured');
  page.setSummary('rows', `${Object.keys(rc).length} tables`);
  page.setSummary('denied', deniedLastMinute > 0 ? `${fmtCount(deniedLastMinute)} in the last minute` : 'none in the last minute');
  page.setSummary('jobs', jobs.length ? `${jobs.length} running` : 'none running');
  if (dbInfo.healthBadge) page.setBadge('health', dbInfo.healthBadge);
  if (deniedLastMinute > 0) page.setBadge('denied', { tone: 'warning', count: deniedLastMinute, label: 'denied' });

  return mountPage(container, page);
}
