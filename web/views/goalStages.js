// SPDX-License-Identifier: AGPL-3.0-or-later
// The Stages page
// (#/work/goals/:id/stages): every stage of a release with its own gate.
//
// A stage is a status machine — planned → open → passed (reopen allowed with a note) — and carries
// its own gate: computed checks (all its plans done, their questions closed, the last change landed
// in it attested), manual ticks and a review step (a human approves the stage, the way a reviewer
// approves a PR). Ordered stages come first, the lanes (ordinal null) last; a lane has a gate too
// but blocks no stage. The route registration imports render() from here.
//
// Data: GET /api/work/goals (the release rows; each stage carries gates / review / plans / landed)
// and GET /api/work/plans (the member rows: plan.stage_id, task_counts). Writes:
// PATCH /api/work/stages/:id (pass; reopen with a note), POST /api/work/goals/:id/gates (a manual
// check on a stage), PATCH /api/work/gates/:id (tick), PATCH /api/work/plans/:id (descope into the
// next release).
//
// Stage editor: each stage card has an Edit toggle (Maintainer,
// the same canWrite gate) that turns its header into an inline editor — the title and the stage's
// scope text (goal_stage.body, markdown; rendered read-only otherwise) — and makes the gate box's
// MANUAL rows editable: rename inline, Remove (asks first; DELETE /api/work/gates/:id). Save sends
// only what changed (PATCH /api/work/stages/:id {title, body}, PATCH /api/work/gates/:id {title} per
// renamed row) and refreshes from GET /api/work/goals; Cancel drops the draft. Computed rows and the
// review row stay read-only. "Add stage" asks for a title and an ordinal (empty = a lane) and is
// POST /api/work/goals/:id/stages (the work tool's action="stage" semantics; born planned).

import { api, friendlyMessage } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { el, replace, breadcrumb, notice, badge, openModal } from '../dom.js';
import { panelPage, pageHeader } from '../ui/page.js';
import { errorNotice } from '../ui/states.js';
import { renderMarkdown } from '../render/markdown.js';
import { mountPage } from './workPagePanels.js';
import {
  isLane, orderedStages, stageKind, stageNum, stageState, isoDay, gatePasses, checkRow, stageGateCounts,
  stageChecks, passBlockedReason, stageOpenBlock, nextStageToOpen, canWriteGoal, stageMembers, planRow, verChip, tile, askNote, askConfirm, cleanGoals,
} from './releaseParts.js';
import { boundTasksBlock } from './taskStagePicker.js'; // tasks bound directly to a stage

// --- the editor's state machine (pure; web/goalStages.test.mjs drives it) ------------------------------
//
// A stage is either shown or being edited; editing holds a draft { title, body, gates: { gateId: title } }
// seeded from the stage row (its MANUAL gates only — a computed row has no title to edit). The draft
// survives a redraw (a tick, another stage's save) and is dropped on Save success or Cancel.

export function openDraft(stage) {
  const gates = {};
  for (const g of stage.gates ?? []) if (g.kind === 'manual') gates[g.gateId] = g.title;
  return { title: stage.title, body: stage.body ?? '', gates };
}

// The writes a Save sends, against the stage as it is NOW (after a refresh a partly-saved draft sends only
// what is still different): { writes: [{ method, path, body }], error } — error (and no writes) when the
// draft cannot be saved (an empty title).
export function draftWrites(stage, draft) {
  const title = draft.title.trim();
  if (!title) return { writes: [], error: `${stageKind(stage)} needs a title` };
  const writes = [];
  const patch = {};
  if (title !== stage.title) patch.title = title;
  if (draft.body !== (stage.body ?? '')) patch.body = draft.body;
  if (Object.keys(patch).length) writes.push({ method: 'PATCH', path: `/api/work/stages/${encodeURIComponent(stage.stage_id)}`, body: patch });
  for (const g of stage.gates ?? []) {
    if (g.kind !== 'manual' || !(g.gateId in draft.gates)) continue;
    const next = draft.gates[g.gateId].trim();
    if (!next) return { writes: [], error: `the manual check "${g.title}" needs a title (Remove it instead)` };
    if (next !== g.title) writes.push({ method: 'PATCH', path: `/api/work/gates/${encodeURIComponent(g.gateId)}`, body: { title: next } });
  }
  return { writes, error: '' };
}

export const draftDirty = (stage, draft) => draftWrites(stage, draft).writes.length > 0;

// "Add stage": the next free ordinal after the highest ordered stage (a suggestion; empty = a lane).
export function nextOrdinal(goal) {
  const ordinals = (goal.stages ?? []).map((s) => s.ordinal).filter((o) => o != null);
  return ordinals.length ? Math.max(...ordinals) + 1 : 1;
}

// The POST body of "Add stage" out of the form's two fields; error when it cannot be sent.
export function addStageBody(titleText, ordinalText) {
  const title = String(titleText ?? '').trim();
  if (!title) return { body: null, error: 'a stage needs a title' };
  const raw = String(ordinalText ?? '').trim();
  if (!raw) return { body: { title, ordinal: null }, error: '' };
  if (!/^-?\d+$/.test(raw)) return { body: null, error: 'the ordinal is a whole number (leave it empty for a lane)' };
  return { body: { title, ordinal: Number(raw) }, error: '' };
}

// The release a descoped plan moves to: the nearest later release that is still planned or open.
export function nextRelease(goals, goal) {
  return goals
    .filter((g) => g.goal_id !== goal.goal_id && (g.status === 'planned' || g.status === 'current') && (g.ordinal ?? 0) > (goal.ordinal ?? 0))
    .sort((a, b) => (a.ordinal ?? 0) - (b.ordinal ?? 0))[0] ?? null;
}

export async function render(container, ctx) {
  const goalId = ctx.params[0];

  replace(ctx.crumbSlot, breadcrumb([
    { label: 'Work', onClick: () => ctx.navigate('#/work') },
    { label: 'Plans', onClick: () => ctx.navigate('#/work/plans') },
    { label: goalId, onClick: () => ctx.navigate(`#/work/goals/${goalId}`) },
    { label: 'Stages' },
  ]));

  // The tasks feed only feeds a plan card's "doing / next" lines: a failure there never breaks the page.
  const loadTasks = () => api.get('/api/work/tasks').catch(() => []);
  let goals, plans, tasks;
  try {
    [goals, plans, tasks] = await Promise.all([api.get('/api/work/goals').then(cleanGoals), api.get('/api/work/plans'), loadTasks()]);
  } catch (e) {
    replace(container, pageHeader(ctx, { title: 'Stages' }), errorNotice(e));
    return undefined;
  }
  let goal = goals.find((g) => g.goal_id === goalId);
  if (!goal) {
    replace(container, pageHeader(ctx, { title: 'Stages' }), notice('critical', `No goal ${goalId}.`));
    return undefined;
  }

  let current = null; // { page, msg }
  let canWrite = canWriteGoal(ctx, goal);
  const editing = new Map(); // stage_id -> draft (openDraft); survives redraws
  // What the reader opened survives a redraw — the plan rows (a Set of plan ids) and the stage
  // cards the reader folded or unfolded against their default (an open stage / one being edited starts unfolded).
  const openPlans = new Set();
  const stageFold = new Map(); // stage_id -> boolean (the reader's own choice)
  let byPlan = null; // plan_id -> its tasks, rebuilt once per draw
  function tasksOf(planId) {
    if (!byPlan) {
      byPlan = new Map();
      for (const t of tasks) {
        if (!t.plan_id) continue;
        if (!byPlan.has(t.plan_id)) byPlan.set(t.plan_id, []);
        byPlan.get(t.plan_id).push(t);
      }
    }
    return byPlan.get(planId) ?? [];
  }

  async function refresh() {
    [goals, plans, tasks] = await Promise.all([api.get('/api/work/goals').then(cleanGoals), api.get('/api/work/plans'), loadTasks()]);
    goal = goals.find((g) => g.goal_id === goalId) ?? goal;
    canWrite = canWriteGoal(ctx, goal);
    for (const id of [...editing.keys()]) if (!(goal.stages ?? []).some((s) => s.stage_id === id)) editing.delete(id);
  }

  async function act(fn, okMessage = 'Saved.') {
    try {
      await fn();
      notify(okMessage, { variant: 'success', id: 'stage-save' }); // UX-NOTICES
      await refresh();
      draw();
    } catch (e) {
      if (current) replace(current.msg, errorNotice(e));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    }
  }

  // ---- editor mode ----
  function startEdit(stage) {
    editing.set(stage.stage_id, openDraft(stage));
    draw();
  }
  function cancelEdit(stage) {
    editing.delete(stage.stage_id);
    draw();
  }
  // Sends the draft's writes in order (the stage, then each renamed manual row). A refusal part-way keeps
  // the editor open: the page refreshes, so the draft then differs only by what did not land, and the
  // refusal shows on the page.
  async function saveEdit(stage) {
    const draft = editing.get(stage.stage_id);
    if (!draft) return;
    const { writes, error } = draftWrites(stage, draft);
    if (error) {
      if (current) replace(current.msg, notice('warning', `Not saved: ${error}.`));
      return;
    }
    if (!writes.length) {
      cancelEdit(stage);
      return;
    }
    let failure = null;
    try {
      for (const w of writes) await api.patch(w.path, w.body);
      editing.delete(stage.stage_id);
      notify('Stage saved.', { variant: 'success', id: 'stage-save' }); // UX-NOTICES
    } catch (e) {
      failure = e;
    }
    try {
      await refresh();
    } catch (e) {
      failure ??= e;
    }
    draw();
    if (failure && current) replace(current.msg, errorNotice(failure));
    if (failure) notify(friendlyMessage(failure), { variant: 'error' }); // UX-NOTICES
  }
  function removeGate(stage, gate) {
    askConfirm({
      title: `Remove the manual check "${gate.title}"?`,
      message: `It leaves the gate of ${stageKind(stage)} — ${stage.title}. The stage's edit history keeps its title.`,
      confirm: 'Remove check',
      onConfirm: () => act(async () => {
        await api.del(`/api/work/gates/${encodeURIComponent(gate.gateId)}`);
        const draft = editing.get(stage.stage_id);
        if (draft) delete draft.gates[gate.gateId];
      }, 'Check removed.'),
    });
  }

  // "Add stage": a title and an ordinal (prefilled with the next one; empty = a lane). Born planned.
  function addStage() {
    const title = el('input', { type: 'text', 'aria-label': 'Stage title', placeholder: 'Stage title' });
    const ordinal = el('input', { type: 'number', 'aria-label': 'Ordinal (empty = a lane)', placeholder: 'empty = a lane', value: String(nextOrdinal(goal)) });
    const msg = el('div', {});
    const ok = el('button', { class: 'btn btn-primary', type: 'submit', disabled: true }, 'Add stage');
    title.addEventListener('input', () => { ok.disabled = title.value.trim().length === 0; });
    let close = () => {};
    const formNode = el('form', { class: 'rel-form' },
      el('label', { class: 'rel-field' }, 'Title', title),
      el('label', { class: 'rel-field' }, 'Ordinal', ordinal),
      el('p', { class: 'rel-hint' }, 'An ordinal makes it a step in the ladder (1, 2, 3 …); leave it empty for a lane beside them. A new stage starts planned.'),
      msg,
      el('div', { class: 'form-row' }, ok, el('button', { class: 'btn', type: 'button', onclick: () => close() }, 'Cancel')));
    formNode.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      const { body, error } = addStageBody(title.value, ordinal.value);
      if (error) {
        msg.replaceChildren(notice('warning', error));
        return;
      }
      ok.disabled = true;
      try {
        await api.post(`/api/work/goals/${encodeURIComponent(goalId)}/stages`, body);
      } catch (e) {
        ok.disabled = false;
        msg.replaceChildren(errorNotice(e));
        return;
      }
      close();
      notify('Stage added.', { variant: 'success', id: 'stage-save' }); // UX-NOTICES
      try {
        await refresh();
        draw();
      } catch (e) {
        if (current) replace(current.msg, errorNotice(e));
      }
    });
    close = openModal(`Add a stage to ${goal.tag ?? goal.title}`, formNode);
  }

  const patchStage = (stage, body) => act(() => api.patch(`/api/work/stages/${encodeURIComponent(stage.stage_id)}`, body), 'Stage updated.');
  const tickGate = (gate) => act(() => api.patch(`/api/work/gates/${encodeURIComponent(gate.gateId)}`, { ticked: gate.state !== 'ticked' }), gate.state !== 'ticked' ? 'Gate ticked.' : 'Gate unticked.');

  function addManualCheck(stage) {
    askNote({
      title: `Add a manual check to ${stageKind(stage)} — ${stage.title}`, label: 'What must a Maintainer confirm?', confirm: 'Add check',
      onSubmit: (title) => act(() => api.post(`/api/work/goals/${encodeURIComponent(goalId)}/gates`, { kind: 'manual', stageId: stage.stage_id, title }), 'Gate row added.'),
    });
  }

  function descope(plan, target) {
    askNote({
      title: `Descope "${plan.title}" → ${target.tag ?? target.title}`, label: 'Why does this plan leave the stage?', confirm: 'Descope',
      onSubmit: (reason) => act(() => api.patch(`/api/work/plans/${encodeURIComponent(plan.planId)}`, { goal_id: target.goal_id, goal_reason: reason }), 'Plan moved to the release.'),
    });
  }

  // "Open stage N" / "Open lane" — planned → open, the same PATCH Reopen sends (no
  // note). Enabled only when the store would accept it (stageOpenBlock); otherwise disabled with the reason as the
  // tooltip. A store refusal shows as the inline error (act()), never swallowed.
  function openButton(stage, block) {
    const label = isLane(stage) ? 'Open lane' : `Open stage ${stage.ordinal}`;
    const why = !canWrite ? 'Needs a Maintainer' : block.reason;
    return el('button', {
      class: 'btn btn-small btn-primary', type: 'button', 'aria-label': label,
      disabled: Boolean(why), title: why || `Open ${stageKind(stage)} ${stage.title} (Maintainer)`,
      onclick: () => patchStage(stage, { status: 'open' }),
    }, label);
  }

  function stageCard(stage) {
    const st = stageState(stage);
    const { green, total } = stageGateCounts(stage);
    const lane = isLane(stage);
    const blocked = passBlockedReason(stage);
    const members = stageMembers(stage, plans);
    const target = nextRelease(goals, goal);

    const openBlock = st === 'planned' ? stageOpenBlock(goal, stage) : null;
    const statusBadge = st === 'passed'
      ? badge('good', ['passed', isoDay(stage.passedAt), stage.review?.by].filter(Boolean).join(' · '))
      : st === 'open' ? badge('warning', `open — gate ${green}/${total}`)
        : badge('neutral', openBlock.short ? `planned · ${openBlock.short}` : 'planned');

    const draft = editing.get(stage.stage_id) ?? null;
    const named = `${stageKind(stage)} ${stage.title}`;
    const acts = [];
    if (draft) {
      acts.push(
        el('button', {
          class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Save ${named}`, title: 'Save the title, the scope and the renamed checks',
          onclick: () => saveEdit(stage),
        }, 'Save'),
        el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Cancel editing ${named}`, onclick: () => cancelEdit(stage) }, 'Cancel'));
    } else {
      acts.push(el('button', {
        class: 'btn btn-small', type: 'button', 'aria-label': `Edit ${named}`, 'aria-pressed': 'false',
        disabled: !canWrite, title: canWrite ? 'Edit the title, the scope and the manual checks (Maintainer)' : 'Needs a Maintainer',
        onclick: () => startEdit(stage),
      }, 'Edit'));
    }
    if (st === 'planned' && !draft) acts.push(openButton(stage, openBlock));
    if (st === 'open' && !draft) {
      acts.push(el('button', {
        class: 'btn btn-small btn-primary', type: 'button', 'aria-label': lane ? 'Pass lane' : `Pass stage ${stage.ordinal}`,
        disabled: !canWrite || Boolean(blocked),
        title: !canWrite ? 'Needs a Maintainer' : blocked || `Pass ${stageKind(stage)} ${stage.title} (Maintainer)`,
        onclick: () => patchStage(stage, { status: 'passed' }),
      }, lane ? 'Pass lane' : `Pass stage ${stage.ordinal}`));
    }
    if (st !== 'passed') {
      acts.push(el('button', {
        class: 'btn btn-small', type: 'button', 'aria-label': `Add manual check to ${stageKind(stage)} ${stage.title}`,
        disabled: !canWrite, title: canWrite ? 'A manual row a Maintainer ticks' : 'Needs a Maintainer',
        onclick: () => addManualCheck(stage),
      }, 'Add manual check'));
    }
    if (st === 'passed' && !draft) {
      acts.push(el('button', {
        class: 'btn btn-small', type: 'button', 'aria-label': `Reopen ${stageKind(stage)} ${stage.title}`,
        disabled: !canWrite, title: canWrite ? 'Reopen this stage (asks why)' : 'Needs a Maintainer',
        onclick: () => askNote({
          title: `Reopen ${stageKind(stage)} — ${stage.title}`, label: 'Why is this stage reopened?', confirm: 'Reopen',
          onSubmit: (note) => patchStage(stage, { status: 'open', note }),
        }),
      }, 'Reopen…'));
    }

    // The plans of the stage: a compact row each (chevron, mark, title, counts) that expands in place into an inset
    // card with the plan's summary, chips, doing / next and its buttons — Descope… is one of them (an open stage's
    // unfinished plans), so there is no loose row of Descope buttons under the list any more.
    const where = `${stageKind(stage)} · ${stage.title}`;
    const planById = new Map(plans.map((p) => [p.plan_id, p]));
    const memberRows = members.rows.map((m) => planRow({
      m, plan: m.planId ? planById.get(m.planId) ?? null : null, tasks: tasksOf(m.planId), memo: openPlans, where,
      descope: st === 'open' && !m.finished && m.planId
        ? {
            can: canWrite && Boolean(target),
            why: !target ? 'no later release to descope into' : canWrite ? `Move this plan to ${target.tag ?? target.title} (asks why)` : 'Needs a Maintainer',
            run: () => descope(m, target),
          }
        : null,
    }));
    const planTotal = stage.plans?.total ?? members.rows.length;
    const planDone = stage.plans?.done ?? members.rows.filter((m) => m.finished).length;
    const memberBlock = el('div', {},
      el('h4', {}, `Plans in this ${lane ? 'lane' : 'stage'}`, el('span', { class: 'n' }, `${planDone} / ${planTotal} done`)),
      memberRows.length ? el('div', { class: 'plist' }, memberRows) : el('p', { class: 'muted small' }, 'No plans in this stage.'),
      members.omitted > 0 ? el('p', { class: 'plist-foot' }, `+ ${members.omitted} finished plan${members.omitted === 1 ? '' : 's'} not listed by the plans feed`) : null,
      boundTasksBlock(stage, tasks, plans));

    // In editor mode a MANUAL row's title is an input and it gains Remove; computed rows and the review row
    // render exactly as they do outside it (read-only).
    const editableRow = (c) => {
      const input = el('input', {
        type: 'text', class: 'check-title-input', 'aria-label': `Rename check ${c.gate.title}`, value: draft.gates[c.gateId] ?? c.title,
      });
      input.addEventListener('input', () => { draft.gates[c.gateId] = input.value; });
      const remove = el('button', {
        class: 'btn btn-small btn-danger check-remove', type: 'button', 'aria-label': `Remove check ${c.gate.title}`, title: 'Remove this manual check (asks first)',
        onclick: () => removeGate(stage, c.gate),
      }, 'Remove');
      return checkRow({ ...c, kind: 'man editing', title: input, right: [c.right, remove] });
    };
    const checks = stageChecks(stage, { can: canWrite, onToggle: tickGate });
    const gateCls = st === 'passed' ? 'green' : st === 'open' ? 'red' : 'locked';
    const gateBox = el('div', { class: `gate inset ${gateCls}` },
      el('div', { class: 'gate-h' }, '▦ Stage gate', el('span', { class: 'n' }, `${green} / ${total} green`)),
      el('div', { class: 'checks' }, checks.map((c) => (draft && c.kind === 'man' ? editableRow(c) : checkRow(c)))),
      draft
        ? el('div', { class: 'gate-hint' }, 'rename or remove the manual checks here (Save keeps the renames); the computed rows and the review row are read-only')
        : st === 'open'
          ? el('div', { class: 'gate-hint' }, 'computed rows re-evaluate on read; a Maintainer ticks the manual row; the review row is the PR/CL step — ',
              el('b', {}, 'approve'), ' on the stage, by a human, after the agents\' attestations')
          : null);

    // The header's title, and the stage's scope text: read-only markdown, or the editor's two fields.
    let titleNode = el('span', { class: 'ttl' }, stage.title);
    let scope = stage.body ? el('div', { class: 'stg-scope' }, renderMarkdown(stage.body)) : null;
    if (draft) {
      const titleInput = el('input', { type: 'text', class: 'stg-title-input', 'aria-label': `Title of ${stageKind(stage)}`, value: draft.title });
      titleInput.addEventListener('input', () => { draft.title = titleInput.value; });
      titleNode = el('span', { class: 'ttl editing' }, titleInput);
      const scopeInput = el('textarea', {
        rows: 6, class: 'stg-scope-input', 'aria-label': `Scope of ${stageKind(stage)} (markdown)`,
        placeholder: 'What this stage is for, what is in and out of it — markdown', value: draft.body,
      });
      scopeInput.addEventListener('input', () => { draft.body = scopeInput.value; });
      scope = el('div', { class: 'stg-scope editing' }, el('span', { class: 'stg-scope-label' }, 'Scope · markdown'), scopeInput);
    }

    // A stage card folds (a <details>): an open stage and one being edited start unfolded, a passed or planned one
    // folded to its header — the header carries the status and every button, so nothing is lost. What the reader
    // chose is remembered per stage across redraws; an editor is always unfolded.
    const unfolded = draft ? true : stageFold.has(stage.stage_id) ? stageFold.get(stage.stage_id) : st === 'open';
    const head = el('summary', { class: 'stg-h' },
      el('span', { class: 'stg-chev', 'aria-hidden': 'true' }, '▸'),
      el('span', { class: 'num', 'aria-hidden': 'true' }, stageNum(stage)),
      titleNode,
      statusBadge,
      el('span', { class: 'muted small' }, `${stage.landed ?? 0} changes landed`),
      el('span', { class: 'stg-acts' }, acts));
    const node = el('details', {
      class: `stg ${st}${lane ? ' lane' : ''}${draft ? ' editing' : ''}`, 'data-stage': stage.stage_id, 'aria-label': `${stageKind(stage)} ${stage.title}`,
      open: unfolded ? true : null,
    }, head, scope, el('div', { class: 'stg-b' }, memberBlock, gateBox));
    head.addEventListener('click', (ev) => {
      if (ev.target?.closest?.('a, button, input, select, textarea')) return;
      ev.preventDefault();
      if (draft) return; // an editor stays unfolded
      const on = !node.hasAttribute('open');
      if (on) node.setAttribute('open', ''); else node.removeAttribute('open');
      stageFold.set(stage.stage_id, on);
    });
    return node;
  }

  function draw() {
    if (current) current.page.destroy();
    byPlan = null;
    const stages = orderedStages(goal);
    const ordered = stages.filter((s) => !isLane(s));
    const passed = ordered.filter((s) => s.status === 'passed').length;
    const openOnes = stages.filter((s) => s.status === 'open');
    const opened = openOnes.map((s) => (isLane(s) ? 'lane' : `stage ${s.ordinal}`));
    const msg = el('div', { class: 'rel-msg', role: 'status' });

    // Red rows across the stages not yet passed, split by what kind of row they are.
    const redRows = { computed: 0, manual: 0, review: 0 };
    for (const s of stages.filter((x) => x.status !== 'passed')) {
      for (const g of s.gates ?? []) {
        if (gatePasses(g)) continue;
        if (g.kind === 'manual') redRows.manual += 1; else redRows.computed += 1;
      }
      if (!s.review?.approved) redRows.review += 1;
    }
    const redTotal = redRows.computed + redRows.manual + redRows.review;

    const subBits = [`${passed} passed`];
    for (const s of openOnes) {
      const { green, total } = stageGateCounts(s);
      subBits.push(`${isLane(s) ? 'lane' : `stage ${s.ordinal}`} open (gate ${green}/${total})`);
    }
    subBits.push(openOnes.length ? 'the release gate waits on both' : 'the release gate is open');

    const page = panelPage({
      ctx, key: 'stages', v2: true,
      header: {
        title: ['Stages of ', verChip(goal.tag, goal.lifecycle), el('span', { class: 'muted rel-goal-title' }, goal.title)],
        sub: subBits.join(' · '),
      },
      panels: [{
        id: 'ladder', title: 'Stage ladder', icon: 'flag', keepMounted: true, noHide: true,
        mount(body) { replace(body, el('div', { class: 'stg-list' }, stages.map(stageCard))); },
      }],
    });
    page.element.classList.add('rel-page', 'stages-page');
    page.setSummary('ladder', 'ordered stages first, the lane last');
    if (openOnes.length) page.setBadge('ladder', { tone: 'critical', count: openOnes.length });

    // Actions: Pass the current ordered stage (with nothing open: Open the next one), Add stage, Add manual check.
    const cur = stages.find((s) => !isLane(s) && s.status === 'open') ?? openOnes[0] ?? null;
    const next = cur ? null : nextStageToOpen(goal);
    const blocked = cur ? passBlockedReason(cur) : 'no stage is open';
    const actions = el('div', { class: 'rel-actions' },
      next ? openButton(next, stageOpenBlock(goal, next)) : el('button', {
        class: 'btn btn-small btn-primary', type: 'button', 'aria-label': cur ? (isLane(cur) ? 'Pass lane' : `Pass stage ${cur.ordinal}`) : 'Pass stage',
        disabled: !canWrite || !cur || Boolean(blocked),
        title: !canWrite ? 'Needs a Maintainer' : blocked || `Pass ${stageKind(cur)} ${cur.title}`,
        onclick: () => patchStage(cur, { status: 'passed' }),
      }, cur ? (isLane(cur) ? 'Pass lane' : `Pass stage ${cur.ordinal}`) : 'Pass stage'),
      el('button', {
        class: 'btn btn-small', type: 'button', 'aria-label': 'Add stage',
        disabled: !canWrite, title: canWrite ? 'Add a stage (or a lane) to this release (Maintainer)' : 'Needs a Maintainer',
        onclick: () => addStage(),
      }, 'Add stage'),
      el('button', {
        class: 'btn btn-small', type: 'button', 'aria-label': cur ? `Add manual check to ${stageKind(cur)}` : 'Add manual check',
        disabled: !canWrite || !cur, title: !cur ? 'no stage is open' : canWrite ? 'A manual row a Maintainer ticks' : 'Needs a Maintainer',
        onclick: () => addManualCheck(cur),
      }, cur ? `Add manual check to ${stageKind(cur)}` : 'Add manual check'),
      el('a', { class: 'btn btn-small', href: `#/work/goals/${encodeURIComponent(goalId)}`, title: 'Back to the release' }, 'Release'),
      el('a', { class: 'btn btn-small', href: `#/work/goals/${encodeURIComponent(goalId)}/build`, title: 'Set the release up: stages, lanes, plans and gates (the Release builder)' }, 'Build…'));

    const hero = el('div', { class: 'rel-hero' },
      tile('Passed', passed, `/ ${ordered.length} ordered stage${ordered.length === 1 ? '' : 's'}`),
      tile('Open gates', openOnes.length, opened.join(' · ') || 'none open', { needs: openOnes.length > 0 }),
      tile('Checks red', redTotal, `${redRows.computed} computed · ${redRows.manual} manual · ${redRows.review} review`),
      tile('Changes landed', stages.map((s) => s.landed ?? 0).join(' · ') || '0', 'per stage, in order'),
      tile('Release gate', openOnes.length ? 'waits' : 'open',
        openOnes.length ? `${opened.join(' + ')} must pass first` : 'every stage passed'));

    const bar = page.element.childNodes[1];
    for (const node of [actions, msg, hero]) page.element.insertBefore(node, bar);
    page.element.append(el('div', { class: 'rel-foot' },
      el('span', {}, 'a planned stage reads dashed — Open stage N once the release is open and every earlier stage has passed'),
      el('span', {}, 'planned → open → passed (reopen allowed with a note) · the next ordered stage opens only when this gate is green and passed')));

    current = { page, msg };
    mountPage(container, page);
  }

  draw();
  return () => { current?.page.destroy(); current = null; };
}
