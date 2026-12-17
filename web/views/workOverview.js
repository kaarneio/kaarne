// SPDX-License-Identifier: AGPL-3.0-or-later
// #/work: the Work overview.
// The Rhythm layout with per-plan cards inside
// the collapsed ledger panel (this is the
// workspace-scoped overview).
//
//   tiles    Finished today · Last 7 days · Streak · Going stale · Wait for a ruling
//   panels   Added and finished (bars) · Where the tasks stand (donut) · Going
//            stale (ui/staleCard.js) · Pace, plan by plan · What is left (the
//            ledger), collapsed
//   header   Export: the ledger as Markdown, downloaded AND copied, built here in
//            the browser from GET /api/work/ledger (no server change)
//
// This page replaces the Work section of groupOverview.js, the foot strip of the
// Plans page (workPlansActivity.js) and the ledger page (workLedger.js):
// '#/work/ledger' is now redirectLedger below, which lands on '#/work?ledger=open'.
//
// Everything counted or written out lives in workOverviewData.js (pure, covered by
// web/workOverview.test.mjs); this file only fetches and draws. One fetch per
// feed on mount; the page does not poll. The stale list is for humans only: it is
// never in session(digest), recall or the nudge tool.

import { api } from '../api.js';
import { routeHash, currentRoute, navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { el, replace, fmtCount, fmtAgo, copyNotice } from '../dom.js';
import { panelPage, pageHeader } from '../ui/page.js';
import { card, stateCard } from '../ui/card.js';
import { bars, donut, sparkline } from '../ui/chart.js';
import { staleCard } from '../ui/staleCard.js';
import { staleItems, isSnoozed, staleDaysPref } from '../ui/staleness.js';
import { chip, questionChip } from '../ui/chips.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { paintSet, mountPage, addFilterRow } from './workPagePanels.js';
import { workScope, loadSections, flatten, withWorkspace, repoHint } from './workScope.js';
import { taskStatusBadge } from './workShared.js';
import { releaseLine } from './workReleases.js';
import {
  rhythmStats, dailyAddedFinished, statusSegments, cancelledCount, deferredCount, paceByPlan,
  ledgerPlans, ledgerSummary, ledgerPlanState, ledgerMarkdown, ledgerFilename,
  LEDGER_OPEN_HASH, wantsLedgerOpen,
} from './workOverviewData.js';

const enc = encodeURIComponent;
const planHref = (id) => `#/work/plans/${enc(id)}`;
const plural = (n, one, many = `${one}s`) => `${fmtCount(n)} ${n === 1 ? one : many}`;
const days = (n) => `${n} day${n === 1 ? '' : 's'}`;
const isOpenTask = (t) => t.status === 'pending' || t.status === 'in_progress' || t.status === 'blocked';

// The panels, in page order. Each has its own toolbar glyph, so the toolbar never
// shows two alike (web/workOverview.test.mjs pins it).
export const PANEL_ICONS = {
  added: 'dashboard', stand: 'hub', stale: 'history', pace: 'check', ledger: 'clipboard',
};

// '#/work/ledger' -> '#/work?ledger=open' (replace, not push: Back must not land
// on the address that redirects again). Registered in app.js's route table.
export const redirectLedger = {
  render(container) {
    replace(container, el('p', { class: 'muted' }, 'Opening the Work overview…'));
    // Inside a pinned tab the tab re-routes itself (it has no history, so that is its replace); location.replace
    // would move the live address instead and leave the tab stuck on "Opening…".
    if (currentRoute()) navigateHash(LEDGER_OPEN_HASH);
    else location.replace(LEDGER_OPEN_HASH);
  },
};

// --- export ------------------------------------------------------------------------

// runExport(ledger, {workspace, now, doc, nav}) -> {filename, text, copied}: the
// ledger as a .md file the browser downloads, and the same text on the
// clipboard. `copied` is false when the clipboard refused (an insecure origin, a
// denied permission); the download still happened.
export async function runExport(ledger, { workspace = null, now = null, doc = document, nav = globalThis.navigator } = {}) {
  const text = ledgerMarkdown(ledger, { workspace, now });
  const filename = ledgerFilename({ workspace, now });
  const url = URL.createObjectURL(new Blob([text], { type: 'text/markdown;charset=utf-8' }));
  const a = doc.createElement('a');
  a.href = url;
  a.download = filename;
  a.click();
  // The click starts the download synchronously; releasing the URL a moment
  // later keeps it valid for browsers that read the blob asynchronously.
  setTimeout(() => URL.revokeObjectURL(url), 4000);
  let copied = false;
  try {
    if (nav?.clipboard?.writeText) { await nav.clipboard.writeText(text); copied = true; }
  } catch { copied = false; }
  return { filename, text, copied };
}

function exportButton(ledger, workspace) {
  const label = 'Export';
  const btn = el('button', {
    class: 'btn work-export', type: 'button', disabled: !ledger,
    title: ledger ? 'Download the ledger as a Markdown file and copy it to the clipboard' : 'The ledger feed is not available',
  }, label);
  let timer = null;
  btn.addEventListener('click', async () => {
    btn.disabled = true;
    try {
      const { copied } = await runExport(ledger, { workspace });
      btn.textContent = copied ? 'Downloaded + copied' : 'Downloaded (copy blocked)';
      copyNotice(copied ? 'Ledger downloaded and copied to the clipboard.' : 'Ledger downloaded — the clipboard was blocked.', copied ? 'success' : 'warning'); // UX-NOTICES
    } catch {
      btn.textContent = 'Export failed';
    }
    btn.disabled = false;
    clearTimeout(timer);
    timer = setTimeout(() => { btn.textContent = label; }, 3000);
  });
  return btn;
}

// Under All the header holds ONE control however many workspaces there are (the actions slot does not
// wrap): a select that lists the workspaces and exports the ledger of the one picked. A workspace
// whose ledger feed is unavailable is listed but disabled.
function exportSelect(sections) {
  const label = 'Export ledger…';
  const first = el('option', { value: '' }, label);
  const select = el('select', { class: 'sort-select work-export', 'aria-label': 'Export a workspace ledger', title: 'Download one workspace ledger as a Markdown file and copy it to the clipboard' },
    first,
    sections.map((sec) => el('option', { value: sec.slug, disabled: !sec.data?.ledger }, sec.label)));
  let timer = null;
  select.addEventListener('change', async () => {
    const sec = sections.find((x) => x.slug === select.value);
    select.value = '';
    if (!sec?.data?.ledger) return;
    select.disabled = true;
    try {
      const { copied } = await runExport(sec.data.ledger, { workspace: sec.slug });
      first.textContent = copied ? 'Downloaded + copied' : 'Downloaded (copy blocked)';
    } catch {
      first.textContent = 'Export failed';
    }
    select.disabled = false;
    clearTimeout(timer);
    timer = setTimeout(() => { first.textContent = label; }, 3000);
  });
  return select;
}

// --- panels ------------------------------------------------------------------------

function paintAdded(body, tasks, now) {
  const d = dailyAddedFinished(tasks, { now, days: 14 });
  replace(body, el('div', { class: 'surf work-surf' },
    bars({
      series: [{ label: 'Added', values: d.added, tone: 'cat1' }, { label: 'Finished', values: d.finished, tone: 'done' }],
      labels: d.labels, label: 'Tasks added and finished per day', period: 'in the last 14 days',
    }),
    el('p', { class: 'muted small work-caption' },
      `14 days: ${plural(d.totals.added, 'task')} added, ${d.totals.finished} finished. Hover a bar for its day.`)));
}

function paintStand(body, tasks) {
  const segments = statusSegments(tasks);
  const open = tasks.filter(isOpenTask).length;
  const cancelled = cancelledCount(tasks);
  const deferred = deferredCount(tasks);
  const hidden = [cancelled ? `${cancelled} cancelled` : null, deferred ? `${deferred} deferred` : null].filter(Boolean).join(', ');
  replace(body, el('div', { class: 'surf work-surf' },
    donut(segments, { label: 'Where the tasks stand' }),
    el('p', { class: 'muted small work-caption' },
      `${plural(open, 'task')} still open · ${fmtCount(tasks.length)} ever filed${hidden ? ` (${hidden}, not shown)` : ''}.`)));
}

function paintPace(body, rows) {
  if (!rows.length) {
    replace(body, emptyState({ icon: 'check', text: 'No plan has finished a task in the last 8 weeks.' }));
    return;
  }
  replace(body, el('div', { class: 'surf work-surf' },
    el('ul', { class: 'work-pace-list' }, rows.map((r) => el('li', { class: 'work-pace-row' },
      el('a', { class: 'work-pace-title', href: planHref(r.planId) }, r.title),
      el('span', { class: 'work-pace-spark' },
        sparkline(r.weekly, { label: `${r.title}: tasks finished per week`, tone: r.quietDays != null ? 'muted' : 'working' })),
      el('span', { class: 'work-pace-left muted small' },
        `${r.left} left${r.quietDays != null ? ` · quiet ${r.quietDays} day${r.quietDays === 1 ? '' : 's'}` : ''}`)))),
    el('p', { class: 'muted small work-caption' }, 'Tasks finished per week, last 8 weeks, oldest first. Plans that finished nothing for two weeks are grey.')));
}

function openList(plan) {
  const tasks = plan.open_tasks ?? [];
  const questions = plan.open_questions ?? [];
  const shown = tasks.slice(0, 5);
  return el('ul', { class: 'work-open-list' },
    shown.map((t) => el('li', {}, taskStatusBadge(t.status), ' ', t.title)),
    tasks.length > shown.length ? el('li', { class: 'muted' }, `+ ${tasks.length - shown.length} more`) : null,
    questions.slice(0, 3).map((q) => el('li', { class: 'ledger-question' },
      el('span', { class: 'question-mark', 'aria-hidden': 'true' }, '?'), ' ', q.title)),
    questions.length > 3 ? el('li', { class: 'muted' }, `+ ${questions.length - 3} more questions`) : null);
}

function ledgerPlanCard(plan) {
  const q = (plan.open_questions ?? []).length;
  return stateCard({
    state: ledgerPlanState(plan),
    title: plan.title,
    href: planHref(plan.plan_id),
    meta: plan.tasks_total > 0 ? `${plan.tasks_done ?? 0}/${plan.tasks_total}` : 'not decomposed',
    chips: [chip(plan.status, { tone: 'neutral', dot: false }), questionChip(q)],
    chipsSig: `${plan.status}/${q}`,
    foot: ((plan.open_tasks ?? []).length || q)
      ? openList(plan)
      : (plan.tasks_total > 0 ? 'Nothing left — closed out.' : 'Nothing recorded yet.'),
  });
}

function ledgerSection(title, hint, content) {
  return el('section', { class: 'work-ledger-sub surf' },
    el('h3', {}, title, hint ? el('span', { class: 'hint' }, hint) : null),
    content);
}

function paintLedger(body, ledger, titleById) {
  if (!ledger) {
    replace(body, emptyState({ icon: 'warning', text: 'The ledger feed is not available — pick a workspace in the switcher.' }));
    return;
  }
  const plans = ledgerPlans(ledger);
  const taskLine = (t, extra = null) => el('li', { class: 'work-ledger-row' },
    taskStatusBadge(t.status), ' ', el('span', { class: 'work-ledger-row-title' }, t.title), extra);
  const shared = ledger.punch_list ?? [];
  const todos = ledger.todos ?? [];
  const loose = ledger.open_loose_questions ?? [];
  const closed = ledger.recently_closed ?? [];
  replace(body,
    ledgerSection('What is left, plan by plan', 'active and draft plans, and any plan with something open',
      plans.length
        ? el('div', { class: 'work-ledger-grid' }, plans.map(ledgerPlanCard))
        : emptyState({ icon: 'check', text: 'Nothing in play.' })),
    // Mock A's interior: the shared tasks on the left, the loose todos and the team's questions stacked on the right.
    el('div', { class: 'work-ledger-cols' },
      el('div', { class: 'work-ledger-col' },
        ledgerSection('Shared between plans', 'one task, linked to N plans, listed once',
          shared.length
            ? el('ul', { class: 'work-ledger-list' }, shared.map((t) => taskLine(t,
              el('span', { class: 'chip-row' }, (t.plan_ids ?? []).map((id) => el('a', { class: 'chip', href: planHref(id) }, titleById.get(id) ?? id))))))
            : emptyState({ text: 'No cross-plan gaps recorded.' }))),
      el('div', { class: 'work-ledger-col' },
        ledgerSection('Todos', 'tasks with no plan',
          todos.length ? el('ul', { class: 'work-ledger-list' }, todos.map((t) => taskLine(t))) : emptyState({ text: 'No open todos.' })),
        ledgerSection('Questions to the team', 'no plan owns these',
          loose.length
            ? [el('ul', { class: 'work-ledger-list' }, loose.map((qq) => el('li', { class: 'work-ledger-row ledger-question' },
              el('span', { class: 'question-mark', 'aria-hidden': 'true' }, '?'), ' ', qq.title))),
            el('p', {}, el('a', { class: 'btn btn-small', href: '#/work/questions' }, 'Rule on these'))]
            : emptyState({ text: 'None — nothing awaits a team ruling.' })))),
    ledgerSection('Recently closed', null,
      closed.length
        ? el('ul', { class: 'work-ledger-list' }, closed.map((t) => el('li', { class: 'work-ledger-row' },
          el('span', { class: 'work-ledger-row-title' }, t.title),
          t.plan_id ? el('a', { class: 'chip', href: planHref(t.plan_id) }, titleById.get(t.plan_id) ?? t.plan_id) : null,
          el('span', { class: 'muted small', title: t.closed_at ?? '' }, fmtAgo(t.closed_at)))))
        : emptyState({ text: 'Nothing closed recently.' })));
}

// Under All the ledger panel holds one ledger per workspace, each under its own heading; a
// workspace with nothing in its ledger is only the heading (collapsed).
const ledgerIsEmpty = (l) => !l || !['plans', 'punch_list', 'todos', 'recently_closed', 'open_loose_questions']
  .some((k) => (l[k] ?? []).length);

function paintLedgers(body, sections, titleById) {
  replace(body, ...sections.map((sec) => {
    const holder = el('div', { class: 'work-ws-section', 'data-ws': sec.slug });
    const empty = ledgerIsEmpty(sec.data?.ledger);
    holder.append(el('h3', { class: 'work-ws-heading' }, sec.label,
      el('span', { class: 'hint' }, sec.error ? 'could not be read' : !sec.data?.ledger ? 'ledger not available' : empty ? 'nothing here yet' : '')));
    if (empty) holder.classList.add('is-empty');
    else {
      const sub = el('div', {});
      paintLedger(sub, sec.data.ledger, titleById);
      holder.append(sub);
    }
    return holder;
  }));
}

// --- tiles, goal line, stale cap ----------------------------------------------------

// A stat tile that is a link: the kit's tile variant with an href (statTile has no such argument).
function linkTile(label, value, note, iconName, href) {
  return card({
    variant: 'tile', icon: iconName, title: label, href,
    body: [el('div', { class: 'stat-value' }, value), el('div', { class: 'stat-note' }, note)],
  });
}

// The workspace's current goal as the header's sub line (a string, or the release link); null when there is none (the static sentence stays).
// A workspace with an open, tagged release reads 'release v3.0.0 — open — 33/38 plans · stage 4
// of 4 open · gates 3/7' and the line is a link to the Releases board; a goal with no tag falls back to the text below.
export function goalLine(goals) {
  const release = releaseLine(goals);
  if (release) return el('a', { class: 'release-line', href: '#/work/releases', title: 'Open the Releases board' }, release);
  const current = (goals ?? []).filter((g) => g.status === 'current')
    .sort((a, b) => (a.ordinal ?? Infinity) - (b.ordinal ?? Infinity))[0];
  if (!current) return null;
  const total = current.plan_counts?.total ?? 0;
  return `goal “${current.title}”: ${current.plan_counts?.done ?? 0} of ${total} plan${total === 1 ? '' : 's'} done`;
}

// The pair (Added and finished | Where the tasks stand) stays side by side down to this page width
// (page.js's default is 820): the donut and its legend still fit the narrow column at 700.
export const WORK_NARROW_BELOW_PX = 700;
export const STALE_CAP = 7;

// --- the page ----------------------------------------------------------------------

export async function render(container, ctx) {
  // The feeds are read per workspace (one read of each under a workspace
  // or repo scope, one per visible workspace under All, where the tiles and charts add them up
  // and the ledger panel keeps one ledger per workspace). The ledger keeps its required
  // ?workspace (ApiRoutes.cpp /api/work/ledger).
  const scope = workScope();
  let loaded;
  try {
    loaded = await loadSections(scope, async (ws) => {
      const [plans, tasks, questions, ledger, goals] = await Promise.all([
        api.get(withWorkspace('/api/work/plans', ws)),
        api.get(withWorkspace('/api/work/tasks', ws)),
        api.get(withWorkspace('/api/work/questions', ws)).catch(() => []),
        api.get(withWorkspace('/api/work/ledger', ws)).catch(() => null),
        api.get(withWorkspace('/api/work/goals', ws)).catch(() => []),
      ]);
      return { plans, tasks, questions, ledger, goals };
    });
    if (loaded.sections.length && loaded.sections.every((sec) => sec.error)) throw loaded.sections[0].error;
  } catch (e) {
    replace(container, pageHeader(ctx, { title: 'Work' }), errorNotice(e));
    return null;
  }
  const single = loaded.shape !== 'all';
  const workspace = single ? loaded.sections[0].slug : null;
  const ledger = single ? loaded.sections[0].data.ledger : null;
  const plans = flatten(loaded, 'plans');
  const tasks = flatten(loaded, 'tasks');
  const questions = flatten(loaded, 'questions');
  const goals = single ? loaded.sections[0].data.goals : [];
  const ledgers = loaded.sections.map((sec) => sec.data?.ledger).filter(Boolean);

  const now = Date.now();
  const rhythm = rhythmStats(tasks, now);
  const data = { tasks, plans, questions };
  const threshold = staleDaysPref.get();
  const staleNow = staleItems(data, { days: threshold, now }).filter((it) => !isSnoozed(localStorage, it, now));
  const waiting = questions.filter((q) => q.status === 'open').length;
  const pace = paceByPlan(tasks, plans, { now });
  const titleById = new Map([...ledgers.flatMap((l) => l.plans ?? []), ...plans].map((p) => [p.plan_id, p.title]));

  const paints = paintSet();
  // Going stale shows the oldest STALE_CAP items and the card's own "Show all N" button (staleCard's `limit`).
  const stale = staleCard({ data, limit: STALE_CAP });
  const goal = goalLine(goals);
  const page = panelPage({
    ctx,
    key: 'work-overview',
    header: {
      crumbs: [{ label: 'Work' }],
      title: 'Work',
      sub: goal ?? 'Whether the work is moving: what finished against what was added, the streak, how each plan paces, and what is about to be forgotten.',
      // Under All still one control: each workspace's ledger is its own file, picked from a select.
      actions: [single ? exportButton(ledger, workspace) : exportSelect(loaded.sections)],
    },
    panels: [
      paints.def('added', 'Added and finished', (b) => paintAdded(b, tasks, now), { icon: PANEL_ICONS.added }),
      paints.def('stand', 'Where the tasks stand', (b) => paintStand(b, tasks), { icon: PANEL_ICONS.stand }),
      {
        id: 'stale', title: 'Going stale', icon: PANEL_ICONS.stale, keepMounted: true,
        mount(b) { b.classList.add('work-stale'); b.append(stale); },
      },
      paints.def('pace', 'Pace, plan by plan', (b) => paintPace(b, pace), { icon: PANEL_ICONS.pace }),
      paints.def('ledger', 'What is left (the ledger)',
        (b) => (single ? paintLedger(b, ledger, titleById) : paintLedgers(b, loaded.sections, titleById)), { icon: PANEL_ICONS.ledger }),
    ],
    defaults: { ledger: 'collapsed' },
    narrowBelow: WORK_NARROW_BELOW_PX,
    v2: true, // the content card system (style.css V2-BASE + 'WORK-PAGES')
  });
  page.element.classList.add('work-overview');
  page.setSummary('added', `tasks per day, last 14 days`);
  page.setSummary('stand', `${plural(tasks.length, 'task')} ever filed`);
  page.setSummary('stale', `nothing touched for ${days(threshold)} or more · oldest first`);
  page.setSummary('pace', 'tasks finished per week, last 8 weeks');
  page.setSummary('ledger', single
    ? (ledger ? ledgerSummary(ledger) : 'not available')
    : `${plural(ledgers.length, 'ledger')}, one per workspace`);
  if (staleNow.length) page.setBadge('stale', { tone: 'warning', count: staleNow.length, label: 'stale' });

  // The tiles sit above the toolbar, as in the mock-up.
  // Every tile is a door (the mock-up's arrows): the first three to the done tasks, Going stale down to its own
  // panel on this page, Wait for a ruling to the questions.
  const doneHref = '#/work/tasks?filter=done';
  const staleTile = linkTile('Going stale', fmtCount(staleNow.length), `untouched for ${days(threshold)} or more ↓`, 'warning', '#/work');
  staleTile.addEventListener('click', (e) => {
    e.preventDefault();
    page.layout.set('stale', 'expanded');
    [...page.element.querySelectorAll('section')].find((sec) => sec.getAttribute('data-panel-id') === 'stale')
      ?.scrollIntoView?.({ block: 'start', behavior: 'smooth' });
  });
  const tiles = el('div', { class: 'grid-tiles work-tiles' },
    linkTile('Finished today', fmtCount(rhythm.today), rhythm.today === 1 ? 'task' : 'tasks', 'check', doneHref),
    linkTile('Last 7 days', fmtCount(rhythm.last7), 'tasks finished', 'history', doneHref),
    linkTile('Streak', days(fmtCount(rhythm.streak)), 'in a row with a finished task', 'flag', doneHref),
    staleTile,
    linkTile('Wait for a ruling', fmtCount(waiting), 'open questions, awaiting a human →', 'help', '#/work/questions'));
  page.element.insertBefore(tiles, page.element.querySelector('.ui-panel-page-bar'));

  addFilterRow(page, repoHint(scope));

  if (wantsLedgerOpen(routeHash())) page.layout.set('ledger', 'expanded');

  return mountPage(container, page);
}
