// SPDX-License-Identifier: AGPL-3.0-or-later
// plan detail, the differentiator screen.
//
// A panelPage with four panels — Summary (the key/value block, links,
// notes, linked memories, backlinks and the reasoning doc), Tasks, Questions
// (workQuestionCard.js as it is) and Sessions on this plan (collapsed; rows of the
// shared session store, each linking to the session page). A change patches the
// panel it touches (paintSet in workPagePanels.js), not the page.
//
// The page frame of the single-plan page. A header with the short
// name, the state chips and ONE line of the rest of the title (a click unfolds it); the glance strip of five tiles (workDerive.glance);
// six sections — Summary (closed; the compact field grid, the plan summary, links, linked memories, backlinks, organisation, the status
// control, the plan's edit history), Tasks (workTaskRows.js), History (workHistory.js: dated one-line entries by day), Questions
// (workQuestionCard.js questionsSection: open questions as full cards, ruled and withdrawn ones one line each), Document (workDocReader.js:
// the reasoning document in its own reader with an outline) and Sessions on this plan (working first). While a question is open the Questions
// section is open and first, above Tasks (placeQuestions below is the one place that decides it). Two columns from PAGE_WIDE_FROM_PX of the WINDOW's width (the
// `@media (min-width: 1900px)` rule), as long as the page itself keeps PAGE_STACKS_MIN_PX — Tasks, Questions, Document left; Sessions,
// History right — with the span rule (page.js columns.span). Nothing here fetches.
//
// Summary + doc_path, then the ordered task list with status/priority chips
// and per-task link chips routing into the rest of the dashboard (file →
// Explorer, memory/session → Memories tab, commit → copyable sha, symbol →
// file-level search fallback). `blocks` edges are shown on both tasks. A
// task that knows its files, its sessions and its resulting decisions is
// the actual upgrade over ContextStream — this is the
// screen where that shows.
//
// Three pieces land here:
//   - the Questions card ("agents pose, humans rule"): the detail envelope's
//     questions[] rendered under the tasks — open first, then answered
//     rulings read-only, withdrawn collapsed and dimmed. Answer/Withdraw are
//     the dashboard's ruling surface, admin-gated like every other mutation.
//   - the reasoning doc (rendered inline): plan.doc
//     resolved against the vault repo's file route, rendered through the
//     shared markdown renderer (web/render/markdown.js), fetched when the
//     Document section opens (workDocReader.js).
//   - controls catch-up: task priority chips and the plan's importance become
//     click-to-cycle for admins (workShared.priorityControl).

import { viewLink } from '../ui/viewerLink.js'; // The one door to the content viewer
import { api } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { el, replace, badge, priorityChip, copyButton, fmtAgo, fmtDateTime, PRIORITY_LABELS } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { askAIBadge } from '../ui/chips.js';
import { planPrompt } from './askAiTemplates.js';
import { panelPage, headedPanel, PAGE_WIDE_FROM_PX, PAGE_STACKS_MIN_PX } from '../ui/page.js';
import { PANEL_STATES } from '../ui/panelLayout.js';
import { pref } from '../ui/prefs.js';
import { stateCard } from '../ui/card.js';
import { sessionStateKey, stateTone, stateWord } from '../ui/sessionStateWords.js'; // The one state -> word table
import { emptyState, errorNotice } from '../ui/states.js';
import {
  linkChip, priorityControl, planStatusControl, planTaskCountsLine, memoryCard,
  goalProgressMeter, editHistoryDisclosure, stageChip,
  supportingDocLinks, supportingDocName, supportingDocOpen, isSupportingDocLink,
} from './workShared.js';
import { askAI } from './quickChat.js';
import { questionsSection, newQuestionsUi, revealQuestion } from './workQuestionCard.js'; // Every question one line that opens in place
import { askEntry } from './workQuestionAsk.js'; // The 'New question' form
import { documentSection } from './workDocReader.js'; // The Document section's reader
import { backlinksCard } from './backlinks.js';
import { causedToggle } from './trail.js'; // "What did this cause" on the plan and its questions (its tasks: workTaskRows.js)
import { taskRows, newRowsUi, revealTask, toDeriveTask, toDeriveSessions } from './workTaskRows.js'; // The Tasks section as one-line rows that open in place
import { toStoreRow, fromStoreRow, rowsOf, pinsOf, pinSignature } from './workTasks.js'; // The pins and the task store, as the Tasks board has them
import { tabPinStore } from '../taskPinStore.js'; // The caller's pins, one live feed
import { merge as storeMerge, get as storeGet, subscribe as storeSubscribe } from '../taskStore.js'; // The shared task rows
import { planHistory, newHistoryUi } from './workHistory.js'; // The History section
import { shortName, titleRest, glance as deriveGlance, questionCode } from './workDerive.js'; // The header's cut title and the glance strip
import { getRows as getSessionRows, subscribe as subscribeSessions } from '../sessionStore.js';
import { paintSet, isOpenQuestion, openQuestionsBadge, mountPage } from './workPagePanels.js';
import { loadPreferredVariantOptions } from './taskPreferredVariant.js';
import { loadOrgCharts, planOrganisationField } from './orgChartPicker.js';
import { marks, hang, markPlace, withMarksSwitch, markQuestions } from './workMarks.js'; // The reliability marks and their switch

// --- split-plan grouping ---------------------------------------
//
// A plan is "split" the moment one task's resolved_goal_id (the override
// if set, else the plan's own default) diverges from the plan's own
// goal_id — one or more tasks are staged into a different goal than the
// plan nominally serves. The common case (every task resolves to exactly
// the plan's own goal, or the plan has no goal at all) renders exactly as
// before: one flat list, no banner chrome. Only the divergent case earns
// the grouped rendering — never lie about "this plan touches two goals"
// by either blurring it flat or by ALWAYS showing group banners even when
// there's nothing to disclose. planIsSplit/groupTasksByResolvedGoal live
// in workShared.js now — shared with the plans board and goal detail,
// which need the exact same "does this plan touch that goal" answer.
// A split plan keeps this grouping as the Tasks
// section's third mode ("by release", workTaskRows.js).

// The plan's doc as a repo file in the content viewer (a vault doc beside its PNG mock-ups, rendered, with
// its relative links) -- the header chip and the Doc field; the Document section's reader (workDocReader.js) has its own.
// null when the plan's doc is not an indexed file.
function docViewLink(plan, text, className = 'btn btn-small') {
  if (!plan.doc) return null;
  return viewLink({ kind: 'repo', repoId: plan.doc.repo_id, repoPath: plan.doc.path }, text,
    { className, title: `View ${plan.doc_path ?? plan.doc.path} in the viewer` });
}

// The key of this browser that holds the state the Questions section had before an open question opened it (placeQuestions).
// One key for every plan, because the layout it restores (kaarne.page.work-plan.layout.v1) is one for every plan too.
export const QUESTIONS_BEFORE_KEY = 'kaarne.page.work-plan.questions-before.v1';

// A one-line slot (the same rule as workTaskRows.js): cut with an ellipsis, never wraps, the full text in the tooltip.
const oneLine = (children, full, cls = '') => el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: full == null ? '' : String(full) }, children);

// What each glance tile is made of — the marks beside its label (a tile is one place). Every tile is worked out by the page
// (workDerive.glance); the ones that show a recorded row as it is name that row too.
export const TILE_MARKS = Object.freeze({
  progress: ['glance'], inWork: ['glance', 'liveSessions'], waiting: ['glance'], landing: ['changeRows'], questions: ['questions'],
});

// The five tiles of the glance strip (workDerive.glance) as plain data, so the page and the test read the same thing:
//   [{ key, label, value, of, detail, full, tone: ''|'warn'|'quiet', target: panel id, seg?: [{key,n}], mono? }]
// `g` is workDerive.glance(...) over the derive-shaped rows `dTasks`; `plan` is the plan row (only updated_at is read).
export function glanceTiles(g, plan, dTasks = []) {
  const taskName = (t) => (t ? (shortName(t.title) || t.title || '') : '');
  const p = g.progress;
  const tiles = [];
  tiles.push({
    key: 'progress', label: 'Progress', target: 'tasks', tone: '',
    value: p.total ? String(p.done) : 'no tasks', of: p.total ? `/ ${p.total}` : '', detail: p.text || (p.total ? 'nothing done yet' : 'not decomposed'), seg: p.segments,
  });
  if (g.inWork.sessions) {
    const names = g.inWork.tasks.map((id) => taskName(dTasks.find((t) => t.id === id))).filter(Boolean);
    tiles.push({
      key: 'inWork', label: 'In work now', target: 'sessions', tone: '',
      value: String(g.inWork.sessions), of: g.inWork.sessions === 1 ? 'session' : 'sessions',
      detail: `${names.join(', ')}${names.length && g.inWork.roles.length ? ' — ' : ''}${g.inWork.roles.join(', ')}`,
    });
  } else {
    tiles.push({ key: 'inWork', label: 'In work now', target: 'sessions', tone: 'quiet', value: 'nothing running', of: '', detail: plan?.updated_at ? `last activity ${fmtAgo(plan.updated_at)}` : 'no activity recorded' });
  }
  const w = g.waiting;
  if (w.kind === 'question') {
    const title = String(w.question?.title ?? '');
    const code = questionCode(w.question);
    tiles.push({ key: 'waiting', label: 'Waiting on', target: 'questions', tone: 'warn', value: String(w.n), of: `open question${w.n > 1 ? 's' : ''} — yours to rule`, detail: code ? `${code} ${title.slice(code.length).replace(/^[\s:—-]+/, '')}` : title, full: title });
  } else if (w.kind === 'blocked') {
    tiles.push({ key: 'waiting', label: 'Waiting on', target: 'tasks', tone: 'warn', value: String(w.n), of: 'blocked', detail: taskName(w.task), full: w.task?.title });
  } else if (w.kind === 'todo') {
    tiles.push({ key: 'waiting', label: 'Waiting on', target: 'tasks', tone: 'warn', value: String(w.n), of: 'not started', detail: taskName(w.task), full: w.task?.title });
  } else {
    tiles.push({ key: 'waiting', label: 'Waiting on', target: 'tasks', tone: 'quiet', value: 'nothing', of: '', detail: 'no blocked task, no open question' });
  }
  if (g.lastLanding) {
    const l = g.lastLanding;
    tiles.push({ key: 'landing', label: 'Last landing', target: 'tasks', tone: '', value: l.tip || 'landed', of: '', mono: true, detail: `${taskName(l.task)}${l.at ? ` · ${fmtAgo(l.at)}` : ''}`, full: l.task?.title });
  } else if (g.lastGated) {
    const l = g.lastGated;
    tiles.push({ key: 'landing', label: 'Last landing', target: 'tasks', tone: 'quiet', value: 'none on main yet', of: '', detail: `last gated into a lane: ${l.head || '—'} ${taskName(l.task)}`.trim(), full: l.task?.title });
  } else {
    tiles.push({ key: 'landing', label: 'Last landing', target: 'tasks', tone: 'quiet', value: 'none yet', of: '', detail: 'no change has landed or been gated' });
  }
  const q = g.questions;
  const lastBit = q.last ? ` · last ${q.last.code || 'question'}${q.last.chosen ? ` = ${q.last.chosen.slice(0, 1)}` : ''}${q.last.at ? `, ${fmtAgo(q.last.at)}` : ''}` : '';
  tiles.push({
    key: 'questions', label: 'Questions', target: 'questions', tone: q.open ? 'warn' : '', value: String(q.open), of: 'open',
    detail: q.open + q.ruled === 0 ? 'no question on this plan' : `${q.ruled} ruled${lastBit}`,
  });
  return tiles;
}

// --- linked memories ------------------------
//
// The memory-kind links get pulled out of the generic chip-row and shown
// as cards instead — this is the piece a chip-out-to-the-Memories-tab
// couldn't do (title-only, no body/importance/author at a glance).

function linkedMemoriesCard(links) {
  const memoryLinks = links.filter((l) => l.target_kind === 'memory');
  if (!memoryLinks.length) return null;
  // The title and the count are the header above the box; the memory cards are the box's insets.
  return headedPanel({
    title: 'Linked memories', summary: String(memoryLinks.length), className: 'linked-memories-card',
    body: el('div', { class: 'memory-card-list' }, memoryLinks.map((l) => memoryCard(l))),
  }).element;
}

// --- Sessions on this plan ----------------------------------------
//
// The rows of the shared session store (web/sessionStore.js: the one poll the
// bottom bar already runs) whose origin is the plan or one of its tasks. Nothing
// is requested here: the panel reads getRows() and subscribes to the store, and
// a row links to the session page (#/orchestrator/:id) — the transcript, the
// composer and the session tools stay on that page.

// A row's state is the one mapping of ui/sessionStateWords.js (an open question no longer makes a session "needs you":
// whether the user rules it is not on the row, the attention list carries those).
const sessionState = sessionStateKey;

// Working first, then the ones that need you, then the rest, each newest first (the mock-up's Sessions section).
const SESSION_STATE_RANK = { working: 0, 'needs-you': 1, idle: 2, sleeping: 2, done: 3, stopped: 4, failed: 4 };
export function sortSessionRows(rows) {
  return [...(rows ?? [])].sort((a, b) => (SESSION_STATE_RANK[sessionState(a)] - SESSION_STATE_RANK[sessionState(b)])
    || String(b.updatedAt ?? '').localeCompare(String(a.updatedAt ?? '')));
}

// A session belongs to this plan when its origin is the plan itself, or a task
// of the plan (origin.planId, threaded through by AgentSessionJson.cpp, or the
// task's own id among the plan's tasks).
export function planSessionRows(rows, planId, taskIds) {
  return (rows ?? []).filter((r) => {
    const o = r.origin;
    if (!o) return false;
    if (o.kind === 'plan') return o.id === planId;
    if (o.kind === 'task') return o.planId === planId || taskIds.has(o.id);
    return false;
  });
}

function sessionCard(row) {
  const state = sessionState(row);
  return stateCard({
    state,
    title: row.title || row.sessionId,
    meta: row.updatedAt ? fmtAgo(row.updatedAt) : null,
    chips: [
      row.role ? badge('neutral', row.role) : null,
      badge(stateTone(state), stateWord(state)),
    ],
    line: row.origin?.title || null,
    href: `#/orchestrator/${encodeURIComponent(row.sessionId)}`,
  });
}

const sessionsSummary = (rows) => (rows.length ? `${rows.length} session${rows.length === 1 ? '' : 's'}` : 'none');

export const PLAN_PANEL_IDS = ['summary', 'tasks', 'history', 'questions', 'document', 'sessions'];

export async function render(container, ctx) {
  const planId = ctx.params[0];
  const isAdmin = !!ctx.state.me?.isAdmin;

  // The breadcrumb click-stack: SPA state, not a route change. A
  // task-target chip jump ARMS the trail right before navigating (see
  // linkChip's onPlanJump) — this render() runs once per actual route
  // entry, so it's the one place that can tell "arrived via a chip
  // jump" (armed, trail already carries the path so far) from "arrived
  // fresh" (sidebar, Plans board, reload, browser back — reset). Later
  // repaints from refresh()/applyQuestionRow() never reach here again, so an
  // in-page mutation never wipes the trail underneath you.
  if (ctx.state.planTrailArmed) {
    ctx.state.planTrailArmed = false;
  } else {
    ctx.state.planTrail = [];
  }

  let data;
  // The pins (taskPinStore) and the task store, as the Tasks board has them (workTasks.js). The read's tasks go into the store;
  // a store change replaces the task in data.tasks and repaints the sections (no request); a pin change repaints the Tasks section.
  let muted = false; // the store merge of this page's own read: its rows are already in hand
  const tellStore = (list) => { muted = true; try { storeMerge(list.map(toStoreRow)); } finally { muted = false; } };
  const pinStore = tabPinStore({ merge: (tasks) => storeMerge(tasks.map(toStoreRow)) });
  const pins = pinsOf(pinStore);
  let pinSig = '';
  async function load() {
    data = await api.get(`/api/work/plans/${encodeURIComponent(planId)}`);
    tellStore(data.tasks ?? []);
  }
  try {
    await load();
  } catch (e) {
    replace(container, errorNotice(e));
    return undefined;
  }

  // goal titles for the split-plan group banners — best-effort,
  // same as workPlans.js's own goalById map; a fetch failure just means
  // group headers fall back to the bare goal_id instead of a title.
  const goals = await api.get('/api/work/goals').catch(() => []);
  const goalById = new Map(goals.map((g) => [g.goal_id, g]));

  // The role-policy variant choices for the preferredVariant select —
  // fetched only when a task row carries the field (nothing today), best-effort.
  let variantOptions = new Map();
  async function loadVariantOptions() {
    variantOptions = await loadPreferredVariantOptions(
      data.tasks, (slug) => api.get(`/api/workspaces/${encodeURIComponent(slug)}/role-policies`), data.plan.workspace_id);
  }
  await loadVariantOptions();

  // The workspace's charts for the Organisation field — best-effort ([] = no field, the page as before).
  const orgCharts = await loadOrgCharts(data.plan.workspace_id, { fresh: false });

  // The plan's change rows (gated / landed, with the session that made them) for the rows' "now" cell and the
  // card's facts and Sessions tab — one read of the existing route, best-effort ([] = rows without those details, the page as before).
  let changeRows = [];
  let changesTotal = 0; // The route's own total — the History section says so when it holds more rows than the 200 read here
  try {
    const res = await api.get(`/api/changes?plan=${encodeURIComponent(planId)}&workspace=${encodeURIComponent(data.plan.workspace_id ?? '')}&limit=200`);
    changeRows = res?.changes ?? [];
    changesTotal = Number(res?.total) || changeRows.length;
  } catch { changeRows = []; }
  const rowsUi = newRowsUi(); // the Tasks section's own state (group mode, open cards, shown-more) survives a repaint
  const historyUi = newHistoryUi(); // The History section's own state (filter, day folds, opened notes) survives a repaint too
  const questionsUi = newQuestionsUi(); // Which ruled rows are open, the folds of Ruled / Withdrawn, the node of each unchanged row
  const docSection = documentSection(); // The Document section's reader and its one header button (box <-> full length, per browser)

  const paints = paintSet();
  let page = null;

  async function refresh() {
    await load();
    await loadVariantOptions();
    paints.repaintAll();
    decorate();
  }

  // A successful question PATCH echoes the updated row — swap it into the
  // envelope and patch the Questions panel (and its badge) in place, no
  // refetch round-trip and no other panel touched.
  function applyQuestionRow(row) {
    const i = (data.questions ?? []).findIndex((qq) => qq.question_id === row.question_id);
    if (i !== -1) data.questions[i] = row;
    paints.repaint('questions');
    decorate();
  }

  const { plan: firstPlan } = data;
  // Records "leaving THIS plan via a chip" before the chip's own href
  // navigates — the trail always names where you'd be BACKING UP to, never the
  // plan you're currently on.
  function onPlanJump() {
    ctx.state.planTrail = ctx.state.planTrail ?? [];
    ctx.state.planTrail.push({ id: firstPlan.plan_id, title: firstPlan.title });
    ctx.state.planTrailArmed = true;
  }
  const trail = ctx.state.planTrail ?? [];
  const crumbs = [
    { label: 'Work', onClick: () => ctx.navigate('#/work') },
    { label: 'Plans', onClick: () => ctx.navigate('#/work/plans') },
    ...trail.map((entry, i) => ({
      label: entry.title,
      onClick: () => {
        // Jumping to an earlier crumb: it becomes "current" again, so
        // drop it and everything after from the trail, arm, navigate.
        ctx.state.planTrail = trail.slice(0, i);
        ctx.state.planTrailArmed = true;
        ctx.navigate(`#/work/plans/${encodeURIComponent(entry.id)}`);
      },
    })),
    { label: firstPlan.title },
  ];

  // Ask AI on a plan: originKind="plan" so the
  // spawned session's own provenance points back at it, same mechanism
  // workQuestionCard.js's own Ask AI button already uses.
  const askAIChip = askAIBadge((errorSlot) => askAI(
    {
      workspace: firstPlan.workspace_id, // API naming quirk: holds the slug, not a numeric id
      kind: 'work',
      id: firstPlan.plan_id,
      title: firstPlan.title,
      originKind: 'plan',
      originId: firstPlan.plan_id,
    },
    errorSlot,
    // The template's facts are read when the button is clicked (the page's data may have moved since it drew).
    { prompt: planPrompt({
      id: data.plan.plan_id, title: data.plan.title, workspace: data.plan.workspace_id, status: data.plan.status,
      tasks: data.tasks, counts: data.plan?.task_counts, openQuestions: (data.questions ?? []).filter((q) => q.status === 'open').length,
    }) }), { title: 'Open a chat pre-filled with this plan' });

  function countsOf() {
    const { plan, tasks } = data;
    return plan.task_counts ?? { total: tasks.length, done: tasks.filter((t) => t.status === 'done').length };
  }

  // --- the six sections -------------------------------------------------------

  // Summary: closed by default. A compact grid of the plan's fields, the plan summary in full (the header no longer
  // says it), then what the page always had: links, notes, the plan's edit history, linked memories and backlinks. The status control and
  // the organisation field are in the grid.
  function paintSummary(body) {
    const { plan, tasks } = data;
    const counts = countsOf();
    // This plan's own stage, if any (always resolves within
    // plan.goal_id by construction, so looking it up under that goal's own
    // stages[] is safe).
    const stage = plan.goal_id && plan.stage_id
      ? (goalById.get(plan.goal_id)?.stages ?? []).find((s) => s.stage_id === plan.stage_id)
      : null;
    const goal = plan.goal_id ? goalById.get(plan.goal_id) : null;
    const otherLinks = (plan.links ?? []).filter((l) => l.target_kind !== 'memory' && !isSupportingDocLink(l)); // The supporting documents are listed in the Document section
    const field = (label, ...kids) => el('div', { class: 'ppr-field' }, el('dt', { class: 'ppr-k' }, label), el('dd', { class: 'ppr-v ppr-fv' }, kids));
    const docPath = plan.doc_path ?? plan.doc?.path ?? null;
    const summaryParas = String(plan.summary ?? '').split(/\n{2,}/).map((x) => x.trim()).filter(Boolean);
    const place = markPlace(); // The Summary section is one place
    // The facts (meter, fields, links, notes, history) are ONE leaf card beside the linked
    // memories / Linked here cards — rows never sit naked under the panel heading.
    replace(body, el('div', { class: 'card plan-facts ppr-summary' },
      counts.total > 0 ? goalProgressMeter(plan, tasks, goalById) : el('p', { class: 'muted' }, 'not decomposed — no task rows yet'),
      el('dl', { class: 'ppr-fields' },
        field(['Status', place.once('planFields')], planStatusControl(plan, tasks, isAdmin, refresh),
          plan.superseded_by ? [' ', el('a', { href: `#/work/plans/${encodeURIComponent(plan.superseded_by)}` }, 'superseded by ', el('span', { class: 'mono' }, plan.superseded_by))] : null),
        field('Importance', isAdmin
          ? priorityControl(plan.importance, `Importance of ${plan.title}`, async (next) => {
              await api.patch(`/api/work/plans/${encodeURIComponent(plan.plan_id)}`, { importance: next });
              notify(`Plan importance set to ${next}.`, { variant: 'success', id: 'plan-save' }); // UX-NOTICES
              await refresh();
            })
          : priorityChip(plan.importance)),
        stage ? field('Stage', stageChip(stage), stage.status !== 'current' ? el('span', { class: 'muted small' }, ` (${stage.status})`) : null) : null,
        plan.goal_id ? field('Goal', oneLine(goal?.title ?? plan.goal_id, goal?.title ?? plan.goal_id)) : null,
        field('Doc', plan.doc
          ? [oneLine(el('span', { class: 'mono' }, docPath), docPath), ' ', docViewLink(plan, 'View'), ' ', copyButton(docPath, 'Copy path'),
             el('div', { class: 'field-help' }, 'Indexed — the Document section renders it inline.')]
          : plan.doc_path
            ? [el('span', { class: 'chip chip-unresolved', title: 'not indexed' },
                 el('span', { class: 'chip-rel' }, 'doc'), el('span', { class: 'mono' }, plan.doc_path)),
               el('div', { class: 'field-help' }, 'Vault-relative path, not indexed as a file yet — index the vault repo to render it inline.')]
            : el('span', { class: 'muted' }, 'no doc — quick plans need none')),
        // Only a workspace that holds a chart has the field — with no chart this page is as before.
        orgCharts.length ? field('Organisation', planOrganisationField({
          plan, charts: orgCharts, canEdit: isAdmin,
          onSave: async (organisation) => {
            await api.patch(`/api/work/plans/${encodeURIComponent(plan.plan_id)}`, { organisation });
            await refresh();
          },
        })) : null,
        field('Author', el('span', { class: 'mono' }, plan.author_id ?? '—')),
        field('Created', el('span', { title: plan.created_at ?? '' }, fmtDateTime(plan.created_at))),
        field('Updated', el('span', { title: plan.updated_at ?? '' }, fmtAgo(plan.updated_at)))),
      summaryParas.length
        ? el('div', { class: 'ppr-sumtext' }, summaryParas.map((x, i) => el('p', {}, linkifyText(x, { fileLink: viewerFileLink }), i === summaryParas.length - 1 ? place.once('summaryText') : null)))
        : null,
      otherLinks.length
        ? el('div', { class: 'chip-row' }, otherLinks.map((l) => linkChip(l, { repoId: plan.repo_id, onPlanJump })))
        : null,
      // A plan's own dated status notes. Read-only here
      // on purpose: this surfaces what a Chief already wrote via
      // `work(update, note=...)`, it doesn't grow a NEW way to write one.
      plan.notes && plan.notes.length
        ? el('div', { class: 'plan-notes' },
            el('h3', { class: 'hint' }, 'Notes', place.once('planNotes')),
            el('ul', { class: 'edit-history-list' }, plan.notes.map((n) => el('li', {},
              el('span', {}, linkifyText(n.note, { fileLink: viewerFileLink })), ' — ', n.edited_by ?? 'operator', ', ', fmtAgo(n.edited_at)))))
        : null,
      // The plan's edit history stays reachable here (the History section shows the status changes as dated entries).
      editHistoryDisclosure(plan.edit_history)),
      linkedMemoriesCard(plan.links ?? []),
      backlinksCard('plan', plan.plan_id));
  }

  // The two writes a task card makes besides its status control (workShared.statusControl PATCHes by itself): priority and the
  // preferred variant — the same PATCH, notice and refresh as the task rows made before the section was redrawn.
  const taskActions = {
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

  // One line per task, a click opens its card in place (workTaskRows.js). Nothing is fetched by opening a
  // card; the rows read the envelope, the session store's rows and the plan's change rows already in hand.
  function paintTasks(body) {
    const { plan, tasks } = data;
    replace(body, tasks.length
      ? taskRows({
          plan, tasks, goalById, refresh, isAdmin, onPlanJump, variantOptions, questions: data.questions ?? [],
          sessions: sessionsOf(), changes: changeRows, ui: rowsUi, repaint: () => paints.repaint('tasks'), actions: taskActions, onJump: jumpTo,
          pins,
        })
      : emptyState({ text: 'No tasks — this plan has not been decomposed. Decompose it with work(action="plan"|"add") so progress can come from rows instead of prose.' }));
  }

  // One section of this page by its panel id. querySelectorAll hands back a NodeList in a browser (no .find): spread it first.
  const panelOf = (panelId) => [...page.element.querySelectorAll('section')].find((x) => x.getAttribute('data-panel-id') === panelId);

  // A task or question chip of the History (and of a task card's own History) opens what it names on this page —
  // the section, then the task's card in place (its group opened, the "show N more" rest shown) or the question's row — and scrolls to it.
  function jumpTo(kind, id) {
    const show = (node) => { node?.scrollIntoView?.({ block: 'center', behavior: 'smooth' }); node?.focus?.({ preventScroll: true }); };
    if (kind === 'task') {
      if (!data.tasks.some((t) => t.task_id === id)) return;
      rowsUi.open.add(id);
      page.layout.set('tasks', 'expanded');
      paints.repaint('tasks');
      const item = revealTask(panelOf('tasks'), id);
      show(item?.querySelector('.ppr-row') ?? item);
    } else if (kind === 'question') {
      if (!(data.questions ?? []).some((qq) => qq.question_id === id)) return;
      page.layout.set('questions', 'expanded');
      const item = revealQuestion(panelOf('questions'), id); // its group opened (Withdrawn is folded), its line opened to the full text
      // the question's holder draws no box of its own: scroll to its line
      show(item?.querySelector('.ppr-qrow') ?? item ?? panelOf('questions'));
    }
  }

  // History (workHistory.js): the plan's notes, its status changes, the change rows already read for the Tasks section (no request of
  // its own), questions asked and ruled, tasks added and closed — one line each, by day.
  function paintHistory(body) {
    replace(body, planHistory({
      plan: data.plan, tasks: data.tasks, questions: data.questions ?? [], changes: changeRows, changesTotal, ui: historyUi, onJump: jumpTo,
    }));
  }

  // Questions (workQuestionCard.js): every question one line that opens in place — open ones first (closed here), then ruled and
  // withdrawn ones. The "What did this cause" toggle is handed in per question (in the foot of the card its line opens to). The section
  // keeps the node of every row whose data did not change (questionsUi), so the PATCH of one question leaves the other cards as they are.
  const questionCaused = (qq) => (qq.question_id ? causedToggle({ root: { kind: 'question', id: qq.question_id }, subject: qq.title }) : null);
  // The 'New question' entry, built ONCE (a half-typed question survives every repaint of the section); null for a
  // reader who may not ask here (a Viewer): its button is in the section's header, its form opens in the body. The plan is fixed; the new question joins the envelope and is shown open, scrolled to.
  const ask = askEntry({
    ctx, fixedPlan: firstPlan.plan_id, onToggle: () => paints.repaint('questions'),
    scopes: () => [{ workspace: data.plan.workspace_id, label: data.plan.workspace_id, plans: [data.plan] }],
    onCreated: (row) => {
      data.questions = [...(data.questions ?? []), row];
      questionsUi.asking.add(row.question_id); // opened, not a closed line
      paints.repaint('questions');
      decorate();
      jumpTo('question', row.question_id);
    },
  });
  function paintQuestions(body) {
    const rows = data.questions ?? [];
    replace(body, ask?.isOpen() ? ask.slot : null, rows.length
      ? questionsSection(rows, isAdmin, applyQuestionRow, { ui: questionsUi, actions: questionCaused })
      : el('p', { class: 'muted' }, 'No questions on this plan.'));
    markQuestions(body); // The proposals label and the decision-memory chip, wherever the cards draw them (kept in place as they change)
  }

  // Document (workDocReader.js): the plan's reasoning document in its own reader. The file is read when the section opens — one click.
  // Above the reader, "Supporting documents" — the plan's path / file / url links whose relation is
  // document, draft, mockup or evidence, one line each. A plan with none draws the reader alone, as before. The reader keeps its own
  // holder, so a repaint with the list never moves its scroll.
  const supHead = el('div', { class: 'ppr-sd-head' });
  const supList = el('ul', { class: 'ppr-sd-list' });
  const supWrap = el('div', { class: 'surf ppr-sd', 'aria-label': 'Supporting documents', role: 'group' }, supHead, supList);
  const docHolder = el('div', { class: 'ppr-sd-reader' });
  function supportingRow(link) {
    const full = String(link.target_id);
    return el('li', { class: 'ppr-sd-row', 'data-sd-rel': link.relation },
      oneLine(supportingDocName(link), full, 'ppr-sd-name'),
      el('span', { class: 'chip-rel ppr-sd-rel' }, link.relation),
      supportingDocOpen(link, { repoId: data.plan.repo_id }),
      copyButton(full, 'Copy path'));
  }
  function paintDocument(body) {
    const supporting = supportingDocLinks(data.plan.links);
    if (!supporting.length) { docSection.paint(body, data.plan); return; }
    replace(supHead, el('span', { class: 'ppr-k' }, 'Supporting documents'), ' ', el('span', { class: 'ppr-n' }, String(supporting.length)));
    replace(supList, supporting.map(supportingRow));
    if (body.childNodes.length !== 2 || body.firstChild !== supWrap || body.lastChild !== docHolder) replace(body, supWrap, docHolder);
    if (data.plan.doc || data.plan.doc_path) docSection.paint(docHolder, data.plan);
    else replace(docHolder);
  }

  // THE ONE PLACE that decides where the Questions section sits and whether it is
  // opened for the reader. While at least one question is open: the page root carries data-questions-first (style.css puts the section first,
  // above Tasks, in both column modes, and turns its toolbar button orange) and the section is opened. When the last one is ruled or withdrawn:
  // the attribute goes (the section is back in its own place) and the section returns to the state it had before.
  // "Before" outlives the page: the layout is one per browser for every plan and layout.set stores it, so the state the section had is kept
  // under QUESTIONS_BEFORE_KEY the moment it is opened here, and put back by the first plan page that finds no open question — this one after
  // the ruling, this plan after a reload, or another plan. A section the reader closed or switched off by hand meanwhile is left as they put it.
  const questionsBefore = pref(QUESTIONS_BEFORE_KEY);
  let questionsOpened = false; // this page has opened the section for an open question (once: the reader may close it again)
  function placeQuestions() {
    const open = (data.questions ?? []).some(isOpenQuestion);
    if (open) page.element.dataset.questionsFirst = '1';
    else delete page.element.dataset.questionsFirst;
    if (open) {
      if (questionsOpened) return;
      questionsOpened = true;
      if (!PANEL_STATES.includes(questionsBefore.get())) questionsBefore.set(page.layout.get('questions'));
      page.layout.set('questions', 'expanded');
      return;
    }
    questionsOpened = false;
    const before = questionsBefore.get();
    if (!PANEL_STATES.includes(before)) return;
    questionsBefore.set(null);
    if (page.layout.get('questions') === 'expanded') page.layout.set('questions', before);
  }

  const sessionsOf = () => planSessionRows(
    getSessionRows(), data.plan.plan_id, new Set(data.tasks.map((t) => t.task_id)));

  function paintSessions(body) {
    const rows = sortSessionRows(sessionsOf());
    replace(body, rows.length
      ? el('div', { class: 'plan-cards ppr-scards' }, rows.map(sessionCard))
      : el('p', { class: 'muted' }, 'No session works on this plan.'));
  }

  // The order of the toolbar buttons is the mock-up's: Summary, Tasks, History, Questions, Document, Sessions on this plan.
  // A section's header carries the marks of what the section as a whole is made of (the counts line, the merged history, the
  // questions and their order, the document and its outline, the session rows); what is marked inside a section is marked there.
  const panels = [
    paints.def('summary', 'Summary', paintSummary, { icon: 'book', actions: marks('counts') }),
    paints.def('tasks', 'Tasks', paintTasks, { icon: 'check' }),
    paints.def('history', 'History', paintHistory, { icon: 'history', actions: marks('planTimeline') }),
    paints.def('questions', 'Questions', paintQuestions, { icon: 'help', actions: [ask?.button, marks('questions', 'qOrder')] }), // "+ New question" in the header
    paints.def('document', 'Document', paintDocument, { icon: 'clipboard', actions: [docSection.fullButton, marks('docRender', 'docOutline')] }), // the one "Full length" button
    paints.def('sessions', 'Sessions on this plan', paintSessions, { icon: 'terminal', actions: marks('liveSessions') }),
  ];

  // --- the header and the glance strip -------------------------------------------------------------------------------

  // Header chips (status, importance, stage, goal, doc, updated) — one line, each cut with an ellipsis, full text in the tooltip.
  const chipsRow = el('div', { class: 'ppr-chips' });
  function paintChips() {
    const { plan } = data;
    const goal = plan.goal_id ? goalById.get(plan.goal_id) : null;
    const stage = plan.goal_id && plan.stage_id ? (goal?.stages ?? []).find((s) => s.stage_id === plan.stage_id) : null;
    const docPath = plan.doc_path ?? plan.doc?.path ?? null;
    // importance is a number 0..3 on the wire (dom.js's priorityChip reads it the same way); a word is kept as it is
    const level = Math.min(3, Math.max(0, Number(plan.importance) || 0));
    const importance = Number.isFinite(Number(plan.importance)) ? PRIORITY_LABELS[level] : String(plan.importance ?? '');
    const chip = (cls, text, full) => el('span', { class: `ppr-chip ${cls}`.trim() }, oneLine(text, full ?? text));
    replace(chipsRow, [
      chip('accent', plan.status, `status: ${plan.status}`),
      el('span', { class: 'ppr-chip', title: `importance: ${importance}` },
        el('span', { class: `ppr-dot ${level >= 2 ? 'warn' : ''}`.trim() }), oneLine(importance, `importance: ${importance}`)),
      stage ? chip('', `stage · ${stage.title}${stage.status ? ` (${stage.status})` : ''}`) : null,
      plan.goal_id ? chip('', `goal · ${goal?.title ?? plan.goal_id}`) : null,
      docPath ? (docViewLink(plan, oneLine(`doc · ${String(docPath).split('/').pop()}`, docPath), 'ppr-chip mono ppr-docchip')
        ?? chip('mono ppr-docchip', `doc · ${String(docPath).split('/').pop()}`, docPath)) : null,
      oneLine(`updated ${fmtAgo(plan.updated_at)}`, plan.updated_at ?? '', 'ppr-muted ppr-small ppr-upd'),
    ]);
  }

  // The rest of the title, one line; a click unfolds it (and folds it again). A title with no short name has no such line.
  function ledeNode() {
    const rest = titleRest(firstPlan.title);
    if (!rest) return null;
    const text = oneLine(rest, firstPlan.title);
    const btn = el('button', { class: 'ppr-lede', type: 'button', 'aria-expanded': 'false', 'aria-label': 'Unfold the full title' }, text);
    btn.addEventListener('click', () => {
      const open = btn.getAttribute('aria-expanded') !== 'true';
      btn.setAttribute('aria-expanded', String(open));
      btn.setAttribute('aria-label', open ? 'Fold the title to one line' : 'Unfold the full title');
      btn.classList.toggle('ppr-lede-open', open);
      if (open) text.removeAttribute('data-one'); else text.setAttribute('data-one', '');
    });
    return btn;
  }

  // One slice of the progress bar: its weight is the task count (a per-property CSSOM write, as panels.js does for flex-grow: no style attribute).
  function segment(x) {
    const node = el('i', { class: `ppr-bs-${x.key}` });
    node.style.flexGrow = String(x.n);
    return node;
  }
  // The glance strip: five tiles from workDerive.glance. A tile is a button that opens the section it points at.
  const glanceEl = el('div', { class: 'ppr-glance', role: 'group', 'aria-label': 'The plan at a glance' });
  function glanceNow() {
    const dTasks = data.tasks.map(toDeriveTask);
    const dQuestions = (data.questions ?? []).map((qq) => ({
      id: String(qq.question_id ?? ''), title: String(qq.title ?? ''), status: String(qq.status ?? ''), options: qq.options ?? [], chosen_option: qq.chosen_option, answered_at: qq.answered_at,
    }));
    const g = deriveGlance({ id: data.plan.plan_id }, dTasks, dQuestions, toDeriveSessions(sessionsOf()), changeRows);
    return glanceTiles(g, data.plan, dTasks);
  }
  function openSection(id) {
    page.layout.set(id, 'expanded');
    panelOf(id)?.scrollIntoView?.({ block: 'start', behavior: 'smooth' });
  }
  function paintGlance() {
    replace(glanceEl, glanceNow().map((t) => {
      const value = [oneLine(t.value, t.value, `ppr-tv ${t.mono ? 'ppr-mono' : ''}`.trim()), t.of ? oneLine(t.of, t.of, 'ppr-of') : null];
      const spoken = `${t.label}: ${t.value} ${t.of}. ${t.detail}`.replace(/\s+/g, ' ').trim();
      return el('button', {
        class: `ppr-tile ppr-tile-${t.key}${t.tone ? ` ppr-tile-${t.tone}` : ''}`, type: 'button', 'data-tile': t.key,
        'aria-label': `${spoken} — open ${t.target}`, title: spoken, onclick: () => openSection(t.target),
      },
      el('span', { class: 'ppr-tk' }, t.label, marks(TILE_MARKS[t.key])),
      el('span', { class: 'ppr-tvrow' }, value),
      t.seg && t.seg.length ? el('span', { class: 'ppr-bar3', 'aria-hidden': 'true' }, t.seg.map((x) => segment(x))) : null,
      oneLine(t.detail, t.full ? `${t.detail} — ${t.full}` : t.detail, 'ppr-td'));
    }));
  }

  // Header summaries and badges: set from the data, mounted or not.
  function decorate() {
    const { tasks } = data;
    const counts = countsOf();
    const q = data.questions ?? [];
    const open = q.filter(isOpenQuestion).length;
    page.setSummary('summary', `${counts.done}/${counts.total} tasks · updated ${fmtAgo(data.plan.updated_at)}`);
    // done / cancelled / deferred / open — cancelled and deferred are their own buckets, so a finished
    // plan with cancelled or parked tasks no longer reads as an unfinished N/total.
    page.setSummary('tasks', tasks.length ? planTaskCountsLine(data.plan, tasks) : 'no tasks');
    const withdrawn = q.filter((x) => x.status === 'withdrawn').length;
    page.setSummary('questions', q.length ? `${open} open · ${q.length - open - withdrawn} answered · ${withdrawn} withdrawn` : 'none');
    page.setBadge('questions', openQuestionsBadge(open));
    page.setSummary('sessions', sessionsSummary(sessionsOf()));
    const noteCount = (data.plan.notes ?? []).length;
    page.setSummary('history', `${noteCount} note${noteCount === 1 ? '' : 's'} · ${changeRows.length} change${changeRows.length === 1 ? '' : 's'}`);
    const supportingN = supportingDocLinks(data.plan.links).length;
    const docLine = data.plan.doc ? (data.plan.doc_path ?? data.plan.doc.path) : (data.plan.doc_path ? 'not indexed' : 'none');
    page.setSummary('document', supportingN ? `${supportingN} supporting document${supportingN === 1 ? '' : 's'}${docLine === 'none' ? '' : ` · ${docLine}`}` : docLine);
    paintChips();
    paintGlance();
    placeQuestions();
  }

  // The whole plan's forward trail opens just under the header, above the panels.
  const planTrail = causedToggle({ root: { kind: 'plan', id: firstPlan.plan_id }, subject: firstPlan.title });
  const shortTitle = shortName(firstPlan.title) || firstPlan.title;
  page = panelPage({
    ctx, key: 'work-plan', panels, v2: true, // The card system
    // Summary closed; Tasks, History, Questions open; the Document section is there when the plan has a doc; Sessions
    // open when a session works on the plan, else closed (a stored layout of this browser wins over every one of these).
    defaults: {
      summary: 'collapsed', document: data.plan.doc || data.plan.doc_path || supportingDocLinks(data.plan.links).length ? 'collapsed' : 'hidden',
      sessions: sessionsOf().length ? 'expanded' : 'collapsed',
    },
    // Summary is a full-width row; Tasks, Questions, Document left; Sessions, History right, from PAGE_WIDE_FROM_PX of
    // the window's width while the page itself keeps PAGE_STACKS_MIN_PX (the right rail can take it away); a column with every
    // section closed gives the whole width to the other one.
    columns: { detail: ['sessions', 'history'], top: ['summary'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX, span: true },
    header: {
      crumbs, title: oneLine(shortTitle, firstPlan.title),
      sub: ledeNode(),
      actions: [askAIChip, planTrail.button],
    },
  });
  page.element.classList.add('ppr-page');
  const head = page.element.querySelector('.ui-page-header');
  head?.classList.add('ppr-head');
  withMarksSwitch(head); // None / Guesses only / All, at the right of the line under the title
  const titleRow = page.element.querySelector('.page-title-row');
  const h1 = titleRow?.querySelector('h1');
  if (titleRow && h1) titleRow.insertBefore(chipsRow, h1.nextSibling);
  // The short name is cut out of the title by the page; the chips after it are the plan row's own fields. Both marks hang from the
  // name (a holder that takes no room): the chips keep their width, and no chip changes its place in the row.
  if (titleRow && h1) titleRow.insertBefore(hang(marks('shortTitle', 'planFields')), chipsRow);
  const panelBar = page.element.querySelector('.ui-panel-page-bar');
  if (panelBar) { page.element.insertBefore(planTrail.slot, panelBar); page.element.insertBefore(glanceEl, panelBar); }
  else page.element.append(planTrail.slot, glanceEl);
  decorate();

  // The shared store: no request of its own — the bottom bar already polls it.
  // A change repaints the Sessions panel (when it is open), its summary and the glance strip.
  let sessionsSig = null; // the Tasks section shows who is on a task now: repaint it only when that set changes (never mid-edit)
  const sessionsSignature = () => sessionsOf().map((r) => `${r.sessionId}:${r.status}:${r.needsInput ? 1 : 0}`).sort().join('|');
  const unsubscribe = subscribeSessions(() => {
    paints.repaint('sessions');
    page.setSummary('sessions', sessionsSummary(sessionsOf()));
    const sig = sessionsSignature();
    if (sessionsSig !== null && sig !== sessionsSig) { paints.repaint('tasks'); paintGlance(); }
    sessionsSig = sig;
  });
  // A task of this plan that changed elsewhere (the store) replaces its row in data.tasks; the sections are drawn again (their own
  // state kept), no request. A pin change repaints the Tasks section only.
  const unsubscribeTasks = storeSubscribe((ids) => {
    if (muted || !data) return;
    const want = new Set(ids);
    let hit = false;
    data.tasks = (data.tasks ?? []).map((t) => {
      if (!want.has(t.task_id)) return t;
      const row = storeGet(t.task_id);
      if (!row) return t;
      hit = true;
      return fromStoreRow(row);
    });
    if (hit) { paints.repaintAll(); decorate(); }
  });
  const unsubscribePins = pinStore.subscribe((snap) => {
    const sig = pinSignature(snap);
    if (sig === pinSig) return;
    pinSig = sig;
    paints.repaint('tasks');
  });

  return mountPage(container, page, () => { planTrail.destroy(); docSection.destroy(); unsubscribe(); unsubscribeTasks(); unsubscribePins(); });
}
