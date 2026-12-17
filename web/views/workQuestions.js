// SPDX-License-Identifier: AGPL-3.0-or-later
// The Questions board (#/work/questions): every question
// in the workspace with the full ruling surface, grouped loose-first.
//
// The interactive card on plan detail reaches only a plan's own questions, so
// a question with no plan (goal scoping, team-wide conventions) is answered
// here. This board is the "needs your ruling" surface the
// sidebar badge links to — loose questions lead (they have no other
// home), then one card per plan, each heading linking into that plan's
// detail page.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { panelPage, pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { replaceHash } from '../ui/tabRoute.js';
import { hashQuery } from '../ui/util.js';
import { questionOpenRow, questionRuledRow, newQuestionsUi } from './workQuestionCard.js';
import { causedToggle } from './trail.js'; // "What did this cause" on a question, as on the plan page
import { paintSet, isOpenQuestion, openQuestionsBadge, addFilterRow, mountPage } from './workPagePanels.js';
import { workScope, loadSections, allSections, withWorkspace, repoHint } from './workScope.js';
import { cleanGoals } from './releaseParts.js';
import { createFilterBar, parseFilter, filterHash, FILTER_DEFAULTS } from './workFilterBar.js';
import { askEntry } from './workQuestionAsk.js'; // The 'New question' form
import { indexGoals, planGoalId, planStageId, matchesWhere, releaseOptions, stageOptionsFor } from './workPlansModel.js';
import { marks, withMarksSwitch, markQuestions } from './workMarks.js'; // The reliability marks and their switch

// "recently closed" quick-access: fixing a mis-answered / mis-withdrawn question would otherwise mean re-finding it
// via the status / scope filters below, even same-day. Purely client-side: GET /api/work/questions already returns answered_at on
// every row, and this page already fetches the full set once — no backend change.
//
// The list is its own panel, FIRST on the page and expanded by default. Answered and
// withdrawn mixed.
//
// Every list on this board is the plan page's Questions section
// (workQuestionCard.js): each question ONE line that opens in place.
// "Waiting for a ruling" draws ONE child card per scope — "To the
// team" first, then one per plan (its name, how many wait, "Open plan") — holding one line per open question in the ruled line's
// markup with the not-ruled graphics; here the lines start OPENED (question in full, options with the recommended one tagged,
// proposals, the ruling line) and each can be collapsed, as can a scope's card. "Answered" / "Withdrawn" draw each question as
// ONE line (question, chosen option or ruling, who and when) that opens to the full text, all options, the ruling and the
// decision memory, with "Revise ruling…" / "Reopen and rule…" inside it, and the recently-closed list is the same line. "What
// did this cause" is on a question here too. Every main card keeps its
// separate header bar.
// A question belongs to a scope — its plan, or "To the team" for a loose one — so the lines are grouped under it (loose first),
// the plan's name a one-line slot with the full text as its tooltip and "Open plan" beside it; a row of the recently-closed
// list, which mixes scopes, carries its scope as a last cell instead.
const RECENTLY_CLOSED_LIMIT = 5;
const LOOSE_LABEL = 'To the team';

// One line, cut with an ellipsis, the full text in its tooltip (the rule of every one-line slot: workQuestionCard.js `one`).
const oneLine = (children, full, cls = '') => el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: String(full ?? '') }, children);

const planLink = (planId, label) => el('a', {
  class: 'ppr-btn', href: `#/work/plans/${encodeURIComponent(planId)}`, title: 'Open this plan', 'aria-label': `Open plan ${label}`,
}, 'Open plan');

// Loose questions lead (they have no other home), then one group per plan, in the order the sort puts each plan's first row.
function scopeGroups(rows, planTitles) {
  const groups = [];
  const loose = rows.filter((qq) => !qq.plan_id);
  if (loose.length) groups.push({ key: 'loose', label: LOOSE_LABEL, planId: null, rows: loose });
  const byPlan = new Map();
  for (const qq of rows) {
    if (!qq.plan_id) continue;
    if (!byPlan.has(qq.plan_id)) byPlan.set(qq.plan_id, []);
    byPlan.get(qq.plan_id).push(qq);
  }
  for (const [planId, planRows] of byPlan) groups.push({ key: planId, label: planTitles.get(planId) ?? planId, planId, rows: planRows });
  return groups;
}

// The node drawn for a row OBJECT is kept in `ui.nodes` (workQuestionCard.newQuestionsUi): a repaint (a filter change, another
// question's PATCH) re-seats the same cards, so a half-typed ruling and an opened line survive. A PATCH echoes the updated row,
// which replaces only that row's object.
// The forward trail ("What did this cause"), handed to the card per question as on the plan page (workPlanDetail.js).
const questionCaused = (qq) => (qq.question_id ? causedToggle({ root: { kind: 'question', id: qq.question_id }, subject: qq.title }) : null);
const drawnIn = (ui, qq, make, isAdmin, applyRow, more = null) => {
  let node = ui.nodes.get(qq);
  if (!node) { node = make(qq, isAdmin, applyRow, { ui, actions: questionCaused, ...more }); ui.nodes.set(qq, node); }
  return node;
};

function recentlyClosedList(questions, planTitles, isAdmin, applyRow, ui) {
  const closed = questions
    .filter((qq) => qq.status !== 'open' && qq.answered_at)
    .sort((a, b) => (a.answered_at < b.answered_at ? 1 : -1))
    .slice(0, RECENTLY_CLOSED_LIMIT);
  if (!closed.length) return el('p', { class: 'muted' }, 'Nothing has been closed yet.');
  const scopeLabel = (qq) => (qq.plan_id ? (planTitles.get(qq.plan_id) ?? qq.plan_id) : LOOSE_LABEL);
  // a package holding the card of the lines, as the plan page's section is: the same card in the same place draws the same
  return el('div', { class: 'surf ppr-questions' }, el('div', { class: 'surf ppr-qruled ppr-qrecent' }, el('div', { class: 'ppr-rows' }, closed.map((qq) => {
    const item = drawnIn(ui, qq, questionRuledRow, isAdmin, applyRow);
    // the scope is the row's last cell (added once: the node is kept across repaints)
    const row = [...item.childNodes].find((n) => n.classList?.contains('ppr-qrow'));
    if (row && !row.querySelector?.('.ppr-qscope')) {
      row.appendChild(el('span', { class: 'ppr-c ppr-qscope' }, oneLine(scopeLabel(qq), `in: ${scopeLabel(qq)}`)));
    }
    return item;
  }))));
}

// With every plan's questions always shown at
// once, finding a specific question gets hard as the workspace grows. The list
// route accepts `status`/`plan` query params server-side — but this
// page does not use them, always fetching everything. Since the whole set is
// small enough to fetch in one call anyway, the scope filter is client-side
// over what's already fetched, not a second round-trip per change.
//
// The status tabs (All / Open / Answered / Withdrawn) pick panels — 'Waiting for a ruling' (the open questions,
// with a badge), 'Answered' and 'Withdrawn' (both collapsed by default; a withdrawn question is never listed as answered).
//
// The filter row is THE shared bar (workFilterBar.js) — the same
// anatomy as Plans and Tasks: status tabs with counts (Open · Answered · Withdrawn · All), Release, Stage, Plan, search, Sort +
// Clear, all in the URL (?status=&release=&stage=&plan=&q=&sort=). A question inherits its plan's release and stage; a loose
// question (no plan) has none. The status tab picks the panels: Open -> Recently closed + Waiting for a ruling (the closed lines
// on top); Answered -> the Answered panel; Withdrawn -> the Withdrawn panel; All -> all four, Recently closed first (Answered and
// Withdrawn collapsed). Each tab keeps its own layout key, so a panel the user folded on one tab does not hide the list on another. The page reads every
// question once and filters client-side; a change that keeps the tab repaints the panels in place.

export const QUESTION_TABS = Object.freeze([
  { key: 'open', label: 'Open', test: (qq) => qq.status === 'open' },
  { key: 'answered', label: 'Answered', test: (qq) => qq.status === 'answered' },
  { key: 'withdrawn', label: 'Withdrawn', test: (qq) => qq.status === 'withdrawn' },
  { key: 'all', label: 'All', test: () => true },
]);
const STATUS_ORDER = { open: 0, answered: 1, withdrawn: 2 };
const newer = (a, b) => ((a.updated_at ?? '') < (b.updated_at ?? '') ? 1 : -1);
export const QUESTION_SORTS = Object.freeze([
  { key: 'smart', label: 'Smart (status · priority)', cmp: (a, b) => (STATUS_ORDER[a.status] ?? 9) - (STATUS_ORDER[b.status] ?? 9) || (b.priority ?? 0) - (a.priority ?? 0) || newer(a, b) },
  { key: 'updated', label: 'Recently updated', cmp: newer },
  { key: 'newest', label: 'Newest added', cmp: (a, b) => ((a.created_at ?? '') < (b.created_at ?? '') ? 1 : -1) },
  { key: 'oldest', label: 'Oldest added', cmp: (a, b) => ((a.created_at ?? '') > (b.created_at ?? '') ? 1 : -1) },
  { key: 'priority', label: 'Priority', cmp: (a, b) => (b.priority ?? 0) - (a.priority ?? 0) || newer(a, b) },
]);
export const QUESTION_FILTER_SPEC = Object.freeze({ tabs: QUESTION_TABS, sorts: QUESTION_SORTS });

// The panels each tab draws, in order, and the layout key of the tab (the default tab keeps the page's old key).
const PANELS_OF = { open: ['recent', 'open'], answered: ['answered'], withdrawn: ['withdrawn'], all: ['recent', 'open', 'answered', 'withdrawn'] };
const layoutKey = (status) => (status === 'open' ? 'work-questions' : `work-questions-${status}`);

// A question's release / stage are its plan's.
function questionPasses(qq, idx, planById, f, q) {
  if (f.plan === 'loose' ? qq.plan_id : f.plan !== 'all' && qq.plan_id !== f.plan) return false;
  const plan = qq.plan_id ? planById.get(qq.plan_id) : null;
  const goalId = plan ? planGoalId(plan, idx) : null;
  const stageId = plan ? planStageId(plan, goalId, idx) : null;
  if (!matchesWhere(f, goalId, stageId, idx.goalById)) return false;
  return !q || `${qq.title ?? ''} ${qq.body ?? ''}`.toLowerCase().includes(q);
}

export async function render(container, ctx) {
  const isAdmin = !!ctx.state.me?.isAdmin;
  let f = parseFilter(hashQuery(), QUESTION_FILTER_SPEC);
  const sortCmp = () => (QUESTION_SORTS.find((s) => s.key === f.sort) ?? QUESTION_SORTS[0]).cmp;

  // Read per workspace (one read of each under a workspace or repo scope,
  // one per visible workspace under All). Goals are best-effort (they only feed the Release / Stage filters).
  const scope = workScope();
  let loaded;
  try {
    loaded = await loadSections(scope, async (ws) => {
      const questions = await api.get(withWorkspace('/api/work/questions', ws));
      const plans = await api.get(withWorkspace('/api/work/plans', ws)).catch(() => []);
      const goals = await api.get(withWorkspace('/api/work/goals', ws)).catch(() => []);
      return { questions, plans, goals: cleanGoals(goals), planTitles: new Map(plans.map((p) => [p.plan_id, p.title])) };
    });
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return undefined;
  }
  const single = loaded.shape !== 'all';
  const header = (subText) => ({
    crumbs: [{ label: 'Work', onClick: () => ctx.navigate('#/work') }, { label: 'Questions' }],
    title: 'Questions',
    sub: subText,
  });

  const allSub = (l) => {
    const open = l.sections.reduce((n, sec) => n + (sec.data?.questions ?? []).filter(isOpenQuestion).length, 0);
    return open ? `${open} awaiting ruling across the workspaces below.` : 'Nothing awaits a ruling.';
  };

  let bar = null;
  let boards = [];
  let boardHost = null;
  let root = null;

  // The page's one line under the title: what waits for a ruling (re-read when an answer moves a question).
  const subText = () => {
    if (!single) return allSub(loaded);
    const totalOpen = loaded.sections[0].data.questions.filter(isOpenQuestion).length;
    return totalOpen
      ? `${totalOpen} awaiting ruling — agents pose, you rule; every answer lands as a decision memory the next session reads.`
      : 'Nothing awaits a ruling.';
  };
  function updateSub() {
    const sub = root?.querySelector('.page-sub');
    if (sub) sub.textContent = subText();
  }

  // The rows of one workspace that pass every filter except the status tab.
  const narrowed = (sec) => {
    const idx = indexGoals(sec.data.goals);
    const planById = new Map(sec.data.plans.map((p) => [p.plan_id, p]));
    const q = String(f.q ?? '').trim().toLowerCase();
    return sec.data.questions.filter((qq) => questionPasses(qq, idx, planById, f, q));
  };
  const dataSections = () => loaded.sections.filter((s) => s.data);

  function barState() {
    const secs = dataSections();
    const counts = Object.fromEntries(QUESTION_TABS.map((t) => [t.key, 0]));
    for (const s of secs) {
      const base = narrowed(s);
      for (const t of QUESTION_TABS) counts[t.key] += base.filter(t.test).length;
    }
    const goals = secs.flatMap((s) => s.data.goals);
    const seen = new Map();
    for (const s of secs) {
      for (const qq of s.data.questions) if (qq.plan_id && !seen.has(qq.plan_id)) seen.set(qq.plan_id, s.data.planTitles.get(qq.plan_id) ?? qq.plan_id);
    }
    return {
      options: {
        releases: releaseOptions(goals),
        stagesOf: (release) => stageOptionsFor(goals, release),
        plans: [
          { value: 'all', label: 'Every plan + loose' },
          ...(secs.some((s) => s.data.questions.some((qq) => !qq.plan_id)) ? [{ value: 'loose', label: 'To the team (loose)' }] : []),
          ...[...seen].map(([value, label]) => ({ value, label })),
        ],
      },
      counts,
    };
  }

  // One workspace's questions board; the panels are the status tab's.
  function buildBoard(sec) {
    const questions = sec.data.questions;
    const planTitles = sec.data.planTitles;
    const paints = paintSet();
    let page = null;

    const inScope = (qq) => narrowed(sec).includes(qq);
    const rowsOf = (test) => questions.filter((qq) => test(qq) && inScope(qq)).sort(sortCmp());

    // A successful PATCH echoes the updated row — swap it in and patch the panels
    // (the question moves from 'Waiting' to 'Answered' by itself).
    function applyRow(row) {
      const i = questions.findIndex((qq) => qq.question_id === row.question_id);
      if (i !== -1) questions[i] = row;
      paints.repaintAll();
      decorate();
      bar?.update(barState());
      updateSub();
    }

    // The rows' own state (workQuestionCard.newQuestionsUi): one per list, so a question that is on two lists (the recently-closed
    // one and Answered) has a node in each.
    const uis = { recent: newQuestionsUi(), open: newQuestionsUi(), answered: newQuestionsUi(), withdrawn: newQuestionsUi() };
    const drawn = (key, qq, make, more) => drawnIn(uis[key], qq, make, isAdmin, applyRow, more);

    // A scope's questions: a group (details) of one-line rows under its header line — the scope's name (a one-line slot, the full
    // text as its tooltip), how many, "Open plan" — open until the user folds it (the fold is kept across repaints).
    function scopeGroup(key, g, tone, make, more) {
      const ui = uis[key];
      const foldKey = `${key}:${g.key}`;
      const det = el('details', { class: 'ppr-grp ppr-qgrp', 'data-group': g.key },
        el('summary', {},
          el('span', { class: `ppr-dot ${tone}`.trim() }),
          oneLine(g.label, g.label, 'ppr-glabel'),
          el('span', { class: 'ppr-n' }, String(g.rows.length)),
          g.planId ? el('span', { class: 'ppr-right' }, planLink(g.planId, g.label)) : null),
        el('div', { class: 'ppr-rows' }, g.rows.map((qq) => drawn(key, qq, make, more))));
      det.open = ui.fold.has(foldKey) ? ui.fold.get(foldKey) : true;
      det.addEventListener('toggle', () => { ui.fold.set(foldKey, det.open); });
      return det;
    }

    // The closed questions of a list: ONE card (in its package, as on the plan page), a group per scope.
    const ruledGroups = (key, rows, tone) => el('div', { class: 'surf ppr-questions' }, el('div', { class: 'surf ppr-qruled' },
      scopeGroups(rows, planTitles).map((g) => scopeGroup(key, g, tone, questionRuledRow))));

    const openRows = () => rowsOf(isOpenQuestion);
    const answeredRows = () => rowsOf((qq) => qq.status === 'answered');
    const withdrawnRows = () => rowsOf((qq) => qq.status === 'withdrawn');

    // Its own panel, expanded unless the user folded it (under "Waiting for a ruling").
    // Taken from ALL questions, never narrowed by the filters.
    // A panel's header carries the marks of what the panel is made of (the question rows; for the closed lists also their order);
    // inside a panel, markQuestions keeps the proposals label and the decision-memory chip of the cards marked.
    function paintRecent(body) {
      replace(body, recentlyClosedList(questions, planTitles, isAdmin, applyRow, uis.recent));
      markQuestions(body);
    }

    // Waiting for a ruling: ONE child card per scope ("To the team" first, then one per plan: its name, how many wait, "Open plan"),
    // one line per open question, the lines OPENED (each can be collapsed).
    function paintOpen(body) {
      const rows = openRows();
      if (!rows.length) {
        replace(body, el('p', { class: 'muted' }, questions.length
          ? 'Nothing awaits a ruling.'
          : 'No questions posed yet — agents pose them with work(action="ask").'));
        return;
      }
      replace(body, el('div', { class: 'surf ppr-questions ppr-qboard' }, scopeGroups(rows, planTitles).map((g) => el('div', { class: 'surf ppr-qruled ppr-qscopecard', 'data-scope': g.key },
        scopeGroup('open', g, 'warn', questionOpenRow, { openLines: true })))));
      markQuestions(body);
    }

    function paintAnswered(body) {
      const rows = answeredRows();
      replace(body, rows.length ? ruledGroups('answered', rows, 'good') : el('p', { class: 'muted' }, 'Nothing has been answered yet.'));
      markQuestions(body);
    }

    function paintWithdrawn(body) {
      const rows = withdrawnRows();
      replace(body, rows.length ? ruledGroups('withdrawn', rows, '') : el('p', { class: 'muted' }, 'Nothing has been withdrawn.'));
      markQuestions(body);
    }

    function decorate() {
      const ids = PANELS_OF[f.status] ?? PANELS_OF.open;
      const open = openRows().length;
      if (ids.includes('recent')) page.setSummary('recent', 'fix a mistake fast');
      if (ids.includes('open')) {
        page.setSummary('open', `${open} open`);
        page.setBadge('open', openQuestionsBadge(open));
      }
      if (ids.includes('answered')) page.setSummary('answered', `${answeredRows().length} answered`);
      if (ids.includes('withdrawn')) page.setSummary('withdrawn', `${withdrawnRows().length} withdrawn`);
    }

    const defs = {
      recent: paints.def('recent', 'Recently closed', paintRecent, { icon: 'history', actions: marks('questions', 'qOrder') }),
      open: paints.def('open', 'Waiting for a ruling', paintOpen, { icon: 'help', actions: marks('questions') }),
      answered: paints.def('answered', 'Answered', paintAnswered, { icon: 'check', actions: marks('questions', 'qOrder') }),
      // the kit has no "retracted" icon: a short text glyph in the toolbar's own initial style
      withdrawn: paints.def('withdrawn', 'Withdrawn', paintWithdrawn, { icon: el('span', { class: 'panel-toolbar-initial', 'aria-hidden': 'true' }, '↩'), actions: marks('questions', 'qOrder') }),
    };
    page = panelPage({
      ctx, key: single ? layoutKey(f.status) : `${layoutKey(f.status)}-${sec.slug}`,
      defaults: f.status === 'all' || f.status === 'open' ? { answered: 'collapsed', withdrawn: 'collapsed' } : {},
      panels: (PANELS_OF[f.status] ?? PANELS_OF.open).map((id) => defs[id]),
    });
    decorate();
    return { page, repaint() { paints.repaintAll(); decorate(); } };
  }

  // Draws the boards for the current status tab: the new ones are mounted before the old ones are torn down.
  function draw() {
    const old = boards;
    let next;
    if (single) {
      const b = buildBoard(loaded.sections[0]);
      next = { element: b.page.element, destroy: () => b.page.destroy(), repaint: () => b.repaint() };
    } else {
      // All: one board per workspace that has questions.
      const parts = [];
      const sections = allSections(loaded, {
        isEmpty: (d) => !d.questions.length,
        build: (sec) => {
          const b = buildBoard(sec);
          parts.push(b);
          return { element: b.page.element, destroy: () => b.page.destroy() };
        },
      });
      next = { element: sections.element, destroy: () => sections.destroy(), repaint: () => parts.forEach((p) => p.repaint()) };
    }
    replace(boardHost, next.element);
    boards = [next];
    for (const b of old) b.destroy();
    bar?.update(barState());
  }

  boardHost = el('div', { class: 'work-questions-boards' });

  // The 'New question' entry (null for a reader who may not ask anywhere shown — a Viewer). The scopes are the workspaces
  // drawn here with their plans; a section with no slug (the unscoped read) is split by the workspace each plan names. A new question joins its
  // workspace's list and the page shows it: the Open tab, with the filters that would hide it cleared, repainted, its opened card scrolled to.
  const askScopes = () => dataSections().flatMap((sec) => {
    if (sec.slug) return [{ workspace: sec.slug, label: sec.label, plans: sec.data.plans }];
    const by = new Map();
    for (const p of sec.data.plans) if (p.workspace_id) by.set(p.workspace_id, [...(by.get(p.workspace_id) ?? []), p]);
    return [...by].map(([workspace, plans]) => ({ workspace, label: workspace, plans }));
  });
  const askNode = askEntry({
    ctx, scopes: askScopes,
    onCreated: (row) => {
      const sec = dataSections().find((s) => (s.slug ? s.slug === row.workspace_id : true)) ?? dataSections()[0];
      sec?.data.questions.push(row);
      const shown = (QUESTION_TABS.find((t) => t.key === f.status) ?? QUESTION_TABS[0]).test(row) && !!sec
        && questionPasses(row, indexGoals(sec.data.goals), new Map(sec.data.plans.map((p) => [p.plan_id, p])), f, String(f.q ?? '').trim().toLowerCase());
      if (!shown) bar.set({ ...FILTER_DEFAULTS }); // the Open tab, no filter: the new question is there (repaints through onChange)
      else { for (const b of boards) b.repaint(); bar.update(barState()); }
      updateSub();
      const card = [...(root?.querySelectorAll?.('.ppr-qitem') ?? [])].find((n) => n.getAttribute('data-question-id') === row.question_id);
      const line = card?.querySelector?.('.ppr-qrow') ?? card;
      line?.scrollIntoView?.({ block: 'center', behavior: 'smooth' });
    },
  })?.node ?? null;
  bar = createFilterBar({
    kind: 'questions', tabs: QUESTION_TABS, sorts: QUESTION_SORTS, withPlan: true, state: f, ...barState(),
    onChange: (next) => {
      const tabChanged = next.status !== f.status;
      f = next;
      replaceHash(filterHash(hashQuery(), f));
      if (tabChanged) draw();
      else { for (const b of boards) b.repaint(); bar.update(barState()); }
    },
  });
  draw();
  root = el('div', { class: `ui-panel-page ${CARDS_V2_CLASSES} work-questions-page${single ? '' : ' work-ws-page'}`, 'data-columns': '1' },
    withMarksSwitch(pageHeader(ctx, header(subText()))), single ? repoHint(scope) : null, askNode, bar.element, bar.chips, boardHost);
  return mountPage(container, { element: root, destroy: () => { for (const b of boards.splice(0)) b.destroy(); root.remove?.(); } });
}
