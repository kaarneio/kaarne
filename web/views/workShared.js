// SPDX-License-Identifier: AGPL-3.0-or-later
// Pieces shared by the four Work screens (plans board, plan
// detail, tasks view, ledger). Not a routed view.
//
// Rule: plan and task titles,
// bodies, close notes and link labels are agent-authored, untrusted input —
// everything here renders through dom.js's createElement/textContent path,
// never innerHTML.

import { api, friendlyMessage } from '../api.js';
import { el, replace, badge, notice, openModal, priorityChip, PRIORITY_LABELS, fmtAgo, icon } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { renderMarkdown } from '../render/markdown.js';
import { card } from '../ui/card.js';
import { questionChip, ageChip } from '../ui/chips.js';
import { form, field, editableCard } from '../ui/form.js';
import { confirm as confirmDialog, modal } from '../ui/dialog.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { viewLink, watchPathChip } from '../ui/viewerLink.js'; // The one door to the content viewer

export const TASK_STATUSES = ['pending', 'in_progress', 'blocked', 'done', 'cancelled', 'deferred'];
export const OPEN_STATUSES = ['pending', 'in_progress', 'blocked'];

// Status is glyph + label via badge(), never color alone (dom.js's own rule).
// "Being worked" states are light-blue
// 'info', so active/in-progress can never read as done's green at a
// glance. done keeps green.
const TASK_STATUS_BADGE = {
  pending:     { status: 'neutral', label: 'pending' },
  in_progress: { status: 'info',    label: 'in progress' },
  blocked:     { status: 'warning', label: 'blocked' },
  done:        { status: 'good',    label: 'done' },
  cancelled:   { status: 'neutral', label: 'cancelled' },
  deferred:    { status: 'parked',  label: 'deferred' }, // parked on purpose, resolved but not dead
};

const PLAN_STATUS_BADGE = {
  draft:      { status: 'neutral', label: 'draft' },
  active:     { status: 'info',    label: 'active' },
  done:       { status: 'good',    label: 'done' },
  superseded: { status: 'warning', label: 'superseded' },
  abandoned:  { status: 'serious', label: 'abandoned' },
};

export function taskStatusBadge(s) {
  const d = TASK_STATUS_BADGE[s] ?? { status: 'neutral', label: s };
  return badge(d.status, d.label);
}

export function planStatusBadge(s) {
  const d = PLAN_STATUS_BADGE[s] ?? { status: 'neutral', label: s };
  return badge(d.status, d.label);
}

// task.self_closed
// (backend: ApiRoutes.cpp's work_task_row_json) flags a "done" task whose
// closing session's own spawn/worked_in origin IS that same task, i.e. no
// one else ever looked at it before it closed. 'warning' (not 'good'/
// 'neutral') on purpose — same "surface it, don't hide it" reasoning
// `blocked` already gets, so a lead scanning the board notices without
// the row reading as an error.
export function selfClosedBadge() {
  return badge('warning', 'self-closed');
}

// A task card's note area: the
// person/agent-written note (`close_note`) and, SEPARATELY, the newest
// tool-generated line (`last_attestation`, the build tool's "[build <job id>]"
// finish line) so the automatic line never hides the worker's own note.
// Both are untrusted text, rendered as text nodes only. Returns an array
// (nulls for the absent parts) to spread into a card's children.
export function taskNoteNodes(task) {
  const attestation = task.last_attestation;
  return [
    task.close_note ? el('div', { class: 'task-close-note' }, '— ', linkifyText(task.close_note, { fileLink: viewerFileLink })) : null,
    attestation && attestation.line
      ? el('div', { class: 'task-attestation', title: attestation.edited_at ?? '' },
        el('span', { class: 'chip-rel' }, 'build'), attestation.line)
      : null,
  ];
}

// The question enum (open|answered|withdrawn) — the Work
// search-results tab is a consumer outside workQuestionCard.js's
// own (heavier, proposal-aware) rendering. 'open' wears the same "being
// worked / awaiting attention" info-blue as task's in_progress, not a
// warning — an open question is normal, not a problem.
const QUESTION_STATUS_BADGE = {
  open:      { status: 'info',    label: 'open' },
  answered:  { status: 'good',    label: 'answered' },
  withdrawn: { status: 'neutral', label: 'withdrawn' },
};

export function questionStatusBadge(s) {
  const d = QUESTION_STATUS_BADGE[s] ?? { status: 'neutral', label: s };
  return badge(d.status, d.label);
}

// The goal tier's own enum, same glyph+label discipline. current
// wears active's light blue (being worked), reached wears done's green.
const GOAL_STATUS_BADGE = {
  planned: { status: 'neutral', label: 'planned' },
  current: { status: 'info',    label: 'current' },
  reached: { status: 'good',    label: 'reached' },
  dropped: { status: 'serious', label: 'dropped' },
};

export function goalStatusBadge(s) {
  const d = GOAL_STATUS_BADGE[s] ?? { status: 'neutral', label: s };
  return badge(d.status, d.label);
}

// A per-goal accent dot cycling by ordinal, same 4-hue palette
// as the priority chip's own chip-dot shape. NEVER the only signal —
// callers always pair this with the goal's title text; a goal with no
// ordinal (shouldn't normally happen, but honestly handled) gets no dot
// rather than a misleading fixed color.
const GOAL_COLOR_COUNT = 4;

export function goalColorClass(ordinal) {
  if (ordinal == null) return null;
  const n = ((Math.trunc(ordinal) - 1) % GOAL_COLOR_COUNT + GOAL_COLOR_COUNT) % GOAL_COLOR_COUNT;
  return `goal-color-${n}`;
}

export function goalDot(ordinal) {
  const cls = goalColorClass(ordinal);
  return cls ? el('span', { class: `chip-dot ${cls}`, 'aria-hidden': 'true' }) : null;
}

// A stage chip: minimal, no color of its own (the goal already
// owns the color signal via goalDot elsewhere on the same card) — just the
// stage's title. `stage` may be null/undefined (no stage bound); callers
// are expected to only call this once they have a real row to show, same
// as goalDot's own "no ordinal, no dot" honesty.
export function stageChip(stage) {
  if (!stage) return null;
  return el('span', { class: 'chip chip-stage', title: `Stage: ${stage.title}` }, stage.title);
}

// --- editable 4-point chip --------------------------------------------------
//
// The read-only chip becomes a click-to-cycle button where an admin looks
// at it: low → normal → high → critical → low, one PATCH per click. The
// caller supplies the PATCH (tasks patch priority, plans patch importance)
// and the refresh; on failure the chip stays at truth and the error shows
// in the same modal statusControl uses. Callers gate on isAdmin —
// non-admins get the plain priorityChip.

export function priorityControl(level, ariaLabel, onCycle) {
  const n = Math.min(3, Math.max(0, Number(level) || 0));
  const next = (n + 1) % 4;
  const btn = el('button', {
    class: 'chip-btn', type: 'button',
    title: `Click to set ${PRIORITY_LABELS[next]}`,
    'aria-label': `${ariaLabel} — ${PRIORITY_LABELS[n]}, click to set ${PRIORITY_LABELS[next]}`,
  }, priorityChip(n));
  btn.addEventListener('click', async () => {
    btn.disabled = true;
    try {
      await onCycle(next);
    } catch (e) {
      btn.disabled = false;
      openModal('Could not update',
        notice('critical', friendlyMessage(e)));
    }
  });
  return btn;
}

// --- the plan status control --------------------------
//
// Promoting a plan out of draft is otherwise possible only
// through work(action="update", status="active") — an agent's own
// MCP call. The "agents pose, humans rule" principle already applies to a
// question's ruling; this control is the same idea applied to the plan's
// status flip itself — the human should be the one who greenlights a draft,
// not stuck waiting for an agent to remember to flip it.
//
// A plan's status isn't a plain click-to-cycle like priorityControl above —
// done/abandoned come from real task/goal completion elsewhere, not a manual
// toggle a human reaches for on a whim — so this is a small segmented
// control over just the three states a human actually flips by hand: draft,
// active, superseded. Non-admins get the same read-only planStatusBadge()
// as without this control; nothing changes for them.
//
// Confirm-gating (destructive-ish transitions
// only): -> superseded prompts for the successor plan's id as a REQUIRED
// field — that required field, gating its own submit button, IS the confirm
// step (the same "never a silent one-click" idiom as goalDetail.js's own
// dropFromGoalForm, for a comparably real, visible plan
// change). active -> draft additionally confirms through ui/dialog's
// confirm() specifically when the plan has a task currently in_progress — a
// "now looks unstarted while real work is underway" trap a human could
// otherwise fall into with one misclick. draft -> active, and every other
// pairing among these three, need neither — that's the whole point of this
// control existing.
const PLAN_STATUS_TOGGLE = ['draft', 'active', 'superseded'];

// The most recent edit_history entry for one field — "who/when last changed
// this plan's status," surfaced right next to the control instead of only
// inside editHistoryDisclosure's own collapsed, all-fields view further down
// the card.
function lastFieldEdit(history, fieldName) {
  return (history ?? []).slice().reverse().find((h) => h.field === fieldName) ?? null;
}

// Supersession is a pointer, not a label (WorkStore::update_plan's own
// validation) — this is the one
// transition that needs a real successor named before it can proceed at
// all, so the prompt is a modal, not an inline slide-in like statusControl's
// task note card below (there's a real "stop and think" moment here that a
// task's done/cancelled note doesn't have to the same degree).
function supersedeForm(plan, refresh) {
  const successorInput = el('input', {
    type: 'text', class: 'mono', placeholder: 'plan id (or its doc-number ordinal)',
    'aria-label': 'Successor plan id',
  });
  const msg = el('div', {});
  const submitBtn = el('button', { class: 'btn btn-danger', type: 'submit', disabled: true }, 'Mark superseded');
  successorInput.addEventListener('input', () => {
    submitBtn.disabled = successorInput.value.trim().length === 0;
  });
  let close;
  const formNode = form(
    [
      el('p', {}, `Superseding "${plan.title}" needs the plan that replaces it — a pointer, not just a label.`),
      field('Superseded by', successorInput, { help: "The successor plan's id (or its doc-number ordinal)." }),
      msg,
      el('div', { class: 'form-row' },
        submitBtn,
        el('button', { class: 'btn', type: 'button', onclick: () => close() }, 'Cancel')),
    ],
    {
      onSubmit: async () => {
        const successor = successorInput.value.trim();
        if (!successor) return;
        submitBtn.disabled = true;
        try {
          await api.patch(`/api/work/plans/${encodeURIComponent(plan.plan_id)}`,
            { status: 'superseded', superseded_by: successor });
          close();
          notify('Plan marked superseded.', { variant: 'success' }); // UX-NOTICES
          await refresh();
        } catch (e) {
          submitBtn.disabled = false;
          replace(msg, notice('critical', friendlyMessage(e)));
        }
      },
    });
  // No extra Escape wiring needed here — modal()'s own overlay already
  // closes on Escape (unlike statusControl's note card just below, which
  // uses editableCard()'s in-place flip instead of a real modal and so has
  // no such default to rely on).
  close = modal('Mark plan superseded', formNode);
  successorInput.focus();
}

// A plan's done / cancelled / deferred / open split. `cancelled` and `deferred` are their own buckets (never folded
// into done); open = total - done - cancelled - deferred, so a plan finished with some tasks cancelled or parked reads
// "N done · M cancelled · K deferred" instead of an unfinished-looking N/total. Counts come from
// the plan's task_counts, with the loaded task rows as the fallback.
export function planTaskCounts(plan, tasks) {
  const rows = tasks ?? [];
  const c = plan?.task_counts;
  const total = c?.total ?? rows.length;
  const done = c?.done ?? rows.filter((t) => t.status === 'done').length;
  const cancelled = c?.cancelled ?? rows.filter((t) => t.status === 'cancelled').length;
  const deferred = c?.deferred ?? rows.filter((t) => t.status === 'deferred').length;
  return { total, done, cancelled, deferred, open: Math.max(0, total - done - cancelled - deferred) };
}

// "N done · M cancelled · K deferred · J open"; the deferred part appears only when some task is parked, so a plan
// that never defers reads exactly as before.
export function planTaskCountsLine(plan, tasks) {
  const c = planTaskCounts(plan, tasks);
  return `${c.done} done · ${c.cancelled} cancelled${c.deferred > 0 ? ` · ${c.deferred} deferred` : ''} · ${c.open} open`;
}

export function planStatusControl(plan, tasks, isAdmin, refresh) {
  if (!isAdmin) return planStatusBadge(plan.status);

  async function apply(next) {
    try {
      await api.patch(`/api/work/plans/${encodeURIComponent(plan.plan_id)}`, { status: next });
      notify(`Plan status set to ${next}.`, { variant: 'success', id: 'plan-status' }); // UX-NOTICES
      await refresh();
    } catch (e) {
      openModal('Could not update plan status', notice('critical', friendlyMessage(e)));
    }
  }

  async function attempt(next) {
    if (next === plan.status) return;
    if (next === 'superseded') { supersedeForm(plan, refresh); return; }
    if (next === 'draft' && plan.status === 'active' && (tasks ?? []).some((t) => t.status === 'in_progress')) {
      const ok = await confirmDialog({
        title: 'Move this plan back to draft?',
        body: `"${plan.title}" has tasks in progress — moving it back to draft can make it look unstarted while work is still underway.`,
        confirmLabel: 'Move to draft', danger: true,
      });
      if (!ok) return;
    }
    await apply(next);
  }

  const wrap = el('div', { class: 'status-segmented', role: 'group', 'aria-label': `Status of ${plan.title}` },
    PLAN_STATUS_TOGGLE.map((s) => {
      const isCurrent = s === plan.status;
      return el('button', {
        class: 'status-segmented-btn' + (isCurrent ? ' active' : ''),
        type: 'button',
        disabled: isCurrent,
        'aria-pressed': String(isCurrent),
        onclick: () => attempt(s),
      }, PLAN_STATUS_BADGE[s]?.label ?? s);
    }));

  // "Close plan" / "Reopen" — the done end of the lifecycle
  // the segmented toggle above does not carry. Close shows for a draft/active plan and is
  // DISABLED (with its reason as visible text, not a tooltip alone) while a task is still
  // open: the store closes a plan itself when its last task closes, so a manual close with
  // open work would only be a way to hide it. Reopen (done -> active) is always available.
  // The server still refuses a close while a question is open; that refusal surfaces in the
  // same error modal as every other status change.
  const counts = planTaskCounts(plan, tasks);
  let lifecycle = null;
  if (plan.status === 'active' || plan.status === 'draft') {
    const blocked = counts.open > 0;
    const reason = `${counts.open} task${counts.open === 1 ? '' : 's'} still open — close or cancel ${counts.open === 1 ? 'it' : 'them'} first`;
    lifecycle = el('div', { class: 'plan-lifecycle' },
      el('button', {
        class: 'btn plan-close-btn', type: 'button', disabled: blocked, title: blocked ? reason : 'Mark this plan done',
        onclick: () => apply('done'),
      }, 'Close plan'),
      blocked ? el('span', { class: 'muted small plan-close-reason' }, reason) : null);
  } else if (plan.status === 'done') {
    lifecycle = el('div', { class: 'plan-lifecycle' },
      el('button', { class: 'btn plan-reopen-btn', type: 'button', title: 'Set this plan back to active', onclick: () => apply('active') }, 'Reopen'));
  }

  const lastStatusEdit = lastFieldEdit(plan.edit_history, 'status');
  return el('div', { class: 'status-control plan-status-control' },
    wrap,
    lifecycle,
    lastStatusEdit
      ? el('div', { class: 'muted small' },
          'last changed by ', lastStatusEdit.edited_by ?? 'operator', ' — ', fmtAgo(lastStatusEdit.edited_at))
      : null);
}

// A plan's own (non-goal-scoped) task_counts, outcome-
// aware: done and cancelled are both terminal/resolved, but cancelled is
// a different RESULT, not a failure, so it never just tints the same bar
// darker. counts.cancelled missing/zero renders EXACTLY as the pre-fix
// single-fill bar (no visual noise on the common case — most plans never
// cancel a task); counts.cancelled > 0 switches to a two-segment bar (done
// + cancelled, each its own color/pattern) and a "resolved" headline
// instead of a bare "done/total" fraction, so a plan that's fully done-or-
// cancelled reads as 100%, not permanently under-filled. `colorClass`
// (optional) is the goal-accent class goalProgressMeter's unsplit branch
// already applies to a plain fill — carried through here so that caller
// doesn't lose its per-goal tint when a cancelled task is in the mix.
// Never color alone (this project's rule): the cancelled segment also
// carries a hatch pattern (CSS) and an "X count" glyph+number in the label,
// so colorblind/grayscale reading still tells done from cancelled.
export function resolvedProgressMeter(counts, colorClass) {
  const total = counts?.total ?? 0;
  const done = counts?.done ?? 0;
  const cancelled = counts?.cancelled ?? 0;
  const deferred = counts?.deferred ?? 0;

  if (cancelled <= 0 && deferred <= 0) {
    const pct = total > 0 ? Math.round((done / total) * 100) : 0;
    const fill = el('div', { class: `meter-fill ${colorClass ?? ''}`.trim() });
    fill.style.width = pct + '%';
    return el('div', { class: 'meter-row' },
      el('div', { class: 'meter' }, fill),
      el('span', {}, `${done}/${total} tasks`));
  }

  // A parked task is resolved like a cancelled one, so it joins the resolved segment (the label and
  // tooltip keep the three outcomes apart).
  const resolved = done + cancelled + deferred;
  const donePct = total > 0 ? (done / total) * 100 : 0;
  const cancelledPct = total > 0 ? ((cancelled + deferred) / total) * 100 : 0;
  const tooltip = `${done} done, ${cancelled} cancelled${deferred > 0 ? `, ${deferred} deferred` : ''}`;

  const doneFill = el('div', { class: `outcome-meter-segment-done ${colorClass ?? ''}`.trim() });
  doneFill.style.width = donePct + '%';
  const cancelledFill = el('div', { class: `outcome-meter-segment-cancelled ${colorClass ?? ''}`.trim() });
  cancelledFill.style.width = cancelledPct + '%';

  return el('div', { class: 'meter-row' },
    el('div', { class: 'outcome-meter-segments', title: tooltip }, doneFill, cancelledFill),
    el('span', { class: 'outcome-meter-label' },
      `${resolved}/${total} resolved`,
      el('span', { class: 'outcome-meter-breakdown' },
        el('span', { class: 'outcome-count outcome-count-done', title: `${done} done` }, `✓ ${done}`),
        cancelled > 0 ? el('span', { class: 'outcome-count outcome-count-cancelled', title: `${cancelled} cancelled` }, `✕ ${cancelled}`) : null,
        deferred > 0 ? el('span', { class: 'outcome-count outcome-count-deferred', title: `${deferred} deferred` }, `⏸ ${deferred}`) : null)));
}

// The anti-0/0 rule in pixels: callers only render this
// when total > 0 — a plan with no tasks gets the "not decomposed" tag, not
// a bar over an empty denominator. Delegates to resolvedProgressMeter so
// the plain (no goal color) case and the outcome-segmented case share one
// implementation.
export function progressMeter(counts) {
  return resolvedProgressMeter(counts);
}

// A plan is "split" the moment one task's resolved_goal_id
// diverges from the plan's own default goal_id. Shared by plan detail
// (task grouping), the plans board, and goal detail (progress bars, split
// indicators, the goal-click filter) so there is one definition of
// "split," not three that can quietly drift apart.
export function planIsSplit(plan, tasks) {
  const planGoalId = plan?.goal_id ?? null;
  return (tasks ?? []).some((t) => (t.resolved_goal_id ?? null) !== planGoalId);
}

// Does this plan touch the given goal at all — as its own default OR via
// any task's override? The doc-38-aware replacement for the pre-doc-38
// `plan.goal_id === activeGoalId` check (which silently missed every
// partial contributor once tasks could override).
export function planTouchesGoal(plan, tasks, goalId) {
  if (!goalId) return false;
  if (plan?.goal_id === goalId) return true;
  return (tasks ?? []).some((t) => (t.resolved_goal_id ?? null) === goalId);
}

export function groupTasksByResolvedGoal(plan, tasks, goalById) {
  const planGoalId = plan?.goal_id ?? null;
  const byGoal = new Map();
  for (const t of tasks ?? []) {
    const goalId = t.resolved_goal_id ?? null;
    if (!byGoal.has(goalId)) byGoal.set(goalId, []);
    byGoal.get(goalId).push(t);
  }
  return [...byGoal.entries()]
    .map(([goalId, groupTasks]) => ({ goalId, tasks: groupTasks, goal: goalId ? goalById.get(goalId) : null }))
    .sort((a, b) => {
      if (a.goalId === planGoalId) return -1;
      if (b.goalId === planGoalId) return 1;
      return (a.goal?.ordinal ?? 99) - (b.goal?.ordinal ?? 99);
    });
}

// The bars are separate per goal: an unsplit plan's bar tints with its own goal's color; a
// split plan's bar becomes genuinely segmented — one block per goal it
// touches, sized by that goal's share of the plan's tasks, each carrying
// its own done-fill. Callers keep owning the anti-0/0 rule (only call
// this when tasks.length > 0 — a plan with no tasks gets the "not
// decomposed" tag from callers instead, same as progressMeter's rule).
export function goalProgressMeter(plan, tasks, goalById) {
  const groups = groupTasksByResolvedGoal(plan, tasks, goalById);
  const total = tasks.length;
  const done = tasks.filter((t) => t.status === 'done').length;

  if (groups.length <= 1) {
    // Unsplit: this IS the plan's own overall progress, so it goes through the same outcome-aware rendering as
    // progressMeter — a cancelled task here shouldn't read as permanently
    // unfinished any more than it does on the board. A SPLIT plan
    // (groups.length > 1, below) stays untouched: each goal's own subset
    // already excludes cancelled from both numerator and denominator
    // (the no-vacuous-0/0 rule), so there's nothing to segment there.
    const cancelled = tasks.filter((t) => t.status === 'cancelled').length;
    const deferred = tasks.filter((t) => t.status === 'deferred').length;
    const colorClass = groups[0] ? goalColorClass(groups[0].goal?.ordinal) : null;
    return resolvedProgressMeter({ total, done, cancelled, deferred }, colorClass);
  }

  const segments = groups.map((group) => {
    const groupTotal = group.tasks.length;
    const groupDone = group.tasks.filter((t) => t.status === 'done').length;
    const widthPct = (groupTotal / total) * 100;
    const fillPct = groupTotal > 0 ? Math.round((groupDone / groupTotal) * 100) : 0;
    const colorClass = goalColorClass(group.goal?.ordinal) ?? 'goal-color-none';
    const fill = el('div', { class: 'goal-meter-segment-fill' });
    fill.style.width = fillPct + '%';
    const label = group.goal?.title ?? (group.goalId ? group.goalId : 'No goal');
    const seg = el('div', {
      class: `goal-meter-segment ${colorClass}`,
      title: `${label}: ${groupDone}/${groupTotal}`,
    }, fill);
    seg.style.width = widthPct + '%';
    return seg;
  });
  return el('div', { class: 'meter-row' },
    el('div', { class: 'goal-meter-segments' }, segments),
    el('span', {}, `${done}/${total} tasks`));
}

// --- link chips (the differentiator) -----------------------
//
// One chip per work_link row, routed into the rest of the dashboard:
//   file    -> the content viewer with the owning row's repo id (Shift-click:
//              Explorer); without one an absolute path opens the viewer like a
//              `path` chip, a relative one is a plain chip (no repo serves it)
//   symbol  -> symbol search, file-level fallback until a symbol
//              drill-in exists
//   memory  -> the Memories tab (there is no per-memory detail view)
//   session -> the orchestrator session board
//   commit  -> copyable text (commits aren't indexed; sha is plain text)
//   task    -> the flat tasks view
//   plan    -> that plan's detail page

export function linkChip(link, opts = {}) {
  const label = link.target_label ?? link.target_id;
  const rel = el('span', { class: 'chip-rel' }, link.relation);
  switch (link.target_kind) {
    case 'file': {
      // A file a repo serves opens in the content viewer (a vault PNG, a markdown doc, a log…); the Explorer
      // route stays one Shift-click away.
      if (opts.repoId != null) {
        const browse = `#/repos/${opts.repoId}/browse?path=${encodeURIComponent(link.target_id)}`;
        const chip = viewLink({ kind: 'repo', repoId: opts.repoId, repoPath: link.target_id },
          [rel, el('span', { class: 'mono' }, link.target_id)],
          { className: 'chip', title: 'View in Kaarne — Shift-click: open in Explorer', shiftHref: browse });
        if (chip) return chip;
        return el('a', { class: 'chip', title: 'Open in Explorer', href: browse }, rel, el('span', { class: 'mono' }, link.target_id));
      }
      // No repo id on the owning row. An absolute path ("D:/…", "/…") takes the `path` chip's road: a viewer link the daemon
      // decides on (evidence / build-log root or a visible repo), demoted by watchPathChip with the reason when the roots say
      // no root holds it. A relative path (or one the viewer refuses: UNC, `..`) has nothing to resolve against: not navigable.
      const fileBody = [rel, el('span', { class: 'mono' }, link.target_id)];
      const viewer = viewLink(link.target_id, fileBody, { className: 'chip', title: 'View in Kaarne' });
      if (viewer) return watchPathChip(viewer, link.target_id);
      return el('span', { class: 'chip', title: 'No repo serves this path — not navigable from here.' }, fileBody);
    }
    case 'path': {
      // A path on the machine Kaarne runs on. The viewer decides what it can show; a chip whose path is under
      // no root the daemon serves is a non-navigable chip saying so (the roots come from /api/content/roots, read once).
      const body = [rel, el('span', { class: 'mono' }, link.target_id)];
      const chip = viewLink(link.target_id, body, { className: 'chip', title: 'View in Kaarne' });
      if (!chip) return el('span', { class: 'chip', title: 'Not an absolute path — not navigable from here.' }, body);
      watchPathChip(chip, link.target_id);
      return chip;
    }
    case 'url': {
      // An http(s) address opens externally: a new tab in the browser (the desktop shell hands it to the OS browser).
      const chip = viewLink(link.target_id, [rel, el('span', { class: 'mono' }, link.target_label ?? link.target_id)], { className: 'chip', title: `Open ${link.target_id} in a new tab` });
      return chip ?? el('span', { class: 'chip', title: 'Not an http(s) address — not navigable from here.' }, rel, el('span', { class: 'mono' }, link.target_id));
    }
    case 'symbol': {
      // target_label convention "Name @ path" — search on the name part.
      const needle = String(label).split(' @ ')[0];
      return el('a', {
        class: 'chip', title: 'Find in symbol search (file-level fallback until symbol drill-in lands)',
        href: `#/search?tab=symbols&q=${encodeURIComponent(needle)}`,
      }, rel, el('span', { class: 'mono' }, label));
    }
    case 'memory':
      return el('a', { class: 'chip', title: 'Open the Memories tab', href: '#/search?tab=memories' }, rel, label);
    case 'session':
      // The orchestrator session board — not a #/search?tab=memories
      // fallback, which points at a view that never carries session rows.
      return el('a', {
        class: 'chip', title: 'Open this orchestrator session',
        href: `#/orchestrator/${encodeURIComponent(link.target_id)}`,
      }, rel, label);
    case 'commit': {
      const sha = el('span', { class: 'mono' }, link.target_id);
      const btn = el('button', { class: 'chip', type: 'button', title: 'Copy commit sha' }, rel, sha);
      btn.addEventListener('click', async () => {
        try {
          await navigator.clipboard.writeText(link.target_id);
          sha.textContent = 'copied';
          notify('Commit sha copied.', { variant: 'success', id: 'copy' }); // UX-NOTICES
        } catch {
          sha.textContent = 'copy failed';
          notify('Could not copy the sha.', { variant: 'warning', id: 'copy' }); // UX-NOTICES
        }
        setTimeout(() => { sha.textContent = link.target_id; }, 1200);
      });
      return btn;
    }
    case 'task': {
      // Resolves to the owning PLAN when the target task has one
      // (target_plan_id, from ApiRoutes.cpp) — the flat
      // tasks list is the honest fallback for a parentless todo or an
      // unresolved id, not the default.
      if (!link.target_plan_id) {
        return el('a', { class: 'chip', title: 'Open the tasks view', href: '#/work/tasks' }, rel, label);
      }
      const chip = el('a', {
        class: 'chip', title: 'Open the owning plan',
        href: `#/work/plans/${encodeURIComponent(link.target_plan_id)}`,
      }, rel, label);
      // The breadcrumb click-stack: opts.onPlanJump (workPlanDetail.js
      // only — records "leaving THIS plan via a chip" before the href
      // navigates) runs as a plain click listener, never preventDefault —
      // the href still does the actual navigating, this only leaves a
      // trail behind it.
      if (opts.onPlanJump) chip.addEventListener('click', opts.onPlanJump);
      return chip;
    }
    case 'question':
      // A question renders on its plan's page when it has a plan (target_plan_id, as for a
      // task); a loose question has no page of its own, so the Questions board that lists it is the honest fallback.
      return el('a', {
        class: 'chip', title: link.target_plan_id ? 'Open the plan this question was asked on' : 'Open the Questions board',
        href: link.target_plan_id ? `#/work/plans/${encodeURIComponent(link.target_plan_id)}` : '#/work/questions',
      }, rel, label);
    case 'plan':
      return el('a', { class: 'chip', title: 'Open this plan', href: `#/work/plans/${encodeURIComponent(link.target_id)}` }, rel, label);
    default:
      return el('span', { class: 'chip' }, rel, label);
  }
}

// --- supporting documents ---------------------------------------------------
//
// A plan's links of kind path / file / url whose relation says "a document that belongs to this plan" are listed in the plan
// page's Document section (one line each) and no longer sit in the Summary chip row. ONE place decides which links those are.
export const SUPPORTING_DOC_KINDS = ['path', 'file', 'url'];
export const SUPPORTING_DOC_RELATIONS = ['document', 'draft', 'mockup', 'evidence'];
export const isSupportingDocLink = (l) => !!l && SUPPORTING_DOC_KINDS.includes(l.target_kind) && SUPPORTING_DOC_RELATIONS.includes(l.relation);
export const supportingDocLinks = (links) => (Array.isArray(links) ? links : []).filter(isSupportingDocLink);

// The file name of a supporting document: the last segment of its path (either slash) or, for an address, of its path part.
export function supportingDocName(link) {
  const raw = String(link?.target_label || link?.target_id || '');
  let s = raw;
  if (link?.target_kind === 'url' && !link?.target_label) { try { const u = new URL(raw); s = u.pathname.replace(/\/+$/, '') || u.host; } catch { s = raw; } }
  const last = s.replace(/[\\/]+$/, '').split(/[\\/]/).pop();
  return last || raw;
}

// "Open" of a supporting document: the SAME viewer link the link's chip is (linkChip: viewLink, demoted by watchPathChip when no
// served root holds the path, a repo file with its repo id) — the chip's element, its handlers kept, drawn as a small button.
// A link the viewer cannot open stays a plain muted word carrying the chip's own reason.
export function supportingDocOpen(link, opts = {}) {
  const chip = linkChip(link, opts);
  if (!chip.getAttribute?.('href')) {
    return el('span', { class: 'muted small ppr-sd-na', title: chip.getAttribute?.('title') ?? 'Not openable from here.' }, 'Not openable');
  }
  chip.className = 'btn btn-small ppr-sd-open';
  replace(chip, 'Open');
  return chip;
}

// --- linked memories, rendered inline ---------------------------------------
//
// The first wiki surface: a memory reached via a plan's `produced`/
// `motivated_by` work_link doesn't have to stay a title-only chip out to the
// Memories tab — the API already carries the memory along (target_memory,
// same field names as /api/memories rows), so it renders here as a small
// card. A link whose target_memory is null (out of the viewer's visibility
// scope, or the memory was deleted since) falls back to the plain chip
// linkChip's 'memory' case already draws — never a blank space.

const MEMORY_VISIBILITY_STATUS = { workspace: 'good', private: 'warning' };

// Built on the kit's card(), not a hand-rolled `.card.memory-card` shape.
export function memoryCard(link) {
  const m = link.target_memory;
  if (!m) return linkChip(link);
  const title = link.target_label ?? link.target_id;
  return card({
    title,
    chips: [
      el('span', { class: 'chip-rel' }, link.relation),
      el('span', { class: 'mono' }, m.scope),
      priorityChip(m.importance),
      badge(MEMORY_VISIBILITY_STATUS[m.visibility] ?? 'neutral', m.visibility),
    ],
    body: [
      m.body ? el('div', { class: 'memory-body' }, renderMarkdown(m.body)) : el('div', { class: 'muted' }, '(no body)'),
      el('div', { class: 'muted small' },
        m.author ? `by ${m.author} · ` : '',
        el('span', { title: m.createdAt ?? '' }, fmtAgo(m.createdAt))),
    ],
  });
}

// --- blocks edges, shown on both ends ---------------
//
// The edge is stored once (owner blocks target); the blocked end derives its
// "blocked by" line by scanning the task set it's rendered among.

export function blockEdges(task, allTasks) {
  const byId = new Map(allTasks.map((t) => [t.task_id, t]));
  const blocks = (task.links ?? [])
    .filter((l) => l.relation === 'blocks' && l.target_kind === 'task')
    .map((l) => ({ id: l.target_id, title: byId.get(l.target_id)?.title ?? l.target_label ?? l.target_id }));
  const blockedBy = [];
  for (const other of allTasks) {
    for (const l of other.links ?? []) {
      if (l.relation === 'blocks' && l.target_kind === 'task' && l.target_id === task.task_id) {
        blockedBy.push({ id: other.task_id, title: other.title });
      }
    }
  }
  return { blocks, blockedBy };
}

export function edgeLines(task, allTasks) {
  const { blocks, blockedBy } = blockEdges(task, allTasks);
  return [
    ...blockedBy.map((e) => el('div', { class: 'task-edge task-edge-blocked' },
      'blocked by · ', e.title, ' ', el('span', { class: 'mono muted' }, `(${e.id})`))),
    ...blocks.map((e) => el('div', { class: 'task-edge' },
      'blocks · ', e.title, ' ', el('span', { class: 'mono muted' }, `(${e.id})`))),
  ];
}

// --- the one browser mutation (a PATCH) -------------------------------------
//
// A status <select> per task row. done/cancelled ask for a close_note
// ("what shipped / why cancelled" — the Ledger's what's-left column in
// miniature); blocked without an existing edge asks for a note, since the
// API refuses a bare blocked (blocked_needs_edge). The select snaps back to
// the true status until the PATCH succeeds; `refresh` re-renders the view.
//
// The note prompt is an editableCard() slid in right next to the select
// via startInEdit (see that option's own comment on form.js: this note doesn't
// exist yet, so there's nothing to "view" before the card is born from the
// select's own change event). `patch()` still drives `refresh` — the
// caller's own full local re-render, not a network ctx.refresh() — because
// a status/priority change can move this task in a sorted/filtered list
// (workTasks.js's own SORTS) and change the parent plan's progress meter
// elsewhere on the page; a single-row DOM patch can't reflect that.
// The note a status move needs before the PATCH. done/cancelled ask what shipped / why; deferred
// ALWAYS needs its reason (and what un-parks it); blocked only when no blocks edge exists. null = no note asked.
export function statusNoteRule(next, hasEdge) {
  if (next === 'done') return { required: false, placeholder: 'What shipped?' };
  if (next === 'cancelled') return { required: false, placeholder: 'Why cancelled?' };
  if (next === 'deferred') return { required: true, placeholder: 'Why is it parked, and what un-parks it? (required)' };
  if (next === 'blocked' && !hasEdge) return { required: true, placeholder: 'What blocks it? (required — no blocks edge exists)' };
  return null;
}

// Only an open task can be parked; a parked one is re-opened (back to pending) from its row.
export const canDefer = (task) => OPEN_STATUSES.includes(task.status);
export const canReopen = (task) => task.status === 'deferred';

// The select's extra entry that detaches a task from its plan. It is not a
// status: choosing it asks for a reason, then one PATCH {plan_id: '', close_note} -- the server's own plan move
// (ordinal cleared, status/priority/links/notes and the task's own goal/stage override stay) and the reason as the note.
export const UNBIND_VALUE = '__unbind';
export const UNBIND_LABEL = 'Unbind from plan…';

// "Unbound from plan <title> (<id>, was #<ordinal>): <reason>" -- the note the move leaves on the task.
export function unbindNoteText(task, plan, reason) {
  const title = plan?.title ?? task.plan_id;
  const was = task.ordinal != null ? `, was #${task.ordinal}` : '';
  return `Unbound from plan ${title} (${String(task.plan_id).slice(0, 8)}${was}): ${String(reason).trim()}`;
}

// The goal this task counts for ONLY because its plan gave it one (no own goal override). Detaching drops that
// attribution; a task with its own goal keeps it. null = nothing is lost. goalById is a Map goal_id -> goal (optional).
export function unbindLostGoal(task, plan, goalById) {
  if (task.goal_id) return null;
  const inherited = task.resolved_goal_id ?? plan?.goal_id ?? null;
  if (!inherited) return null;
  return goalById?.get?.(inherited)?.title ?? inherited;
}

export function unbindConfirmText(task, plan, goalById) {
  const lost = unbindLostGoal(task, plan, goalById);
  return `This task leaves "${plan?.title ?? task.plan_id}" and becomes a standalone task; its status, priority, links and notes stay.`
    + (lost ? ` It will no longer count for ${lost}.` : '');
}

// opts: { plan, goalById } -- the owning plan row and a Map of goals, for the prompt's wording. A task with no plan
// gets no unbind entry.
export function statusControl(task, allTasks, refresh, opts = {}) {
  const canUnbind = Boolean(task.plan_id);
  const sel = el('select', { class: 'task-status-select', 'aria-label': `Status of ${task.title}` },
    TASK_STATUSES.map((s) => el('option', { value: s }, s.replace('_', ' '))),
    canUnbind ? el('option', { value: UNBIND_VALUE, class: 'task-unbind-option' }, UNBIND_LABEL) : null);
  sel.value = task.status;
  const noteSlot = el('div', { class: 'status-note-slot' });

  async function patch(body) {
    try {
      await api.patch(`/api/work/tasks/${encodeURIComponent(task.task_id)}`, body);
      notify(body.status ? `Task status set to ${String(body.status).replace('_', ' ')}.`
        : body.plan_id === '' ? 'Task unbound from its plan — it is now a standalone task.' : 'Task saved.', { variant: 'success', id: 'task-save' }); // UX-NOTICES
      await refresh();
      return true;
    } catch (e) {
      sel.value = task.status;
      openModal('Could not update task',
        notice('critical', friendlyMessage(e)));
      return false;
    }
  }

  function change(next) {
    if (next === task.status) return;

    const hasEdge = blockEdges(task, allTasks).blockedBy.length > 0
      || blockEdges(task, allTasks).blocks.length > 0;
    const rule = statusNoteRule(next, hasEdge);
    if (!rule) { patch({ status: next }); return; }
    if (next === 'deferred' && !canDefer(task)) {
      openModal('Could not update task', notice('critical', `A ${task.status} task cannot be deferred — only pending, in progress or blocked.`));
      return;
    }

    function closeCard() { replace(noteSlot); }
    const noteCard = editableCard({
      startInEdit: true,
      renderView: () => null, // never actually shown — closeCard() removes the whole slot instead
      renderEdit: (cancel) => {
        const noteInput = el('textarea', {
          rows: '3',
          placeholder: rule.placeholder,
        });
        const msg = el('div', {});
        const formNode = form(
          [
            el('h3', {}, `Mark "${task.title}" ${next.replace('_', ' ')}`),
            field('Note', noteInput),
            msg,
            el('div', { class: 'form-row' },
              el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save'),
              el('button', { class: 'btn', type: 'button', onclick: () => { closeCard(); cancel(); } }, 'Cancel')),
          ],
          {
            onSubmit: async () => {
              const note = noteInput.value.trim();
              if (rule.required && !note) {
                replace(msg, notice('warning', next === 'deferred'
                  ? 'deferred needs a note: why it is parked and what un-parks it.'
                  : 'blocked needs a blocks edge or a note saying what blocks it.'));
                return;
              }
              const ok = await patch(note ? { status: next, close_note: note } : { status: next });
              if (ok) closeCard();
            },
          });
        formNode.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') { closeCard(); cancel(); } });
        noteInput.focus();
        return formNode;
      },
    });
    noteCard.classList?.add('inset'); // Inside a card the note form is an inset, not a second frame
    replace(noteSlot, noteCard);
  }

  // The reason prompt (required, like deferred's) with the goal-loss wording, then the PATCH.
  function unbind() {
    function closeCard() { replace(noteSlot); }
    const noteCard = editableCard({
      startInEdit: true,
      renderView: () => null, // never shown -- closeCard() removes the slot
      renderEdit: (cancel) => {
        const reasonInput = el('textarea', { rows: '3', placeholder: 'Why does it not belong to this plan? (required)' });
        const msg = el('div', {});
        const formNode = form(
          [
            el('h3', {}, `Unbind "${task.title}" from its plan`),
            el('p', { class: 'muted task-unbind-confirm' }, unbindConfirmText(task, opts.plan, opts.goalById)),
            field('Reason', reasonInput),
            msg,
            el('div', { class: 'form-row' },
              el('button', { class: 'btn btn-primary', type: 'submit' }, 'Unbind'),
              el('button', { class: 'btn', type: 'button', onclick: () => { closeCard(); cancel(); } }, 'Cancel')),
          ],
          {
            onSubmit: async () => {
              const reason = reasonInput.value.trim();
              if (!reason) {
                replace(msg, notice('warning', 'Unbinding needs a reason: why this task does not belong to the plan.'));
                return;
              }
              const ok = await patch({ plan_id: '', close_note: unbindNoteText(task, opts.plan, reason) });
              if (ok) closeCard();
            },
          });
        formNode.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') { closeCard(); cancel(); } });
        reasonInput.focus();
        return formNode;
      },
    });
    noteCard.classList?.add('inset');
    replace(noteSlot, noteCard);
  }

  sel.addEventListener('change', () => {
    const next = sel.value;
    sel.value = task.status; // truth until the PATCH lands
    if (next === UNBIND_VALUE) { unbind(); return; }
    change(next);
  });

  // "Defer…" parks an open task (asks for the reason), "Re-open" brings a parked one back to pending.
  const defer = canDefer(task)
    ? el('button', { class: 'btn btn-small task-defer', type: 'button', title: 'Park this task on purpose, with a reason', onclick: () => change('deferred') }, 'Defer…')
    : null;
  const reopen = canReopen(task)
    ? el('button', { class: 'btn btn-small task-reopen', type: 'button', title: 'Bring this parked task back to pending', onclick: () => change('pending') }, 'Re-open')
    : null;

  return el('span', { class: 'status-control' }, sel, defer, reopen, noteSlot);
}

// --- The edit-history disclosure --------------------------------
//
// Minimal by design (a simple 'edited N times, view history' disclosure;
// don't over-build the UI). A collapsed <details> — nothing renders until the human actually
// wants to see it — listing each field's prior value, newest edit first,
// with who (edited_by is already resolved to a slug server-side, same as
// answered_by/author_id elsewhere — null reads as "operator") and when.
// Shared by plan detail and task rows; a
// question's own copy isn't wired into workQuestionCard.js yet (same
// "minimal read surface" cut — the data is there in its editHistory[]
// whenever that gets built).
export function editHistoryDisclosure(history) {
  if (!history || !history.length) return null;
  const ordered = history.slice().reverse(); // newest first for the reader
  return el('details', { class: 'edit-history' },
    el('summary', { class: 'hint' }, `edited ${history.length} time${history.length === 1 ? '' : 's'} — view history`),
    el('ul', { class: 'edit-history-list' }, ordered.map((entry) => entry.kind === 'note' ? el('li', {},
      // A task's note row: who, when, and the ~80-char preview.
      el('span', { class: 'mono' }, 'note'), ' — ', entry.edited_by ?? 'operator', ', ', fmtAgo(entry.edited_at),
      entry.preview ? `: ${entry.preview}` : '') : el('li', {},
      el('span', { class: 'mono' }, entry.field), ' was ',
      el('span', { class: 'edit-history-old' }, entry.old_value ? `"${entry.old_value}"` : '(empty)'),
      ' — ', entry.edited_by ?? 'operator', ', ', fmtAgo(entry.edited_at)))));
}

// --- the plan-card family, consolidated -------------------------------------
//
// Two independent implementations of "how a plan card looks" drift apart
// (one silently misses the open-question badge the other carries), so there
// is one implementation, built on the kit's
// card(), used by workPlans.js's board, goalDetail.js's full-member cards,
// and goalDetail.js's partial-contributor cards alike. Each caller supplies
// only what actually differs between those three:
//   statusChip — plan status badge, or badge('info','partial') for a
//                partial contributor; goalDetail's cards omit a goal chip
//                (the page is already scoped to one goal) where workPlans's
//                board includes one.
//   tags       — goal/stage/priority/"also X" chips, caller-built (each
//                needs goalById/stageById context this module doesn't have).
//   meter      — the already-computed progress meter node (or a
//                "not decomposed" fallback) — the three callers use three
//                different meters (segmented goalProgressMeter, single-goal
//                resolvedProgressMeter, a partial-subset meter), so this
//                stays the caller's job, not reinvented here.
//   metaLines  — extra body lines (superseded-by, doc path + updated,
//                "N of its tasks staged into this goal").
//   actions    — "Open in tab" (workPlans board) or the edit-mode remove
//                "×" (goalDetail full members) — card()'s own actions row
//                already exempts buttons from a clickable card's onClick,
//                so neither needs its own stopPropagation any more.
//   onClick    — only workPlans's board navigates the whole card; goalDetail
//                never has, its title's own <a> is the only click target.
// questionChip()'s own open-question pill is built in here once, not
// copy-pasted at each call site.
export function planCard(plan, {
  statusChip = null, tags = [], meter = null, metaLines = [], actions = [], onClick = null, showSummary = true,
} = {}) {
  const href = `#/work/plans/${encodeURIComponent(plan.plan_id)}`;
  // The age chip: the same ageChip() the Work pages' task and
  // plan cards and the Going-stale card use; a closed plan reads neutral.
  const chips = [statusChip, ageChip(plan.updated_at, null, { kind: 'plan', status: plan.status }), ...tags, questionChip(plan.open_question_count ?? 0)].filter(Boolean);
  const body = [
    showSummary && plan.summary ? el('div', { class: 'plan-card-summary' }, linkifyText(plan.summary, { fileLink: viewerFileLink })) : null,
    meter,
    ...metaLines,
  ].filter((n) => n != null);
  return card({
    title: el('a', { href }, plan.title),
    chips, actions, body, onClick,
  });
}

// --- one activityRow, not two -----------------------------------------------
//
// workPlans.js's own "Recent activity" accordion and overview.js's merged
// feed each hand-rolled the same `<li class="task-row">` — icon + link +
// meta + relative time — with only overview.js's copy carrying the leading
// icon. `iconName` optional (workPlans's accordion rows already group by
// icon at the accordion-header level, so its own rows never needed one).
export function activityRow(row) {
  return el('li', { class: 'task-row' },
    el('div', { class: 'task-row-head' },
      row.iconName ? icon(row.iconName) : null,
      el('a', { href: row.href }, row.title),
      row.meta ? el('span', { class: 'muted small' }, row.meta) : null),
    el('div', { class: 'muted', title: row.ts ?? '' }, fmtAgo(row.ts)));
}
