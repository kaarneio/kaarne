// SPDX-License-Identifier: AGPL-3.0-or-later
// The Configure hub — #/configure and #/configure/links.
//
// The old switcher panel (find a workspace or project, + Workspace, + Project, Manage
// workspaces) is gone. "⚙ Configure…" is one hub page that houses every
// administration entry: the Workspaces panel (the table of the old #/workspaces plus repos,
// plans and state, with Open and Set as scope per row), the two create forms (the SAME createCard
// forms the old switcher panel used — views/createForms.js), and cards into the pages that exist already:
// the workspace page, Members, Devices, Vaults & links, Settings and Me. Switching is not done
// here any more — the scope tree does that; "Set as scope" is a convenience on the row.
//
// #/configure/links is the one new view: "Vaults & links" — every workspace_link of every workspace
// the caller can see (GET /api/workspaces/:slug/links) and every repo whose key says vault (no repo
// kind exists yet; views/sideMenu.js isVaultRepo is that one rule). Existing rows only, no new storage.
//
// Permissions: the create actions and the New workspace / Register repo forms are admin-only (the
// server refuses anyone else anyway); a member sees the same tables read-only. There is no delete
// here: deleting a workspace lives with the workspace page.
//
// Feeds: GET /api/workspaces (the rows), GET /api/workspaces/:slug/summary (plans, sessions — one
// per workspace, a failed one leaves its cells "—"), and for the links page GET
// /api/workspaces/:slug/links, GET /api/workspaces/:slug/repo-links and GET /api/workspaces/:slug/repos.
//
// The links page's third panel, "Repo links" — a link from a workspace to ONE
// repo of another workspace, files only (its files and symbols are found from the linking workspace; its workspace's
// memories, plans, journals and settings are not). Admin only: an admin lists every row,
// adds one (From workspace + a repo of another workspace: POST /api/workspaces/:slug/repo-links {repo}) and removes one
// (DELETE /api/workspaces/:slug/repo-links/:repoId); a member is never sent to the list and sees one line saying so.
// The server refuses anyone else anyway.
//
// The hub's third panel, Orchestrator, between Workspaces and More to configure — cards into pages that exist (the Organisation
// page, the workspace page's Agents panel, Settings, Orchestrator › Sessions). Nothing new is stored and no page is
// created; its one read is the chart list of the workspace in scope (GET /api/workspaces/:slug/org-charts), for the count.
// #/configure?section=orchestrator (the Orchestrator area's "⚙ Configure…", views/menuAreas.js) opens that panel and
// scrolls to it; the stored panel layout is not rewritten by the link (openForThisVisit below).
//
// The hub page: a strip of five tiles (ui/glance.js) under the header; Workspaces as one line per workspace, grouped Needs you / Working / Idle
// (or by name), a line opening in place into a child card (ui/rowCard.js) whose band carries Open workspace, Set as scope and, for
// an admin, Workspace settings, then the tabs Summary, Repos, Agents and People (one read each when the tab first opens); the create
// forms (createForms.js, unchanged) in a child card at the top of that section; Orchestrator and More to configure as a header bar
// and a framed box of doors, More's doors with one live line each from the reads already made. Three reads more, for the workspace
// in scope only: GET /api/freshness?workspace=, GET /api/workspaces/:slug/role-policies, GET /api/principals. Both of the last two
// answer a member who is not an admin; a read the server refuses leaves its tile at "—" and its tab out.
// Two stacks from a 1900 px window (style.css block CONFIGURE-STACKS).
//
// Two sections inside the hub, above Workspaces, no new route and no new storage. Setup checks — seven one-line checks, red and look
// first, green folded (views/configureChecks.js holds the rules, each a pure function of what was read; a read that failed gives "not
// read", never green) — and Who may do what, the people table and the agent-roles table, read-only. Reads for them, beyond those three:
// GET /api/agent-sessions?workspace=all&status=running, GET /api/instance/session-caps, GET /api/workspaces/:slug/role-defaults (scope),
// then, once those answered: GET /api/repos/:id/files pages for each repo of the scope that reads "changed" (to leave out the paths the index
// refuses by rule), and GET /api/workspaces/:slug/role-policies for each other workspace where a session runs. Not built: the map,
// What changed, the find field (the history feed is not served).

import { api } from '../api.js';
import { el, replace, notice, badge, fmtAgo, fmtCount } from '../dom.js';
import { card, cardGrid } from '../ui/card.js';
import { panelPage, PAGE_WIDE_FROM_PX, PAGE_STACKS_MIN_PX } from '../ui/page.js';
import { rowGroup, rowCard } from '../ui/rowCard.js';
import { glance } from '../ui/glance.js';
import { pref } from '../ui/prefs.js';
import { emptyState } from '../ui/states.js';
import { storedScope, scopeWorkspace, workspaceScope } from '../ui/scope.js';
import { mountPage, addFilterRow } from './workPagePanels.js';
import { newWorkspaceCard, newProjectCard } from './createForms.js';
import { isVaultRepo } from './sideMenu.js';
import { loadOrgCharts } from './orgChartPicker.js';
import { sessionsPageVisibleTo } from './orchestratorSessions.js';
import { runningByPolicy } from './settings/rolesPage.js';
import { setupChecks, checkGroups, checksSummary, peopleRights, rolesRights, refusedTracked, maintainsIn, maintainsAny } from './configureChecks.js';

const settled = (promise) => promise.then((value) => ({ value }), (error) => ({ error }));
const plural = (n, one, many) => `${fmtCount(n)} ${n === 1 ? one : many}`;
const enc = encodeURIComponent;

// --- the pure half (exported for the tests) ---------------------------------------------------------

// A workspace's state from its summary: needs you (a running session waits for input) over working
// (sessions running) over idle. A null summary (the feed failed) is 'unknown'.
export function workspaceState(summary) {
  if (!summary) return { state: 'unknown', needsYou: 0, running: 0 };
  const needsYou = summary.sessions?.needsInput ?? 0;
  const running = summary.sessions?.running ?? 0;
  return { state: needsYou > 0 ? 'needs-you' : running > 0 ? 'working' : 'idle', needsYou, running };
}

// configureRows(workspaces, summaries, scopeSlug) -> one row per workspace for the table.
//   summaries: { slug: summary | null }
// Each row also carries what the opened card's Summary tab shows (files, draft plans, open tasks, vault repos); null where the summary
// was not read.
export function configureRows(workspaces, summaries, scopeSlug = null) {
  return (Array.isArray(workspaces) ? workspaces : []).map((w) => {
    const s = summaries?.[w.slug] ?? null;
    return {
      slug: w.slug, label: w.label || w.slug,
      repos: s?.repos?.count ?? w.projectCount ?? 0,
      vaults: s ? (s.repos?.vault ?? 0) : null,
      members: w.memberCount ?? 0,
      plans: s ? (s.plans?.active ?? 0) : null,
      drafts: s ? (s.plans?.draft ?? 0) : null,
      tasks: s ? (s.tasks?.open ?? 0) : null,
      files: s ? (s.files ?? 0) : null,
      ...workspaceState(s),
      current: scopeSlug === w.slug,
    };
  });
}

// --- the hub's strip, its groups and the doors' live lines -----------------

// The groups of the Workspaces section. by 'state': Needs you, Working, Idle (as drawn), and Not read for a workspace whose summary
// failed (its state is not known, so it is in none of the three); a group with no row is left out. by 'name': one group, A to Z.
// -> [{ key, title, why, dot, rows }]
export const GROUPINGS = ['state', 'name'];
export function workspaceGroups(rows, by = 'state') {
  const list = Array.isArray(rows) ? rows : [];
  if (by === 'name') {
    const sorted = [...list].sort((a, b) => a.label.localeCompare(b.label, undefined, { sensitivity: 'base' }) || a.slug.localeCompare(b.slug));
    return sorted.length ? [{ key: 'all', title: 'By name', why: 'A to Z', dot: null, rows: sorted }] : [];
  }
  const groups = [
    { key: 'needs-you', title: 'Needs you', why: 'a session in it waits for an answer', dot: 'warn' },
    { key: 'working', title: 'Working', why: 'agent sessions run in it', dot: 'work' },
    { key: 'idle', title: 'Idle', why: 'nothing runs in it', dot: '' },
    { key: 'unknown', title: 'Not read', why: 'its summary could not be read', dot: null },
  ];
  return groups.map((g) => ({ ...g, rows: list.filter((r) => r.state === g.key) })).filter((g) => g.rows.length);
}

// The role policies of a workspace (GET /api/workspaces/:slug/role-policies, the roster's policy view): roles, variants, gate-bearing.
export function policyCounts(policies) {
  const list = Array.isArray(policies) ? policies : [];
  return {
    roles: list.length,
    variants: list.reduce((n, p) => n + (Array.isArray(p?.variants) ? p.variants.length : 0), 0),
    gateBearing: list.filter((p) => p?.gateBearing === true).length,
  };
}

// The people of a workspace from GET /api/principals: every principal not revoked that has a membership in it, A to Z.
//   -> [{ slug, label, isAdmin, canWrite }]
export function workspacePeople(principals, slug) {
  return (Array.isArray(principals) ? principals : [])
    .filter((p) => !p?.revokedAt && (p.memberships ?? []).some((m) => m.workspace === slug))
    .map((p) => ({ slug: p.slug, label: p.label || p.slug, isAdmin: p.isAdmin === true, canWrite: (p.memberships ?? []).find((m) => m.workspace === slug)?.canWrite === true }))
    .sort((a, b) => a.label.localeCompare(b.label));
}

const personLine = (p) => `${p.label}${p.isAdmin ? ', admin' : p.canWrite ? '' : ', read only'}`;

// The strip, as glanceTile() options (web/ui/glance.js). Reads: the workspace list and one summary per workspace (as before), and
// for the workspace in scope its freshness, its role policies and the principals — each null when it was not read or was refused.
//   { rows, scope, isAdmin, freshness, policies, principals }
export function hubGlance({ rows = [], scope = null, isAdmin = false, freshness = null, policies = null, principals = null, peopleHidden = false } = {}) {
  const read = rows.filter((r) => r.state !== 'unknown');
  const scopeRow = rows.find((r) => r.slug === scope) ?? null;
  const running = read.reduce((n, r) => n + r.running, 0);
  const needsYou = read.reduce((n, r) => n + r.needsYou, 0);
  const busy = read.filter((r) => r.running > 0).sort((a, b) => b.running - a.running);
  const workingDetail = !read.length ? 'no summary could be read'
    : !busy.length ? 'nothing runs in any workspace'
      : busy.length === 1 && read.length > 1 ? `all in ${busy[0].slug}` : busy.map((r) => `${fmtCount(r.running)} in ${r.slug}`).join(' · ');
  const tiles = [
    {
      key: 'workspaces', label: 'Workspaces', value: fmtCount(rows.length), of: isAdmin ? 'all of them' : 'yours',
      detail: rows.length ? rows.map((r) => (r.slug === scope ? `${r.slug} (the scope)` : r.slug)).join(' · ') : 'none yet',
    },
    {
      key: 'working', label: 'Working now', value: read.length ? fmtCount(running) : '—', of: running === 1 ? 'session' : 'sessions',
      detail: needsYou ? `${workingDetail} · ${fmtCount(needsYou)} need${needsYou === 1 ? 's' : ''} you` : workingDetail, tone: needsYou ? 'warn' : '',
    },
  ];
  const changed = freshness?.totals?.changedCount ?? null;
  if (scopeRow) {
    const files = scopeRow.files == null ? null : `${fmtCount(scopeRow.files)} files tracked`;
    tiles.push({
      key: 'repos', label: 'Repos', value: fmtCount(scopeRow.repos), of: `in ${scopeRow.slug}`,
      detail: [files, changed == null ? 'freshness not read' : `${fmtCount(changed)} changed on disk`].filter(Boolean).join(', '),
      tone: changed ? 'warn' : '',
    });
  } else {
    tiles.push({ key: 'repos', label: 'Repos', value: fmtCount(rows.reduce((n, r) => n + r.repos, 0)), of: 'in all', detail: 'no workspace in scope' });
  }
  if (scopeRow && policies) {
    const c = policyCounts(policies);
    tiles.push({ key: 'roles', label: 'Agent roles', value: fmtCount(c.roles), detail: `${plural(c.variants, 'variant', 'variants')} · ${fmtCount(c.gateBearing)} gate-bearing · in ${scopeRow.slug}` });
  } else {
    tiles.push({ key: 'roles', label: 'Agent roles', value: '—', detail: scopeRow ? `the role policies of ${scopeRow.slug} could not be read` : 'no workspace in scope', tone: 'quiet' });
  }
  if (scopeRow && principals) {
    const people = workspacePeople(principals, scopeRow.slug);
    const admins = principals.filter((p) => !p.revokedAt && p.isAdmin === true).length;
    tiles.push({
      key: 'people', label: 'People', value: fmtCount(people.length), of: `in ${scopeRow.slug}`,
      detail: people.length ? people.map(personLine).join(' · ') : 'no member', full: `${plural(admins, 'instance admin', 'instance admins')} see every workspace`,
    });
  } else {
    tiles.push({
      key: 'people', label: 'People', value: '—', tone: 'quiet',
      detail: peopleHidden ? 'the members are shown to a Maintainer or above' : scopeRow ? 'the members could not be read' : 'no workspace in scope',
    });
  }
  return tiles;
}

// One live line per door of More to configure, from the reads the hub has already made (no read of its own). A door whose page
// holds nothing the hub reads says so. -> { <hubCards id>: text }
export function doorLines({ rows = [], scope = null, freshness = null, principals = null, me = null, peopleHidden = false } = {}) {
  const scopeRow = rows.find((r) => r.slug === scope) ?? null;
  const changed = freshness?.totals?.changedCount ?? null;
  const lines = {};
  if (scopeRow) {
    lines.workspace = [plural(scopeRow.repos, 'repo', 'repos'), changed == null ? null : changed ? `${fmtCount(changed)} files changed on disk` : 'the index is fresh'].filter(Boolean).join(' · ');
  }
  if (Array.isArray(principals)) {
    const live = principals.filter((p) => !p.revokedAt);
    lines.members = `${plural(live.length, 'principal', 'principals')} · ${plural(live.filter((p) => p.isAdmin === true).length, 'admin', 'admins')}`;
  } else {
    lines.members = peopleHidden ? 'the members: shown to a Maintainer or above' : 'the members: not read';
  }
  lines.devices = 'paired devices: not read here';
  const vaults = rows.filter((r) => r.vaults != null);
  lines.links = vaults.length ? `${plural(vaults.reduce((n, r) => n + r.vaults, 0), 'vault repo', 'vault repos')} in ${plural(vaults.length, 'workspace', 'workspaces')} read` : 'vault repos: not read';
  lines.settings = scopeRow && changed != null ? `Indexing: ${changed ? `${fmtCount(changed)} files changed in ${scopeRow.slug}` : `${scopeRow.slug} is fresh`}` : 'Indexing: not read here';
  lines.me = me?.slug ? `signed in as ${me.label || me.slug}${me.isAdmin ? ', admin' : ''}` : 'your own defaults';
  return lines;
}

// The hub's cards. `workspace` is the workspace in scope (its page is the first card); a member has
// no Devices card (the devices panel of Settings draws nothing for anyone but an admin).
// Every href is a route of app.js's table (configure.test.mjs checks that against the source).
export function hubCards({ workspace = null, isAdmin = false } = {}) {
  const cards = [];
  if (workspace) {
    cards.push({ id: 'workspace', label: 'This workspace', title: workspace, href: `#/workspaces/${workspace}`, sub: 'repos · links · members · agents · vaults' });
  }
  cards.push({ id: 'members', label: 'Instance', title: 'Members & roles', href: '#/settings/members', sub: 'principals, tokens, the role ladder' });
  if (isAdmin) {
    cards.push({ id: 'devices', label: 'Instance', title: 'Devices & push', href: '#/settings', sub: 'paired phones, QR pairing, push subscriptions — the Members, workspaces & devices panel' });
  }
  cards.push(
    { id: 'links', label: 'Instance', title: 'Vaults & links', href: '#/configure/links', sub: 'every vault repo and every workspace link on this instance, in one table' },
    { id: 'settings', label: 'Instance', title: 'Settings', href: '#/settings', sub: 'Endpoints · Harnesses · Indexing' },
    { id: 'me', label: 'Me', title: 'My defaults', href: '#/settings', sub: 'session default, theme, stale threshold — the Me panel' });
  return cards;
}

// The cards of the Orchestrator panel, in the page's order. `workspace` is the workspace in scope, `charts` its
// chart list (an array), or null when it was not read (no workspace in scope) or the read failed: the count is then "—".
// Who gets which card is hubCards' rule for Devices — a card is drawn for someone its page shows something to:
//   Organisation charts   everyone: the page and the chart file are readable by every member (it refuses the edits itself)
//   Roles and variants    an admin with a workspace in scope: the Agents panel of the workspace page is admin-only
//   caps / harnesses      an admin: Settings draws a member the Me panel only
//   clean-up              whoever gets Orchestrator › Sessions (sessionsPageVisibleTo); a member reads the list,
//                         Select mode and Settings › Reaping are an admin's, and the card's line says so
// Every href is a route of app.js's table (configure.test.mjs checks that against the source).
export function orchestratorCards({ workspace = null, isAdmin = false, charts = null } = {}) {
  const count = Array.isArray(charts) ? plural(charts.length, 'chart', 'charts') : '— charts';
  const cards = [
    { id: 'charts', label: 'Organisation', title: 'Organisation charts', href: '#/orchestrator/organisation', sub: `${count} · load a file · edit · the file and its revisions` },
  ];
  if (isAdmin && workspace) {
    cards.push({ id: 'roles', label: 'This workspace', title: 'Roles and variants', href: `#/workspaces/${workspace}`, sub: `the Agents panel of the workspace page · #/workspaces/${workspace}` });
  }
  if (isAdmin) {
    cards.push(
      { id: 'caps', label: 'Instance', title: 'Running-session caps, gate and build', href: '#/settings', sub: 'Settings › Gate & build · children per lead, running sessions, build concurrency' },
      { id: 'harnesses', label: 'Instance', title: 'Harnesses and endpoints', href: '#/settings', sub: 'Settings › Harnesses · Endpoints · Local models' });
  }
  if (sessionsPageVisibleTo({ isAdmin })) {
    cards.push({
      id: 'cleanup', label: 'Instance', title: 'Reaping and session clean-up', href: '#/orchestrator/sessions',
      sub: isAdmin ? 'Settings › Reaping · Orchestrator › Sessions › Select' : 'Orchestrator › Sessions · the list, read-only',
    });
  }
  return cards;
}

// The panels a link may open: #/configure?section=<id>. -> the id, or null (no query, another key, an id not listed).
export const HUB_SECTIONS = ['orchestrator'];
export function hubSection(hash) {
  const h = typeof hash === 'string' ? hash : '';
  const q = h.indexOf('?');
  if (q < 0) return null;
  const asked = new URLSearchParams(h.slice(q + 1)).get('section');
  return HUB_SECTIONS.includes(asked) ? asked : null;
}

// linkRows(perWorkspace) -> [{ from, fromLabel, to, toLabel, createdBy, createdAt }], by workspace then target.
//   perWorkspace: [{ slug, label, links: [{ toSlug, toLabel, createdBy, createdAt }] }]
export function linkRows(perWorkspace) {
  const rows = [];
  for (const ws of perWorkspace ?? []) {
    for (const l of ws.links ?? []) {
      rows.push({
        from: ws.slug, fromLabel: ws.label || ws.slug, to: l.toSlug, toLabel: l.toLabel || l.toSlug,
        createdBy: l.createdBy ?? null, createdAt: l.createdAt ?? null,
      });
    }
  }
  return rows;
}

// repoLinkRows(perWorkspace) -> [{ from, fromLabel, repoId, repo, workspace, label, createdBy, createdAt }], by workspace
// then repo name.   perWorkspace: [{ slug, label, repoLinks: [{ repoId, repo, workspace, label, createdBy, createdAt }] }]
export function repoLinkRows(perWorkspace) {
  const rows = [];
  for (const ws of perWorkspace ?? []) {
    for (const l of ws.repoLinks ?? []) {
      rows.push({
        from: ws.slug, fromLabel: ws.label || ws.slug, repoId: l.repoId, repo: l.repo, workspace: l.workspace || null,
        label: l.label || null, createdBy: l.createdBy || null, createdAt: l.createdAt ?? null,
      });
    }
  }
  return rows;
}

// linkableRepos(perWorkspace, from) -> the repos `from` may link: every repo of every OTHER workspace, not linked yet,
// as [{ name: 'ws/key', wsSlug }] sorted by name (a workspace's own repos need no link).
export function linkableRepos(perWorkspace, from) {
  const linked = new Set((perWorkspace ?? []).find((w) => w.slug === from)?.repoLinks?.map((l) => l.repo) ?? []);
  const out = [];
  for (const ws of perWorkspace ?? []) {
    if (ws.slug === from) continue;
    for (const r of ws.repos ?? []) {
      const name = `${ws.slug}/${r.repoKey}`;
      if (!linked.has(name)) out.push({ name, wsSlug: ws.slug });
    }
  }
  return out.sort((a, b) => a.name.localeCompare(b.name));
}

// vaultRows(perWorkspace) -> the repos whose key says vault: [{ id, wsSlug, repoKey, label, files, symbols, freshness }].
//   perWorkspace: [{ slug, repos: [{ id, repoKey, label, files, symbols }], freshness?: { repos: [{ repoId, repo, changedCount, ... }] } | null }]
//   freshness: null when the workspace's GET /api/freshness?workspace= was not read or does not name this repo,
//   else { changed, missing, dirty } as the Freshness page counts them.
export function vaultRows(perWorkspace) {
  const rows = [];
  for (const ws of perWorkspace ?? []) {
    for (const r of ws.repos ?? []) {
      if (isVaultRepo(r.repoKey)) {
        const f = (ws.freshness?.repos ?? []).find((x) => (r.id != null && x.repoId === r.id) || x.repo === `${ws.slug}/${r.repoKey}`);
        rows.push({
          id: r.id ?? null, wsSlug: ws.slug, repoKey: r.repoKey, label: r.label || r.repoKey, files: r.files ?? null, symbols: r.symbols ?? null,
          freshness: f ? { changed: f.changedCount ?? 0, missing: f.missingCount ?? 0, dirty: f.dirtyCount ?? 0 } : null,
        });
      }
    }
  }
  return rows;
}

// freshnessText(f) -> the Freshness cell, in the words of the Freshness page (views/freshness.js: Changed, Missing, Dirty; "up to date").
export function freshnessText(f) {
  if (!f) return 'not read';
  const parts = [[f.changed, 'changed'], [f.missing, 'missing'], [f.dirty, 'dirty']].filter(([n]) => n > 0).map(([n, w]) => `${fmtCount(n)} ${w}`);
  return parts.length ? parts.join(' · ') : 'up to date';
}

// linkSentence(from, to) -> what a workspace link gives, in the workspace page's words (views/workspace.js, Links).
const possessive = (slug) => (/s$/.test(slug) ? `${slug}'` : `${slug}'s`);
export function linkSentence(from, to) {
  return `${possessive(from)} searches also return the repos of ${to}, read-only and ranked below its own`;
}

// linksGlance({ links, repoLinks, vaults, failed, workspaces }) -> the four tiles of the strip: Links, Vault repos, Vault freshness,
// Could not read. `failed`: the slugs whose links or repos could not be read; `workspaces`: how many were asked.
export function linksGlance({ links = [], repoLinks = [], vaults = [], failed = [], workspaces = 0 } = {}) {
  const pairs = links.map((l) => `${l.from} → ${l.to}`);
  const readOf = vaults.filter((v) => v.freshness);
  const changed = readOf.reduce((n, v) => n + v.freshness.changed, 0);
  const staleNames = readOf.filter((v) => v.freshness.changed > 0).map((v) => `${v.wsSlug}/${v.repoKey} ${fmtCount(v.freshness.changed)}`);
  const files = vaults.reduce((n, v) => n + (v.files ?? 0), 0);
  const freshTile = { key: 'freshness', label: 'Vault freshness' };
  if (!vaults.length) Object.assign(freshTile, { value: '—', detail: 'no vault repo', tone: 'quiet' });
  else if (!readOf.length) Object.assign(freshTile, { value: '—', detail: 'the freshness of the vault repos could not be read', tone: 'quiet' });
  else {
    Object.assign(freshTile, {
      value: fmtCount(changed), of: 'changed', tone: changed ? 'warn' : '',
      detail: changed ? staleNames.join(' · ') : `${plural(readOf.length, 'vault repo', 'vault repos')} up to date`,
    });
    if (readOf.length < vaults.length) freshTile.full = `${fmtCount(vaults.length - readOf.length)} not read`;
  }
  return [
    {
      key: 'links', label: 'Links', value: fmtCount(links.length), of: repoLinks.length ? `+ ${plural(repoLinks.length, 'repo link', 'repo links')}` : null,
      detail: pairs.length ? pairs.join(' · ') : 'no workspace links another one yet',
    },
    {
      key: 'vaults', label: 'Vault repos', value: fmtCount(vaults.length), of: vaults.length ? 'read' : null,
      detail: vaults.length ? `${vaults.map((v) => `${v.wsSlug}/${v.repoKey}`).join(' · ')} · ${fmtCount(files)} files tracked` : 'none yet',
    },
    freshTile,
    {
      key: 'unread', label: 'Could not read', value: fmtCount(failed.length), of: `of ${fmtCount(workspaces)}`, tone: failed.length ? 'warn' : '',
      detail: failed.length ? failed.join(' · ') : 'every workspace answered, links and repos',
    },
  ];
}

// --- the hub -------------------------------------------------------------------------------------

function scopeSlugOf(ctx) {
  const s = ctx.getScope?.() ?? storedScope() ?? null;
  return scopeWorkspace(s) ?? ctx.state?.workspace ?? null;
}

// A state chip of the plan page's family (.ppr-chip, as the kit's rows draw it), not ui/chips.js's .chip: a .chip is a
// control for the card system's depth rule, and the row's card band sits inside the section's box.
const dotOf = (tone) => el('span', { class: `ppr-dot${tone ? ` ${tone}` : ''}`, 'aria-hidden': 'true' });
function stateChip(row) {
  if (row.state === 'needs-you') return el('span', { class: 'ppr-chip warn', 'data-cell': 'state' }, dotOf('warn'), `${fmtCount(row.needsYou)} need${row.needsYou === 1 ? 's' : ''} you`);
  if (row.state === 'working') return el('span', { class: 'ppr-chip work', 'data-cell': 'state' }, dotOf('work'), `${fmtCount(row.running)} working`);
  if (row.state === 'idle') return el('span', { class: 'ppr-chip', 'data-cell': 'state' }, dotOf(''), 'idle');
  return el('span', { class: 'ppr-chip', 'data-cell': 'state', title: 'the summary of this workspace could not be read' }, 'not read');
}
// the row's coloured left edge (rowCard's state names): needs you = the needs-you colour, working = the working colour, idle none
const STATE_EDGE = { 'needs-you': 'blocked', working: 'live' };

// "Set as scope": the app's setScope (the router's ctx carries it); the page repaints from the address.
function setAsScope(ctx, slug) {
  const next = workspaceScope(slug);
  if (next && ctx.setScope) ctx.setScope(next, {});
}

// panelPage's storage key for this page (ui/page.js: 'kaarne.page.<key>.layout.v1').
const HUB_PAGE_KEY = 'configure';
const HUB_LAYOUT_KEY = `kaarne.page.${HUB_PAGE_KEY}.layout.v1`;

// A link opens a panel for this visit only. The panel kit has no set that does not persist (ui/panelLayout.js writes on
// every change, and the kit is not edited by this plan), so the stored value is read first and put back right after:
// the page shows the panel open, the storage holds what the user last arranged (nothing, when nothing was stored).
// Not covered: when the user then toggles a panel on this page, the layout as drawn is stored, the opened panel included.
function openForThisVisit(page, id) {
  if (page.layout.get(id) === 'expanded') return;
  const store = pref(HUB_LAYOUT_KEY);
  let before = null;
  let readable = true;
  try { before = store.get(); } catch { readable = false; } // a storage that cannot be read: nothing to put back
  page.layout.set(id, 'expanded');
  if (readable) store.set(before); // null removes the key
}

// What stays at the top of the window and would lie over a panel scrolled to it, in px from the window's top: the content
// bar (fixed; app.js measures its lower edge into --contentbar-bottom) and, where it sticks (from 801 px), the page's own
// toolbar row (.ui-panel-page-bar: its `top` plus its height). Read from the computed style, so every Appearance value
// and width gives its own number. 0 where there is no layout to ask (the tests' DOM stand-in).
function topCover(page) {
  if (typeof getComputedStyle !== 'function') return 0;
  const contentBar = parseFloat(getComputedStyle(document.documentElement).getPropertyValue('--contentbar-bottom')) || 0;
  const bar = page.element.querySelector('.ui-panel-page-bar');
  const style = bar ? getComputedStyle(bar) : null;
  const toolbar = style?.position === 'sticky' ? (parseFloat(style.top) || 0) + bar.getBoundingClientRect().height : 0;
  return Math.max(contentBar, toolbar);
}

// The panel's head just under the bars: scroll-margin-top on the panel itself (a per-property style write, as the kit's
// own flex-grow; style.css is not this task's to edit), then the browser's own scrollIntoView, whatever the scroller is.
function scrollToPanel(page, panel) {
  if (!panel || typeof panel.scrollIntoView !== 'function') return;
  try {
    const cover = topCover(page);
    if (cover > 0) panel.style.scrollMarginTop = `${Math.ceil(cover) + 8}px`;
    panel.scrollIntoView({ block: 'start' });
  } catch { /* a view that cannot scroll still shows the panel open */ }
}

// The hub page a section link last scrolled, while it is still the page drawn: a repaint of the same address ("Set as
// scope" re-routes, and the router keeps the reader's place) must not scroll again. Leaving the hub removes that page's
// element, so the next arrival by the link scrolls.
let sectionShown = null; // { hash, element }

// The tools row at the top of a section's box (the box starts with it, no title inside the box) — a hint at the left,
// the section's own control at the right.
const hintOf = (text) => el('span', { class: 'ppr-tx ppr-hint', 'data-one': '', title: text }, text);
const toolsRow = (hint, ...right) => el('div', { class: 'ppr-bar cf-tools' }, hintOf(hint), right.length ? [el('span', { class: 'ppr-sp' }), right] : null);

// A child card with no row of its own (the create forms): the kit's child-card markup (.ppr-open.ppr-child: the band with the
// chevron, the title and its rest, then the body). rowCard() builds this card only under a row, so the hub draws the same classes
// here; the chevron folds the body and leaves the band, as rowCard's does.
let childSeq = 0;
function childCard({ kind, title, rest = null, body }) {
  childSeq += 1;
  const bodyId = `cf-child-${kind}-${childSeq}`;
  const label = [title, rest].filter(Boolean).join(' ');
  const cbody = el('div', { class: 'ppr-cbody', id: bodyId }, body);
  const node = el('div', { class: 'ppr-open ppr-child cf-create-card', 'data-state': 'expanded', 'data-create': kind });
  const chev = el('button', {
    class: 'ppr-chev', type: 'button', 'aria-expanded': 'true', 'aria-controls': bodyId, 'aria-label': `Collapse ${label}`, title: 'Collapse or expand this card',
    onclick: () => {
      const open = chev.getAttribute('aria-expanded') !== 'true';
      chev.setAttribute('aria-expanded', open ? 'true' : 'false');
      chev.setAttribute('aria-label', `${open ? 'Collapse' : 'Expand'} ${label}`);
      cbody.hidden = !open;
      if (open) cbody.removeAttribute('hidden'); else cbody.setAttribute('hidden', '');
      node.setAttribute('data-state', open ? 'expanded' : 'collapsed');
    },
  }, el('span', { 'aria-hidden': 'true' }, '▸'));
  node.append(
    el('div', { class: 'ppr-chead' }, chev,
      el('div', { class: 'ppr-ctitle' }, el('span', { class: 'ppr-tx', 'data-one': '', title: label }, el('b', {}, title), rest ? [' ', el('span', { class: 'rest' }, rest)] : null))),
    cbody);
  return node;
}

// A pane that makes its one read when its tab first shows (rowCard builds a pane the first time its tab opens): "Reading…",
// then what fill() draws from the answer, or one honest line when the read fails.
function readInto(pane, load, fill, what) {
  replace(pane, el('p', { class: 'muted small' }, `Reading ${what}…`));
  Promise.resolve().then(load).then(
    (value) => replace(pane, fill(value)),
    (e) => replace(pane, notice('warning', `Could not read ${what}: ${e?.message ?? e}`)));
}

const facts = (pairs) => el('div', { class: 'ppr-facts' }, pairs.map(([k, v]) => el('div', { class: 'ppr-fact', 'data-fact': k }, el('span', { class: 'ppr-k' }, k), el('div', { class: 'ppr-v' }, v))));

// How many tracked paths of a repo the index refuses by rule (a dot-prefixed component), from GET /api/repos/:id/files, 50 a page.
// The first page names the total; a repo of more than FILE_PAGES_MAX pages is not listed (it says so), a page that fails is recorded.
// -> { refused: n } | { skipped: 'text' } | { error: 'text' }   (exported: the tests drive it)
export const FILE_PAGE_SIZE = 50;
export const FILE_PAGES_MAX = 10;
export async function trackedRefused(repoId) {
  const first = await settled(api.get(`/api/repos/${enc(repoId)}/files?page=1`));
  if (first.error || !first.value || !Array.isArray(first.value.paths)) return { error: first.error?.message ?? 'the file list was not served' };
  const total = Number(first.value.total) || 0;
  const pages = Math.ceil(total / FILE_PAGE_SIZE);
  if (pages > FILE_PAGES_MAX) return { skipped: `more than ${FILE_PAGES_MAX * FILE_PAGE_SIZE} tracked files` };
  const rest = await Promise.all(Array.from({ length: Math.max(0, pages - 1) }, (_, i) => settled(api.get(`/api/repos/${enc(repoId)}/files?page=${i + 2}`))));
  const bad = rest.find((r) => r.error || !r.value || !Array.isArray(r.value.paths));
  if (bad) return { error: bad.error?.message ?? 'a page of the file list was not served' };
  return { refused: refusedTracked([first.value, ...rest.map((r) => r.value)]) };
}

export async function render(container, ctx) {
  const isAdmin = Boolean(ctx.state?.me?.isAdmin);
  const workspaces = await api.get('/api/workspaces');
  const scopeSlug = scopeSlugOf(ctx);
  const scopeWs = scopeSlug && workspaces.some((w) => w.slug === scopeSlug) ? scopeSlug : null; // the workspace in scope, when it exists
  const summaries = {};
  // Three reads more, for the workspace in scope only (the strip, the doors' lines, its card's tabs): its freshness, its role
  // policies and the principals. Each settles on its own; a refused one leaves its tile at "—" and its tab out.
  // Three reads more for the setup checks (sessions and caps: the instance's; role defaults: the scope's).
  const [chartsRead, freshRead, policiesRead, principalsRead, sessionsRead, capsRead, defaultsRead] = await Promise.all([
    scopeWs ? settled(loadOrgCharts(scopeWs, { strict: true })) : null,
    scopeWs ? settled(api.get(`/api/freshness?workspace=${enc(scopeWs)}`)) : null,
    scopeWs ? settled(api.get(`/api/workspaces/${enc(scopeWs)}/role-policies`)) : null,
    settled(api.get('/api/principals')), // Always (the second-admin check is the instance's), once, shared with the strip and the tabs
    settled(api.get('/api/agent-sessions?workspace=all&status=running&includeQuick=1')),
    settled(api.get('/api/instance/session-caps')),
    scopeWs ? settled(api.get(`/api/workspaces/${enc(scopeWs)}/role-defaults`)) : null,
    ...workspaces.map(async (w) => {
      const r = await settled(api.get(`/api/workspaces/${enc(w.slug)}/summary`));
      summaries[w.slug] = r.error ? null : r.value;
    }),
  ]);
  const charts = chartsRead && !chartsRead.error ? chartsRead.value : null; // null: not read, or the read failed
  const freshness = freshRead && !freshRead.error ? freshRead.value : null;
  const policies = policiesRead && !policiesRead.error && Array.isArray(policiesRead.value) ? policiesRead.value : null;
  let principals = principalsRead && !principalsRead.error && Array.isArray(principalsRead.value) ? principalsRead.value : null;
  const principalsRefused = Boolean(principalsRead?.error);
  // A viewer or plain member is answered 403 on the principals, the role policies and the
  // freshness. That is a refusal, not an empty answer: the read is "not read" (a check never goes green on it) and what it would have
  // drawn is left out — People, Agents and Who may do what. The hub never NEEDS the refusal: a 200 (an older daemon) draws as before.
  const viewerRefused = (read) => read?.error?.status === 403;
  // GET /api/principals is open to every member, so a refusal does not say
  // "not allowed". The hub hides People, Agents and the people part of Who may do what from the standing it already knows: /api/me's
  // isAdmin and the per-workspace canMaintain. A Maintainer of the scope (or an administrator) sees them; a Contributor or a viewer does
  // not, and the read the page made is not drawn from or counted. With no scope, a Maintainer of any workspace is the one who may.
  const me = ctx.state?.me ?? null;
  const maintains = (slug) => maintainsIn(me, slug);
  const peopleAllowed = scopeWs != null ? maintains(scopeWs) : maintainsAny(me);
  const policiesDenied = new Set(); // the slugs whose role policies a 403 refused (the scope's read here, the others' in the second stage)
  if (scopeWs && viewerRefused(policiesRead)) policiesDenied.add(scopeWs);
  const rows = configureRows(workspaces, summaries, scopeSlug);
  const goToWorkspace = (slug) => ctx.navigate(`#/workspaces/${slug}`);

  // ---- What the setup checks and the rights tables read (the pure rules are views/configureChecks.js) ----
  const sessions = sessionsRead && !sessionsRead.error && Array.isArray(sessionsRead.value) ? sessionsRead.value : null;
  const caps = capsRead && !capsRead.error ? capsRead.value : null;
  const defaults = defaultsRead && !defaultsRead.error && Array.isArray(defaultsRead.value) ? defaultsRead.value : null;
  // second stage, once the first answered: the tracked paths of each repo that reads "changed" (to leave out the paths the index
  // refuses by rule), and the role policies of each other workspace where a session runs. A read that fails is recorded, never skipped.
  const refused = {};
  const policiesBy = scopeWs && policies ? { [scopeWs]: policies } : {};
  await Promise.all([
    ...(freshness?.repos ?? []).filter((r) => (r.changedCount ?? 0) > 0 && r.repoId != null).map(async (r) => { refused[r.repoId] = await trackedRefused(r.repoId); }),
    ...rows.filter((r) => r.state !== 'unknown' && r.running > 0 && !(r.slug in policiesBy)).map(async (r) => {
      const got = await settled(api.get(`/api/workspaces/${enc(r.slug)}/role-policies`));
      policiesBy[r.slug] = got.error || !Array.isArray(got.value) ? null : got.value;
      if (viewerRefused(got)) policiesDenied.add(r.slug);
    }),
  ]);
  const shownPrincipals = peopleAllowed ? principals : null; // what the page may draw, name or count of the people
  const checks = setupChecks({ isAdmin, scope: scopeWs, rows, freshness, refused, principals: shownPrincipals, policies, sessions, caps, policiesBy, defaults });
  const checksSum = checksSummary(checks);
  const peopleTable = peopleRights(shownPrincipals, rows.map((r) => r.slug));
  const rolesTable = rolesRights(policies, sessions ? runningByPolicy(sessions.filter((s) => s.workspaceSlug === scopeWs), policies) : null);

  // ---- the create forms: the shared createForms cards (unchanged), each in a child card at the top of the Workspaces section ----
  const createSlot = el('div', { class: 'configure-create' });
  let creating = null; // null | 'workspace' | 'project'
  let repoWorkspace = workspaces.find((w) => w.slug === scopeSlug)?.slug ?? workspaces[0]?.slug ?? null;

  function drawCreate() {
    if (!isAdmin || !creating) { replace(createSlot); return; }
    const close = () => { creating = null; drawCreate(); };
    if (creating === 'workspace') {
      replace(createSlot, childCard({
        kind: 'workspace', title: '+ New workspace', rest: 'a container for repos, members and work',
        body: newWorkspaceCard(close, (ws) => { close(); goToWorkspace(ws.slug); }),
      }));
      return;
    }
    if (!repoWorkspace) {
      replace(createSlot, childCard({ kind: 'project', title: '+ Register repo', body: emptyState({ text: 'Create a workspace first — a repo is registered into one.' }) }));
      return;
    }
    const picker = el('select', { 'aria-label': 'Register the repo in workspace' },
      workspaces.map((w) => el('option', { value: w.slug }, w.slug)));
    picker.value = repoWorkspace;
    picker.addEventListener('change', () => { repoWorkspace = picker.value; drawCreate(); });
    const cardNode = newProjectCard(repoWorkspace, close, ({ wsSlug }) => { close(); goToWorkspace(wsSlug); });
    replace(createSlot, childCard({
      kind: 'project', title: '+ Register repo', rest: `into ${repoWorkspace}`,
      body: [workspaces.length > 1 ? el('div', { class: 'form-row' }, el('label', {}, 'In workspace ', picker)) : null, cardNode],
    }));
  }
  const toggle = (which) => { creating = creating === which ? null : which; drawCreate(); };

  // ---- the Workspaces section: one line per workspace, grouped; a line opens in place ----
  // The opened card: the band (name, state, Open workspace, Set as scope, Workspace settings for an admin), then the tabs Summary,
  // Repos, Agents, People — one read each when the tab first opens. For the workspace in scope its role policies and the principals
  // were read with the page and are used as they are; a read the server refused there leaves its tab out.
  let principalsLoad = null; // one principals read for every card that opens its People tab, when the page did not read them
  const loadPrincipals = () => {
    if (principals) return Promise.resolve(principals);
    principalsLoad ??= api.get('/api/principals').then((v) => { principals = Array.isArray(v) ? v : []; return principals; }, (e) => { principalsLoad = null; throw e; });
    return principalsLoad;
  };
  const changedOf = (repoId) => freshness?.repos?.find((x) => x.repoId === repoId)?.changedCount ?? null;

  function summaryPane(r) {
    const c = r.slug === scopeWs && policies ? policyCounts(policies) : null;
    const dash = (v, f = (x) => fmtCount(x)) => (v == null ? '—' : f(v));
    const out = [facts([
      ['Repos', r.state === 'unknown' ? '—' : `${fmtCount(r.repos)}${r.vaults ? ` · ${fmtCount(r.vaults)} vault` : ''}`],
      ['Files tracked', dash(r.files)],
      ['Plans', r.plans == null ? '—' : `${fmtCount(r.plans)} active · ${fmtCount(r.drafts)} draft`],
      ['Tasks open', dash(r.tasks)],
      ['Sessions', r.state === 'unknown' ? '—' : `${fmtCount(r.running)} running${r.needsYou ? ` · ${fmtCount(r.needsYou)} need${r.needsYou === 1 ? 's' : ''} you` : ''}`],
      ['Members', fmtCount(r.members)],
      ...(c ? [['Roles', `${fmtCount(c.roles)} · ${plural(c.variants, 'variant', 'variants')}`]] : []),
    ])];
    if (r.state === 'unknown') out.push(notice('warning', `The summary of ${r.slug} could not be read.`));
    if (r.slug === scopeWs && freshness) {
      const stale = (freshness.repos ?? []).filter((x) => (x.changedCount ?? 0) > 0);
      const n = freshness.totals?.changedCount ?? 0;
      if (n > 0) {
        out.push(notice('warning', `${plural(n, 'file', 'files')} of `, stale.map((x, i) => [i ? ', ' : '', el('code', {}, x.repo)]),
          ' changed on disk since the last index.'));
      }
    }
    return out;
  }

  function reposPane(r) {
    return (list) => {
      const repos = (Array.isArray(list) ? list : []).slice().sort((a, b) => (b.files ?? 0) - (a.files ?? 0));
      if (!repos.length) return emptyState({ text: `No repo is registered in ${r.slug} yet.` });
      const shown = repos.slice(0, 6);
      return [
        table([{ text: 'Repo' }, { text: 'Files tracked', num: true }, { text: 'Freshness' }],
          shown.map((x) => {
            const changed = r.slug === scopeWs ? changedOf(x.id) : null;
            return el('tr', { 'data-repo': x.repoKey },
              el('td', {}, el('span', { class: 'mono' }, x.repoKey)),
              el('td', { class: 'num' }, x.files == null ? '—' : fmtCount(x.files)),
              el('td', { class: 'muted' }, r.slug !== scopeWs || !freshness ? 'not read here' : changed ? `${fmtCount(changed)} changed` : 'fresh'));
          })),
        el('p', { class: 'muted small cf-more' },
          el('a', { href: `#/workspaces/${r.slug}` }, repos.length > shown.length ? `all ${fmtCount(repos.length)} repos` : 'the workspace page'),
          ` · ${repos.length > shown.length ? `the ${fmtCount(shown.length)} largest of ${fmtCount(repos.length)}` : plural(repos.length, 'repo', 'repos')} · the list, register and re-index are on the workspace page`),
      ];
    };
  }

  function agentsPane(r) {
    return (list) => {
      const roles = Array.isArray(list) ? list : [];
      if (!roles.length) return emptyState({ text: `No role policy in ${r.slug} yet.` });
      const c = policyCounts(roles);
      return [
        el('p', { class: 'ppr-lead' }, `${plural(c.roles, 'role', 'roles')} · ${plural(c.variants, 'variant', 'variants')} · ${fmtCount(c.gateBearing)} gate-bearing`),
        el('div', { class: 'chip-row cf-roles' }, roles.map((p) => el('span', { class: `ppr-chip${p.gateBearing ? ' prov' : ''}`, 'data-policy': p.policyKey, title: p.gateBearing ? 'gate-bearing' : null },
          p.displayName || p.policyKey, ' ', el('b', {}, String(Array.isArray(p.variants) ? p.variants.length : 0))))),
        isAdmin ? el('p', { class: 'muted small cf-more' }, el('a', { href: `#/workspaces/${r.slug}` }, 'Roles and variants'), ' · the Agents panel of the workspace page') : null,
      ];
    };
  }

  function peoplePane(r) {
    return (list) => {
      const people = workspacePeople(list, r.slug);
      return [
        people.length
          ? el('div', { class: 'cf-people' }, people.map((p) => el('div', { class: 'cf-person', 'data-principal': p.slug },
            el('b', {}, p.label), ' ', el('span', { class: 'mono muted' }, p.slug), ' ',
            el('span', { class: 'muted' }, p.isAdmin ? 'instance admin' : p.canWrite ? 'can write' : 'read only'))))
          : emptyState({ text: `No principal has a membership in ${r.slug}.` }),
        el('p', { class: 'muted small cf-more' }, el('a', { href: '#/settings/members' }, 'Members & roles'), ' · an instance admin sees every workspace without a membership'),
      ];
    };
  }

  function workspaceTabs(r) {
    const isScope = r.slug === scopeWs;
    const tabs = [{ key: 'sum', label: 'Summary', build: () => summaryPane(r) }];
    tabs.push({
      key: 'repos', label: 'Repos', count: r.state === 'unknown' ? null : r.repos,
      build: (pane) => readInto(pane, () => api.get(`/api/workspaces/${enc(r.slug)}/repos`), reposPane(r), `the repos of ${r.slug}`),
    });
    if (maintains(r.slug) && !(isScope && policiesRead?.error) && !policiesDenied.has(r.slug)) { // the role policies are a Maintainer's
      tabs.push({
        key: 'agents', label: 'Agents', count: isScope && policies ? policies.length : null,
        build: (pane) => readInto(pane, () => (isScope && policies ? policies : api.get(`/api/workspaces/${enc(r.slug)}/role-policies`)), agentsPane(r), `the role policies of ${r.slug}`),
      });
    }
    if (maintains(r.slug) && !principalsRefused) {
      tabs.push({
        key: 'people', label: 'People', count: principals ? workspacePeople(principals, r.slug).length : null,
        build: (pane) => readInto(pane, loadPrincipals, peoplePane(r), 'the members'),
      });
    }
    return tabs;
  }

  const keyOf = (slug) => el('span', { class: 'cf-key' }, slug);
  function workspaceItem(r) {
    const line = r.state === 'unknown'
      ? `${plural(r.members, 'member', 'members')} · the summary was not read`
      : `${plural(r.repos, 'repo', 'repos')} · ${plural(r.plans ?? 0, 'active plan', 'active plans')} · ${plural(r.members, 'member', 'members')}`;
    const rest = [r.label !== r.slug ? r.label : null, r.current ? 'the scope ✓' : null].filter(Boolean).join(' · ') || null;
    const actions = [
      el('button', { class: 'btn btn-small btn-primary', type: 'button', 'data-act': 'open', onclick: () => goToWorkspace(r.slug) }, 'Open workspace'),
      el('button', {
        class: 'btn btn-small', type: 'button', 'data-act': 'scope', title: 'Make this workspace the scope of the pages that follow the scope',
        onclick: () => setAsScope(ctx, r.slug),
      }, 'Set as scope'),
      isAdmin ? el('a', { class: 'btn btn-small', href: `#/settings/workspace/${r.slug}`, 'data-act': 'settings' }, 'Workspace settings') : null,
    ].filter(Boolean);
    const item = rowCard({
      id: `ws-${r.slug}`, ord: r.label.slice(0, 1).toUpperCase(), title: keyOf(r.slug), rest, line,
      chip: stateChip(r), when: r.current ? 'scope' : null, state: STATE_EDGE[r.state] ?? null,
      card: {
        title: keyOf(r.slug), // a node of its own: one node cannot stand in the line and in the band
        rest: r.current ? 'the workspace in scope' : (r.label !== r.slug ? r.label : null),
        chips: [stateChip(r)], actions, tabs: workspaceTabs(r),
      },
    });
    item.row.classList.add('cf-row');
    item.row.setAttribute('data-slug', r.slug);
    return item;
  }

  const items = new Map(rows.map((r) => [r.slug, workspaceItem(r)]));
  let grouping = 'state';
  const groupsSlot = el('div', { class: 'cf-groups' });
  const seg = el('span', { class: 'ppr-seg cf-seg', role: 'group', 'aria-label': 'Group the workspaces' },
    GROUPINGS.map((g) => el('button', {
      class: 'ppr-seg-btn', type: 'button', 'data-group-by': g, 'aria-pressed': g === grouping ? 'true' : 'false',
      title: g === 'state' ? 'Needs you, Working, Idle' : 'one list, A to Z',
      onclick: () => { grouping = g; drawGroups(); },
    }, `by ${g}`)));
  function drawGroups() {
    for (const b of seg.querySelectorAll('button')) b.setAttribute('aria-pressed', b.getAttribute('data-group-by') === grouping ? 'true' : 'false');
    replace(groupsSlot, workspaceGroups(rows, grouping).map((g) => rowGroup({
      key: g.key, title: g.title, count: g.rows.length, why: g.why, dot: g.dot,
      right: g.key === 'working' ? plural(g.rows.reduce((n, r) => n + r.running, 0), 'session', 'sessions') : null,
      rows: g.rows.map((r) => items.get(r.slug)), // the same items: a line opened under one grouping is still open under the other
    })));
  }
  drawGroups();

  function workspacesBody() {
    if (!rows.length) {
      return el('div', { class: 'card st-card cf-workspaces' },
        createSlot,
        emptyState({
          text: isAdmin
            ? 'No workspaces yet — use "+ New workspace" above to create one.'
            : 'No workspaces yet. Ask an administrator to add you to one — you only see workspaces you belong to.',
        }));
    }
    return el('div', { class: 'card st-card cf-workspaces' },
      toolsRow('one line each · a line opens the workspace in place · Open and Set as scope are in its card', seg),
      createSlot,
      groupsSlot);
  }

  // ---- Orchestrator and More to configure: a header bar, then a framed box holding the doors ----
  // A door is card() + cardGrid() as built; its label is a small key above the title (as drawn), no longer a .chip: a chip is a
  // control, and a control may sit under one frame only (the card system's depth rule) — the door is that frame, the box the second.
  const doorGrid = (list, lines = null) => cardGrid(list.map((c) => {
    const node = card({
      title: c.title, href: c.href, body: el('p', { class: 'muted small' }, c.sub),
      foot: lines?.[c.id] ? el('span', { class: 'cf-door-line', 'data-line': c.id }, lines[c.id]) : null,
    });
    node.classList.add('cf-door');
    node.setAttribute('data-door', c.id);
    node.prepend(el('span', { class: 'cf-door-key' }, c.label));
    return node;
  }));
  const orchestratorList = orchestratorCards({ workspace: scopeWs, isAdmin, charts });
  const moreList = hubCards({ workspace: scopeWs, isAdmin });
  const lines = doorLines({ rows, scope: scopeWs, freshness, principals: shownPrincipals, peopleHidden: !peopleAllowed, me });
  const orchestratorBody = () => el('div', { class: 'cf-doors' },
    toolsRow('cards into pages that exist · nothing new is stored'), doorGrid(orchestratorList));
  const cardsBody = () => el('div', { class: 'cf-doors' },
    toolsRow('each card opens a page that exists · its last line is read with this page'), doorGrid(moreList, lines));

  // ---- Setup checks (SITE-configure-next-setup.html): seven one-line checks; red and look first, green folded ----
  const BADGE = { red: 'critical', look: 'warning', green: 'good' };
  const EDGE = { red: 'failed', look: 'blocked', green: 'done' };
  function checkRow(c) {
    return el('div', { class: 'ui-rc-item' },
      el('div', { class: `ui-rc-row cf-flat cf-check s-${EDGE[c.state]}`, 'data-check': c.id, 'data-state': c.state, 'data-not-read': c.notRead ? 'true' : null },
        el('span', { class: 'ppr-c cf-check-s' }, badge(BADGE[c.state], c.notRead ? 'not read' : c.state)),
        el('span', { class: 'ppr-t cf-check-what' }, el('b', {}, c.what)),
        el('span', { class: 'ppr-c cf-check-found', 'data-found': '' }, c.found),
        el('span', { class: 'ppr-c cf-check-act' }, c.act ? el('a', { class: 'btn btn-small', href: c.act.href, 'data-act': 'fix' }, c.act.label) : null)));
  }
  function checksBody() {
    const { attention, green } = checkGroups(checks, { isAdmin });
    return el('div', { class: 'card st-card cf-checks' },
      toolsRow('what a careful admin checks by hand across several pages, computed here · each line names the one page that fixes it'),
      attention.length
        ? rowGroup({ key: 'look', title: 'To look at', count: attention.length, why: 'red = wrong now · look = works, but one accident from trouble · not read = a read failed', dot: 'warn', rows: attention.map(checkRow) })
        : el('div', { class: 'cf-calm', 'data-calm': '' }, el('b', {}, 'Nothing to look at'), ` All ${checks.length} checks are green. The list is folded below.`),
      green.length ? rowGroup({ key: 'green', title: 'Green', count: green.length, why: 'checked and fine', dot: 'good', open: false, rows: green.map(checkRow) }) : null);
  }

  // ---- Who may do what: the people table and the agent-roles table, side by side under one heading; nothing in them edits ----
  const CELL = {
    write: { glyph: '✓', title: 'reads and writes', cls: 'cf-yes' }, read: { glyph: 'r', title: 'reads only', cls: 'muted' }, none: { glyph: '–', title: 'no access', cls: 'cf-no' },
    yes: { glyph: '✓', title: 'yes', cls: 'cf-yes' }, no: { glyph: '–', title: 'no', cls: 'cf-no' }, gate: { glyph: '✓ gate', title: 'after the gate', cls: 'cf-yes' },
    unknown: { glyph: '—', title: 'not read: this server\'s role rows carry no capabilities', cls: 'muted' },
  };
  const cell = (kind, extra = '') => {
    const c = CELL[kind] ?? CELL.unknown;
    return el('td', { class: 'cf-m' }, el('span', { class: c.cls, title: c.title, role: 'img', 'aria-label': c.title }, `${c.glyph}${extra}`));
  };
  function peopleSection() {
    const slugs = rows.map((r) => r.slug);
    if (!peopleTable) {
      const why = viewerRefused(principalsRead) ? 'the members are shown to an administrator only' : 'the members could not be read';
      return [el('span', { class: 'cf-sub' }, 'People · where each reads (r) and writes (✓)'), notice('warning', `Not read: ${why}, so who may do what in the workspaces is not shown.`)];
    }
    return [
      el('span', { class: 'cf-sub' }, 'People · where each reads (r) and writes (✓)'),
      table([{ text: 'Person' }, { text: 'Standing' }, ...slugs.map((s) => ({ text: s, cls: 'cf-m' }))],
        peopleTable.rows.map((p) => el('tr', { 'data-person': p.slug },
          el('td', { class: 'nm' }, el('b', { class: 'cf-key' }, p.label)), el('td', { class: 'sub' }, p.standing), ...slugs.map((s) => cell(p.cells[s]))))),
    ];
  }
  function rolesSection() {
    const head = scopeWs ? `Agent roles in ${scopeWs} · what each may do (the number after ✓ is how deep it may delegate)` : 'Agent roles · what each may do';
    if (!scopeWs) return [el('span', { class: 'cf-sub' }, head), emptyState({ text: 'No workspace is in scope: set one as the scope to read its agent roles.' })];
    if (!rolesTable) return [el('span', { class: 'cf-sub' }, head), notice('warning', `Not read: the role policies of ${scopeWs} could not be read.`)];
    if (!rolesTable.length) return [el('span', { class: 'cf-sub' }, head), emptyState({ text: `No role policy in ${scopeWs} yet.` })];
    return [
      el('span', { class: 'cf-sub' }, head),
      table([{ text: 'Role · variants' }, ...['launches others', 'messages users', 'reads all transcripts', 'launches metered', 'closes a task', 'merges', 'interrupts'].map((text) => ({ text, cls: 'cf-m' })), { text: 'running', num: true }],
        rolesTable.map((r) => el('tr', { 'data-role': r.key },
          el('td', { class: 'nm' }, el('b', {}, r.name), r.variants.length ? [' ', el('span', { class: 'muted' }, r.variants.join(' · '))] : null),
          cell(r.launches.on, r.launches.on === 'yes' && r.launches.depth != null ? ` ${r.launches.depth}` : ''),
          cell(r.messages), cell(r.transcripts), cell(r.metered), cell(r.closes), cell(r.merges), cell(r.interrupts),
          el('td', { class: 'num', title: r.running == null ? 'the running sessions could not be read' : null }, r.running == null ? '—' : r.running ? fmtCount(r.running) : '—')))),
    ];
  }
  const rightsBody = () => el('div', { class: 'card st-card cf-rights-box' },
    toolsRow('people and agent roles side by side: both act in a workspace, and they are set on different pages'),
    peopleSection(), rolesSection(),
    el('p', { class: 'muted small cf-more cf-read' }, 'Read-only: nothing here changes a right. A person is changed on ', el('a', { href: '#/settings/members' }, 'Members & roles'),
      isAdmin && scopeWs ? [', a role on its ', el('a', { href: `#/settings/workspace/${scopeWs}` }, 'Workspace settings')] : null, '.'));

  // Who may do what is the people table beside the agent-roles table. The principals are for an
  // administrator only, a Maintainer keeps the role policies: a refused principals read leaves the roles part standing and marks the
  // people part "not read"; the section is left out only when there is no role part to show — the scope's role policies refused (403,
  // a viewer), or not readable, or no scope at all.
  // The principals read is open, so the standing decides first — a non-Maintainer has neither part to see.
  const rightsHidden = !peopleAllowed || (scopeWs != null && policiesDenied.has(scopeWs)) || (viewerRefused(principalsRead) && !(scopeWs != null && rolesTable));
  const panels = [
    { id: 'checks', title: 'Setup checks', icon: 'check', keepMounted: true, mount(body) { replace(body, checksBody()); } },
    ...(rightsHidden ? [] : [{ id: 'rights', title: 'Who may do what', icon: 'group', keepMounted: true, mount(body) { replace(body, rightsBody()); } }]),
    { id: 'workspaces', title: 'Workspaces', icon: 'dashboard', keepMounted: true, mount(body) { replace(body, workspacesBody()); } },
    { id: 'orchestrator', title: 'Orchestrator', icon: 'terminal', keepMounted: true, mount(body) { replace(body, orchestratorBody()); } },
    { id: 'more', title: 'More to configure', icon: 'settings', keepMounted: true, mount(body) { replace(body, cardsBody()); } },
  ];

  const page = panelPage({
    ctx, key: HUB_PAGE_KEY, v2: true, // The card ladder
    header: {
      crumbs: [{ label: 'Configure' }],
      title: 'Configure',
      sub: 'Workspaces, members, devices, vaults, the organisation charts and the instance settings. Each workspace is one line that opens in place; each card below it is a door into a page that exists.',
      actions: isAdmin ? [
        el('button', { class: 'btn btn-small', type: 'button', 'data-act': 'register-repo', onclick: () => toggle('project') }, '+ Register repo'),
        el('button', { class: 'btn btn-primary btn-small', type: 'button', 'data-act': 'new-workspace', onclick: () => toggle('workspace') }, '+ New workspace'),
      ] : [],
    },
    panels,
    // Two columns: Workspaces the main stack, Orchestrator and More to configure the side one,
    // from a 1900 px window while the page itself is at least 1200 px wide (page.js data-columns; style.css block CONFIGURE-STACKS).
    columns: { detail: ['orchestrator', 'more'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX },
  });
  page.element.classList.add('configure-page', 'st-page', 'ui-stacks-main-side'); // st-page: the page-rule scope
  // the strip, full width between the header and the section buttons (none on an empty hub, as drawn)
  if (rows.length) {
    const bar = page.element.querySelector('.ui-panel-page-bar');
    page.element.insertBefore(glance(hubGlance({ rows, scope: scopeWs, isAdmin, freshness, policies, principals: shownPrincipals, peopleHidden: !peopleAllowed }), { label: 'Configure at a glance' }), bar);
  }
  const counted = workspaceGroups(rows, 'state').map((g) => `${fmtCount(g.rows.length)} ${g.key === 'unknown' ? 'not read' : g.title.toLowerCase()}`);
  page.setSummary('checks', checksSum.text);
  page.setSummary('rights', `${peopleTable ? plural(peopleTable.rows.length, 'person', 'people') : 'people not read'} · ${rolesTable ? plural(rolesTable.length, 'agent role', 'agent roles') : 'roles not read'}`);
  page.setSummary('workspaces', counted.length ? counted.join(' · ') : 'none yet');
  page.setSummary('orchestrator', plural(orchestratorList.length, 'card', 'cards'));
  page.setSummary('more', plural(moreList.length, 'card', 'cards'));

  // #/configure?section=orchestrator — the panel is open on every draw of that address; the scroll happens once.
  const section = hubSection(ctx.hash);
  if (section) {
    openForThisVisit(page, section);
    const repaint = sectionShown?.hash === ctx.hash && sectionShown.element.isConnected === true;
    sectionShown = { hash: ctx.hash, element: page.element };
    if (!repaint) {
      const panel = [...page.element.querySelectorAll('section')].find((s) => s.getAttribute('data-panel-id') === section);
      // The router attaches this view's node after render() returns (app.js route()): scroll on the frame after that.
      const later = typeof requestAnimationFrame === 'function' ? requestAnimationFrame : setTimeout;
      later(() => scrollToPanel(page, panel));
    }
  }
  return mountPage(container, page);
}

// --- Vaults & links ------------------------------------------------------------------------------------
//
// The Vaults & links page: a strip of four tiles (Links, Vault repos, Vault freshness, Could not read); the tables stay (the reader compares columns), each in a
// box that starts with its tools row (no title inside a box); Workspace links with From, Reads, What it gives, Linked by, Since (the
// last two leave first when narrow); Repo links (admin: list, add, remove) between them and
// the vaults, the same requests as before; Vault repos with a Freshness column read from GET /api/freshness?workspace= (one read per
// workspace that holds a vault repo; a refused read says "not read"); the new section What a link does, in the workspace page's words,
// the side stack of two (columns.detail). A workspace that could not be read is a tile and one line above the
// sections, not a notice above everything.

// head: [{ text, num?, cls? }] -> the table; `cls` marks an optional column (cf-opt-1 leaves first, then cf-opt-2: style.css CONFIGURE-LINKS).
function table(head, body) {
  return el('div', { class: 'cf-tblwrap' }, el('table', {},
    el('thead', {}, el('tr', {}, head.map((h) => el('th', { class: [h.num ? 'num' : null, h.cls ?? null].filter(Boolean).join(' ') || null }, h.text)))),
    el('tbody', {}, body)));
}
const wsLink = (slug, label) => el('a', { href: `#/workspaces/${slug}`, class: 'cf-key', title: label && label !== slug ? label : null }, slug);
const sinceCell = (iso, cls) => el('td', { class: `sub ${cls}`, title: iso ?? null }, iso ? fmtAgo(iso) : '—');

export async function renderLinks(container, ctx) {
  const isAdmin = Boolean(ctx.state?.me?.isAdmin);
  const workspaces = await api.get('/api/workspaces');
  const perWorkspace = await Promise.all(workspaces.map(async (w) => {
    // The repo-links list is admin only on the server: a member does not ask for it.
    const [links, repos, repoLinks] = await Promise.all([
      settled(api.get(`/api/workspaces/${enc(w.slug)}/links`)),
      settled(api.get(`/api/workspaces/${enc(w.slug)}/repos`)),
      isAdmin ? settled(api.get(`/api/workspaces/${enc(w.slug)}/repo-links`)) : Promise.resolve({ value: [] }),
    ]);
    // The freshness of the workspace's vault repos, asked only where one exists (the Freshness page's own read).
    const hasVault = (repos.value ?? []).some((r) => isVaultRepo(r.repoKey));
    const fresh = hasVault ? await settled(api.get(`/api/freshness?workspace=${enc(w.slug)}`)) : null;
    return {
      slug: w.slug, label: w.label, links: links.value ?? [], repos: repos.value ?? [], repoLinks: repoLinks.value ?? [],
      failed: Boolean(links.error || repos.error), repoLinksFailed: Boolean(repoLinks.error),
      freshness: fresh && !fresh.error ? fresh.value : null,
    };
  }));
  const links = linkRows(perWorkspace);
  const vaults = vaultRows(perWorkspace);
  const repoLinks = repoLinkRows(perWorkspace);
  const failed = perWorkspace.filter((w) => w.failed);
  const repoLinksFailed = perWorkspace.filter((w) => w.repoLinksFailed);
  const repoCountOf = (slug) => { const w = perWorkspace.find((x) => x.slug === slug); return w && !w.failed ? w.repos.length : null; };
  // After a repo link is added or removed: the router's refresh (it tears this page down), else a re-render in place.
  const rerender = async () => {
    if (typeof ctx.refresh === 'function') { ctx.refresh(); return; }
    page.destroy();
    await renderLinks(container, ctx);
  };

  // Each box starts with its tools row (a hint, no title); the table is the box's content. One leaf card per box.
  const linksBody = () => el('div', { class: 'card st-card cf-links' },
    toolsRow('a table: the reader compares who reads whom'),
    links.length
      ? table([{ text: 'From' }, { text: 'Reads' }, { text: 'What it gives' }, { text: 'Linked by', cls: 'cf-opt-2' }, { text: 'Since', cls: 'cf-opt-1' }],
        links.map((l) => {
          const n = repoCountOf(l.to);
          return el('tr', { 'data-from': l.from, 'data-to': l.to },
            el('td', {}, wsLink(l.from, l.fromLabel)),
            el('td', {}, wsLink(l.to, l.toLabel)),
            el('td', { class: 'sub cf-gives' }, linkSentence(l.from, l.to), n == null ? null : el('span', { class: 'muted' }, ` · ${plural(n, 'repo', 'repos')}`)),
            el('td', { class: 'sub cf-opt-2' }, l.createdBy ?? '—'),
            sinceCell(l.createdAt, 'cf-opt-1'));
        }))
      : emptyState({ text: 'No workspace is linked to another one yet. A link is added on a workspace’s page, under Links to other workspaces.' }));

  const vaultsBody = () => el('div', { class: 'card st-card cf-vaults' },
    toolsRow('a repo whose key is "vault" or ends in "-vault"'),
    vaults.length
      ? table([{ text: 'Vault' }, { text: 'Workspace' }, { text: 'Files', num: true }, { text: 'Symbols', num: true, cls: 'cf-opt-1' }, { text: 'Freshness' }, { text: '' }],
        vaults.map((v) => el('tr', { 'data-repo': `${v.wsSlug}/${v.repoKey}` },
          el('td', {}, el('span', { class: 'mono' }, v.repoKey), v.label !== v.repoKey ? el('span', { class: 'muted' }, ` ${v.label}`) : null),
          el('td', {}, el('a', { href: `#/workspaces/${v.wsSlug}` }, v.wsSlug)),
          el('td', { class: 'num' }, v.files == null ? '—' : fmtCount(v.files)),
          el('td', { class: 'num cf-opt-1' }, v.symbols == null ? '—' : fmtCount(v.symbols)),
          el('td', { class: v.freshness ? 'sub' : 'sub muted', 'data-cell': 'freshness' }, freshnessText(v.freshness)),
          el('td', {}, v.id != null ? el('a', { href: `#/repos/${v.id}/browse` }, 'Browse files') : null))))
      : emptyState({ text: 'No vault repo yet. A repo whose key is "vault" (or ends in "-vault") shows here.' }));

  // One repo of another workspace. The add row is an admin's: From (a workspace) + Repo (of another workspace).
  const status = el('div', { class: 'cf-repo-link-status', role: 'status' });
  const addRow = () => {
    const fromSelect = el('select', { class: 'sort-select', 'aria-label': 'From workspace', 'data-field': 'from' },
      perWorkspace.map((w) => el('option', { value: w.slug }, w.slug)));
    const scoped = scopeSlugOf(ctx);
    fromSelect.value = perWorkspace.some((w) => w.slug === scoped) ? scoped : (perWorkspace[0]?.slug ?? '');
    const repoSelect = el('select', { class: 'sort-select', 'aria-label': 'Repo', 'data-field': 'repo' });
    const fillRepos = () => {
      const choices = linkableRepos(perWorkspace, fromSelect.value);
      replace(repoSelect, choices.length ? choices.map((r) => el('option', { value: r.name }, r.name)) : el('option', { value: '' }, 'no repo to link'));
      repoSelect.value = choices[0]?.name ?? '';
    };
    fromSelect.addEventListener('change', fillRepos);
    fillRepos();
    const add = el('button', {
      class: 'btn btn-small', type: 'button', 'data-act': 'add-repo-link',
      async onClick() {
        if (!repoSelect.value) return;
        add.disabled = true;
        try {
          await api.post(`/api/workspaces/${enc(fromSelect.value)}/repo-links`, { repo: repoSelect.value });
          await rerender();
        } catch (e) {
          add.disabled = false;
          replace(status, notice('error', e?.message ?? String(e)));
        }
      },
    }, 'Link repo');
    return el('div', { class: 'cf-repo-link-add' },
      el('span', { class: 'muted' }, 'From '), fromSelect, el('span', { class: 'muted' }, ' see the files of '), repoSelect, ' ', add);
  };
  const removeButton = (r) => el('button', {
    class: 'btn btn-small', type: 'button', 'data-act': 'remove-repo-link', title: `Remove ${r.from} -> ${r.repo}`,
    async onClick(ev) {
      const btn = ev.currentTarget;
      if (btn) btn.disabled = true;
      try {
        await api.del(`/api/workspaces/${enc(r.from)}/repo-links/${enc(String(r.repoId))}`);
        await rerender();
      } catch (e) {
        if (btn) btn.disabled = false;
        replace(status, notice('error', e?.message ?? String(e)));
      }
    },
  }, 'Remove');
  const repoLinksBody = () => el('div', { class: 'card st-card cf-repo-links' },
    toolsRow('files only · an administrator lists, adds and removes'),
    el('p', { class: 'muted small cf-repo-links-lead' }, 'A workspace sees the files and symbols of one repo of another workspace — never that workspace’s memories, plans, journals or settings, and never its other repos.'),
    repoLinksFailed.length ? notice('warning', `Could not read the repo links of ${repoLinksFailed.map((w) => w.slug).join(', ')}.`) : null,
    !isAdmin
      ? emptyState({ text: 'Only an administrator can list the repo links.' })
      : repoLinks.length
      ? table([{ text: 'From' }, { text: 'Repo' }, { text: 'Of workspace' }, { text: 'Created by', cls: 'cf-opt-2' }, { text: 'Created', cls: 'cf-opt-1' }, { text: '' }],
        repoLinks.map((r) => el('tr', { 'data-from': r.from, 'data-repo': r.repo },
          el('td', {}, wsLink(r.from, r.fromLabel)),
          el('td', {}, el('span', { class: 'mono' }, r.repo), r.repoId != null ? [' ', el('a', { href: `#/repos/${r.repoId}/browse` }, 'Browse files')] : null),
          el('td', {}, r.workspace ? el('span', { class: 'mono' }, r.workspace) : '—'),
          el('td', { class: 'cf-opt-2' }, r.createdBy ?? '—'),
          sinceCell(r.createdAt, 'cf-opt-1'),
          el('td', {}, removeButton(r)))))
      : emptyState({ text: 'No workspace links a single repo yet.' }),
    isAdmin ? addRow() : null,
    status);

  // What a link does: the workspace page's own words (views/workspace.js, Links), with the first link as the example.
  const eg = links[0] ?? { from: 'one workspace', to: 'another' };
  const whatBody = () => el('div', { class: 'card st-card cf-what' },
    toolsRow('the rule, in the workspace page’s own words'),
    el('dl', { class: 'cf-brief' },
      el('dt', {}, 'Reads'), el('dd', {}, 'Reads from a workspace reach its own repos only; a link adds the target workspace’s repos read-only and rank-discounted.'),
      el('dt', {}, 'Direction'), el('dd', {}, `One way. ${eg.from} → ${eg.to} does not let ${eg.to} read ${eg.from}.`),
      el('dt', { class: 'no' }, 'Does not chain'), el('dd', {}, `If ${eg.to} linked a third workspace, ${eg.from} would not see it through ${eg.to}.`),
      el('dt', {}, 'Who'), el('dd', {}, 'An admin adds and removes a link, on the page of the workspace that reads. A repo link is added and removed here, under Repo links.')));

  const panels = [
    { id: 'links', title: 'Workspace links', icon: 'hub', keepMounted: true, mount(body) { replace(body, linksBody()); } },
    { id: 'repolinks', title: 'Repo links', icon: 'folder', keepMounted: true, mount(body) { replace(body, repoLinksBody()); } },
    { id: 'vaults', title: 'Vault repos', icon: 'book', keepMounted: true, mount(body) { replace(body, vaultsBody()); } },
    { id: 'what', title: 'What a link does', icon: 'help', keepMounted: true, mount(body) { replace(body, whatBody()); } },
  ];
  const page = panelPage({
    ctx, key: 'configure-links', v2: true, // The card ladder
    header: {
      crumbs: [{ label: 'Configure', onClick: () => ctx.navigate('#/configure') }, { label: 'Vaults & links' }],
      title: 'Vaults & links',
      sub: 'Every workspace link, every repo link and every vault repo on this instance. A vault is a repo whose key is "vault" or ends in "-vault": a naming rule, nothing in the data marks it. A workspace link is added and removed on the workspace page; a repo link here.',
    },
    panels,
    // Two columns: the tables the main stack, What a link does the side one; from a 1900 px window
    // while the page is at least 1200 px wide (style.css block CONFIGURE-STACKS). A hidden side section gives its width back.
    columns: { detail: ['what'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX },
  });
  page.element.classList.add('configure-page', 'st-page', 'ui-stacks-main-side'); // st-page: the page-rule scope
  // the strip, between the header and the section bar; none when there is nothing to count (the drawn empty state)
  if (links.length || vaults.length || repoLinks.length || failed.length) {
    const bar = page.element.querySelector('.ui-panel-page-bar');
    page.element.insertBefore(glance(linksGlance({ links, repoLinks, vaults, failed: failed.map((w) => w.slug), workspaces: workspaces.length }), { label: 'Vaults and links at a glance' }), bar);
  }
  // one line above the sections for a workspace that could not be read (the tile says it too)
  if (failed.length) {
    addFilterRow(page, notice('warning', `Could not read ${failed.map((w) => w.slug).join(', ')} — what shows is what could be read.`));
  }
  const changed = vaults.reduce((n, v) => n + (v.freshness?.changed ?? 0), 0);
  page.setSummary('links', links.length ? `${plural(links.length, 'link', 'links')} · ${links.slice(0, 3).map((l) => `${l.from} → ${l.to}`).join(' · ')}` : 'none yet');
  page.setSummary('repolinks', isAdmin ? plural(repoLinks.length, 'repo link', 'repo links') : 'admin only');
  page.setSummary('vaults', vaults.length ? `${plural(vaults.length, 'vault', 'vaults')}${changed ? ` · ${plural(changed, 'file', 'files')} changed` : ''}` : 'none yet');
  page.setSummary('what', 'read-only · one way · does not chain');
  return mountPage(container, page);
}
