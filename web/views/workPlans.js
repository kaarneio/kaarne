// SPDX-License-Identifier: AGPL-3.0-or-later
// The plans board: a release-grouped LADDER with no paging:
//
//   - one release card per release (tag, lifecycle, gate strip, open stage, plans done) and inside it the plans form a
//     stage ladder — a passed stage folds to its header, the open plans come first, the done ones sit behind a
//     "▸ N done plans" fold, ten rows per section and then "show 10 more · n left / show all"; the release and stage
//     headers are sticky. The set of release cards depends on the releases and the filters ONLY, never on a page.
//   - ONE filter bar (workFilterBar.js) — [status tabs with counts] [Release] [Stage] [search] [Group] [Sort] + Clear, with
//     Expand all / Collapse all and removable filter chips — the same bar Tasks and Questions render. Every filter lives in
//     the URL (?status=&release=&stage=&q=&sort=&group=, only what differs from the default) and survives a reload; a
//     change repaints the ladder in place and rewrites the address (replaceHash: no refetch, no history entry).
//   - the plan row stays as it was: ✓/… mark, title, bar + "N done · M cancelled".
//
// The model (which cards, which rows, fold state) is workPlansModel.js, the DOM workPlansLadder.js. The old goal pager
// (?goalPage=) and plan pager (?planPage=) and the "Show reached/dropped goals" checkbox are gone: Released is a Release option.
// Old links keep working: ?filter= reads as ?status=, ?goal= as ?release=.

import { api } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { el, replace } from '../dom.js';
import { pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { errorNotice } from '../ui/states.js';
import { hashQuery } from '../ui/util.js';
import { replaceHash } from '../ui/tabRoute.js';
import { isOpenQuestion, mountPage } from './workPagePanels.js';
import { workScope, loadSections, allSections, withWorkspace, repoHint } from './workScope.js';
import { cleanGoals } from './releaseParts.js';
import { createFilterBar, parseFilter, filterHash, LEGACY_PLAN_STATUS } from './workFilterBar.js';
import {
  PLAN_TABS, PLAN_SORTS, PLAN_GROUPS, buildBoard, boardSummary, createLadderState, releaseOptions, stageOptionsFor,
} from './workPlansModel.js';
import { renderLadder } from './workPlansLadder.js';

export const PLAN_FILTER_SPEC = Object.freeze({ tabs: PLAN_TABS, sorts: PLAN_SORTS, groups: PLAN_GROUPS, legacyStatus: LEGACY_PLAN_STATUS });

// Fold / show-more state per page key: it survives a repaint of the same page (a bind refreshes the route) but a changed
// filter resets the show-more part (workPlansModel.createLadderState).
const states = new Map();
const stateFor = (key) => {
  if (!states.has(key)) states.set(key, createLadderState());
  return states.get(key);
};
export const resetLadderState = () => states.clear(); // tests: every mount starts from the defaults

// Each release header's own height is the offset of its stage headers (the summary line wraps differently per release): a
// ResizeObserver keeps --rh on the card current. No observer (the unit tests' DOM stand-in): the css fallback stands.
function trackHeads(grid) {
  if (typeof ResizeObserver === 'undefined') return null;
  const observer = new ResizeObserver((entries) => {
    for (const entry of entries) {
      const card = entry.target.parentNode;
      const height = Math.round(entry.target.getBoundingClientRect().height);
      if (card && height > 0) card.style.setProperty('--rh', `${height}px`);
    }
  });
  for (const head of grid.querySelectorAll('.rc-head')) observer.observe(head);
  return observer;
}

export async function render(container, ctx) {
  const header = {
    crumbs: [{ label: 'Work', onClick: () => ctx.navigate('#/work') }, { label: 'Plans' }],
    title: 'Plans',
    sub: null, // the board's counts, once the feeds are read (below)
  };
  // The filter is read ONCE from the address; from then on the bar is the source and writes the address back.
  let f = parseFilter(hashQuery(), PLAN_FILTER_SPEC);

  // The feeds are read per workspace (one read of each under a workspace or repo scope, one per
  // visible workspace under All); goals and the questions are best-effort.
  const scope = workScope();
  const loaded = await loadSections(scope, async (ws) => {
    const [plans, goals, questions] = await Promise.all([
      api.get(withWorkspace('/api/work/plans', ws)),
      api.get(withWorkspace('/api/work/goals', ws)).catch(() => []),
      api.get(withWorkspace('/api/work/questions', ws)).catch(() => []),
    ]);
    return { plans, goals: cleanGoals(goals), questions };
  });
  const single = loaded.shape !== 'all';
  const boards = [];
  const summaries = [];

  // One workspace's ladder: the grid is drawn again from the same rows on every change.
  function buildBoard1(sec) {
    const { plans, goals, questions } = sec.data;
    const state = stateFor(single ? 'work-plans' : `work-plans-${sec.slug}`);
    const openByPlan = new Map();
    for (const qq of questions) {
      if (!qq.plan_id || !isOpenQuestion(qq)) continue;
      openByPlan.set(qq.plan_id, (openByPlan.get(qq.plan_id) ?? 0) + 1);
    }
    const bindMsg = el('div', { class: 'rel-msg', role: 'status' });
    summaries.push(boardSummary({ plans, goals, openByPlan }));
    const holder = el('div', { class: 'plans-ladder', 'data-ladder-host': sec.slug ?? '' });
    let model = null;
    let heads = null;

    async function bindPlan(plan, bindTo) {
      try {
        await api.patch(`/api/work/plans/${encodeURIComponent(plan.plan_id)}`, { goal_id: bindTo.goal_id });
        notify('Plan bound to the release.', { variant: 'success' }); // UX-NOTICES
        ctx.refresh?.();
      } catch (e) {
        replace(bindMsg, errorNotice(e));
      }
    }

    const board = {
      goals, holder, state,
      destroy() { heads?.disconnect(); heads = null; },
      get model() { return model; },
      paint(filter, hooks) {
        model = buildBoard({ plans, goals, openByPlan, f: filter });
        const grid = renderLadder(model, {
          f: filter, state, openByPlan, ctx, goals, bindMsg, bindPlan,
          repaint: hooks.repaint, showReleased: hooks.showReleased,
        });
        replace(holder, grid);
        // The release header's height is where its stage headers stick (style.css: --rh, per card); measured once laid out.
        heads?.disconnect();
        heads = trackHeads(grid);
        return model;
      },
    };
    boards.push(board);
    return board;
  }

  // --- the bar -------------------------------------------------------------------------------------------------
  const allGoals = () => boards.flatMap((b) => b.goals);
  const options = () => ({
    releases: releaseOptions(allGoals()),
    stagesOf: (release) => stageOptionsFor(allGoals(), release),
  });
  const sumCounts = () => boards.reduce((acc, b) => {
    const t = b.model?.tabCounts ?? {};
    for (const k of ['open', 'draft', 'done', 'retired', 'all']) acc[k] = (acc[k] ?? 0) + (t[k] ?? 0);
    return acc;
  }, {});

  let bar = null;
  function repaint() {
    for (const b of boards) b.paint(f, hooks);
    bar?.update({ options: options(), counts: sumCounts() });
  }
  const hooks = {
    repaint,
    showReleased: () => bar.set({ release: 'released' }),
  };
  function onChange(next) {
    f = next;
    for (const b of boards) b.state.resetPaging(); // a changed filter starts every list at its first rows (mock-up B)
    replaceHash(filterHash(hashQuery(), f));
    repaint();
  }
  const setAll = (open) => {
    for (const b of boards) b.state.setAll(b.model?.cards ?? [], open);
    repaint();
  };
  const extras = [el('span', { class: 'fb-extra' },
    el('button', { class: 'btn btn-small', type: 'button', 'data-expand': '1', onclick: () => setAll(true) }, 'Expand all'),
    el('button', { class: 'btn btn-small', type: 'button', 'data-expand': '0', onclick: () => setAll(false) }, 'Collapse all'))];

  let body;
  let sections = null;
  if (single) {
    body = buildBoard1(loaded.sections[0]).holder;
  } else {
    // All: the page head, the bar once, then one ladder per workspace that has rows.
    sections = allSections(loaded, {
      isEmpty: (d) => !d.plans.length && !d.goals.length,
      build: (sec) => ({ element: buildBoard1(sec).holder, destroy() {} }),
    });
    body = sections.element;
  }
  const total = summaries.reduce((acc, x) => ({
    open: acc.open + x.open, draft: acc.draft + x.draft, done: acc.done + x.done, retired: acc.retired + x.retired, questions: acc.questions + x.questions,
  }), { open: 0, draft: 0, done: 0, retired: 0, questions: 0 });
  // `open` includes the drafts; the parenthesis says how many of those are still unpromoted.
  header.sub = `${total.open} open${total.draft ? ` (${total.draft} draft)` : ''} · ${total.done} done · ${total.retired} retired · ${total.questions} open question${total.questions === 1 ? '' : 's'}`;
  bar = createFilterBar({
    kind: 'plans', tabs: PLAN_TABS, sorts: PLAN_SORTS, groups: PLAN_GROUPS, state: f, options: options(), extras, onChange,
  });
  repaint();

  const root = el('div', { class: `ui-panel-page ${CARDS_V2_CLASSES} work-plans-page${single ? '' : ' work-ws-page'}`, 'data-columns': '1' },
    pageHeader(ctx, header), single ? repoHint(scope) : null, bar.element, bar.chips, body);
  return mountPage(container, { element: root, destroy: () => { for (const b of boards) b.destroy(); sections?.destroy(); root.remove?.(); } });
}
