// SPDX-License-Identifier: AGPL-3.0-or-later
// The DOM of the Plans ladder, drawn from workPlansModel.js. The
// markup and the class names are the mock-up's (mock-up plans-B); the CSS is style.css's "PLANS-LADDER" block.
//
//   .rc-grid                         one column of release cards (nothing is paged)
//     section.panel.rc               a release card: .panel-header.rc-head (STICKY: tag, lifecycle, gate strip, open stage,
//                                    plans done, the open-question badge, View) and .panel-body.rc-b
//       .sec                         a stage section (or the release's loose plans)
//         button.sec-h               STICKY under the release header: number, title, passed / open / planned word, counts, bar
//         .sec-rows                  30px plan rows (.member.pl), the "show N more" row, the "▸ N done plans" fold
//
// Every control is a real <button>; the fold state lives in the model's ladder state, a click calls deps.repaint() (the page
// draws the grid again from the same data — the cards are keyed by release, so nothing is added or removed by a click).
// Server strings (titles) go in through el() text nodes.

import { el } from '../dom.js';
import { ageChip } from '../ui/chips.js';
import {
  planCounts, planCountsLabel, isoDay, stageState, verChip, lifecycleBadge, gateStrip, canWriteGoal,
} from './releaseParts.js';
import { openRelease, releaseGate, releaseGateCounts, stageWord, releaseName } from './workReleases.js';
import { goalStatusBadge, planStatusBadge } from './workShared.js';
import {
  STEP, NO_RELEASE, isReleaseOpen, isStageOpen, sectionView, isRetiredPlan, isOpenPlan,
} from './workPlansModel.js';

const planHref = (p) => `#/work/plans/${encodeURIComponent(p.plan_id)}`;

function meter(pct, done, title) {
  const fill = el('div', { class: 'meter-fill' });
  fill.style.width = `${Math.max(0, Math.min(100, pct))}%`;
  return el('span', { class: `meter${done ? ' done' : ''}`, title }, fill);
}

// One plan row: the member row of the Stages page — mark · title · [chips] · bar + counts.
export function planRow(plan, { stage = null, openQuestions = 0, bind = null } = {}) {
  const c = planCounts(plan);
  const retired = isRetiredPlan(plan);
  const label = planCountsLabel(c);
  const none = c.total === 0;
  const extras = [];
  if (stage) {
    extras.push(el('span', {
      class: `stgchip pl-stage${stageState(stage) === 'passed' ? ' passed' : ''}${stage.ordinal == null ? ' lane' : ''}`,
      title: `stage: ${stage.title}`,
    }, stage.title));
  }
  if (openQuestions > 0) {
    extras.push(el('span', { class: 'badge badge-warning pl-q', title: `${openQuestions} open question${openQuestions === 1 ? '' : 's'}` },
      el('span', { class: 'badge-glyph', 'aria-hidden': 'true' }, '⚠'), String(openQuestions)));
  }
  if (isOpenPlan(plan) && c.complete && !none) {
    extras.push(el('span', { class: 'badge badge-good pl-q', title: 'all tasks resolved — close it (one act, refused while questions are open)' }, 'close it'));
  }
  // The stale-work signal: an OPEN plan wears the shared age chip; a done / retired one is history.
  if (isOpenPlan(plan)) {
    const age = ageChip(plan.updated_at, null, { kind: 'plan', status: plan.status });
    if (age) { age.classList.add('pl-age'); extras.push(age); }
  }
  // An unpromoted plan wears its status next to the title, so it is seen among the open ones.
  if (plan.status === 'draft') extras.unshift(planStatusBadge('draft'));
  if (bind) extras.push(bind);
  return el('div', { class: `member pl${retired ? ' retired' : ''}`, 'data-plan-id': plan.plan_id },
    el('span', { class: `mk${c.complete && !retired ? ' done' : ''}`, 'aria-hidden': 'true' }, retired ? '–' : c.complete ? '✓' : '…'),
    el('span', { class: 't', title: plan.title }, el('a', { href: planHref(plan) }, plan.title)),
    el('span', { class: 'pl-x' }, extras),
    el('span', { class: 'r pl-r' },
      none ? null : meter(c.complete ? 100 : Math.round((100 * c.resolved) / Math.max(1, c.total)), c.complete,
        `${c.done} done · ${c.cancelled} cancelled${c.deferred > 0 ? ` · ${c.deferred} deferred` : ''} · ${c.open} open (${c.total} tasks)`),
      el('span', { class: 'pl-n' }, none ? 'not decomposed' : label.text, label.muted ? el('span', { class: 'muted' }, label.muted) : null)));
}

function moreRow(key, left, deps) {
  return el('div', { class: 'more-row' },
    el('button', {
      class: 'more', type: 'button', 'data-more': key,
      onclick: () => { deps.state.moreOf(key, left); deps.repaint(); },
    }, el('span', {}, `⌄ show ${Math.min(STEP, left)} more`), el('small', {}, `${left} left`)),
    el('button', {
      class: 'more-all', type: 'button', 'data-more-all': key, 'aria-label': `show all ${left} remaining`,
      onclick: () => { deps.state.showAll(key); deps.repaint(); },
    }, 'show all'));
}

// The rows of one section: STEP main rows (+ more), then the done fold (+ its rows, + more).
function sectionRows(key, plans, o, deps) {
  const v = sectionView({ key, plans, status: deps.f.status, state: deps.state, keepFolded: o.keepFolded });
  const rowOf = (p) => planRow(p, {
    stage: o.stageChip ? o.stageOf(p) : null,
    openQuestions: deps.openByPlan.get(p.plan_id) ?? 0,
    bind: o.bind ? deps.bindButton(p) : null,
  });
  const nodes = v.shown.map(rowOf);
  if (v.left > 0) nodes.push(moreRow(key, v.left, deps));
  if (v.fold) {
    const f = v.fold;
    nodes.push(el('button', {
      class: `fold${f.open ? ' on' : ''}`, type: 'button', 'data-fold': key, 'aria-expanded': String(f.open),
      onclick: () => { deps.state.done[key] = !f.open; deps.repaint(); },
    }, el('span', { class: 'ch', 'aria-hidden': 'true' }, '▸'), `${f.count} done plan${f.count === 1 ? '' : 's'}`,
    el('small', {}, f.open ? 'hide' : 'shown on demand')));
    if (f.open) {
      nodes.push(...f.shown.map(rowOf));
      if (f.left > 0) nodes.push(moreRow(`${key}/done`, f.left, deps));
    }
  }
  if (!nodes.length) nodes.push(el('div', { class: 'rc-empty' }, 'no plans match'));
  return { nodes, view: v };
}

function stageWordChip(stage) {
  const st = stageState(stage);
  if (st === 'passed') return el('span', { class: 'stgchip passed' }, `✓ passed ${isoDay(stage.passedAt ?? stage.closed_at)}`.trim());
  if (st === 'open') return el('span', { class: `stgchip open${stage.ordinal == null ? ' lane' : ''}` }, 'open ●');
  return el('span', { class: 'stgchip planned' }, 'planned');
}

function stageSection(card, sec, o, deps) {
  const open = isStageOpen(sec, deps.f, deps.state);
  const { nodes, view } = sectionRows(sec.key, sec.plans, { ...o, keepFolded: stageState(sec.stage) === 'passed' }, deps);
  const pct = view.total ? Math.round((100 * view.done) / view.total) : 0;
  const head = el('button', {
    class: `sec-h surf-head${stageState(sec.stage) === 'passed' ? ' passed' : ''}`, type: 'button', 'data-sec': sec.key, // .surf-head: the card's header line
    'aria-expanded': String(open), 'aria-label': `${sec.stage.ordinal == null ? 'lane' : `stage ${sec.stage.ordinal}`} ${sec.stage.title}, ${view.open} open, ${view.done} done`,
    onclick: () => { deps.state.sec[sec.key] = !open; deps.repaint(); },
  },
  el('span', { class: 'panel-chevron', 'aria-hidden': 'true' }, '▸'),
  el('span', { class: 'sec-n', 'aria-hidden': 'true' }, sec.stage.ordinal == null ? '∥' : String(sec.stage.ordinal)),
  el('span', { class: 'sec-t' }, sec.stage.title),
  stageWordChip(sec.stage),
  el('span', { class: 'sec-c' }, view.open ? [el('b', {}, String(view.open)), ' open · '] : null, `${view.done} done`),
  meter(pct, view.total > 0 && view.done === view.total, `${view.done} of ${view.total} plans done`));
  // UX-UPLIFT-V2 S2: a stage section is a card (.surf) under its release heading; .sec-h is its header line
  return el('div', { class: 'sec surf', 'data-sec-box': sec.key }, head, open ? el('div', { class: 'sec-rows' }, nodes) : null);
}

function releaseBody(card, deps) {
  const { f } = deps;
  const stageOf = (p) => card.goal && (card.goal.stages ?? []).find((s) => s.stage_id === card.stageOf.get(p.plan_id)) || null;
  const o = { bind: card.key === NO_RELEASE && !!deps.bindTo, stageOf };
  // group by Release (or a release without stages): one flat section, the stage as a chip on each row
  if (f.group === 'release' || !card.stages.length) {
    const { nodes } = sectionRows(`${card.key}/*`, card.base, { ...o, stageChip: f.group === 'release' }, deps);
    return el('div', { class: 'sec-rows surf' }, nodes); // UX-UPLIFT-V2 S2: one flat section = one leaf card of rows
  }
  const out = card.stages.map((sec) => stageSection(card, sec, o, deps));
  if (card.loose.length) {
    out.push(el('div', { class: 'sec surf' }, el('div', { class: 'sec-rows' }, sectionRows(`${card.key}/-`, card.loose, o, deps).nodes)));
  }
  return out;
}

function releaseSummary(card, deps) {
  const { goal } = card;
  const pct = card.total ? Math.round((100 * card.done) / card.total) : 0;
  if (!goal) {
    const bindTo = deps.bindTo;
    return el('span', { class: 'rel-sum-head' }, el('span', { class: 'muted' },
      `${card.open} open · no release yet${bindTo ? ` — bind a plan to ${releaseName(bindTo)}, the open one` : ' (no release is open to bind to)'}`));
  }
  const prog = el('span', { class: 'rc-prog' }, meter(pct, card.total > 0 && pct === 100, `${card.done} of ${card.total} plans done`), `${card.done}/${card.total} plans done`);
  if (!goal.tag) return el('span', { class: 'rel-sum-head' }, goalStatusBadge(goal.status), ' ', prog);
  const stages = (goal.stages ?? []).filter((s) => s.status === 'open');
  const { green, total } = releaseGateCounts(goal);
  const strip = gateStrip(releaseGate(goal));
  strip.setAttribute('aria-label', `release gate ${green} of ${total} green`);
  return el('span', { class: 'rel-sum-head' },
    verChip(goal.tag, goal.lifecycle), ' ', lifecycleBadge(goal.lifecycle ?? goal.status), ' ', strip,
    stages.map((s) => el('span', { class: `stgchip open${s.ordinal == null ? ' lane' : ''}`, title: 'the open stage' }, stageWord(s), ' ●')),
    ' ', prog);
}

function releaseCard(card, deps) {
  const open = isReleaseOpen(card, deps.f, deps.state);
  const name = card.goal ? card.goal.title : 'No release';
  // UX-UPLIFT-V2 S2: .head-sticky = the generic hook for a sticky L1 heading under the card system (style.css V2-BASE)
  const header = el('div', { class: 'panel-header rc-head head-sticky' },
    el('button', {
      class: 'panel-header-toggle', type: 'button', 'aria-expanded': String(open), 'data-toggle': card.key,
      onclick: () => { deps.state.rel[card.key] = !open; deps.repaint(); },
    }, el('span', { class: 'panel-chevron', 'aria-hidden': 'true' }, '▸'), el('span', { class: 'panel-title' }, name)),
    el('span', { class: 'panel-badge-slot' }, card.openQuestions > 0
      ? el('span', { class: 'panel-badge panel-badge-warning', title: `${card.openQuestions} open question${card.openQuestions === 1 ? '' : 's'}` },
        el('span', { class: 'panel-badge-dot', 'aria-hidden': 'true' }), String(card.openQuestions))
      : null),
    el('span', { class: 'panel-actions' }, card.goal
      ? el('a', { class: 'btn btn-small', href: `#/work/goals/${encodeURIComponent(card.goal.goal_id)}`, title: `Open ${name}` }, 'View') : null),
    el('span', { class: 'panel-summary' }, releaseSummary(card, deps)));
  return el('section', { class: 'panel rc', 'data-card': card.key, 'data-state': open ? 'expanded' : 'collapsed' },
    header, el('div', { class: 'panel-body rc-b' }, open ? releaseBody(card, deps) : null));
}

// The dashed line under the cards: the released releases are not on the board until asked for.
function releasedLine(model, deps) {
  const { goals, plans } = model.releasedHidden;
  if (!goals.length) return null;
  const done = plans.filter((p) => !isRetiredPlan(p));
  const finished = done.filter((p) => planCounts(p).complete).length;
  return el('div', { class: 'rc-released' },
    goals.map((g) => verChip(g.tag, 'released')),
    el('span', {}, `Released · ${finished}/${done.length} plans done · hidden`),
    el('button', { class: 'btn btn-small', type: 'button', 'data-show-released': '1', onclick: () => deps.showReleased() }, 'Show'));
}

// renderLadder(model, deps) -> .rc-grid
//   deps: { f, state, openByPlan, ctx, goals, repaint(), showReleased(), bindPlan(plan), bindMsg }
export function renderLadder(model, deps) {
  const bindTo = openRelease(deps.goals);
  const can = bindTo ? canWriteGoal(deps.ctx, bindTo) : false;
  const bindButton = (plan) => el('button', {
    class: 'btn btn-small pl-bind', type: 'button', 'aria-label': `Bind ${plan.title} to ${releaseName(bindTo)}`,
    disabled: !can, title: can ? `Bind this plan to the open release ${releaseName(bindTo)} (Maintainer)` : 'Needs a Maintainer',
    onclick: () => deps.bindPlan(plan, bindTo),
  }, `bind → ${releaseName(bindTo)}`);
  const full = { ...deps, bindTo, bindButton };
  const grid = el('div', { class: 'rc-grid', 'data-ladder': '1' },
    deps.bindMsg,
    model.cards.map((card) => releaseCard(card, full)),
    deps.f.release === 'all' ? releasedLine(model, full) : null);
  return grid;
}
