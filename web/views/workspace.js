// SPDX-License-Identifier: AGPL-3.0-or-later
// The workspace page — #/workspaces/:slug (a section
// is a header bar above its box, the box starts with its tools row, no title inside a box; a card a row opens into starts with its
// band). It replaced projects.js and absorbed the workspace tier of Settings; the Agents section is the roles as
// lines and a door, the editing is on Workspace settings.
//
//   header      label, slug, a "workspace" badge and the "admin view" / "member view" badge; the actions Workspace settings and
//               + Register repo (admin)
//   the strip   five tiles (ui/glance.js): Repos, Freshness, Plans, Sessions, Memories. GET /api/workspaces/:slug/summary
//               fills four of them; a server that does not answer it (404) leaves them at "—" with ONE muted line, never an
//               invented number and never an error notice. Freshness: GET /api/freshness?workspace=<slug> (the Freshness page's
//               read); a refused read leaves that tile at "—".
//   Repos       one line per repo (ui/rowCard.js), grouped Changed on disk / No content yet / Fresh / Not checked, or by name; a
//               line opens in place into its card: band = the freshness chip, Re-index… and Detach (admin), Browse files; tabs
//               Summary, Changed, Indexed paths, Build profile, Re-index (admin). Each read is today's, made when its tab first
//               opens. Registration is a child card at the top of the box (createCard): "Add project" is registration, not
//               ingestion — the server has no filesystem relationship to any checkout, so the page hands you a correct,
//               pre-filled index command (the Re-index tab of the new repo) and gets out of the way.
//   Links       GET/POST/DELETE /api/workspaces/:slug/links (add/remove: admin only)
//   Members     this workspace's members and the role ladder (members.js's per-workspace part:
//               PUT /api/workspaces/:ws/members/:slug); a non-admin sees it read-only; the door "New member / tokens"
//   Agents      (admin) the roles as lines — GET /api/workspaces/:slug/role-policies, read when the section first mounts — and the
//               door "Open workspace settings". The deep link ?history=<policyKey>:<rev> (a session's frozen binding,
//               rolePolicies.js roleHistoryHref) still opens that role's History: a child card under the lines mounts the Roles
//               part of settings/workspace.js with the target.
//   Vaults      repos whose key is "vault" + linked workspaces named like a vault
//   Devices     (admin) one line and the door to Settings: paired devices are instance-level, there is no per-workspace binding
//   Danger zone (admin) the typed-confirm delete (workspaces.js's), folded by default
//
// TWO STACKS: from a 1900 px window while the page is >= 1200 px, Links, Members & roles, Vaults and
// Devices & push stand in the side stack; under that the page is one column in the drawn order (style.css block CONFIGURE-WORKSPACE).
//
// A non-admin sees Repos / Links / Members / Vaults, read-only, and no Agents, Devices or Danger zone: an admin action is never
// drawn for them (not disabled — absent). A workspace that does not exist (or that the caller cannot see) is the state panel of
// -notfound, not a red notice.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice, badge, codeBlock, fmtCount, fmtAgo } from '../dom.js';
import { panelPage, pageHeader, PAGE_WIDE_FROM_PX, PAGE_STACKS_MIN_PX, CARDS_V2_CLASSES } from '../ui/page.js';
import { field, createCard, SLUG_RE, fieldError, routeFieldError } from '../ui/form.js';
import { debounce } from '../ui/util.js';
import { emptyState, loading } from '../ui/states.js';
import { confirm, toast } from '../ui/dialog.js';
import { rowGroup, rowCard } from '../ui/rowCard.js';
import { glance } from '../ui/glance.js';
import { mountPage } from './workPagePanels.js';
import { renderWorkspaceSettings } from './settings/workspace.js';
import { rolesSummary } from './settings/rolesPage.js';
import { parseHistoryTarget } from './settings/rolePolicies.js'; // The Roles History deep link

const DASH = '—';
export const SUMMARY_MISSING_NOTE = 'The workspace summary is not available from this server — the tiles show — instead of a number.';
// A vault is a naming convention today (a repo is a repo; a link has no kind column).
const isVaultKey = (key) => key === 'vault' || key.endsWith('-vault');
// A code block that is an inset (V3 R5: --well, no frame): the command and the build profile.
const insetBlock = (node) => { node.classList.add('inset'); return node; };
const plural = (n, word) => `${fmtCount(n)} ${word}${n === 1 ? '' : 's'}`;
const enc = encodeURIComponent;
const settled = (p) => Promise.resolve(p).then((value) => ({ value }), (error) => ({ error }));

// ---- the kit's small parts (configure.js keeps its own copies; they are not exported) ----
const hintOf = (text) => el('span', { class: 'ppr-tx ppr-hint', 'data-one': '', title: text }, text);
// the tools row at the top of a section's box (the box starts with it, no title inside the box)
const toolsRow = (hint, ...right) => el('div', { class: 'ppr-bar cf-tools' }, hintOf(hint), right.filter(Boolean).length ? [el('span', { class: 'ppr-sp' }), right] : null);
const dotOf = (tone) => el('span', { class: `ppr-dot${tone ? ` ${tone}` : ''}`, 'aria-hidden': 'true' });
const facts = (pairs) => el('div', { class: 'ppr-facts' }, pairs.map(([k, v]) => el('div', { class: 'ppr-fact', 'data-fact': k }, el('span', { class: 'ppr-k' }, k), el('div', { class: 'ppr-v' }, v))));
const keyOf = (text) => el('span', { class: 'cf-key' }, text);
// a line that does not open (Agents, Vaults, Members' look): the kit row's grid and cells, no role=button
function flatLine({ ord = '', title, rest = null, line = null, chip = null, when = '', state = null, data = {} }) {
  const full = [title, rest].map((v) => (v == null ? '' : typeof v === 'string' ? v : v.textContent ?? '')).filter(Boolean).join(' ');
  const lineText = line == null ? '' : typeof line === 'string' ? line : line.textContent ?? '';
  return el('div', { class: 'ui-rc-item' },
    el('div', { class: `ui-rc-row cf-flat${state ? ` s-${state}` : ''}`, ...data },
      el('span', { class: 'ppr-ord' }, ord),
      el('span', { class: 'ppr-t' }, el('span', { class: 'ppr-tx', 'data-one': '', title: full || null }, el('b', {}, title), rest ? [' ', el('span', { class: 'ppr-rest-title' }, rest)] : null)),
      el('span', { class: 'ppr-c' }, line != null ? el('span', { class: 'ppr-tx', 'data-one': '', title: lineText || null }, line) : null),
      el('span', { class: 'ppr-c ui-rc-x' }, chip),
      el('span', { class: 'ppr-c ui-rc-w' }, when ?? '')));
}
// a child card with no row of its own (the register form, the History of a role): the kit's child-card markup (band = chevron,
// title and rest; then the body); the chevron folds the body and leaves the band, as rowCard's does
let childSeq = 0;
function childCard({ kind, title, rest = null, body, actions = [] }) {
  childSeq += 1;
  const bodyId = `ws-child-${kind}-${childSeq}`;
  const label = [title, rest].filter(Boolean).join(' ');
  const cbody = el('div', { class: 'ppr-cbody', id: bodyId }, body);
  const node = el('div', { class: 'ppr-open ppr-child cf-create-card', 'data-state': 'expanded', 'data-child': kind });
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
      el('div', { class: 'ppr-ctitle' }, el('span', { class: 'ppr-tx', 'data-one': '', title: label }, el('b', {}, title), rest ? [' ', el('span', { class: 'rest' }, rest)] : null)),
      actions.length ? el('div', { class: 'ppr-cact' }, actions) : null),
    cbody);
  return node;
}

// ---- pure functions (exported for the tests) ----------------------------------------------------------------------------------

// The freshness of one repo from GET /api/freshness?workspace= (null = not read):
//   empty      registered, nothing indexed yet (files 0)
//   changed    the index is behind the files (changed or missing on disk)
//   fresh      the index matches the disk (unknown = files it cannot check)
//   unchecked  the read failed, or the answer does not name this repo
export function repoFreshness(repo, freshness) {
  const row = freshness?.repos?.find((x) => x.repoId === repo.id) ?? null;
  if (!repo.files) return { state: 'empty', row };
  if (!row) return { state: 'unchecked', row: null, unread: !freshness };
  const changed = row.changedCount ?? 0;
  const missing = row.missingCount ?? 0;
  if (changed + missing > 0) return { state: 'changed', row, changed, missing };
  return { state: 'fresh', row, unknown: row.unknownCount ?? 0 };
}

export const REPO_GROUPINGS = ['freshness', 'name'];
// The groups of the Repos box, in the drawn order (empty groups left out); `by name` is one list, A to Z.
export function repoGroups(repos, freshness, by = 'freshness') {
  const list = Array.isArray(repos) ? repos : [];
  if (by === 'name') {
    const sorted = [...list].sort((a, b) => a.repoKey.localeCompare(b.repoKey));
    return sorted.length ? [{ key: 'all', title: 'By name', why: 'A to Z', dot: null, repos: sorted }] : [];
  }
  const groups = [
    { key: 'changed', title: 'Changed on disk', why: 'the index is behind the files', dot: 'warn' },
    { key: 'empty', title: 'No content yet', why: 'registered; nothing is indexed yet', dot: '' },
    { key: 'fresh', title: 'Fresh', why: 'the index matches the disk', dot: 'good' },
    { key: 'unchecked', title: 'Not checked', why: freshness ? 'the freshness answer does not name it' : 'the freshness of this workspace could not be read', dot: null },
  ];
  const by_ = new Map(groups.map((g) => [g.key, []]));
  for (const r of list) by_.get(repoFreshness(r, freshness).state).push(r);
  // largest first inside a group (the drawing's order)
  for (const rows of by_.values()) rows.sort((a, b) => (b.files ?? 0) - (a.files ?? 0) || a.repoKey.localeCompare(b.repoKey));
  return groups.map((g) => ({ ...g, repos: by_.get(g.key) })).filter((g) => g.repos.length);
}

// The strip, as glanceTile() options. summary null = the route is absent: four tiles at "—"; freshness null = not read: "—".
export function workspaceGlance({ summary, freshness, repos }) {
  const s = summary;
  const largest = [...(repos ?? [])].sort((a, b) => (b.files ?? 0) - (a.files ?? 0)).slice(0, 3);
  const tiles = [
    s ? { key: 'repos', label: 'Repos', value: fmtCount(s.repos.count), of: `${fmtCount(s.repos.vault ?? 0)} vault`,
      detail: largest.length ? `the largest: ${largest.map((r) => `${r.repoKey} ${fmtCount(r.files ?? 0)}`).join(' · ')}` : `${fmtCount(s.repos.local ?? 0)} local` }
      : { key: 'repos', label: 'Repos', value: DASH },
  ];
  if (freshness) {
    const rows = Array.isArray(freshness.repos) ? freshness.repos : [];
    const tracked = rows.reduce((n, r) => n + (r.tracked ?? 0), 0);
    const changed = freshness.totals?.changedCount ?? rows.reduce((n, r) => n + (r.changedCount ?? 0), 0);
    const missing = freshness.totals?.missingCount ?? rows.reduce((n, r) => n + (r.missingCount ?? 0), 0);
    const unknown = rows.reduce((n, r) => n + (r.unknownCount ?? 0), 0);
    const behind = rows.filter((r) => (r.changedCount ?? 0) + (r.missingCount ?? 0) > 0).map((r) => r.repo);
    const parts = [];
    if (behind.length) parts.push(behind.length === 1 ? `all in ${behind[0]}` : `in ${behind.join(', ')}`);
    else parts.push('every repo matches the disk');
    if (missing) parts.push(`${fmtCount(missing)} missing`);
    if (unknown) parts.push(`${fmtCount(unknown)} more cannot be checked`);
    tiles.push({ key: 'freshness', label: 'Freshness', value: fmtCount(changed), of: `changed of ${fmtCount(tracked)}`, detail: parts.join(' · '),
      tone: changed + missing > 0 ? 'warn' : '', href: '#/freshness' });
  } else {
    tiles.push({ key: 'freshness', label: 'Freshness', value: DASH, detail: 'not read' });
  }
  if (s) {
    tiles.push(
      { key: 'plans', label: 'Plans', value: fmtCount(s.plans.active), of: 'active', detail: `${fmtCount(s.plans.draft)} draft · ${fmtCount(s.tasks.open)} open tasks · ${fmtCount(s.tasks.blocked)} blocked` },
      { key: 'sessions', label: 'Sessions', value: fmtCount(s.sessions.running), of: 'running', detail: `${fmtCount(s.sessions.needsInput)} need${s.sessions.needsInput === 1 ? 's' : ''} you` },
      { key: 'memories', label: 'Memories', value: fmtCount(s.memories.count), detail: 'in this workspace' });
  } else {
    tiles.push({ key: 'plans', label: 'Plans', value: DASH }, { key: 'sessions', label: 'Sessions', value: DASH }, { key: 'memories', label: 'Memories', value: DASH });
  }
  return tiles;
}

// One role as a line (Agents): the variants (★ default, $ metered), the ceiling and gate-bearing, the revision.
export function roleLineParts(p) {
  const variants = Array.isArray(p?.variants) ? p.variants : [];
  return {
    title: p?.displayName || p?.policyKey || '?',
    rest: p?.displayName && p.displayName !== p.policyKey ? p.policyKey : null,
    variants: variants.length ? variants.map((v) => `${v.variantKey}${v.isDefault ? ' ★' : ''}${v.metered === true ? ' $' : ''}`).join(' · ') : 'no variant',
    ceiling: `ceiling ${String(p?.permissionCeiling || 'unset').replace(/_/g, ' ')}${p?.gateBearing ? ' · gate-bearing' : ''}`,
    rev: p?.policyRevision != null ? `rev ${p.policyRevision}` : '',
  };
}

// ---- the page -----------------------------------------------------------------------------------------------------------------

// No such workspace (or not visible to the caller): the state panel of -notfound (the content viewer's .viewer-state look).
function notFoundPage(ctx, slug) {
  return el('div', { class: `${CARDS_V2_CLASSES} workspace-page configure-page ws-notfound` },
    pageHeader(ctx, {
      crumbs: [{ label: 'Configure', onClick: () => ctx.navigate('#/configure') }, { label: 'Workspaces', onClick: () => ctx.navigate('#/workspaces') }, { label: slug }],
      title: el('span', { class: 'cf-key' }, slug),
      sub: [badge('neutral', 'workspace')],
    }),
    el('div', { class: 'card ws-state-card' },
      el('div', { class: 'viewer-state ws-state', 'data-state': 'notfound' },
        el('span', { class: 'viewer-state-glyph', 'aria-hidden': 'true' }, '?'),
        el('h3', { class: 'viewer-state-title' }, `No workspace "${slug}"`),
        el('p', { class: 'viewer-state-text' }, 'It does not exist, or you are not a member of it: the page says the same in both cases.'),
        el('div', { class: 'viewer-state-path' }, `#/workspaces/${slug}`),
        el('div', { class: 'viewer-state-actions' },
          el('a', { class: 'btn btn-primary btn-small', href: '#/configure' }, 'All workspaces')))));
}

export async function render(container, ctx) {
  const wsSlug = ctx.params[0];
  const isAdmin = !!ctx.state?.me?.isAdmin;
  // `repos` is mutated in place (register/detach patch it locally from the echoed row) rather than re-fetched.
  const [workspaces, reposRead, status, unassigned, summary, links, principals, freshRead] = await Promise.all([
    api.get('/api/workspaces'),
    settled(api.get(`/api/workspaces/${wsSlug}/repos`)),
    api.get('/api/status').catch(() => null),
    isAdmin ? api.get('/api/repos?workspace=none').catch(() => []) : Promise.resolve([]),
    // The summary route is optional for this page: absent (404) or failing, the tiles say "—".
    api.get(`/api/workspaces/${wsSlug}/summary`).catch(() => null),
    api.get(`/api/workspaces/${wsSlug}/links`).catch(() => null),
    api.get('/api/principals').catch(() => null),
    // The Freshness tile and the repo groups (the Freshness page's read); a refused one leaves the tile at "—".
    settled(api.get(`/api/freshness?workspace=${enc(wsSlug)}`)),
  ]);
  const ws = (Array.isArray(workspaces) ? workspaces : []).find((w) => w.slug === wsSlug);
  if (!ws) {
    replace(container, notFoundPage(ctx, wsSlug));
    return undefined;
  }
  if (reposRead.error) throw reposRead.error; // a workspace the list names whose repos cannot be read: the router's error, as before
  const repos = Array.isArray(reposRead.value) ? reposRead.value : [];
  const freshness = freshRead.error ? null : freshRead.value;
  const serverUrl = status?.bind ?? window.location.origin;
  // Router-contract teardown: each opened repo's path filter gets its own debounce() (below), so a pending one doesn't
  // fire a fetch against an already-torn-down card after navigation.
  const pendingDebounces = [];
  let page = null;

  function ingestCommand(repoKey) {
    return `kaarne-index --server ${serverUrl} --workspace ${wsSlug} --repo ${repoKey} .`;
  }

  // ---- Repos: one line per repo that opens into its card ------------------------------------------------------------------

  const message = el('div', {});
  const registered = new Set(); // repo keys registered on this visit: their Re-index tab says so

  function freshChip(r) {
    const f = repoFreshness(r, freshness);
    if (f.state === 'changed') {
      return el('span', { class: 'ppr-chip warn', 'data-cell': 'fresh' }, dotOf('warn'),
        [f.changed ? `${fmtCount(f.changed)} changed` : null, f.missing ? `${fmtCount(f.missing)} missing` : null].filter(Boolean).join(' · '));
    }
    if (f.state === 'fresh' && f.unknown) return el('span', { class: 'ppr-chip', 'data-cell': 'fresh' }, dotOf(''), `${fmtCount(f.unknown)} unverifiable`);
    if (f.state === 'fresh') return el('span', { class: 'ppr-chip good', 'data-cell': 'fresh' }, dotOf('good'), 'fresh');
    if (f.state === 'empty') return el('span', { class: 'ppr-chip', 'data-cell': 'fresh' }, 'no content');
    return el('span', { class: 'ppr-chip', 'data-cell': 'fresh', title: f.unread ? 'the freshness of this workspace could not be read' : 'the freshness answer does not name this repo' }, 'not checked');
  }

  function embeddedText(r) {
    if (!status?.embedding?.configured) return el('span', { class: 'muted' }, 'no provider configured');
    if (!r.embedded || !r.embedded.total) return el('span', { class: 'muted' }, DASH);
    const pct = Math.round((r.embedded.covered / r.embedded.total) * 100);
    const fill = el('div', { class: 'meter-fill' });
    fill.style.width = pct + '%'; // CSSOM, not a style attribute — CSP-safe
    return el('div', { class: 'meter-row', title: `${fmtCount(r.embedded.covered)} of ${fmtCount(r.embedded.total)} symbols embedded` },
      el('div', { class: 'meter' }, fill), el('span', {}, pct + '%'));
  }

  function taskText(r) {
    if (!r.currentTask) return el('span', { class: 'muted' }, DASH);
    const pct = Math.round((r.currentTask.progress ?? 0) * 100);
    const fill = el('div', { class: 'meter-fill' });
    fill.style.width = pct + '%';
    return el('a', { class: 'jobs-page-link', href: '#/jobs', title: 'Open the Jobs page' }, el('div', { class: 'meter-row' },
      el('div', { class: 'meter' }, fill), el('span', {}, `${r.currentTask.kind} ${pct}%`)));
  }

  // The nested-repo mode of a repo, once its row carries one. Before that nothing records it: a dash.
  function nestedText(r) {
    const mode = typeof r.nestedRepos === 'string' && r.nestedRepos ? r.nestedRepos : null;
    return mode
      ? el('span', { class: 'mono' }, mode)
      : el('span', { class: 'muted', title: 'The nested-repo mode is not recorded yet.' }, DASH);
  }

  // Summary: the numbers of the repo row (today's table columns, as facts). Show the last ingest and claim nothing more: two
  // checkouts at different commits are last-writer-wins on (repo_id, path), and nothing computed a "current state of the repo".
  function summaryPane(r) {
    const f = repoFreshness(r, freshness);
    return facts([
      ['Files tracked', fmtCount(r.files)],
      ['Symbols', fmtCount(r.symbols)],
      ['Blobs', el('span', { title: 'Distinct content-addressed blobs — files with identical content share one blob.' },
        fmtCount(r.distinctBlobs), r.files && r.distinctBlobs ? el('span', { class: 'muted' }, ` · ${(r.files / r.distinctBlobs).toFixed(1)}× dedup`) : '')],
      ['Embedded', embeddedText(r)],
      ['Last ingest', r.lastIngest
        ? el('span', { title: 'The repo state is whatever the most recent ingest said — possibly an older commit than someone else\'s checkout.' },
          `${fmtAgo(r.lastIngest.at)} by `, el('span', { class: 'mono' }, r.lastIngest.by))
        : el('span', { class: 'muted' }, 'never')],
      ['Current task', taskText(r)],
      ['Nested repos', nestedText(r)],
      ['Freshness', f.state === 'changed' ? 'behind the disk' : f.state === 'fresh' ? 'matches the disk' : f.state === 'empty' ? 'nothing indexed' : 'not checked'],
      ['Vault', isVaultKey(r.repoKey) ? 'yes: the key says so' : 'no'],
    ]);
  }

  // Changed: what the freshness answer says of this repo. The route answers counts, not paths: the Freshness page has the rest.
  function changedPane(r) {
    const f = repoFreshness(r, freshness);
    const row = f.row ?? {};
    return [
      el('p', { class: 'ppr-lead' }, 'Changed on disk since the last index:'),
      facts([
        ['Changed', fmtCount(row.changedCount ?? 0)],
        ['Missing', fmtCount(row.missingCount ?? 0)],
        ['Edited, not saved to the index', fmtCount(row.dirtyCount ?? 0)],
        ['Cannot be checked', fmtCount(row.unknownCount ?? 0)],
        ['Tracked', fmtCount(row.tracked ?? r.files ?? 0)],
      ]),
      el('p', { class: 'muted small' }, 'A re-index (the Re-index tab) brings the index level with the files. ',
        el('a', { href: '#/freshness' }, 'The Freshness page'), ' lists every repo of the workspace with its auto-repair setting.'),
    ];
  }

  // Indexed paths: the flat, searchable, paginated path list — deliberately not a tree. A tree built from file.path would silently
  // omit everything gitignored, every asset and every unsupported language, and would look complete. Read when the tab first opens.
  function pathsPane(r, pane) {
    async function loadPage(query, pageNo) {
      const data = await api.get(`/api/repos/${r.id}/files?q=${enc(query)}&page=${pageNo}`).catch(() => null);
      if (!data) { replace(pane, el('p', { class: 'muted' }, 'Path listing is not available.')); return; }
      const searchBox = el('input', { type: 'search', placeholder: 'filter paths', 'aria-label': 'filter paths', value: query, 'data-shortcut-focus': '' });
      const debounced = debounce(() => loadPage(searchBox.value.trim(), 1), 250);
      pendingDebounces.push(debounced);
      searchBox.addEventListener('input', debounced);
      const shown = (data.page - 1) * data.pageSize + data.paths.length;
      replace(pane,
        el('div', { class: 'ppr-bar ws-fbar' }, searchBox),
        el('ul', { class: 'path-list' }, data.paths.map((path) => el('li', {}, path))),
        el('div', { class: 'pager' },
          el('button', { class: 'btn btn-small', type: 'button', disabled: data.page <= 1, onclick: () => loadPage(query, data.page - 1) }, 'Previous'),
          el('button', { class: 'btn btn-small', type: 'button', disabled: shown >= data.total, onclick: () => loadPage(query, data.page + 1) }, 'Next'),
          el('span', { class: 'muted' },
            `${fmtCount(data.total)} indexed paths${data.sampled ? ' (mock data holds a sample)' : ''}. Gitignored files, assets and unsupported languages are not indexed and not listed.`)));
    }
    replace(pane, el('p', { class: 'muted small' }, 'Reading the indexed paths…'));
    loadPage('', 1);
  }

  // read-only: the resolved BuildProfile (system + configure/build/test commands) from the repo detail
  // route, read when the tab first opens. No edit UI here (`.kaarne/build.json` is the override mechanism).
  function profilePane(r, pane) {
    const commandRow = (label, command) => (command
      ? el('div', { class: 'spacer-top' }, el('p', { class: 'field-help' }, label), insetBlock(codeBlock(command, `${label} command`)))
      : null);
    replace(pane, el('p', { class: 'muted small' }, 'Reading the build profile…'));
    api.get(`/api/repos/${r.id}`).catch(() => null).then((data) => {
      const profile = data?.buildProfile;
      if (!profile) {
        replace(pane, el('p', { class: 'muted' }, 'No build profile resolved yet — the project has no local checkout registered on this server, or nothing was detected.'));
        return;
      }
      replace(pane,
        el('p', {}, 'Detected system: ', el('span', { class: 'mono' }, profile.system)),
        commandRow('Configure', profile.configure),
        commandRow('Build', profile.build),
        commandRow('Test', profile.test),
        profile.secondary && profile.secondary.length
          ? el('p', { class: 'field-help' }, `Also detected: ${profile.secondary.map((s) => `${s.system} at ${s.path}`).join(', ')}`)
          : null,
        profile.warnings && profile.warnings.length ? notice('warning', profile.warnings.join(' ')) : null);
    });
  }

  // Re-index: the same hand-off as the first ingest — the dashboard never indexes anything itself, it shows the command to run
  // where the checkout is. A repo registered on this visit says so first (the former "is registered" command card).
  function reindexPane(r) {
    return [
      registered.has(r.repoKey) || !r.files
        ? el('p', { class: 'ppr-lead ws-registered' }, `${r.repoKey} is registered. It has no content yet.`)
        : null,
      el('p', { class: 'ppr-lead' }, 'On a machine with the checkout, run:'),
      insetBlock(codeBlock(ingestCommand(r.repoKey), 'ingest command')),
      el('p', { class: 'field-help' }, "You'll need KAARNE_TOKEN set in that shell. The dashboard never indexes anything itself — the files are on your machine, not the server's."),
    ];
  }

  async function detach(r) {
    const ok = await confirm({
      title: `Detach ${r.repoKey} from ${wsSlug}?`,
      body: 'Its data stays; it moves to the Unassigned list.',
      confirmLabel: 'Detach', danger: true,
    });
    if (!ok) return;
    try {
      await api.patch(`/api/repos/${r.id}`, { workspaceId: null });
      // Patch the already-fetched `repos` array (the row just left this list) and redraw locally, no re-fetch.
      const idx = repos.indexOf(r);
      if (idx !== -1) repos.splice(idx, 1);
      items.delete(r);
      drawRepos();
      toast(`${r.repoKey} detached from ${wsSlug}.`, { kind: 'good' });
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      toast(`Could not detach ${r.repoKey}.`, { kind: 'critical' });
    }
  }

  const items = new Map(); // repo -> rowCard item (kept across regroupings: an open card stays open)
  function repoItem(r) {
    if (items.has(r)) return items.get(r);
    const f = repoFreshness(r, freshness);
    const vault = isVaultKey(r.repoKey);
    const rest = [`${wsSlug}/${r.repoKey}`, r.label && r.label !== r.repoKey ? r.label : null, vault ? 'a vault' : null].filter(Boolean).join(' · ');
    let item = null;
    const tabs = [{ key: 'sum', label: 'Summary', build: () => summaryPane(r) }];
    if (f.state === 'changed') tabs.push({ key: 'chg', label: 'Changed', count: (f.changed ?? 0) + (f.missing ?? 0), build: () => changedPane(r) });
    if (r.files) tabs.push({ key: 'paths', label: 'Indexed paths', count: fmtCount(r.files), build: (pane) => { pathsPane(r, pane); return null; } });
    tabs.push({ key: 'prof', label: 'Build profile', build: (pane) => { profilePane(r, pane); return null; } });
    if (isAdmin) tabs.push({ key: 'cmd', label: 'Re-index', build: () => reindexPane(r) });
    const actions = [
      isAdmin ? el('button', {
        class: 'btn btn-small btn-primary', type: 'button', 'data-act': 'reindex', title: 'Shows the kaarne-index command to run on the machine with the checkout.',
        onclick: () => item.showTab('cmd'),
      }, r.files === 0 ? 'Ingest command' : 'Re-index…') : null,
      // The card dashboard lives on its own full-width page.
      r.files ? el('a', { class: 'btn btn-small', href: `#/repos/${r.id}/browse`, 'data-act': 'browse' }, 'Browse files') : null,
      isAdmin ? el('button', {
        class: 'btn btn-small', type: 'button', 'data-act': 'detach', title: 'Moves the project to Unassigned. Nothing is deleted — its indexed content stays on the server.',
        onclick: () => detach(r),
      }, 'Detach') : null,
    ].filter(Boolean);
    item = rowCard({
      id: `repo-${r.id}`, ord: vault ? 'V' : '', title: keyOf(r.repoKey), rest,
      line: r.files ? `${fmtCount(r.files)} files tracked` : 'no content yet',
      chip: freshChip(r), when: r.lastIngest ? fmtAgo(r.lastIngest.at) : DASH,
      state: f.state === 'changed' ? 'blocked' : null,
      card: {
        title: keyOf(r.repoKey), rest: `${wsSlug}/${r.repoKey}`,
        chips: [freshChip(r)], actions, tabs, tab: f.state === 'changed' ? 'chg' : 'sum',
      },
    });
    item.row.classList.add('cf-row');
    item.row.setAttribute('data-repo', r.repoKey);
    items.set(r, item);
    return item;
  }

  let grouping = 'freshness';
  const groupsSlot = el('div', { class: 'cf-groups ws-repo-groups' });
  const seg = el('span', { class: 'ppr-seg cf-seg', role: 'group', 'aria-label': 'Group the repos' },
    REPO_GROUPINGS.map((g) => el('button', {
      class: 'ppr-seg-btn', type: 'button', 'data-group-by': g, 'aria-pressed': g === grouping ? 'true' : 'false',
      title: g === 'freshness' ? 'Changed on disk, No content yet, Fresh' : 'one list, A to Z',
      onclick: () => { grouping = g; drawRepos(); },
    }, `by ${g}`)));
  const reposSummary = () => {
    const groups = repoGroups(repos, freshness, 'freshness');
    const n = (key) => groups.find((g) => g.key === key)?.repos.length ?? 0;
    if (!repos.length) return 'none registered yet';
    const parts = [];
    if (n('changed')) parts.push(`${fmtCount(n('changed'))} changed on disk`);
    if (n('empty')) parts.push(`${fmtCount(n('empty'))} with no content yet`);
    if (n('fresh')) parts.push(`${fmtCount(n('fresh'))} fresh`);
    if (n('unchecked')) parts.push(`${fmtCount(n('unchecked'))} not checked`);
    return `${plural(repos.length, 'repo')} · ${parts.join(' · ')}`;
  };
  function drawRepos() {
    for (const b of seg.querySelectorAll('button')) b.setAttribute('aria-pressed', b.getAttribute('data-group-by') === grouping ? 'true' : 'false');
    const groups = repoGroups(repos, freshness, grouping);
    replace(groupsSlot,
      groups.length
        ? groups.map((g) => rowGroup({
          key: g.key, title: g.title, count: g.repos.length, why: g.why, dot: g.dot,
          right: g.key === 'changed' ? g.repos.map((r) => `${wsSlug}/${r.repoKey}`).join(' · ')
            : g.key === 'fresh' ? `${fmtCount(g.repos.reduce((n, r) => n + (r.files ?? 0), 0))} files` : null,
          rows: g.repos.map(repoItem),
        }))
        : emptyState({
          text: isAdmin
            ? 'No projects registered yet. Use "+ Register repo" to register one — a kaarne-index run (the command it hands you) fills it with real content.'
            : 'No projects registered in this workspace yet.',
        }),
      isAdmin && unassigned.length
        ? rowGroup({
          key: 'unassigned', title: 'Unassigned projects', count: unassigned.length, why: 'detached from a workspace; data retained', open: false,
          rows: [el('ul', { class: 'path-list ws-unassigned' }, unassigned.map((r) => el('li', {}, `${r.repoKey} — ${fmtCount(r.files)} files`)))],
        })
        : null);
    page?.setSummary('repos', reposSummary());
  }

  // + Register repo: the kit's child card at the top of the Repos box, holding createCard's form row.
  const createSlot = el('div', { class: 'ws-create' });
  let createOpen = false;
  function closeCreate() { createOpen = false; drawCreate(); }
  function drawCreate() {
    if (!createOpen) { replace(createSlot); return; }
    const keyInput = el('input', { type: 'text', class: 'mono', placeholder: 'crawler', spellcheck: 'false' });
    const labelInput = el('input', { type: 'text', placeholder: 'Crawler' });
    const keyFieldNode = field('Repo key', keyInput, {
      help: 'Registration creates the project on the server with no content. Indexing happens afterwards, from a machine that has the checkout — the next screen hands you the exact command.',
    });
    const labelFieldNode = field('Label', labelInput);
    const cc = createCard({
      title: '+ Register repo',
      submitLabel: 'Register',
      fields: [keyFieldNode, labelFieldNode],
      onCancel: closeCreate,
      onSubmit: async () => {
        fieldError(keyFieldNode, null);
        const repoKey = keyInput.value.trim();
        if (!SLUG_RE.test(repoKey)) {
          const err = 'Repo key must be lowercase letters, digits and hyphens.';
          fieldError(keyFieldNode, err);
          throw new Error(err);
        }
        try {
          const created = await api.post(`/api/workspaces/${wsSlug}/repos`, { repoKey, label: labelInput.value.trim() });
          repos.unshift(created);
          registered.add(repoKey);
          closeCreate();
          drawRepos();
          // the former "is registered" command card: the new repo's line opens on its Re-index tab
          const it = items.get(created);
          it?.open();
          it?.showTab('cmd');
          it?.element?.scrollIntoView?.({ behavior: 'smooth', block: 'nearest' });
        } catch (e) {
          routeFieldError(e, { bad_slug: keyFieldNode, exists: keyFieldNode });
          throw e;
        }
      },
    });
    replace(createSlot, childCard({ kind: 'register', title: '+ Register repo', rest: `into ${wsSlug}`, body: cc }));
  }
  const openRegister = () => { page?.layout.set('repos', 'expanded'); createOpen = true; drawCreate(); };

  function paintRepos(body) {
    drawRepos();
    // the first repo that is behind the disk opens at once (as drawn), on its Changed tab
    const first = repoGroups(repos, freshness, 'freshness').find((g) => g.key === 'changed')?.repos[0];
    if (first) items.get(first)?.open();
    replace(body, el('div', { class: 'card ws-box ws-repos' },
      toolsRow('one line each · a row opens into its numbers, its paths and the re-index command', seg),
      createSlot,
      groupsSlot,
      message));
  }

  // ---- Links ----------------------------------------------------------------------------------------------------------------
  //
  // One-directional and non-transitive: a link adds the target's repos to reads from THIS workspace, read-only and
  // rank-discounted. Listing is open to any member; add and remove are admin only (the route enforces it; a member is never shown
  // the controls).

  let linkRows = links ? [...links] : null;
  const linkMessage = el('div', {});
  const linksBody = el('div', { class: 'card ws-box ws-links' });
  const linksSummary = () => (linkRows == null ? 'not available'
    : linkRows.length ? `${plural(linkRows.length, 'link')} out · reads ${linkRows.map((l) => l.toSlug).join(', ')}` : 'none yet');

  function paintLinks() {
    if (linkRows == null) {
      replace(linksBody, toolsRow('one-directional, non-transitive'), el('p', { class: 'muted' }, 'The link list is not available from this server.'));
      page?.setSummary('links', linksSummary());
      return;
    }
    const taken = new Set(linkRows.map((l) => l.toSlug));
    const candidates = workspaces.filter((w) => w.slug !== wsSlug && !taken.has(w.slug));
    let addForm = null;
    if (isAdmin) {
      const select = el('select', { 'aria-label': 'Workspace to link to' },
        candidates.map((w) => el('option', { value: w.slug }, `${w.label} (${w.slug})`)));
      const addBtn = el('button', { class: 'btn btn-small', type: 'button', disabled: !candidates.length }, 'Link workspace');
      addBtn.addEventListener('click', async () => {
        const to = select.value;
        if (!to) return;
        try {
          linkRows = await api.post(`/api/workspaces/${enc(wsSlug)}/links`, { to });
          replace(linkMessage);
          toast(`${wsSlug} now links to ${to}.`, { kind: 'good' });
          paintLinks();
        } catch (e) {
          replace(linkMessage, notice('critical', friendlyMessage(e)));
        }
      });
      addForm = el('div', { class: 'form-row ws-form' }, el('label', { class: 'ws-form-k' }, 'Add a link'), select, addBtn,
        el('span', { class: 'field-help' }, `${wsSlug} will read the chosen workspace; that workspace will not read ${wsSlug}.`));
    }
    replace(linksBody,
      toolsRow('one-directional, non-transitive'),
      el('p', { class: 'ppr-lead' },
        'Reads from this workspace reach its own repos only; a link adds the target workspace\'s repos read-only and rank-discounted. The link is one way and does not chain.'),
      linkRows.length
        ? el('div', { class: 'cf-tblwrap' }, el('table', {},
          el('thead', {}, el('tr', {},
            el('th', {}, 'Linked workspace'), el('th', { class: 'cf-opt-2' }, 'Linked by'), el('th', { class: 'cf-opt-1' }, 'Since'), el('th', {}, ''))),
          el('tbody', {}, linkRows.map((l) => el('tr', { 'data-link': l.toSlug },
            el('td', {}, el('a', { class: 'cf-key', href: `#/workspaces/${enc(l.toSlug)}` }, l.toSlug),
              l.toLabel && l.toLabel !== l.toSlug ? [' ', el('span', { class: 'muted' }, l.toLabel)] : null),
            el('td', { class: 'sub cf-opt-2' }, l.createdBy ?? DASH),
            el('td', { class: 'sub cf-opt-1', title: l.createdAt ?? '' }, l.createdAt ? fmtAgo(l.createdAt) : DASH),
            el('td', {}, isAdmin ? removeLinkButton(l) : null))))))
        : el('p', { class: 'muted' }, `${ws.label} links to no other workspace.`),
      addForm,
      linkMessage);
    page?.setSummary('links', linksSummary());
    page?.setSummary('vaults', vaultsSummary());
    paintVaultsLive();
  }

  function removeLinkButton(l) {
    const btn = el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Remove the link to ${l.toSlug}` }, 'Remove');
    btn.addEventListener('click', async () => {
      const ok = await confirm({
        title: `Remove the link from ${wsSlug} to ${l.toSlug}?`,
        body: `Reads from ${wsSlug} stop reaching ${l.toSlug}'s repos. Nothing is deleted in either workspace.`,
        confirmLabel: 'Remove link',
      });
      if (!ok) return;
      try {
        await api.del(`/api/workspaces/${enc(wsSlug)}/links/${enc(l.toSlug)}`);
        linkRows = linkRows.filter((x) => x.toSlug !== l.toSlug);
        replace(linkMessage);
        toast(`Link to ${l.toSlug} removed.`, { kind: 'good' });
        paintLinks();
      } catch (e) {
        replace(linkMessage, notice('critical', friendlyMessage(e)));
      }
    });
    return btn;
  }

  // ---- Members & roles ------------------------------------------------------------------------------------------------------
  //
  // members.js's per-workspace part. The dashboard models two rungs through the API (canWrite: viewer / member); maintainer is set
  // from the CLI and admin is instance-wide (Settings → Members), so both are shown and not editable here. A non-admin sees the
  // list read-only.

  const memberMessage = el('div', {});
  const membersBody = el('div', { class: 'card ws-box ws-members' });
  const membershipOf = (p) => (p.memberships ?? []).find((x) => x.workspace === wsSlug);
  const members = () => (principals ?? []).filter((p) => membershipOf(p));
  // A revoked member stays listed (their authored memories keep their name) but is not counted.
  const membersSummary = () => {
    if (principals == null) return 'not available';
    const live = members().filter((p) => !p.revokedAt);
    const admins = live.filter((p) => p.isAdmin).length;
    const writers = live.filter((p) => !p.isAdmin && membershipOf(p).canWrite).length;
    const readers = live.length - admins - writers;
    return `${plural(live.length, 'member')} · ${[admins ? `${fmtCount(admins)} admin` : null, writers ? `${fmtCount(writers)} member` : null, readers ? `${fmtCount(readers)} viewer` : null].filter(Boolean).join(' · ') || 'none'}`;
  };

  function roleCell(p) {
    const m = membershipOf(p);
    if (p.isAdmin) return el('span', { class: 'actions' }, badge('info', 'admin'), el('span', { class: 'muted' }, 'instance admin'));
    if (!isAdmin || p.revokedAt) return el('span', {}, m.canWrite ? 'member' : 'viewer');
    const select = el('select', { 'aria-label': `Role of ${p.slug} in ${wsSlug}` },
      el('option', { value: 'viewer' }, 'viewer'),
      el('option', { value: 'member' }, 'member'));
    select.value = m.canWrite ? 'member' : 'viewer';
    select.addEventListener('change', async () => {
      try {
        const updated = await api.put(`/api/workspaces/${enc(wsSlug)}/members/${enc(p.slug)}`, { canWrite: select.value === 'member' });
        Object.assign(p, updated);
        replace(memberMessage);
        paintMembers();
      } catch (e) {
        select.value = m.canWrite ? 'member' : 'viewer';
        replace(memberMessage, notice('critical', friendlyMessage(e)));
      }
    });
    return select;
  }

  function paintMembers() {
    const tools = toolsRow('role ladder: viewer / member / maintainer / admin',
      isAdmin ? el('a', { class: 'btn btn-small', href: '#/settings/members', 'data-act': 'tokens' }, 'New member / tokens →') : null);
    if (principals == null) {
      replace(membersBody, tools, el('p', { class: 'muted' }, 'The member list is not available from this server.'));
      return;
    }
    const rows = members();
    let addForm = null;
    if (isAdmin) {
      const candidates = principals.filter((p) => !p.revokedAt && !membershipOf(p));
      const select = el('select', { 'aria-label': 'Member to add' },
        candidates.map((p) => el('option', { value: p.slug }, `${p.label} (${p.slug})`)));
      const addBtn = el('button', { class: 'btn btn-small', type: 'button', disabled: !candidates.length }, 'Add member');
      addBtn.addEventListener('click', async () => {
        const slug = select.value;
        const target = principals.find((p) => p.slug === slug);
        if (!target) return;
        try {
          const updated = await api.put(`/api/workspaces/${enc(wsSlug)}/members/${enc(slug)}`, { canWrite: true });
          Object.assign(target, updated);
          replace(memberMessage);
          toast(`${slug} added to ${wsSlug}.`, { kind: 'good' });
          paintMembers();
        } catch (e) {
          replace(memberMessage, notice('critical', friendlyMessage(e)));
        }
      });
      addForm = el('div', { class: 'form-row ws-form' }, el('label', { class: 'ws-form-k' }, 'Add a member'), select, addBtn);
    }
    replace(membersBody,
      tools,
      rows.length
        ? el('div', { class: 'cf-tblwrap' }, el('table', {},
          el('thead', {}, el('tr', {}, el('th', {}, 'Member'), el('th', {}, 'Role'), el('th', {}, ''))),
          el('tbody', {}, rows.map((p) => el('tr', { class: p.revokedAt ? 'revoked' : '', 'data-member': p.slug },
            el('td', {}, el('span', { class: 'cf-key' }, p.slug),
              p.label && p.label !== p.slug ? [' ', el('span', { class: 'muted' }, p.label)] : null,
              p.slug === ctx.state?.me?.slug ? el('span', { class: 'muted' }, ' (you)') : null),
            el('td', {}, roleCell(p)),
            el('td', {}, p.revokedAt ? el('span', { class: 'muted' }, 'revoked') : null))))))
        : el('p', { class: 'muted' }, 'No member of this workspace is listed.'),
      addForm,
      memberMessage);
    page?.setSummary('members', membersSummary());
  }

  // ---- Agents: the roles as lines and the door to Workspace settings ------------------------------------------

  // "#/workspaces/<slug>?history=<policyKey>:<rev>" (a session's frozen binding links here) -- the Agents
  // section opens on arrival and a child card under the lines shows the Roles with that role's History on that revision. Admin
  // only (the section is).
  const historyTarget = isAdmin ? parseHistoryTarget(ctx.hash ?? '') : null;
  const settingsHref = `#/settings/workspace/${enc(wsSlug)}`;

  function historyCard() {
    const host = el('div', {});
    const spare = { profiles: el('div', {}), defaults: el('div', {}), session: el('div', {}), rules: el('div', {}), repos: el('div', {}) };
    replace(host, loading());
    Promise.resolve().then(async () => {
      const endpoints = await api.get('/api/endpoints');
      replace(host);
      await renderWorkspaceSettings(null, ctx, wsSlug, endpoints, { hosts: { roles: host, ...spare }, historyTarget });
    }).catch((e) => replace(host, notice('critical', friendlyMessage(e))));
    return childCard({ kind: 'history', title: `History of ${historyTarget.policyKey}`, rest: `rev ${historyTarget.revision} · from a session's binding`, body: host });
  }

  function mountAgents(body) {
    const box = el('div', { class: 'card ws-box ws-agents' },
      toolsRow('the roles of this workspace · editing a role is on Workspace settings',
        el('a', { class: 'btn btn-small btn-primary', href: settingsHref, 'data-act': 'workspace-settings' }, 'Open workspace settings')),
      loading('Reading the roles…'));
    replace(body, box);
    api.get(`/api/workspaces/${enc(wsSlug)}/role-policies`).then((list) => {
      const roles = Array.isArray(list) ? list : (Array.isArray(list?.policies) ? list.policies : []);
      const tools = box.firstChild;
      replace(box, tools,
        roles.length
          ? roles.map((p) => {
            const parts = roleLineParts(p);
            return flatLine({ title: parts.title, rest: parts.rest, line: parts.variants, chip: el('span', { class: 'ppr-tx', 'data-one': '', title: parts.ceiling }, parts.ceiling), when: parts.rev, data: { 'data-policy': p.policyKey } });
          })
          : el('p', { class: 'muted' }, 'No role policy in this workspace yet.'),
        roles.length ? el('p', { class: 'muted small ws-more' }, '★ default variant · $ metered (API-billed) · editing a role, the auxiliary model roles, the session default and the task rules are on Workspace settings') : null,
        historyTarget ? historyCard() : null);
      page?.setSummary('agents', rolesSummary(roles));
    }, (e) => {
      const tools = box.firstChild;
      replace(box, tools, el('p', { class: 'muted' }, `The roles could not be read: ${friendlyMessage(e)}`), historyTarget ? historyCard() : null);
      page?.setSummary('agents', 'not read');
    });
  }

  // ---- Vaults ---------------------------------------------------------------------------------------------------------------

  const vaultRepos = () => repos.filter((r) => isVaultKey(r.repoKey));
  const vaultLinks = () => (linkRows ?? []).filter((l) => isVaultKey(l.toSlug));
  const vaultsSummary = () => `${plural(vaultRepos().length, 'vault repo')} · ${plural(vaultLinks().length, 'linked vault workspace')}`;
  function paintVaults(box) {
    const repoRows = vaultRepos();
    const linked = vaultLinks();
    replace(box,
      toolsRow(`${plural(repoRows.length, 'vault repo')} · linked vault workspaces: ${linked.length ? linked.map((l) => l.toSlug).join(', ') : 'none'}`),
      repoRows.length || linked.length
        ? [
          repoRows.map((r) => flatLine({
            ord: 'V', title: keyOf(r.repoKey), rest: `${wsSlug}/${r.repoKey} · a repo of this workspace`,
            line: el('span', {}, `${fmtCount(r.files)} files`, r.files ? [' · ', el('a', { href: `#/repos/${r.id}/browse` }, 'Open in Explorer')] : null),
            chip: freshChip(r), data: { 'data-vault': r.repoKey },
          })),
          linked.map((l) => flatLine({
            ord: '→', title: el('a', { class: 'cf-key', href: `#/workspaces/${enc(l.toSlug)}` }, l.toSlug), rest: 'linked vault workspace',
            line: 'read through the link', data: { 'data-vault-link': l.toSlug },
          })),
        ]
        : el('p', { class: 'muted' }, 'No vault here: no repo keyed "vault" and no linked vault workspace.'),
      el('p', { class: 'field-help ws-more' },
        'A vault is a naming convention today — a repo keyed "vault" (or a linked workspace named like one); nothing in the data marks it as one.'));
  }
  function paintVaultsLive() { if (vaultsHost) paintVaults(vaultsHost); }
  let vaultsHost = null;

  // ---- Devices & push (admin): one line and the door to Settings ---------------------------------------------------

  function mountDevices(body) {
    replace(body, el('div', { class: 'card ws-box ws-devices' },
      toolsRow('instance-level today: no per-workspace binding yet',
        el('a', { class: 'btn btn-small', href: '#/settings', 'data-act': 'devices' }, 'Open Settings › Devices')),
      el('p', { class: 'ppr-lead' }, 'Paired devices and push belong to the instance, not to one workspace: Settings lists every paired device and its push setting.')));
  }

  // ---- Danger zone (admin) ----------------------------------------------------------------------------------------------------
  //
  // The delete cascade is designed now (Storage::delete_workspace): repos are detached to Unassigned, memberships removed, memories
  // unbound to global — nothing indexed and no memory is destroyed. The gate here is the GitHub pattern: danger styling +
  // type-the-slug-to-confirm, because "severs every binding of a whole workspace" is one click too cheap without it.

  const dangerMessage = el('div', {});
  async function deleteWorkspace() {
    const ok = await confirm({
      title: `Delete workspace "${ws.label}"?`,
      body: `This detaches its ${ws.projectCount ?? repos.length} project(s) to Unassigned, removes its ${ws.memberCount ?? members().length} membership(s), ` +
        'and unbinds its memories (they become global). Indexed content and memories are NOT deleted — ' +
        'but the workspace, its slug, and every binding to it are gone. Agents and .mcp.json files naming ' +
        `"${ws.slug}/..." repos will fail until the projects are adopted into a workspace again.`,
      confirmLabel: 'Delete this workspace',
      danger: true,
      typeToConfirm: ws.slug,
    });
    if (!ok) return;
    try {
      const result = await api.del(`/api/workspaces/${enc(ws.slug)}`);
      toast(`Workspace "${ws.slug}" deleted. ${result.detachedRepos} project(s) moved to Unassigned, `
        + `${result.removedMembers} membership(s) removed, ${result.unboundMemories} memorie(s) became global.`, { kind: 'good' });
      ctx.navigate('#/workspaces');
    } catch (e) {
      replace(dangerMessage, notice('critical', friendlyMessage(e)));
    }
  }
  function mountDanger(body) {
    replace(body, el('div', { class: 'card card-danger ws-box ws-danger' },
      toolsRow('delete the workspace'),
      el('dl', { class: 'cf-brief' },
        el('dt', { class: 'no' }, 'What it does'),
        el('dd', {}, 'Delete this workspace: its repos detach to Unassigned, its memberships are removed and its memories become global. Nothing indexed and no memory is destroyed.')),
      el('div', { class: 'form-row ws-form' },
        el('button', {
          class: 'btn btn-danger', type: 'button',
          title: 'Delete this workspace (asks for typed confirmation first).',
          onclick: deleteWorkspace,
        }, 'Delete this workspace…'),
        el('span', { class: 'field-help' }, 'Asks for the slug, typed, before anything is sent.')),
      dangerMessage));
  }

  // ---- the page ---------------------------------------------------------------------------------------------------------------

  // the drawn order (the toolbar's order, and the reading order of one column)
  const panelDefs = [
    { id: 'repos', title: 'Repos', icon: 'folder', keepMounted: true, mount: paintRepos },
    { id: 'links', title: 'Links to other workspaces', icon: 'hub', keepMounted: true, mount(body) { replace(body, linksBody); paintLinks(); } },
    { id: 'members', title: 'Members & roles', icon: 'group', keepMounted: true, mount(body) { replace(body, membersBody); paintMembers(); } },
  ];
  if (isAdmin) panelDefs.push({ id: 'agents', title: 'Agents', icon: 'terminal', keepMounted: true, mount: mountAgents });
  panelDefs.push({ id: 'vaults', title: 'Vaults', icon: 'folder', keepMounted: true, mount(body) { vaultsHost = el('div', { class: 'card ws-box ws-vaults' }); replace(body, vaultsHost); paintVaults(vaultsHost); } });
  if (isAdmin) {
    panelDefs.push(
      { id: 'devices', title: 'Devices & push', icon: 'dashboard', keepMounted: true, mount: mountDevices },
      { id: 'danger', title: 'Danger zone', icon: 'warning', keepMounted: true, mount: mountDanger });
  }

  const subLine = summary
    ? `${plural(summary.repos.count, 'repo')} · ${plural(summary.plans.active, 'active plan')} · ${fmtCount(summary.sessions.running)} sessions running`
    : null;
  page = panelPage({
    ctx, key: 'workspace',
    header: {
      crumbs: [{ label: 'Configure', onClick: () => ctx.navigate('#/configure') }, { label: 'Workspaces', onClick: () => ctx.navigate('#/workspaces') }, { label: ws.label }],
      title: ws.label,
      sub: [
        el('span', { class: 'mono' }, ws.slug), ' ',
        badge('neutral', 'workspace'), ' ',
        badge(isAdmin ? 'info' : 'neutral', isAdmin ? 'admin view' : 'member view'),
        subLine ? [' ', el('span', { class: 'muted ws-sub-counts' }, subLine)] : null,
        el('span', { class: 'ws-sub-what' },
          ` · what this workspace holds, who may act in it${isAdmin ? ' and how its agents are set up' : ''}. A repo is one row that opens in place.${isAdmin ? '' : ' You see it read-only.'}`),
      ],
      actions: isAdmin ? [
        el('a', { class: 'btn btn-small', href: settingsHref, 'data-act': 'header-settings' }, 'Workspace settings'),
        el('button', { class: 'btn btn-primary btn-small', type: 'button', 'data-act': 'register-repo', onclick: openRegister }, '+ Register repo'),
      ] : [],
    },
    panels: panelDefs,
    defaults: { devices: 'collapsed', danger: 'collapsed' },
    // TWO COLUMNS: Repos, Agents and the Danger zone the main stack; Links, Members & roles, Vaults and
    // Devices & push the side one, from a 1900 px window while the page itself is at least 1200 px wide (style.css CONFIGURE-STACKS).
    // Under that the page is one column in the drawn order (style.css CONFIGURE-WORKSPACE).
    columns: { detail: ['links', 'members', 'vaults', 'devices'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX },
    v2: true,
  });
  page.element.classList.add('workspace-page', 'configure-page', 'ui-stacks-main-side');
  if (historyTarget) page.layout.set('agents', 'expanded'); // the deep link: Agents open (a stored "collapsed" would hide it)
  // the strip, full width between the header and the section buttons
  const bar = page.element.querySelector('.ui-panel-page-bar');
  page.element.insertBefore(el('div', { class: 'ws-glance' },
    glance(workspaceGlance({ summary, freshness, repos }), { label: `${ws.label} at a glance` }),
    summary ? null : el('p', { class: 'muted ws-hero-note' }, SUMMARY_MISSING_NOTE)), bar);

  page.setSummary('repos', reposSummary());
  page.setSummary('links', linksSummary());
  page.setSummary('members', membersSummary());
  page.setSummary('vaults', vaultsSummary());
  if (isAdmin) {
    if (page.layout.get('agents') !== 'expanded') page.setSummary('agents', 'the roles of this workspace · open to read them');
    page.setSummary('devices', 'instance-level today — no per-workspace binding yet');
    page.setSummary('danger', '1 action · the slug typed first');
  }

  // Router-contract teardown — cancels any path-filter debounce still pending in a card that was open when navigation
  // away from this workspace happened.
  return mountPage(container, page, () => { for (const d of pendingDebounces) d.cancel(); });
}
