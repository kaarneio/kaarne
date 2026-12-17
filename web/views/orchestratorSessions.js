// SPDX-License-Identifier: AGPL-3.0-or-later
// Orchestrator › Sessions, #/orchestrator/sessions: the Agent sessions table as a page of its own, next to the board.
//
// The table is views/sessions.js's agentSessionsPanel, imported and mounted UNCHANGED (its body belongs to the group-by-org
// feature: the panel draws the "Group by None | Org chart" control, this page only puts the panel's
// groupControl in the panel header's actions slot). The Knowledge › Sessions page keeps the sittings and is called Sittings.
//
// Above the table: four tiles (Running, Needs you, Untitled, Sittings) drawn with the plan page's glance strip classes
// (.ppr-glance / .ppr-tile, style.css PLAN-PAGE-REDESIGN; no rule of its own, two per-node values: TILE_STRIP_STYLE). They count the rows the table lists: the
// panel's own rows, read again on every draw of the panel, so a tile and the table never disagree and the page makes no
// second request. A tile is a button, as on the plan page: the three counts open the board (where the same sessions are
// live), Sittings opens #/sessions.
//
// WHO SEES WHAT — each rule in ONE named place:
//   sessionsPageVisibleTo(me): every signed-in member gets the page
//     (GET /api/agent-sessions is a member route, DeviceRoutes.cpp); admins only would be a change to its one line.
//     The menu row has its own place for the same question: showsSessionsRow() in views/menuAreas.js.
//   Select mode: showsSelectMode(me) = admins. Not sessionsPageVisibleTo: Select ends in DELETE /api/agent-sessions/:id, an admin-only
//     route, so anyone else gets the same table read-only. The panel always draws its "Select…" button (its body is not
//     this page's to edit), so for a reader the page takes the button out after every draw of the panel.

import { el, replace } from '../dom.js';
import { panelPage } from '../ui/page.js';
import { emptyState } from '../ui/states.js';
import { mountPage } from './workPagePanels.js';
import { scopeWorkspace } from '../ui/scope.js';
import { currentScope } from '../ui/scopeRows.js';
import { agentSessionsPanel } from './sessions.js';
import { sessionStateKey } from '../ui/sessionStateWords.js'; // the one state table (needs you = its key)
import { liveSessions, LIVE_LABEL } from './liveSessions.js'; // the one Live count and its word, shared with the Overview tile

export const SESSIONS_PAGE_HASH = '#/orchestrator/sessions';
export const SESSIONS_PAGE_KEY = 'orchestrator-sessions';
const BOARD_HASH = '#/orchestrator';
const SITTINGS_HASH = '#/sessions';

// The page is for every member; the table is read-only without Select (showsSelectMode).
// Admins only would be: return me?.isAdmin === true;
export function sessionsPageVisibleTo(_me) {
  return true;
}

// Select mode deletes, and the DELETE route is admin-only.
export function showsSelectMode(me) {
  return me?.isAdmin === true;
}

const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;

// "needs you" is the table's key (sessionStateWords.js), the same reading as the side menu and the cards. A running
// session with an open question is NOT counted on that alone: the row carries no question ruler, and a question an agent rules
// asks the user nothing (the questions that ask the user are the Needs-you page's own).
const needsYou = (r) => sessionStateKey(r) === 'needs-you';
const titleOf = (r) => String(r?.title ?? '').trim();

// The two things .ppr-glance says for the plan page that do not fit this one, set on the strip itself (CSSOM, the house
// idiom for a per-node value: dom.js applyStyle; style.css is not this task's to edit):
//   columns  the plan page's grid has five; this strip has four tiles, so the fifth column would stay empty from 1200 px
//            up. As many equal columns as fit, never under 150 px: four at desktop widths, two on a phone.
//   margin   the class's bottom margin clears the plan page's sticky toolbar row and is computed from the content bar's
//            height; where that bar wraps (a phone) it goes NEGATIVE. This page has no toolbar row (its one panel has no
//            hide button), so the panel would be pulled 56 px up over the tiles at 390 px. A plain gap instead.
const TILE_STRIP_STYLE = { 'grid-template-columns': 'repeat(auto-fit, minmax(150px, 1fr))', 'margin-bottom': '0.75rem' };

// The four tiles as plain data, so the page and the test read the same thing:
//   [{ key, label, value, of, detail, full, tone: ''|'warn'|'quiet', href, opens }]
// `rows` = the rows the table lists (already narrowed to the scope), or null while they are not read (`failed`: the read
// failed). Quick chats are listed by the table and left out of the three counts.
export function sessionTiles(rows, { failed = false } = {}) {
  const sittings = {
    key: 'sittings', label: 'Sittings', tone: 'quiet', value: 'Knowledge › Sittings', of: '',
    detail: 'what the session tool recorded: one row per sitting', href: SITTINGS_HASH, opens: 'Sittings',
  };
  const board = { href: BOARD_HASH, opens: 'the board' };
  if (!Array.isArray(rows)) {
    const detail = failed ? 'the list could not be read' : 'reading the list…';
    return [
      { key: 'running', label: LIVE_LABEL, tone: 'quiet', value: '—', of: '', detail, ...board },
      { key: 'needs', label: 'Needs you', tone: 'quiet', value: '—', of: '', detail, ...board },
      { key: 'untitled', label: 'Untitled', tone: 'quiet', value: '—', of: '', detail, ...board },
      sittings,
    ];
  }
  const own = rows.filter((r) => !r.isQuick);
  const quick = rows.length - own.length;
  const live = liveSessions(rows); // the one shared count: live = active + needs you + idle, no quick chats, a rotated lineage once
  const waiting = own.filter(needsYou);
  const untitled = own.filter((r) => !titleOf(r));

  const first = waiting[0] ? (titleOf(waiting[0]) || waiting[0].sessionId || 'a session') : '';
  const byRole = new Map();
  for (const r of untitled) byRole.set(r.role || '', (byRole.get(r.role || '') ?? 0) + 1);
  const roles = [...byRole].sort((a, b) => b[1] - a[1] || a[0].localeCompare(b[0]))
    .map(([role, n]) => (role ? `${n} ${role}` : `${n} with no role`));

  return [
    {
      key: 'running', label: LIVE_LABEL, tone: '', value: String(live.length), of: '',
      detail: `of ${plural(own.length, 'session')} listed${quick ? ` · ${plural(quick, 'quick chat')} not counted` : ''}`, ...board,
    },
    {
      key: 'needs', label: 'Needs you', tone: waiting.length ? 'warn' : '', value: String(waiting.length), of: '',
      detail: waiting.length ? `${first}${waiting.length > 1 ? ` and ${waiting.length - 1} more` : ''}` : 'no session waits for input',
      full: waiting.length ? waiting.map((r) => titleOf(r) || r.sessionId).join(' · ') : undefined, ...board,
    },
    {
      key: 'untitled', label: 'Untitled', tone: '', value: String(untitled.length), of: '',
      detail: untitled.length ? roles.join(', ') : 'every session has a title', ...board,
    },
    sittings,
  ];
}

// A one-line slot (the plan page's rule): cut with an ellipsis, never wraps, the full text in the tooltip.
const oneLine = (text, full, cls) => el('span', { class: `ppr-tx ${cls}`, 'data-one': '', title: String(full ?? text) }, text);

function tileNode(t, ctx) {
  const spoken = `${t.label}: ${t.value}${t.of ? ` ${t.of}` : ''}. ${t.detail}`.replace(/\s+/g, ' ').trim();
  return el('button', {
    class: `ppr-tile ppr-tile-${t.key}${t.tone ? ` ppr-tile-${t.tone}` : ''}`, type: 'button', 'data-tile': t.key, 'data-href': t.href,
    'aria-label': `${spoken} — open ${t.opens}`, title: spoken, onclick: () => ctx?.navigate?.(t.href),
  },
  el('span', { class: 'ppr-tk' }, t.label),
  el('span', { class: 'ppr-tvrow' }, oneLine(t.value, t.value, 'ppr-tv'), t.of ? oneLine(t.of, t.of, 'ppr-of') : null),
  oneLine(t.detail, t.full ? `${t.detail} — ${t.full}` : t.detail, 'ppr-td'));
}

// render(container, ctx) is the router's call. The third argument is for the tests: `visibleTo` swaps the
// visibility predicate (so the admins-only branch is exercised while the open one is built), `deps` goes to the panel (the dialog, the clock).
export async function render(container, ctx, { visibleTo = sessionsPageVisibleTo, deps = {} } = {}) {
  const me = ctx?.state?.me;
  const canSelect = showsSelectMode(me);
  const header = {
    crumbs: [{ label: 'Orchestrator', onClick: () => ctx.navigate(BOARD_HASH) }, { label: 'Sessions' }],
    title: 'Sessions',
    sub: `Every agent session kaarne spawned, running or ended: the list behind the board${canSelect ? ', with Select mode for clean-up' : ''}.`,
  };

  if (!visibleTo(me)) {
    // Admins only: no table and no request for anyone else.
    const closed = panelPage({
      ctx, key: SESSIONS_PAGE_KEY, header, v2: true,
      panels: [{
        id: 'agent-sessions', title: 'Agent sessions', noHide: true,
        mount(body) { replace(body, emptyState({ text: 'The agent sessions list is shown to admins.' })); return undefined; },
      }],
    });
    closed.element.classList.add('orch-sessions-page');
    return mountPage(container, closed);
  }

  // The panel narrows its rows to the scope before it lists them; the tiles count the same rows.
  const scope = currentScope(ctx);
  const scopedWs = scopeWorkspace(scope);
  const scopedRepo = scope?.kind === 'repo' ? scope.repo : null;
  const listed = (rows) => rows.filter((r) => (!scopedWs || r.workspaceSlug === scopedWs) && (!scopedRepo || r.repo?.repoKey === scopedRepo));

  const strip = el('div', { class: 'ppr-glance', role: 'group', 'aria-label': 'The agent sessions at a glance', style: TILE_STRIP_STYLE });
  const paintTiles = (rows, opts) => replace(strip, sessionTiles(rows, opts).map((t) => tileNode(t, ctx)));

  let page = null;
  let host = null;
  const dropSelect = () => { for (const btn of host?.querySelectorAll('.sm-enter') ?? []) btn.remove(); };
  const paintFromPanel = () => {
    const rows = agents.state.rows;
    if (rows) paintTiles(listed(rows)); else paintTiles(null, { failed: true });
  };
  const agents = agentSessionsPanel(ctx, {
    deps,
    // The panel calls this on every draw of its list (and with '' when the read failed), just before it replaces its
    // body: the tiles follow the rows it holds now, and a reader's Select button goes once that draw has finished.
    onSummary: (text) => {
      page?.setSummary('agent-sessions', text);
      paintFromPanel();
      if (!canSelect) queueMicrotask(dropSelect);
    },
  });

  page = panelPage({
    ctx, key: SESSIONS_PAGE_KEY, header, v2: true, // The content card system
    // The panel's 'Group by None | Org chart' sits in its header (the panel keeps it current), never in its body.
    panels: [{ id: 'agent-sessions', title: 'Agent sessions', noHide: true, actions: agents.groupControl, mount: (body) => { host = body; return agents.mount(body); } }],
  });
  page.element.classList.add('orch-sessions-page');
  // The strip sits between the header and the (empty) toolbar row, where the plan page puts its own.
  const bar = page.element.querySelector('.ui-panel-page-bar');
  if (bar) page.element.insertBefore(strip, bar); else page.element.append(strip);
  paintTiles(null);
  // A stored layout can keep the panel folded: it is then not mounted and draws nothing, so the page asks the panel to
  // read its rows for the tiles (the same request the panel makes when it opens).
  if (!host) agents.reload().then(paintFromPanel, () => {});
  return mountPage(container, page);
}
