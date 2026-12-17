// SPDX-License-Identifier: AGPL-3.0-or-later
// The flat cross-plan tasks view. A panelPage with
// a panel per plan holding its task rows (todos in the last panel).
//
// One screen covers ContextStream's Tasks *and* Todos boards: a parentless
// task (plan_id null) is the todo case, rendered as a row with no plan chip.
// Open-first ordering; blocked items show their blocking edge inline.
// The filter row is THE shared bar (workFilterBar.js) — status tabs with counts, Release, Stage, Plan,
// search, Sort + Clear, all in the URL (?status=&release=&stage=&plan=&q=&sort=). A task inherits its plan's release and
// stage (a task override of the release, wins). The page reads every task once and filters client-side, so a change
// repaints in place (replaceHash, no refetch) and the tab counts need no second request.
//
// A panel body is the plan page's Tasks section (workTaskRows.js) — one
// line per task, grouped by state or by time added, "show N more" inside a long group, and a click opens the task's card IN PLACE
// (state chip, priority, the status control, "launch as", "What did this cause"; Brief and Sessions). The filter bar, the panels
// (a panel per plan, the todos last) and the reads are as before. What the rows need besides the task rows:
//   - who is on a task now: the shared session store's rows whose origin is a task of this board (no request of its own; the
//     panels are drawn again only when that set changes);
//   - gated / landed: the workspace's newest change rows, ONE best-effort read of the existing route per workspace at load
//     (GET /api/changes?limit=200&workspace=<slug>), never on a filter change.
// The group mode is ONE choice for the whole board (a click on any panel's switch redraws every panel in it); the open cards, the
// folded groups and the "show more" state are kept per panel across a redraw, so a filter change or a status PATCH leaves a card open.

import { api } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { replaceHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { hashQuery } from '../ui/util.js';
import { el, replace } from '../dom.js';
import { panelPage, pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { OPEN_STATUSES } from './workShared.js';
import { paintSet, addFilterRow, mountPage } from './workPagePanels.js';
import { workScope, loadSections, allSections, withWorkspace, repoHint } from './workScope.js';
import { loadPreferredVariantOptions } from './taskPreferredVariant.js';
import { createFilterBar, parseFilter, filterHash } from './workFilterBar.js';
import { indexGoals, planGoalId, planStageId, matchesWhere, releaseOptions, stageOptionsFor } from './workPlansModel.js';
import { cleanGoals } from './releaseParts.js';
import { canChangeDeliverables } from './taskDeliverables.js'; // Add / Remove on a task's Deliverables are the Contributor's
import { taskRows, newRowsUi, MODES } from './workTaskRows.js'; // The same rows and cards as the plan page
import { getRows as getSessionRows, subscribe as subscribeSessions } from '../sessionStore.js';
import { withMarksSwitch } from './workMarks.js'; // The Marks switch (the rows' own marks are workTaskRows.js's)
import { tabPinStore } from '../taskPinStore.js'; // The caller's pins, one live feed
import { merge as storeMerge, get as storeGet, subscribe as storeSubscribe } from '../taskStore.js'; // The shared task rows

// The status tabs: Open = pending + in_progress + blocked; Blocked; Done (done only, as before); Deferred (parked on
// purpose); All.
export const TASK_TABS = Object.freeze([
  { key: 'open', label: 'Open', test: (t) => OPEN_STATUSES.includes(t.status) },
  { key: 'blocked', label: 'Blocked', test: (t) => t.status === 'blocked' },
  { key: 'done', label: 'Done', test: (t) => t.status === 'done' },
  { key: 'deferred', label: 'Deferred', test: (t) => t.status === 'deferred' },
  { key: 'all', label: 'All', test: () => true },
]);

const STATUS_ORDER = { in_progress: 0, blocked: 1, pending: 2, done: 3, deferred: 4, cancelled: 5 };

// Global filters/sort:
// "smart" is the standing status→priority→recency order; the rest are the
// plain single-key orders that make "what just landed" findable. Sort
// lives in the URL beside ?filter=, same single-source-of-truth rule.
// The rows are grouped (by state | by time added); the sort decides the order of the PANELS (a plan's
// panel sits where its first task sorts) and of the rows INSIDE each group.
const SORTS = [
  { key: 'smart', label: 'Smart (status · priority)', cmp: (a, b) =>
    (STATUS_ORDER[a.status] ?? 9) - (STATUS_ORDER[b.status] ?? 9)
    || (b.priority ?? 0) - (a.priority ?? 0)
    || (a.updated_at < b.updated_at ? 1 : -1) },
  { key: 'updated', label: 'Recently updated', cmp: (a, b) => (a.updated_at < b.updated_at ? 1 : -1) },
  { key: 'newest', label: 'Newest added', cmp: (a, b) => (a.created_at < b.created_at ? 1 : -1) },
  { key: 'oldest', label: 'Oldest added', cmp: (a, b) => (a.created_at > b.created_at ? 1 : -1) },
  { key: 'priority', label: 'Priority', cmp: (a, b) => (b.priority ?? 0) - (a.priority ?? 0) || (a.updated_at < b.updated_at ? 1 : -1) },
];

export const TODO_PANEL = 'todos';
export const planPanelId = (planId) => `plan-${planId}`;

export const TASK_FILTER_SPEC = Object.freeze({ tabs: TASK_TABS, sorts: SORTS });

// The board's two group modes (workTaskRows.MODES: by state | by time added). "By release" (a split plan's
// third mode on the plan page) is not a board mode — the bar's Release select is how this page narrows by release — so its button
// is not shown here (style.css, block PLAN-PAGE-REDESIGN) and the board never draws in it.
export const BOARD_MODES = Object.freeze(MODES.map(([key]) => key));
// The plan a todo panel hands the rows: a task with no plan has none, and the rows read only optional fields of it.
const NO_PLAN = Object.freeze({ plan_id: null, goal_id: null, status: null });
// How many of a workspace's newest change rows the board reads (the route's own ceiling).
export const CHANGE_ROWS_LIMIT = 200;

// The session store's rows that sit on a task of `taskIds` (origin.kind 'task'); a row with another origin is not this board's.
export function taskSessionRows(rows, taskIds) {
  return (rows ?? []).filter((r) => r?.origin?.kind === 'task' && taskIds.has(r.origin.id));
}

// Shared with workPlanDetail.js. The task store keys a row by `id`; a task row carries `task_id`, so the store copy adds `id`
// and a row handed back drops it. The rows a PATCH answers with are the task row itself (a task_id on it); anything else is no row.
export const toStoreRow = (task) => ({ ...task, id: task.task_id });
export const fromStoreRow = (row) => { const { id, ...task } = row; return task; };
export const rowsOf = (res) => (res && typeof res === 'object' && res.task_id !== undefined ? [res] : []);
// The rows' { isPinned, toggle } (workTaskRows.js): a toggle is one write of the pin store, whichever way the row is pinned now.
export function pinsOf(pinStore) {
  return {
    isPinned: (id) => pinStore.isPinned(id),
    toggle: (task) => (pinStore.isPinned(task.task_id) ? pinStore.unpin(task.task_id) : pinStore.pin(task)),
  };
}
// What the rows show as pinned (the pinned set and the pending ones): the rows repaint only when this changes.
export const pinSignature = (snap) => (snap?.pins ?? []).map((p) => `${p.taskId}${p.pending ? '~' : ''}`).sort().join(',');

// The Release / Stage / Plan / search narrowing of one workspace's tasks (every filter except the status tab).
function narrow(tasks, plans, goals, f) {
  const idx = indexGoals(goals);
  const planById = new Map(plans.map((p) => [p.plan_id, p]));
  const q = String(f.q ?? '').trim().toLowerCase();
  return tasks.filter((t) => {
    if (f.plan === 'loose' ? t.plan_id : f.plan !== 'all' && t.plan_id !== f.plan) return false;
    const plan = t.plan_id ? planById.get(t.plan_id) : null;
    // a task's own release override wins over its plan's; the stage is the plan's, inside the same release
    const own = t.resolved_goal_id && idx.goalById.has(t.resolved_goal_id) ? t.resolved_goal_id : null;
    const goalId = own ?? (plan ? planGoalId(plan, idx) : null);
    const stageId = plan ? planStageId(plan, goalId, idx) : null;
    if (!matchesWhere(f, goalId, stageId, idx.goalById)) return false;
    return !q || `${t.title ?? ''} ${t.body ?? ''}`.toLowerCase().includes(q);
  });
}

export async function render(container, ctx) {
  const isAdmin = !!ctx.state.me?.isAdmin;
  // The filter is read ONCE from the address; from then on the bar is the source and writes the address back.
  let f = parseFilter(hashQuery(), TASK_FILTER_SPEC);
  const sort = () => SORTS.find((s) => s.key === f.sort) ?? SORTS[0];
  let boards = []; // the pages currently mounted
  let loaded = null;
  let bar = null;
  let boardHost = null;
  // The rows' own state. One group mode for the board; per panel (keyed by workspace + panel id) the open
  // cards, the folded groups and the "show more" state, kept across draw() so a filter change or a PATCH leaves a card open.
  let groupMode = BOARD_MODES[0];
  const rowsUi = new Map();
  let paintSets = []; // the mounted boards' panel painters (one per workspace section)
  let taskIds = new Set(); // every task read: which session rows concern this board
  let sessionsSig = '';
  // The pins (taskPinStore: the rows' pin buttons) and the task store. The rows this board reads go into the store; the store's
  // changes replace the task in the rows in hand and draw the board again (no request); the pins repaint the rows when the set of pins
  // they show changes. `muted` covers the store merge of this board's own read, whose rows are already in hand.
  let muted = false;
  const tellStore = (list) => { muted = true; try { storeMerge(list.map(toStoreRow)); } finally { muted = false; } };
  const pinStore = tabPinStore({ merge: (tasks) => storeMerge(tasks.map(toStoreRow)) });
  const pins = pinsOf(pinStore);
  let pinSig = '';
  const repaintRows = () => { for (const p of paintSets) p.repaintAll(); };
  const sessionsOf = () => taskSessionRows(getSessionRows(), taskIds);
  const sessionsSignature = () => sessionsOf().map((r) => `${r.sessionId}:${r.origin.id}:${r.status}:${r.needsInput ? 1 : 0}`).sort().join('|');

  const header = {
    crumbs: [{ label: 'Work', onClick: () => ctx.navigate('#/work') }, { label: 'Tasks' }],
    title: 'Tasks',
    sub: 'Every atomic work item across plans, open first. A task with no plan is a todo — same row, no ceremony.',
  };

  // Read per workspace (one read of each under a workspace or repo scope, one per visible
  // workspace under All). Goals are best-effort (they only feed the Release / Stage filters).
  const scope = workScope();
  async function load() {
    loaded = await loadSections(scope, async (ws) => {
      const [tasks, plans, goals, changes] = await Promise.all([
        api.get(withWorkspace('/api/work/tasks', ws)),
        api.get(withWorkspace('/api/work/plans', ws)).catch(() => []),
        api.get(withWorkspace('/api/work/goals', ws)).catch(() => []),
        // The change rows behind "Gated" and "landed <tip>" — best-effort ([] = rows without those details).
        api.get(withWorkspace(`/api/changes?limit=${CHANGE_ROWS_LIMIT}`, ws)).then((r) => (Array.isArray(r?.changes) ? r.changes : [])).catch(() => []),
      ]);
      // variant choices per workspace for the preferredVariant select —
      // fetched only when a task row carries the field (nothing today), best-effort.
      const variantOptions = await loadPreferredVariantOptions(
        tasks, (slug) => api.get(`/api/workspaces/${encodeURIComponent(slug)}/role-policies`));
      return { allTasks: tasks, plans, goals: cleanGoals(goals), variantOptions, changes };
    });
    taskIds = new Set(loaded.sections.flatMap((s) => (s.data?.allTasks ?? []).map((t) => t.task_id)));
    tellStore(loaded.sections.flatMap((s) => s.data?.allTasks ?? []));
  }
  const dataSections = () => loaded.sections.filter((s) => s.data);

  // The bar's options and counts, from every section read (the tab counts ignore the status tab itself, as in the mock-up).
  function barState() {
    const secs = dataSections();
    const goals = secs.flatMap((s) => s.data.goals);
    const plans = secs.flatMap((s) => s.data.plans);
    const withTasks = new Set(secs.flatMap((s) => s.data.allTasks.map((t) => t.plan_id).filter(Boolean)));
    const counts = Object.fromEntries(TASK_TABS.map((t) => [t.key, 0]));
    for (const s of secs) {
      const base = narrow(s.data.allTasks, s.data.plans, s.data.goals, f);
      for (const t of TASK_TABS) counts[t.key] += base.filter(t.test).length;
    }
    return {
      options: {
        releases: releaseOptions(goals),
        stagesOf: (release) => stageOptionsFor(goals, release),
        plans: [
          { value: 'all', label: 'Every plan + loose' },
          ...(secs.some((s) => s.data.allTasks.some((t) => !t.plan_id)) ? [{ value: 'loose', label: 'No plan (todos)' }] : []),
          ...plans.filter((p) => withTasks.has(p.plan_id)).map((p) => ({ value: p.plan_id, label: p.title })),
        ],
      },
      counts,
    };
  }

  // A mutation (status / priority) reads the rows again and draws the boards from them: the set of panels can change (the only
  // open task of a plan just closed). The new boards are mounted before the old ones are torn down, and the panel layout lives
  // in storage, so an open/collapsed panel stays as the user left it.
  async function refresh() {
    await load();
    draw();
  }

  // The two writes a task card makes besides its status control (workShared.statusControl PATCHes by itself): the priority
  // (admins cycle the chip in place) and the preferred variant — the same PATCH, notice and refresh
  // the rows of this board made before they were redrawn.
  const actions = {
    async setPriority(task, next) {
      tellStore(rowsOf(await api.patch(`/api/work/tasks/${encodeURIComponent(task.task_id)}`, { priority: next })));
      notify(`Task priority set to ${next}.`, { variant: 'success', id: 'task-save' }); // UX-NOTICES
      await refresh();
    },
    async patchTask(task, body) {
      tellStore(rowsOf(await api.patch(`/api/work/tasks/${encodeURIComponent(task.task_id)}`, body)));
      notify('Task saved.', { variant: 'success', id: 'task-save' }); // UX-NOTICES
      await refresh();
    },
  };

  // One workspace's tasks board; the panel per plan holds its task rows. `collect` receives the board's panel painters.
  function buildBoard(sec, collect) {
    const { allTasks, plans, goals, variantOptions, changes } = sec.data;
    const single = loaded.shape !== 'all';
    const planById = new Map(plans.map((p) => [p.plan_id, p]));
    const goalById = indexGoals(goals).goalById;
    const active = TASK_TABS.find((t) => t.key === f.status) ?? TASK_TABS[0];
    const shown = narrow(allTasks, plans, goals, f).filter(active.test).sort(sort().cmp);

    // A panel per plan holding that plan's tasks, in the order the sort puts each plan's first task; a task with no
    // plan (a todo) goes to the last panel. A row never names its plan — the panel is the plan.
    const groups = new Map();
    const todos = [];
    for (const t of shown) {
      if (!t.plan_id) { todos.push(t); continue; }
      if (!groups.has(t.plan_id)) groups.set(t.plan_id, []);
      groups.get(t.plan_id).push(t);
    }
    const paints = paintSet();
    collect.push(paints);
    // The panel's one leaf: the rows of workTaskRows.js. `tasks` is what the panel shows (after the filter); a card's edge lines
    // and its status control read the workspace's whole task set (edgeTasks), as the rows of this board always did.
    const rowsPaint = (panelId, rows, plan) => (body) => {
      const key = `${sec.slug ?? ''}:${panelId}`;
      if (!rowsUi.has(key)) rowsUi.set(key, newRowsUi());
      const ui = rowsUi.get(key);
      ui.mode = groupMode;
      replace(body, taskRows({
        plan, tasks: rows, edgeTasks: allTasks, goalById, refresh, isAdmin, variantOptions, questions: [],
        sessions: sessionsOf(), changes, ui, actions, order: sort().cmp, pins,
        canDeliver: (task) => canChangeDeliverables(ctx.state.me, task),
        // the switch of ANY panel sets the board's mode, and every panel is drawn again in it
        repaint: () => { groupMode = BOARD_MODES.includes(ui.mode) ? ui.mode : BOARD_MODES[0]; repaintRows(); },
      }));
    };
    const defs = [];
    const decorate = [];
    for (const [planId, rows] of groups) {
      const plan = planById.get(planId);
      const id = planPanelId(planId);
      defs.push(paints.def(id, plan?.title ?? planId, rowsPaint(id, rows, plan ?? { ...NO_PLAN, plan_id: planId }), {
        icon: 'clipboard', // every plan panel shares one glyph (a plan); the fixed Todos panel has its own
        actions: el('a', { class: 'btn btn-small', href: `#/work/plans/${encodeURIComponent(planId)}`, title: 'Open this plan' }, 'Open plan'),
      }));
      decorate.push([id, rows]);
    }
    if (todos.length) {
      defs.push(paints.def(TODO_PANEL, 'Todos (no plan)', rowsPaint(TODO_PANEL, todos, NO_PLAN), { icon: 'check' }));
      decorate.push([TODO_PANEL, todos]);
    }

    const board = panelPage({ ctx, key: single ? 'work-tasks' : `work-tasks-${sec.slug}`, panels: defs });
    // A plan title is long: a panel's header title and its toolbar label are one-line slots (cut by style.css), the full text in the tooltip.
    for (const slotEl of board.element.querySelectorAll('.panel-title, .panel-toolbar-label')) {
      slotEl.setAttribute('data-one', '');
      slotEl.setAttribute('title', slotEl.textContent);
    }
    for (const [id, rows] of decorate) {
      const done = rows.filter((t) => t.status === 'done').length;
      const blocked = rows.filter((t) => t.status === 'blocked').length;
      board.setSummary(id, `${rows.length} task${rows.length === 1 ? '' : 's'} · ${done} done${blocked ? ` · ${blocked} blocked` : ''}`);
    }
    if (!shown.length) addFilterRow(board, el('p', { class: 'muted' }, 'No tasks match this filter.'));
    return board;
  }

  // Draws the boards from the rows in hand: the new ones are mounted before the old ones are torn down.
  function draw() {
    const old = boards;
    const collect = [];
    let next;
    if (loaded.shape !== 'all') {
      const board = buildBoard(loaded.sections[0], collect);
      next = { element: board.element, destroy: () => board.destroy() };
    } else {
      // All: one board per workspace that has tasks.
      const sections = allSections(loaded, {
        isEmpty: (d) => !d.allTasks.length,
        build: (sec) => {
          const board = buildBoard(sec, collect);
          return { element: board.element, destroy: () => board.destroy() };
        },
      });
      next = { element: sections.element, destroy: () => sections.destroy() };
    }
    replace(boardHost, next.element);
    boards = [next];
    paintSets = collect;
    sessionsSig = sessionsSignature(); // the panels were just drawn with these session rows
    for (const b of old) b.destroy();
    bar?.update(barState());
  }

  await load();
  const single = loaded.shape !== 'all';
  boardHost = el('div', { class: 'work-tasks-boards' });
  bar = createFilterBar({
    kind: 'tasks', tabs: TASK_TABS, sorts: SORTS, withPlan: true, state: f, ...barState(),
    onChange: (next) => {
      f = next;
      replaceHash(filterHash(hashQuery(), f));
      draw();
    },
  });
  draw();
  const root = el('div', { class: `ui-panel-page ${CARDS_V2_CLASSES} work-tasks-page${single ? '' : ' work-ws-page'}`, 'data-columns': '1' },
    withMarksSwitch(pageHeader(ctx, header)), single ? repoHint(scope) : null, bar.element, bar.chips, boardHost);
  mountPage(container, { element: root, destroy: () => {} });
  // The shared session store (no request of its own: the bottom bar polls it). Who is on a task decides its group ("In work
  // now"), so the panels are drawn again when that set differs from the one they were drawn with — and only then.
  const unsubscribe = subscribeSessions(() => {
    const sig = sessionsSignature();
    if (sig === sessionsSig) return;
    sessionsSig = sig;
    repaintRows();
  });
  // A task of this board that changed elsewhere (the store) replaces its row in hand and the board is drawn again. No request.
  const unsubscribeTasks = storeSubscribe((ids) => {
    if (muted || !loaded) return;
    const want = new Set(ids);
    let hit = false;
    for (const sec of loaded.sections) {
      const list = sec.data?.allTasks;
      if (!list) continue;
      for (let i = 0; i < list.length; i++) {
        if (!want.has(list[i].task_id)) continue;
        const row = storeGet(list[i].task_id);
        if (!row) continue;
        list[i] = fromStoreRow(row);
        hit = true;
      }
    }
    if (hit) draw();
  });
  // The pins repaint the rows when the set of pins they show changes (the first read included); never otherwise.
  const unsubscribePins = pinStore.subscribe((snap) => {
    const sig = pinSignature(snap);
    if (sig === pinSig) return;
    pinSig = sig;
    repaintRows();
  });
  return () => {
    unsubscribe();
    unsubscribeTasks();
    unsubscribePins();
    paintSets = [];
    for (const b of boards.splice(0)) b.destroy();
    root.remove?.();
  };
}
