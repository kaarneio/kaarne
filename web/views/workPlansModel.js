// SPDX-License-Identifier: AGPL-3.0-or-later
// The PURE model of the Plans ladder: which release cards the
// board has, which plans sit in which stage section, what a section shows (its first rows, the "show 10 more" count, the
// done fold) and the fold / show-more state. No DOM, no fetch, no storage: workPlansLadder.js draws it, workPlans.js feeds it.
//
// Why a ladder (B): the old board sliced the WHOLE plan list ten at a time
// BEFORE dealing it into the release panels, so a page turn added and removed whole release cards. Here the set of release
// cards depends on the releases and the filters only — never on a page — and the plans inside a card grow downward in place:
// release -> stage sections (a passed stage folds to its header) -> open plans first, the done ones behind a fold ->
// STEP rows, then "show STEP more · n left / show all".
//
// Release of a plan = plan.goal_id, else the goal its stage_id belongs to (the live feed carries both; a row with only a
// stage still lands in the right card). A goal the board does not know (the goals feed failed) leaves the plan in "No release".

import { orderedStages, stageState } from './releaseParts.js';
import { FILTER_DEFAULTS, NO_STAGE_RELEASES } from './workFilterBar.js';

export const STEP = 10;
export const NO_RELEASE = 'none';

export const PLAN_TABS = Object.freeze([
  { key: 'open', label: 'Open' },
  { key: 'draft', label: 'Drafts' },
  { key: 'done', label: 'Done' },
  { key: 'retired', label: 'Retired' },
  { key: 'all', label: 'All' },
]);
export const PLAN_GROUPS = Object.freeze([
  { key: 'stage', label: 'Release › Stage' },
  { key: 'release', label: 'Release' },
]);

// "open" = active + draft (an unpromoted plan is still open work, and the Open tab keeps showing
// it with a draft badge on the row); "Drafts" is the subset of open that has not been promoted yet, its own tab so it can be found alone.
export const isOpenPlan = (p) => p.status === 'active' || p.status === 'draft';
export const isDraftPlan = (p) => p.status === 'draft';
export const isDonePlan = (p) => p.status === 'done';
export const isRetiredPlan = (p) => p.status === 'superseded' || p.status === 'abandoned';

// A released (or reached / dropped) release leaves the board; the "Released" option brings it back.
export const isReleasedGoal = (g) => g.lifecycle === 'released' || g.status === 'reached' || g.status === 'dropped';
export const isPlannedGoal = (g) => (g.lifecycle ? g.lifecycle === 'planned' : g.status === 'planned');

// The page's one line under the title (the mock-up's): what is on the board — every plan that is not in a released release.
// -> { open, draft, done, retired, questions }   (`open` INCLUDES the drafts; `draft` says how many of them are unpromoted)
export function boardSummary({ plans, goals, openByPlan = new Map() }) {
  const idx = indexGoals(goals);
  const onBoard = (plans ?? []).filter((p) => {
    const goalId = planGoalId(p, idx);
    return !goalId || !isReleasedGoal(idx.goalById.get(goalId));
  });
  return {
    open: onBoard.filter(isOpenPlan).length,
    draft: onBoard.filter(isDraftPlan).length,
    done: onBoard.filter(isDonePlan).length,
    retired: onBoard.filter(isRetiredPlan).length,
    questions: onBoard.reduce((n, p) => n + (openByPlan.get(p.plan_id) ?? 0), 0),
  };
}

// --- sorting -----------------------------------------------------------------------------------------------------

const BAND = { active: 0, draft: 1, done: 2, superseded: 3, abandoned: 4 };
const newer = (a, b) => (a.updated_at < b.updated_at ? 1 : a.updated_at > b.updated_at ? -1 : 0);
export const PLAN_SORTS = Object.freeze([
  { key: 'smart', label: 'Smart (status · importance)', cmp: (a, b) => (BAND[a.status] ?? 9) - (BAND[b.status] ?? 9) || (b.importance ?? 0) - (a.importance ?? 0) || newer(a, b) },
  { key: 'updated', label: 'Recently updated', cmp: newer },
  { key: 'newest', label: 'Newest added', cmp: (a, b) => (a.created_at < b.created_at ? 1 : a.created_at > b.created_at ? -1 : 0) },
  { key: 'oldest', label: 'Oldest added', cmp: (a, b) => (a.created_at > b.created_at ? 1 : a.created_at < b.created_at ? -1 : 0) },
  { key: 'importance', label: 'Importance', cmp: (a, b) => (b.importance ?? 0) - (a.importance ?? 0) || newer(a, b) },
]);
const cmpOf = (key) => (PLAN_SORTS.find((s) => s.key === key) ?? PLAN_SORTS[0]).cmp;

// --- goals, stages, the release of a plan --------------------------------------------------------------------------

export function indexGoals(goals) {
  const goalById = new Map((goals ?? []).map((g) => [g.goal_id, g]));
  const stageById = new Map((goals ?? []).flatMap((g) => (g.stages ?? []).map((s) => [s.stage_id, s])));
  return { goalById, stageById };
}

// The goal id a plan belongs to for the board (null = "No release").
export function planGoalId(plan, { goalById, stageById }) {
  const direct = plan.goal_id && goalById.has(plan.goal_id) ? plan.goal_id : null;
  if (direct) return direct;
  const viaStage = plan.stage_id ? stageById.get(plan.stage_id)?.goal_id : null;
  return viaStage && goalById.has(viaStage) ? viaStage : null;
}

// A stage id of the plan, only when it really is a stage of the plan's release.
export function planStageId(plan, goalId, { goalById }) {
  if (!plan.stage_id || !goalId) return null;
  return (goalById.get(goalId)?.stages ?? []).some((s) => s.stage_id === plan.stage_id) ? plan.stage_id : null;
}

// "v3.0.0 · V3" — the tag first, the part of the title before the dash after it.
export function releaseLabel(goal) {
  const short = String(goal.title ?? '').split(' — ')[0];
  return goal.tag ? (short && short !== goal.tag ? `${goal.tag} · ${short}` : goal.tag) : (goal.title ?? goal.goal_id);
}

export const stageLabel = (stage) => (stage.ordinal == null ? '∥ ' : `${stage.ordinal} · `) + (stage.title ?? stage.stage_id);

// The Release select: every release that is not released, then No release, then Released (…). Shared by the three pages.
export function releaseOptions(goals) {
  const sorted = [...(goals ?? [])].sort((a, b) => (a.ordinal ?? 99) - (b.ordinal ?? 99));
  const board = sorted.filter((g) => !isReleasedGoal(g));
  const released = sorted.filter(isReleasedGoal);
  return [
    { value: 'all', label: 'All releases' },
    ...board.map((g) => ({ value: g.goal_id, label: releaseLabel(g) })),
    { value: NO_RELEASE, label: 'No release' },
    ...(released.length ? [{ value: 'released', label: `Released (${released.map((g) => g.tag ?? g.title).join(', ')})` }] : []),
  ];
}

// The Stage select for the current Release value; null while the Release is not one release (the select is disabled).
export function stageOptionsFor(goals, release) {
  if (NO_STAGE_RELEASES.includes(release)) return null;
  const goal = (goals ?? []).find((g) => g.goal_id === release);
  if (!goal) return null;
  return [...orderedStages(goal).map((s) => ({ value: s.stage_id, label: stageLabel(s) })), { value: 'none', label: 'No stage' }];
}

// Does a (goalId, stageId) pair pass the Release and Stage filters? Tasks and Questions inherit their plan's pair.
export function matchesWhere(f, goalId, stageId, goalById) {
  if (f.release === NO_RELEASE) { if (goalId) return false; }
  else if (f.release === 'released') { const g = goalId ? goalById.get(goalId) : null; if (!g || !isReleasedGoal(g)) return false; }
  else if (f.release !== FILTER_DEFAULTS.release && goalId !== f.release) return false;
  if (f.stage === 'none') return !stageId;
  if (f.stage !== FILTER_DEFAULTS.stage && !NO_STAGE_RELEASES.includes(f.release)) return stageId === f.stage;
  return true;
}

// --- the board -----------------------------------------------------------------------------------------------------

// The release cards the Release filter shows, in order: the goals (by ordinal), then No release.
//   all -> every goal that is not released, then No release;  released -> the released goals;
//   none -> No release only;  a goal id -> that goal.
export function visibleCards(goals, release) {
  const sorted = [...(goals ?? [])].sort((a, b) => (a.ordinal ?? 99) - (b.ordinal ?? 99));
  const card = (g) => ({ key: g.goal_id, goal: g });
  const none = { key: NO_RELEASE, goal: null };
  if (release === 'released') return sorted.filter(isReleasedGoal).map(card);
  if (release === NO_RELEASE) return [none];
  if (release !== 'all') { const g = sorted.find((x) => x.goal_id === release); return g ? [card(g)] : []; }
  return [...sorted.filter((g) => !isReleasedGoal(g)).map(card), none];
}

// buildBoard({ plans, goals, openByPlan, f }) ->
//   { cards: [{ key, goal, all, base, stages:[{ key, stage, plans }], loose, open, done, retired, total, openQuestions }],
//     tabCounts: { open (active + draft), draft, done, retired, all }, releasedHidden: { count, tags } }
// `all` = every plan of the card; `base` = the plans passing every filter EXCEPT the status tab (the tab counts and the section
// rows need that), sorted; `loose` = base plans with no stage of this release.
export function buildBoard({ plans, goals, openByPlan = new Map(), f }) {
  const idx = indexGoals(goals);
  const q = String(f.q ?? '').trim().toLowerCase();
  const sorter = cmpOf(f.sort);
  const placed = (plans ?? []).map((p) => {
    const goalId = planGoalId(p, idx);
    return { plan: p, goalId, stageId: planStageId(p, goalId, idx) };
  });
  const cards = visibleCards(goals, f.release).map(({ key, goal }) => {
    const mine = placed.filter((x) => (goal ? x.goalId === goal.goal_id : x.goalId == null));
    const all = mine.map((x) => x.plan);
    const base = mine
      .filter((x) => matchesWhere(f, x.goalId, x.stageId, idx.goalById))
      .filter((x) => !q || String(x.plan.title ?? '').toLowerCase().includes(q))
      .map((x) => x.plan)
      .sort(sorter);
    const stageOf = new Map(mine.map((x) => [x.plan.plan_id, x.stageId]));
    const stages = goal
      ? orderedStages(goal)
        .map((stage) => ({ key: `${key}/${stage.stage_id}`, stage, plans: base.filter((p) => stageOf.get(p.plan_id) === stage.stage_id) }))
        .filter((s) => s.plans.length)
      : [];
    const staged = new Set(stages.flatMap((s) => s.plans.map((p) => p.plan_id)));
    const live = all.filter((p) => !isRetiredPlan(p));
    return {
      key, goal, all, base, stages, stageOf,
      loose: base.filter((p) => !staged.has(p.plan_id)),
      open: all.filter(isOpenPlan).length,
      draft: all.filter(isDraftPlan).length,
      done: all.filter(isDonePlan).length,
      retired: all.length - live.length,
      total: live.length,
      openQuestions: all.reduce((n, p) => n + (openByPlan.get(p.plan_id) ?? 0), 0),
    };
  });
  const every = cards.flatMap((c) => c.base);
  const tabCounts = { open: every.filter(isOpenPlan).length, draft: every.filter(isDraftPlan).length, done: every.filter(isDonePlan).length, retired: every.filter(isRetiredPlan).length, all: every.length };
  const hidden = f.release === 'all' ? (goals ?? []).filter(isReleasedGoal) : [];
  const hiddenIds = new Set(hidden.map((g) => g.goal_id));
  return {
    cards, tabCounts,
    releasedHidden: {
      goals: hidden,
      plans: (plans ?? []).filter((p) => hiddenIds.has(planGoalId(p, idx))),
    },
  };
}

// --- one section: a stage, a whole release (group by Release / a release with no stages), the loose plans ----------

// sectionView({ key, plans, status, state, keepFolded }) ->
//   { main:[plans], shown:[plans], left, fold: null | { count, open, shown:[plans], left, key }, open, done, retired, total }
//
// status 'open'    the open plans are the main list; the done plans sit behind a fold row (closed, unless the section has
//                  nothing open and a done plan — a release with nothing open starts with its done fold open — and `keepFolded`
//                  (a passed stage) is not set);
// status 'draft'   the draft plans only (the subset of open that is not promoted yet; no done fold);
// status 'done'    the done plans only;  'retired' the superseded / abandoned only;  'all' everything inline, open first.
// STEP rows of the main list, then "show STEP more"; the fold has its own STEP once it is open.
export function sectionView({ key, plans, status, state, keepFolded = false }) {
  const open = plans.filter(isOpenPlan);
  const done = plans.filter(isDonePlan);
  const retired = plans.filter(isRetiredPlan);
  const drafts = plans.filter(isDraftPlan);
  const main = status === 'draft' ? drafts : status === 'done' ? done : status === 'retired' ? retired : status === 'all' ? [...open, ...done, ...retired] : open;
  const n = state.more[key] ?? STEP;
  const shown = main.slice(0, n);
  let fold = null;
  if (status === 'open' && done.length) {
    const isOpen = state.done[key] ?? (open.length === 0 && !keepFolded);
    const nd = state.more[`${key}/done`] ?? STEP;
    const dshown = isOpen ? done.slice(0, nd) : [];
    fold = { key, count: done.length, open: isOpen, shown: dshown, left: isOpen ? done.length - dshown.length : 0 };
  }
  return { main, shown, left: main.length - shown.length, fold, open: open.length, done: done.length, retired: retired.length, total: open.length + done.length };
}

// --- fold / show-more state ----------------------------------------------------------------------------------------

// Everything the user opened or grew by hand. A filter change resets the show-more and done-fold state (a changed filter
// starts every list at its first rows); the release / stage fold choices stay (they are about the cards, not the rows).
export function createLadderState() {
  return {
    rel: {}, sec: {}, more: {}, done: {},
    resetPaging() { this.more = {}; this.done = {}; },
    moreOf(key, left) { this.more[key] = (this.more[key] ?? STEP) + Math.min(STEP, left); },
    showAll(key) { this.more[key] = Infinity; },
    setAll(cards, open) {
      for (const c of cards) {
        this.rel[c.key] = open;
        for (const s of c.stages) this.sec[s.key] = open;
      }
    },
  };
}

// A release card starts open unless it is a planned release with no plan done yet, or it holds no plan the filters show; picking
// one release (the Release select) or searching (the matches) always opens it.
export function releaseDefaultOpen(card, f) {
  if (f.release === card.key) return true;
  if (!card.base.length) return false;
  if (String(f.q ?? '').trim()) return true; // a search never hides the matches it found
  if (f.status === 'draft' && card.base.some(isDraftPlan)) return true; // the Drafts tab exists to find them: a planned release holding one opens
  if (card.goal && isPlannedGoal(card.goal) && card.done === 0) return false;
  return true;
}
export const isReleaseOpen = (card, f, state) => state.rel[card.key] ?? releaseDefaultOpen(card, f);

// A stage section starts open unless the stage has passed; picking that stage (the Stage select) opens it.
export function stageDefaultOpen(stage, f) {
  if (f.stage === stage.stage_id) return true;
  return stageState(stage) !== 'passed';
}
export const isStageOpen = (section, f, state) => state.sec[section.key] ?? stageDefaultOpen(section.stage, f);
