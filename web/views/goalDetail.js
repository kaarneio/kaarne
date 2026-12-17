// SPDX-License-Identifier: AGPL-3.0-or-later
// The release page
// (#/work/goals/:id): the goal row IS a release (tag, lifecycle, gates, reviews, release note), the
// plans under it are its features. The release is the roll-up of its stages: the stage ladder is the spine of
// the page, each rung is a gate, the release gate is what is left once every stage passed.
//
// A FULL member plan is plan.goal_id === this goal, a PARTIAL
// contributor only touches it through tasks staged here (task.goal_id), loose todos bound to the goal
// are never plans — this page never blurs them (the ethos: don't lie about what is real vs.
// inferred). They now live on the "Release level" rung (plans with no stage of their own) and under
// it; a plan that belongs to a stage is listed on that stage (the Stages page).
//
// Data: GET /api/work/goals (the release rows: gates, stagePassed, reviews, stages with their own
// gates / review / plans / landed), /api/work/plans, /api/work/tasks, GET /api/changes (the primary
// tip's last landed change). Writes: PATCH /api/work/goals/:id (freeze,
// unfreeze, release_note), PATCH /api/work/gates/:id (tick a manual gate), POST /api/work/reviews
// (approve a stage / the release), PATCH /api/work/plans/:id (descope a plan: goal_id null + reason).
// A write the server refuses (Maintainer-only) shows its own message; nothing is invented client-side.

import { api, friendlyMessage } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { el, replace, breadcrumb, notice, badge, fmtDateTime, fmtAgo } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { renderMarkdown } from '../render/markdown.js';
import { field, form, editableCard } from '../ui/form.js';
import { panelPage, pageHeader, headedPanel } from '../ui/page.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { paintSet, mountPage } from './workPagePanels.js';
import { planIsSplit } from './workShared.js';
import { askAIBadge } from '../ui/chips.js';
import { askAI } from './quickChat.js';
import { buildReleaseNotePrompt } from './releaseNotePrompt.js';
import { takeNoteDraft } from './releaseSuggestions.js';
import {
  isLane, orderedStages, stageKind, stageNum, stageState, isoMonthDay, gatePasses, gateCheck, checkRow, gateStrip,
  stageGateCounts, stageChecks, canWriteGoal, stageMembers, planMember, planRow, foldSection, taskRow, taskFilterCounts,
  taskFilterRows, filterBar, droppedRow, landedRow, countsCell, verChip, shaChip, lifecycleBadge, tile, cleanGoals, askNote, LIFE_AT, shortSha,
  releaseLifecycleControl,
} from './releaseParts.js';
import { confirm as confirmDialog } from '../ui/dialog.js';

// --- the descope form (kept from the old page: never a silent one-click unbind) -----------------------
// A real, visible change that needs a non-empty reason before the confirm button even enables; it
// attaches to the goal_id edit_history row the `reason` column exists for,
// read back by the "Dropped from this release" list below. `onDropped` gets the PATCH's
// echoed plan row.
function descopeForm(plan, cancel, onDropped) {
  const reasonInput = el('textarea', { rows: 3, placeholder: 'Why is this plan leaving the release?', 'aria-label': 'Reason for descoping' });
  const msg = el('div', {});
  const confirmBtn = el('button', { class: 'btn btn-danger', type: 'submit', disabled: true }, 'Descope');
  reasonInput.addEventListener('input', () => { confirmBtn.disabled = reasonInput.value.trim().length === 0; });
  const formNode = form(
    [
      el('p', {}, `This removes "${plan.title}" from this release — a real, visible change, recorded below.`),
      field('Reason', reasonInput),
      msg,
      el('div', { class: 'form-row' }, confirmBtn, el('button', { class: 'btn', type: 'button', onclick: cancel }, 'Cancel')),
    ],
    {
      onSubmit: async () => {
        confirmBtn.disabled = true;
        try {
          const updated = await api.patch(`/api/work/plans/${encodeURIComponent(plan.plan_id)}`,
            { goal_id: null, goal_reason: reasonInput.value.trim() });
          onDropped(updated);
        } catch (e) {
          confirmBtn.disabled = false;
          replace(msg, errorNotice(e));
        }
      },
    });
  formNode.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') cancel(); });
  return formNode;
}

// --- the page --------------------------------------------------------------------------------------

// The lifecycle stepper: planned → open → frozen → released (labels over the stored words).
function lifecycleSteps(goal) {
  const at = LIFE_AT[goal.lifecycle] ?? 1;
  const defs = [
    ['Planned', goal.lifecycle === 'planned' ? `goal row born${goal.ordinal != null ? ` · ordinal ${goal.ordinal}` : ''}` : `born ${(goal.created_at ?? '').slice(0, 10)}`],
    ['Open', '= current · plans land, the tip moves'],
    ['Frozen', goal.frozen_at ? `no new members; only gate fixes land · since ${(goal.frozen_at).slice(0, 10)}` : 'no new members; only gate fixes land'],
    ['Released', `= reached · tag ${goal.tag ?? '—'} · critical decision written`],
  ];
  return el('div', { class: 'steps', role: 'list', 'aria-label': 'Release lifecycle' }, defs.map((d, i) => {
    // A release reached without ever being frozen skips the frozen step (dashed).
    const skipped = i === 2 && goal.lifecycle === 'released' && !goal.frozen_at;
    const cls = i < at ? 'done' : i === at ? 'now' : 'todo';
    return el('div', { class: `step ${cls}${skipped ? ' skip' : ''}`, role: 'listitem', 'aria-current': i === at ? 'step' : null },
      el('b', {}, d[0]), el('span', { class: 'w' }, d[1]));
  }));
}

// The attestation chip of the tip: read off the release's "Tip attested — full" gate (it names the
// attestation id and the case count); nothing there reads honestly as unknown.
function tipAttestation(goal) {
  const gate = (goal.gates ?? []).find((g) => g.kind === 'tip_attested_full');
  if (!gate) return el('span', { class: 'chip att unknown', title: 'this release has no tip-attestation gate' }, 'attestation unknown');
  if (gate.state === 'green') {
    const id = /ga_\w+/.exec(gate.detail ?? '')?.[0];
    const cases = /([\d,]+) cases/.exec(gate.detail ?? '')?.[1];
    return el('span', { class: 'chip att', title: gate.detail ?? '' }, ['✓', id, 'full', cases ? `${cases} cases` : null].filter(Boolean).join(' · '));
  }
  if (gate.state === 'red') return el('span', { class: 'chip att bad', title: gate.detail ?? '' }, '✕ tip not attested');
  return el('span', { class: 'chip att unknown', title: gate.detail ?? '' }, 'attestation unknown');
}

function tipCard(goal, lastLanded) {
  const moved = lastLanded?.landedAt ? `moved ${fmtAgo(lastLanded.landedAt)} · ff-only` : null;
  return el('div', { class: 'car tip' },
    el('div', { class: 'car-label' }, 'Release candidate · the primary tip'),
    el('div', { class: 'car-row' },
      goal.tipSha ? null : el('b', { class: 'mono muted' }, 'tip unknown'),
      shaChip(goal.tipSha),
      moved ? el('span', { class: 'muted small' }, moved) : null,
      tipAttestation(goal)),
    el('div', { class: 'car-sub', title: lastLanded?.task?.title ?? goal.tipNote ?? '' },
      lastLanded?.task?.title ?? goal.tipNote ?? (goal.tipSha ? '' : 'the primary tip could not be resolved')));
}

// Why Release stays refused: the unpassed stages, the gates that are not green, the missing approval.
function releaseBlockedReason(goal) {
  if (goal.lifecycle === 'released') return 'already released';
  if (goal.lifecycle === 'planned') return 'a planned release opens first';
  const unpassed = orderedStages(goal).filter((s) => s.status !== 'passed')
    .map((s) => (isLane(s) ? `lane ${s.title}` : `stage ${s.ordinal} ${s.title}`));
  const red = (goal.gates ?? []).filter((g) => !gatePasses(g)).map((g) => g.title);
  const approved = (goal.reviews ?? []).some((r) => r.subjectKind === 'goal' && r.verdict === 'approve');
  const parts = [];
  if (unpassed.length) parts.push(`stages not passed — ${unpassed.join(', ')}`);
  if (red.length) parts.push(`gates not green — ${red.join('; ')}`);
  if (!approved) parts.push('release not approved');
  return parts.length ? `Not yet: ${parts.join(' · ')}` : '';
}

// "open" when any lane is open, "passed" when all are, else "planned".
const laneWord = (lanes) => (lanes.some((s) => s.status === 'open') ? 'open' : lanes.every((s) => s.status === 'passed') ? 'passed' : 'planned');

const subjectLabel = (goal, r) => {
  if (r.subjectKind === 'goal') return 'the release';
  if (r.subjectKind === 'stage') {
    const s = (goal.stages ?? []).find((x) => x.stage_id === r.subjectId);
    return s ? `${stageKind(s)} — ${s.title}` : `stage ${r.subjectId}`;
  }
  return `task ${r.subjectId}`;
};

export async function render(container, ctx) {
  const goalId = ctx.params[0];

  replace(ctx.crumbSlot, breadcrumb([
    { label: 'Work', onClick: () => ctx.navigate('#/work') },
    { label: 'Plans', onClick: () => ctx.navigate('#/work/plans') },
    { label: goalId },
  ]));

  let goals, plans, tasks;
  try {
    [goals, plans, tasks] = await Promise.all([
      api.get('/api/work/goals').then(cleanGoals), api.get('/api/work/plans'), api.get('/api/work/tasks'),
    ]);
  } catch (e) {
    replace(container, pageHeader(ctx, { title: 'Release' }), errorNotice(e));
    return undefined;
  }
  let goal = goals.find((g) => g.goal_id === goalId);
  if (!goal) {
    replace(container, pageHeader(ctx, { title: 'Release' }), notice('critical', `No goal ${goalId}.`));
    return undefined;
  }

  // The primary tip's last landed change (the tip card's "moved … ago" and subject). A read that
  // fails reads as "no such change", never a broken page.
  let lastLanded = null;
  try {
    const res = await api.get(`/api/changes?goal=${encodeURIComponent(goalId)}&status=landed&limit=1`);
    lastLanded = res?.changes?.[0] ?? null;
  } catch { /* the tip card shows only what the goal row carries */ }

  // The reached-decision memory (goals carry no work_links in v1: found by its exact title).
  let decision = null;
  if (goal.status === 'reached') {
    try {
      const decisions = await api.get('/api/memories?kind=decision');
      decision = decisions.find((m) => m.title === `Goal reached: ${goal.title}`) ?? null;
    } catch { /* reads as not found */ }
  }

  let current = null;     // { page, msg }
  let canWrite = canWriteGoal(ctx, goal);
  // 'Use draft' on the Release builder's rail leaves a release-note draft here: the editor opens on it, UNSAVED (its Save is the only PATCH).
  let noteDraft = takeNoteDraft(goalId);
  // RELEASE-NESTED: what the reader opened survives a redraw - the plan rows and the foldable sections (Sets of
  // keys), and the loose-task filter (open / done / all).
  const openRows = new Set();
  const openSections = new Set(['loose']);
  let taskFilter = 'open';
  let repaintLadder = () => {};

  // A write: run it, refetch the release rows, redraw. A refusal shows above the hero.
  async function act(fn, okMessage = 'Saved.') {
    try {
      await fn();
      notify(okMessage, { variant: 'success', id: 'release-save' }); // UX-NOTICES
      goals = cleanGoals(await api.get('/api/work/goals'));
      goal = goals.find((g) => g.goal_id === goalId) ?? goal;
      canWrite = canWriteGoal(ctx, goal);
      draw();
    } catch (e) {
      if (current) replace(current.msg, errorNotice(e));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    }
  }

  const tickGate = (gate) => act(() => api.patch(`/api/work/gates/${encodeURIComponent(gate.gateId)}`, { ticked: gate.state !== 'ticked' }), gate.state !== 'ticked' ? 'Gate ticked.' : 'Gate unticked.');
  const approve = (kind, id) => act(() => api.post('/api/work/reviews', { subjectKind: kind, subjectId: id, verdict: 'approve' }), 'Approved.');

  // ---- membership at the release level (unchanged rules) -------------------------------------
  const tasksByPlan = new Map();
  for (const t of tasks) {
    if (!t.plan_id) continue;
    if (!tasksByPlan.has(t.plan_id)) tasksByPlan.set(t.plan_id, []);
    tasksByPlan.get(t.plan_id).push(t);
  }
  function membership() {
    const planById = new Map(plans.map((p) => [p.plan_id, p]));
    const resolved = (t) => t.goal_id ?? (t.plan_id ? (planById.get(t.plan_id)?.goal_id ?? null) : null);
    const full = plans.filter((p) => p.goal_id === goalId && !planIsSplit(p, tasksByPlan.get(p.plan_id) ?? []));
    const fullIds = new Set(full.map((p) => p.plan_id));
    const partialIds = new Set(tasks.filter((t) => t.plan_id && resolved(t) === goalId && !fullIds.has(t.plan_id)).map((t) => t.plan_id));
    const dropped = [];
    for (const p of plans) {
      if (p.goal_id === goalId) continue;
      let lastDrop = null;
      for (const entry of p.edit_history ?? []) if (entry.field === 'goal_id' && entry.old_value === goalId) lastDrop = entry;
      if (lastDrop) dropped.push({ plan: p, entry: lastDrop });
    }
    return {
      unstaged: full.filter((p) => !p.stage_id),
      partial: plans.filter((p) => partialIds.has(p.plan_id)),
      dropped,
      loose: tasks.filter((t) => !t.plan_id && resolved(t) === goalId),
    };
  }

  function onDropped(updated) {
    const idx = plans.findIndex((p) => p.plan_id === updated.plan_id);
    if (idx !== -1) plans[idx] = updated;
    draw();
  }

  // ---- the stage ladder ---------------------------------------------------------------------------------
  // A rung is a card on the rail (the surface); inside it the gate is an inset of check rows and the plans are
  // compact rows - an open stage shows both, a passed or locked one only its head.
  const planById = () => new Map(plans.map((p) => [p.plan_id, p]));
  function rung(stage) {
    const st = stageState(stage);
    const { green, total } = stageGateCounts(stage);
    const members = stageMembers(stage, plans);
    const donePlans = stage.plans?.done ?? 0;
    const totalPlans = stage.plans?.total ?? members.rows.length;
    const stagesHref = `#/work/goals/${encodeURIComponent(goalId)}/stages`;
    const dot = st === 'passed' ? 'done' : st === 'open' ? 'needs' : 'lock';
    const open = st === 'open';
    const byId = planById();
    const where = `${stageKind(stage)} · ${stage.title}`;
    const gateSec = open
      ? el('div', { class: 'rung-sec', 'data-sec': 'gate' },
          el('h4', {}, 'Gate', el('span', { class: 'n' }, `${total - green} of ${total} rows not green`)),
          el('div', { class: 'checks' }, stageChecks(stage, { can: canWrite, onToggle: tickGate }).map(checkRow)))
      : null;
    const planSec = open
      ? el('div', { class: 'rung-sec', 'data-sec': 'plans' },
          el('h4', {}, `Plans in this ${isLane(stage) ? 'lane' : 'stage'}`, el('span', { class: 'n' }, `${donePlans} / ${totalPlans} done`)),
          members.rows.length
            ? el('div', { class: 'plist' }, members.rows.map((m) => planRow({
                m, plan: m.planId ? byId.get(m.planId) ?? null : null, tasks: tasksByPlan.get(m.planId) ?? [], memo: openRows, key: `stage:${m.planId ?? m.title}`, where,
              })))
            : el('p', { class: 'muted small' }, 'No plans in this stage.'),
          members.omitted > 0 ? el('p', { class: 'plist-foot' }, `+ ${members.omitted} finished plan${members.omitted === 1 ? '' : 's'} not listed`) : null)
      : null;
    return [
      el('div', { class: 't' }, st === 'passed' ? isoMonthDay(stage.passedAt) : open ? 'now' : '—'),
      el('div', { class: 'rail2' }, el('i', { class: dot })),
      el('div', { class: `b ${st}`, 'data-stage': stage.stage_id },
        el('div', { class: 'rung-head' },
          el('span', { class: 'k' }, stageKind(stage)),
          el('a', { class: 'rung-link', href: stagesHref, title: 'Open the stages page' }, stage.title),
          st === 'passed'
            ? badge('good', `passed${stage.review?.by ? ` · ${stage.review.by}` : ''}`)
            : open ? badge('warning', 'gate open') : badge('neutral', 'locked'),
          gateStrip(stage),
          el('span', { class: 'muted small' }, `${donePlans}/${totalPlans} plans · ${stage.landed ?? 0} changes`)),
        gateSec, planSec),
    ];
  }

  function releaseLevelRung(m) {
    const loose = goal.loose_task_counts ?? { total: 0, done: 0 };
    const byId = planById();
    const released = goal.lifecycle === 'released';
    // A plan bound to the release but to no stage: a compact row, Descope... inside its card, which draws the form in
    // the card (never a silent one-click unbind: the confirm stays disabled until a reason is typed).
    const memberRow = (p) => planRow({
      m: planMember(p), plan: byId.get(p.plan_id) ?? p, tasks: tasksByPlan.get(p.plan_id) ?? [], memo: openRows, key: `bound:${p.plan_id}`, where: 'no stage',
      descope: canWrite && !released
        ? {
            can: true, why: 'Remove this plan from the release (asks for a reason first)',
            run: ({ slot, acts }) => {
              const cancel = () => { replace(slot); acts.style.display = ''; };
              acts.style.display = 'none';
              replace(slot, descopeForm(p, cancel, onDropped));
            },
          }
        : null,
    });
    const memberDone = m.unstaged.filter((p) => planMember(p).finished).length;
    const sections = [];
    if (m.loose.length) {
      const counts = taskFilterCounts(m.loose);
      const shown = taskFilterRows(m.loose, taskFilter);
      const { section } = foldSection({
        key: 'loose', title: 'Loose tasks', small: `${m.loose.length} · parentless todos bound to this release, never counted as plans`,
        right: countsCell({ text: `${counts.done}/${counts.all} done`, pct: Math.round((100 * counts.done) / Math.max(1, counts.all)), done: counts.done === counts.all }),
        memo: openSections,
        children: [
          filterBar(counts, taskFilter, (name) => { taskFilter = name; repaintLadder(); }),
          shown.length ? shown.map(taskRow) : el('p', { class: 'rel-hint' }, `Nothing ${taskFilter === 'all' ? 'here' : taskFilter} — pick another filter.`),
        ],
      });
      sections.push(section);
    }
    if (m.partial.length) {
      let staged = 0;
      let stagedDone = 0;
      const rows = m.partial.map((p) => {
        const subset = (tasksByPlan.get(p.plan_id) ?? []).filter((t) => (t.goal_id ?? p.goal_id) === goalId && t.status !== 'cancelled' && t.status !== 'deferred');
        const done = subset.filter((t) => t.status === 'done').length;
        staged += subset.length;
        stagedDone += done;
        return planRow({
          m: { planId: p.plan_id, title: p.title, done, total: subset.length, counts: null, finished: false },
          plan: byId.get(p.plan_id) ?? p, tasks: subset, memo: openRows, key: `partial:${p.plan_id}`, status: badge('info', 'partial'), where: 'partial',
          note: subset.length ? `${subset.length} of its tasks staged into this release` : 'subset emptied — not counted here',
        });
      });
      sections.push(foldSection({
        key: 'partial', title: 'Partial contributors', small: `${m.partial.length} · only some of their tasks count toward this release`,
        right: `${stagedDone}/${staged} staged tasks done`, memo: openSections, children: el('div', { class: 'plist' }, rows),
      }).section);
    }
    if (m.dropped.length) {
      const targets = [...new Set(m.dropped.map(({ plan: p }) => goals.find((g) => g.goal_id === p.goal_id)).filter(Boolean).map((g) => g.tag ?? g.title))];
      sections.push(foldSection({
        key: 'dropped', title: 'Dropped from this release', small: String(m.dropped.length),
        right: targets.length ? `→ ${targets.join(', ')}` : null, memo: openSections, children: m.dropped.map(droppedRow),
      }).section);
    }
    return [
      el('div', { class: 't' }, ''),
      el('div', { class: 'rail2' }, el('i', { class: 'warn' })),
      el('div', { class: 'b relevel', 'data-rung': 'release-level' },
        el('div', { class: 'rung-head' },
          el('span', { class: 'k' }, 'release level'),
          el('b', {}, 'Release level'),
          el('span', { class: 'muted small' },
            `${m.unstaged.length} plan${m.unstaged.length === 1 ? '' : 's'} in no stage · loose todos ${loose.done}/${loose.total} done`)),
        el('div', { class: 'rung-sec' },
          el('h4', {}, 'Plans bound to the release, in no stage', el('span', { class: 'n' }, `${memberDone} / ${m.unstaged.length} done`)),
          m.unstaged.length
            ? el('div', { class: 'plist' }, m.unstaged.map(memberRow))
            : el('p', { class: 'rel-hint' }, 'Every member plan sits in a stage.')),
        sections),
    ];
  }

  // ---- the release gate (the roll-up) ------------------------------------------------------------------
  function releaseGate() {
    const rows = [];
    const rolled = goal.stagePassed ?? [];
    const stageById = new Map((goal.stages ?? []).map((s) => [s.stage_id, s]));
    const greens = rolled.filter((r) => r.state === 'green');
    if (greens.length) {
      const names = greens.map((r) => {
        const s = stageById.get(r.stageId);
        return s && !isLane(s) ? String(s.ordinal) : (s ? s.title : r.title);
      });
      rows.push(checkRow({
        state: 'ok', title: `${greens.length > 1 ? 'Stages' : 'Stage'} ${names.join(', ')} passed`,
        right: `${greens.length} / ${rolled.length}`,
      }));
    }
    for (const r of rolled.filter((x) => x.state !== 'green')) {
      const s = stageById.get(r.stageId);
      const { right, sub } = splitStagePassed(r, s);
      rows.push(checkRow({
        state: 'bad', title: `${s ? `${isLane(s) ? 'Lane' : `Stage ${s.ordinal}`} — ${s.title}` : r.title} passed`, right, sub,
      }));
    }
    for (const g of goal.gates ?? []) rows.push(checkRow(gateCheck(g, { can: canWrite, onToggle: tickGate })));
    const approval = (goal.reviews ?? []).find((r) => r.subjectKind === 'goal' && r.verdict === 'approve');
    rows.push(checkRow({
      state: 'rev', kind: 'rev', glyphKey: 'rev', title: 'Release approved',
      right: approval ? `${approval.reviewer} approved${approval.createdAt ? ` · ${isoMonthDay(approval.createdAt)}` : ''}` : 'not yet',
    }));
    return el('div', { class: 'surf' },
      el('div', { class: 'checks' }, rows),
      el('p', { class: 'rel-hint' },
        el('b', {}, 'One table, two scopes:'),
        ' a stage gate is a gate row with a stage; the release gate is the rows with none plus one computed row per stage ("stage passed"). The roll-up costs no second mechanism.'));
  }

  function splitStagePassed(r, s) {
    // "open — not passed yet": the stage's own gate says why — the count of gate rows still red.
    const reds = s ? (s.gates ?? []).filter((g) => !gatePasses(g)).length + (s.review?.approved ? 0 : 1) : 0;
    const plansLine = s ? `${s.plans?.done ?? 0}/${s.plans?.total ?? 0} plans` : '';
    return {
      right: s ? `gate red · ${plansLine}` : (r.detail ?? ''),
      sub: s ? `${reds} gate row${reds === 1 ? '' : 's'} not green${s.status === 'passed' ? ' (red after pass)' : ''}` : '',
    };
  }

  // ---- reviews -----------------------------------------------------------------------------------------
  // An approvals list first - one row per approval still owed (each open stage not yet approved, then the
  // release), the Approve button ON the row it approves - then the reviews so far, the threads.
  function reviews() {
    const approvalRow = ({ mark, title, why, btn }) => el('div', { class: 'rv todo' },
      el('span', { class: 'rel-avatar', 'aria-hidden': 'true' }, mark),
      el('span', { class: 'tt' }, el('b', {}, title), why ? el('q', {}, why) : null),
      el('span', { class: 'r' }, btn));
    const owed = [];
    for (const s of orderedStages(goal).filter((x) => x.status === 'open' && !x.review?.approved)) {
      const { green, total } = stageGateCounts(s);
      const label = isLane(s) ? `Approve lane ${s.title}` : `Approve stage ${s.ordinal}`;
      owed.push(approvalRow({
        mark: stageNum(s), title: `${stageKind(s)} — ${s.title}`, why: `gate ${green}/${total} green`,
        btn: el('button', {
          class: 'btn btn-small', type: 'button', 'aria-label': label, disabled: !canWrite,
          title: canWrite ? `Approve ${stageKind(s)} ${s.title} (Maintainer) — a human approval on the stage, after the agents' attestations` : 'Needs a Maintainer',
          onclick: () => approve('stage', s.stage_id),
        }, isLane(s) ? 'Approve lane' : label),
      }));
    }
    const releaseApproved = (goal.reviews ?? []).some((r) => r.subjectKind === 'goal' && r.verdict === 'approve');
    if (!releaseApproved && goal.lifecycle !== 'released') {
      const blocked = releaseBlockedReasonForApproval();
      owed.push(approvalRow({
        mark: 'R', title: 'The release', why: blocked || null,
        btn: el('button', {
          class: 'btn btn-small', type: 'button', 'aria-label': 'Approve release',
          disabled: !canWrite || Boolean(blocked),
          title: !canWrite ? 'Needs a Maintainer' : blocked || 'Approve the release (Maintainer)',
          onclick: () => approve('goal', goal.goal_id),
        }, 'Approve release'),
      }));
    }
    const threads = (goal.reviews ?? []).map((r) => el('div', { class: 'rv' },
      el('span', { class: 'rel-avatar', 'aria-hidden': 'true' }, (r.reviewer ?? '?').slice(0, 1).toUpperCase()),
      el('span', { class: 'tt' },
        el('b', {}, r.reviewer), r.verdict === 'approve' ? ' approved ' : ' requested changes on ',
        el('b', {}, subjectLabel(goal, r)), r.note ? el('q', {}, linkifyText(r.note, { fileLink: viewerFileLink })) : null),
      el('span', { class: 'r', title: r.createdAt ?? '' }, r.createdAt ? fmtAgo(r.createdAt) : '')));
    return [
      el('div', { class: 'surf', 'data-sec': 'approvals' },
        el('h4', {}, 'Approvals', el('span', { class: 'n' }, owed.length ? `${owed.length} owed` : 'none owed')),
        owed.length ? owed : el('p', { class: 'rel-hint' }, 'No approval is waiting.')),
      el('div', { class: 'surf', 'data-sec': 'threads' },
        el('h4', {}, 'Reviews so far', el('span', { class: 'n' }, 'per stage and for the release')),
        threads.length ? threads : el('p', { class: 'muted' }, 'No reviews yet.')),
    ];
  }
  function releaseBlockedReasonForApproval() {
    if (goal.lifecycle === 'released') return 'already released';
    if ((goal.reviews ?? []).some((r) => r.subjectKind === 'goal' && r.verdict === 'approve')) return 'already approved';
    const unpassed = orderedStages(goal).filter((s) => s.status !== 'passed').map((s) => (isLane(s) ? `lane ${s.title}` : `stage ${s.ordinal}`));
    return unpassed.length ? `Stage gates red — not passed: ${unpassed.join(', ')}` : '';
  }

  // ---- the release note ----------------------------------------------------------------------------------
  function releaseNote() {
    // The Ask AI prompt is built client-side from what the page holds + the landed changes (read on click).
    // `currentDraft` is the user's text AS IT IS NOW: the textarea in edit mode, the saved note in view mode.
    let currentDraft = () => goal.release_note ?? '';
    async function openAsk(errorSlot) {
      let changes = null;
      let totalChanges;
      try {
        const res = await api.get(`/api/changes?goal=${encodeURIComponent(goalId)}&status=landed&limit=200`); // the route's max page
        changes = res?.changes ?? [];
        totalChanges = res?.total;
      } catch { /* the prompt says the list is missing; it never invents one */ }
      const memberPlans = [
        ...plans.filter((p) => p.goal_id === goalId).map((p) => ({ ...p, partial: false })),
        ...membership().partial.map((p) => ({ ...p, partial: true })),
      ];
      const prompt = buildReleaseNotePrompt({
        goal, stages: orderedStages(goal), plans: memberPlans, changes, draft: currentDraft(),
        totalChanges,
      });
      return askAI({ workspace: goal.workspace_id, kind: 'work', id: goalId, title: goal.title }, errorSlot, { prompt });
    }
    function askButton() {
      const chip = askAIBadge(openAsk, {
        title: 'Open a chat pre-filled with this release and its landed changes, asking for a PR-ready release note (nothing is saved)',
        disabledReason: canWrite ? null : 'Needs a Maintainer',
      });
      chip.querySelector('button')?.setAttribute('aria-label', 'Ask AI to draft the release note');
      return chip;
    }
    function view(edit) {
      currentDraft = () => goal.release_note ?? '';
      const released = goal.lifecycle === 'released';
      return [
        el('div', { class: 'note-head' },
          el('span', { class: 'grow' }, released ? 'the note as released' : 'drafted per stage from the landed changes'),
          goal.release_note ? badge(released ? 'good' : 'neutral', released ? 'released' : 'draft') : badge('neutral', 'no note yet')),
        goal.release_note
          ? el('div', { class: 'relnote relnote-body inset' }, renderMarkdown(goal.release_note))
          : el('p', { class: 'muted' }, 'No release note yet.'),
        el('div', { class: 'rel-btns' },
          canWrite ? el('button', { class: 'btn btn-small', type: 'button', onclick: edit, 'aria-label': 'Edit the release note' }, 'Edit') : null,
          askButton()),
      ];
    }
    function edit(cancel) {
      const text = el('textarea', { rows: 12, 'aria-label': 'Release note (markdown)' });
      text.value = noteDraft ?? goal.release_note ?? '';
      currentDraft = () => text.value;
      const msg = el('div', {});
      const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save');
      return form([text, msg, el('div', { class: 'form-row' }, save, el('button', { class: 'btn', type: 'button', onclick: () => { noteDraft = null; cancel(); } }, 'Cancel'), askButton())], {
        onSubmit: async () => {
          save.disabled = true;
          try {
            noteDraft = null;
            await act(() => api.patch(`/api/work/goals/${encodeURIComponent(goalId)}`, { release_note: text.value }), 'Release note saved.');
          } catch (e) { save.disabled = false; replace(msg, errorNotice(e)); }
        },
      });
    }
    const host = editableCard({ renderView: view, renderEdit: edit, startInEdit: noteDraft != null && canWrite });
    host.classList.add('surf'); // the page's card (the note body inside it is the inset)
    return host;
  }

  // ---- the tag ---------------------------------------------------------------------------------------------
  // An inline input + Save next to the tag chip: PATCH /api/work/goals/:id {tag}; an empty box clears
  // the tag. Same gate as the other release controls (a Maintainer), and read-only once released.
  function tagControl() {
    const released = goal.lifecycle === 'released';
    const disabled = !canWrite || released;
    const why = released ? 'a released tag is frozen with the release' : canWrite ? 'Set the release tag (Maintainer); empty clears it' : 'Needs a Maintainer';
    const input = el('input', { type: 'text', class: 'tag-input', placeholder: 'vX.Y.Z', 'aria-label': 'Release tag', title: why, disabled, autocomplete: 'off', spellcheck: 'false' });
    input.value = goal.tag ?? '';
    const save = el('button', { class: 'btn btn-small', type: 'submit', title: why, disabled, 'aria-label': 'Save the tag' }, 'Save');
    const msg = el('span', { class: 'tag-msg', role: 'status' });
    const node = form([input, save, msg], {
      onSubmit: async () => {
        if (disabled) return;
        save.disabled = true;
        try {
          // act() refetches and redraws (the chip and this box with it); a refusal lands in the page's message line.
          await act(() => api.patch(`/api/work/goals/${encodeURIComponent(goalId)}`, { tag: input.value.trim() }), 'Release tag saved.');
        } finally {
          save.disabled = false;
        }
      },
    });
    node.classList.add('tag-edit');
    return node;
  }

  // ---- landed changes ---------------------------------------------------------------------------------------
  // One bar per stage, each as long as its share of the busiest stage; the count at the right.
  function landed() {
    const stages = orderedStages(goal);
    const max = Math.max(0, ...stages.map((s) => s.landed ?? 0));
    const sum = stages.reduce((n, s) => n + (s.landed ?? 0), 0);
    return el('div', { class: 'surf' },
      el('h4', {}, 'Landed changes by stage', el('span', { class: 'n' }, `${goal.changeCounts?.landed ?? sum} attested ff-only merges`)),
      stages.map((s) => landedRow(s, max)),
      el('p', { class: 'rel-hint' }, el('a', { href: `#/work/changes?goal=${encodeURIComponent(goalId)}` }, 'All changes of this release →'),
        ' · grouped by the stage their plan sat in when they landed'));
  }

  // ---- assembly -------------------------------------------------------------------------------------------------
  function draw() {
    if (current) current.page.destroy();
    const m = membership();
    const stages = orderedStages(goal);
    const ordered = stages.filter((s) => !isLane(s));
    const passedOrdered = ordered.filter((s) => s.status === 'passed').length;
    const unpassed = stages.filter((s) => s.status !== 'passed');
    const openOnes = stages.filter((s) => s.status === 'open');
    const redStages = openOnes.length;
    const relGreen = (goal.gates ?? []).filter(gatePasses).length;
    const note = (goal.release_note ? 'note drafted' : 'no note');
    const blockedRel = releaseBlockedReason(goal);
    const msg = el('div', { class: 'rel-msg', role: 'status' });

    const subBits = [];
    if (stages.length) {
      const openNames = openOnes.map((s) => (isLane(s) ? 'the lane' : `stage ${s.ordinal}`));
      subBits.push(`${passedOrdered} of ${ordered.length} stages passed${openNames.length ? ` · ${openNames.join(' and ')} open` : ''}`);
    }

    const subNodes = [goal.summary ? linkifyText(goal.summary, { fileLink: viewerFileLink }) : null, goal.summary && subBits.length ? ' · ' : null, subBits.join(' · ')].flat().filter((x) => x);
    const ps = paintSet();
    repaintLadder = () => ps.repaint('ladder');
    const panels = [
      ps.def('ladder', 'Stage ladder', (body) => replace(body,
        el('div', { class: 'ladder' }, [stages.map(rung), releaseLevelRung(m)])), { icon: 'flag' }),
      ps.def('landed', 'Landed changes', (body) => replace(body, landed()), { icon: 'check' }),
      ps.def('gate', 'Release gate', (body) => replace(body, releaseGate()), { icon: 'clipboard' }),
      ps.def('reviews', 'Reviews', (body) => replace(body, reviews()), { icon: 'person' }),
      ps.def('note', 'Release note', (body) => replace(body, releaseNote()), { icon: 'book' }),
    ];
    const page = panelPage({
      ctx, key: 'release', v2: true,
      header: {
        title: [goal.title, verChip(goal.tag, goal.lifecycle), lifecycleBadge(goal.lifecycle), tagControl()],
        sub: subNodes.length ? subNodes : null,
      },
      panels,
      defaults: { landed: 'collapsed', note: 'collapsed' },
      columns: { detail: ['gate', 'reviews', 'note'] },
    });
    page.element.classList.add('rel-page');
    if (noteDraft != null && canWrite) page.layout.set('note', 'expanded'); // the draft is waiting in the note editor
    page.setSummary('ladder', stages.map((s) => (s.status === 'passed' ? 'passed' : s.status)).join(' → '));
    if (redStages) page.setBadge('ladder', { tone: 'critical', count: redStages });
    page.setSummary('landed', `${goal.changeCounts?.landed ?? 0} · grouped by the stage their plan sat in when they landed`);
    page.setSummary('gate', 'what is left after every stage passed — the roll-up');
    const redRelease = (goal.gates ?? []).filter((g) => !gatePasses(g)).length + (goal.stagePassed ?? []).filter((r) => r.state !== 'green').length;
    if (redRelease) page.setBadge('gate', { tone: 'critical', count: redRelease });
    page.setSummary('reviews', 'per stage and for the release · Verifier attestations are the agent approvals on tasks');
    page.setSummary('note', 'drafted per stage from the landed changes');

    // Actions: Freeze / Unfreeze…, Release (disabled with the reasons), the Stages page.
    const frozen = goal.lifecycle === 'frozen';
    // Open release / Back to planned…, next to Freeze; a refusal lands in
    // the message line right under these actions (act()).
    const lifecycle = releaseLifecycleControl({
      goal, canWrite,
      onOpen: (w) => act(() => api.patch(w.path, w.body), 'Release opened.'),
      onBack: async (w) => {
        const yes = await confirmDialog({ title: 'Back to planned?', body: `${goal.title} goes back to planned: its stages cannot open until it is opened again.`, confirmLabel: 'Back to planned' });
        if (yes) await act(() => api.patch(w.path, w.body), 'Release back to planned.');
      },
    });
    const actions = el('div', { class: 'rel-actions' },
      lifecycle,
      frozen
        ? el('button', {
            class: 'btn btn-small', type: 'button', disabled: !canWrite, 'aria-label': 'Unfreeze',
            title: canWrite ? 'Take new members again (asks why)' : 'Needs a Maintainer',
            onclick: () => askNote({
              title: 'Unfreeze release', label: 'Why does this release take new members again?', confirm: 'Unfreeze',
              onSubmit: (note) => act(() => api.patch(`/api/work/goals/${encodeURIComponent(goalId)}`, { status: 'current', note }), 'Release marked current.'),
            }),
          }, 'Unfreeze…')
        : el('button', {
            class: 'btn btn-small', type: 'button', 'aria-label': 'Freeze',
            disabled: !canWrite || goal.lifecycle !== 'open',
            title: goal.lifecycle !== 'open' ? `only an open release can be frozen — this one is ${goal.lifecycle}`
              : canWrite ? 'No new members; only gate fixes land (Maintainer)' : 'Needs a Maintainer',
            onclick: () => act(() => api.patch(`/api/work/goals/${encodeURIComponent(goalId)}`, { status: 'frozen' }), 'Release frozen.'),
          }, 'Freeze'),
      el('button', {
        class: 'btn btn-small btn-primary', type: 'button', 'aria-label': 'Release',
        disabled: !canWrite || Boolean(blockedRel),
        title: !canWrite ? 'Needs a Maintainer' : blockedRel || 'Reaching a release goes through the work tool (work update, status=reached) — no dashboard route yet',
        onclick: () => replace(msg, notice('info', 'Everything is green. Reaching a release is written by the work tool — work(action="update", id="', goal.goal_id, '", status="reached") — there is no dashboard route for it yet.')),
      }, 'Release'),
      el('a', { class: 'btn btn-small', href: `#/work/goals/${encodeURIComponent(goalId)}/stages`, title: 'Every stage with its gate' }, 'Stages'),
      el('a', { class: 'btn btn-small', href: `#/work/goals/${encodeURIComponent(goalId)}/build`, title: 'Set the release up: stages, lanes, plans and gates (the Release builder)' }, 'Build…'));

    // Hero: the tip, then the four tiles.
    const stagesHref = `#/work/goals/${encodeURIComponent(goalId)}/stages`;
    const perStage = stages.map((s) => s.landed ?? 0).join(' · ');
    const hero = el('div', { class: 'rel-hero' },
      tipCard(goal, lastLanded),
      tile('Stages passed', passedOrdered, `/ ${ordered.length} ordered${stages.length > ordered.length ? ` · ${stages.length - ordered.length} lane${stages.length - ordered.length === 1 ? '' : 's'} ${laneWord(stages.filter(isLane))}` : ''}`, { href: stagesHref }),
      tile('Stage gates red', unpassed.filter((s) => s.status === 'open').length,
        openOnes.map((s) => (isLane(s) ? 'lane' : `stage ${s.ordinal}`)).join(' · ') || 'none open', { href: stagesHref, needs: openOnes.length > 0 }),
      tile('Release checks', relGreen, `/ ${(goal.gates ?? []).length} green · ${goal.tag ? 'tag set' : 'no tag'} · ${note}`),
      tile('Landed changes', goal.changeCounts?.landed ?? 0, perStage ? `by stage: ${perStage}` : 'none yet'));

    // Between the page header and the panel toolbar.
    const bar = page.element.childNodes[1];
    for (const node of [actions, msg, lifecycleSteps(goal), hero]) page.element.insertBefore(node, bar);
    if (goal.status === 'reached') {
      // The header above (chevron toggle, title, when it was recorded), the decision in one box under it.
      const decisionPanel = headedPanel({
        title: 'Milestone decision',
        summary: decision ? el('span', { class: 'muted', title: decision.createdAt ?? '' }, 'recorded ', fmtDateTime(decision.createdAt)) : null,
        storageKey: 'kaarne.releaseDetail.decision.layout.v1',
        className: 'rel-decision',
        body: decision
          ? el('div', {}, decision.body ? renderMarkdown(decision.body) : el('p', { class: 'muted' }, '(no body)'))
          : el('p', { class: 'muted' }, `Reached, but no "Goal reached: ${goal.title}" decision memory was found.`),
      });
      page.element.insertBefore(decisionPanel.element,
      page.host.element);
    }
    if (!stages.length) {
      page.element.insertBefore(emptyState({ text: 'No stages yet — organize this release into phases or lanes with the work tool\'s action="stage".' }), page.host.element);
    }
    page.element.append(el('div', { class: 'rel-foot' },
      el('span', {}, `Freeze = no new members; Release stays refused until every stage passed`),
      el('span', {}, goal.tipSha ? `tip ${shortSha(goal.tipSha)}` : (goal.tipNote ?? ''))));

    current = { page, msg };
    mountPage(container, page);
  }

  draw();
  return () => { current?.page.destroy(); current = null; };
}
