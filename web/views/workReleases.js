// SPDX-License-Identifier: AGPL-3.0-or-later
// The Releases board,
// #/work/releases: the goals list as a ladder of releases with stage gates. One .rel card per
// goal in ordinal order (title, version chip, lifecycle, requirements meter, gate strip, landed
// changes) with the stage chip strip under it — passed ✓ green, open ● glowing, locked ○ dashed,
// lane ∥ — each chip a link to that release's Stages page (goalStages.js).
//
// Data: GET /api/work/goals only — the release-shaped rows carry plan_counts, loose_task_counts,
// changeCounts, tipSha/tipNote, gates, reviews and per-stage gates / review (web/mock/work_goals.json
// is the specification). Read per workspace under the one scope (workScope(): one board under a
// workspace or repo scope, one board per workspace under All), like the plans board.
//
// What is a hint, not a button that writes (the dashboard has no route for it):
//   New release — there is no POST /api/work/goals (a release is made with the work tool);
//   Reorder     — there is no reorder route either (ordinals are set with the work tool).
// What is not drawn: a fourth tile ("live daemon", a deploy state). Kaarne records no
// deploy state, so the tile is left out rather than invented (a footnote says so).
//
// The pure helpers at the top (openRelease, redStageGates, releaseGate, releaseHeadline …) are shared
// with the overview line (workOverview.js), the plans board's goal panels (workPlans.js) and the
// side menu's badge (app.js). Server text is agent-authored and untrusted: every string
// goes in through el()'s text nodes.

import { api } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { panelPage, pageHeader } from '../ui/page.js';
import { errorNotice } from '../ui/states.js';
import { hashQuery } from '../ui/util.js';
import { mountPage } from './workPagePanels.js';
import { workScope, loadSections, allSections, withWorkspace, repoHint } from './workScope.js';
import {
  isLane, orderedStages, stageNum, gateStrip, stageGateCounts, verChip, shaChip, lifecycleBadge, tile, isoDay, countsCell, cleanGoals, stageTitle,
} from './releaseParts.js';

// --- pure helpers --------------------------------------------------------------------------------

const byOrdinal = (a, b) => (a.ordinal ?? Infinity) - (b.ordinal ?? Infinity);

// A release's own approval: a goal-level review with the verdict 'approve'.
export const releaseApproved = (goal) => (goal.reviews ?? []).some((r) => r.subjectKind === 'goal' && r.verdict === 'approve');

// The release's gate shaped like a stage's (gates + a review row) so gateStrip / stageGateCounts read it.
export function releaseGate(goal) {
  return { ordinal: goal.ordinal ?? 0, gates: goal.gates ?? [], review: { approved: releaseApproved(goal) } };
}

// "3/7": green rows over all rows (the review is the last one).
export function releaseGateCounts(goal) { return stageGateCounts(releaseGate(goal)); }

// The one release in play of a goal list: the open one of the lowest ordinal.
export const openRelease = (goals) => (goals ?? []).filter((g) => g.lifecycle === 'open').sort(byOrdinal)[0] ?? null;

// The open stages whose gate is not all green — the "red stage gates" of a release.
export function redStages(goal) {
  return (goal.stages ?? []).filter((s) => s.status === 'open').filter((s) => {
    const { green, total } = stageGateCounts(s);
    return green < total;
  });
}
export const redStageGates = (goal) => redStages(goal).length;

// The open stage chip's word: "stage 4 · Worktree Isolation" / "lane · Grinding the Edges".
export function stageWord(stage) { return isLane(stage) ? `lane · ${stageTitle(stage)}` : `stage ${stage.ordinal} · ${stageTitle(stage)}`; }

// The tag, or the title when the goal carries none.
export const releaseName = (goal) => goal.tag || goal.title;

// 'v3.0.0 open · stage 4 of 4 open, lane open · v4.0.0 and v5.0.0 locked'
export function releaseHeadline(goals) {
  const open = openRelease(goals);
  const planned = (goals ?? []).filter((g) => g.lifecycle === 'planned').sort(byOrdinal).map(releaseName);
  const parts = [];
  if (open) {
    parts.push(`${releaseName(open)} open`);
    const ordered = orderedStages(open).filter((s) => !isLane(s));
    const openOrdered = ordered.find((s) => s.status === 'open');
    const stageBits = [];
    if (openOrdered) stageBits.push(`stage ${openOrdered.ordinal} of ${ordered.length} open`);
    if (orderedStages(open).some((s) => isLane(s) && s.status === 'open')) stageBits.push('lane open');
    if (stageBits.length) parts.push(stageBits.join(', '));
  } else {
    parts.push('no release open');
  }
  if (planned.length) parts.push(`${planned.length === 2 ? planned.join(' and ') : planned.join(', ')} locked`);
  return parts.join(' · ');
}

// The overview's line: 'release v3.0.0 — open — 33/38 plans · stage 4 of 4 open · gates 3/7'; null when the
// workspace has no open release carrying a tag (the caller falls back to today's text).
export function releaseLine(goals) {
  const open = openRelease(goals);
  if (!open || !open.tag) return null;
  const pc = open.plan_counts ?? { total: 0, done: 0 };
  const { green, total } = releaseGateCounts(open);
  const ordered = orderedStages(open).filter((s) => !isLane(s));
  const openOrdered = ordered.find((s) => s.status === 'open');
  const bits = [`release ${open.tag} — open — ${pc.done}/${pc.total} plans`];
  if (openOrdered) bits.push(`stage ${openOrdered.ordinal} of ${ordered.length} open`);
  bits.push(`gates ${green}/${total}`);
  return bits.join(' · ');
}

const daysSince = (iso, now) => Math.max(0, Math.floor((now - Date.parse(iso)) / 86400000));

// --- the page ------------------------------------------------------------------------------------

export const NEW_RELEASE_HINT = 'A release is made with the work tool — work(action="goal", title="…", tag="v…", ordinal=…) — there is no dashboard route for it yet.';
export const REORDER_HINT = 'Release ordinals are set with the work tool — there is no reorder route in the dashboard yet.';

// The stage chip's mark: ✓ passed, • open, ○ locked.
export const STAGE_MARK = { passed: '✓', open: '•', planned: '○' };

function stageChips(goal) {
  const stages = orderedStages(goal);
  if (!stages.length) return null;
  const href = `#/work/goals/${encodeURIComponent(goal.goal_id)}/stages`;
  return el('div', { class: 'rel-stages' },
    el('span', { class: 'rel-stages-k' }, 'stages'),
    stages.map((s) => {
      const lane = isLane(s);
      const state = s.status === 'passed' || s.status === 'open' ? s.status : 'planned';
      const mark = STAGE_MARK[state];
      const word = state === 'planned' ? 'locked' : state;
      return el('a', {
        class: `stgchip ${state}${lane ? ' lane' : ''}`, href,
        'aria-label': `${lane ? 'lane' : `stage ${s.ordinal}`} ${s.title} — ${word}`,
        title: `${lane ? 'lane' : `stage ${s.ordinal}`} ${s.title} — ${word} · open the Stages page`,
      }, el('b', {}, stageNum(s)), ` ${s.title} `, el('span', { 'aria-hidden': 'true' }, mark));
    }));
}

// One release card of the ladder. `prev` is the release before it in ordinal order (a planned one "opens when #k releases").
function releaseCard(goal, prev, ctx, now) {
  const life = goal.lifecycle ?? goal.status;
  const pc = goal.plan_counts ?? { total: 0, done: 0 };
  const loose = goal.loose_task_counts;
  const gate = releaseGate(goal);
  const { green, total } = releaseGateCounts(goal);
  const href = `#/work/goals/${encodeURIComponent(goal.goal_id)}`;

  let when = null;
  if (life === 'released') {
    when = el('span', { class: 'rel-when' }, `released ${isoDay(goal.closed_at ?? goal.frozen_at)}${goal.released_sha ? ' · ' : ''}`, shaChip(goal.released_sha));
  } else if (life === 'open' || life === 'frozen') {
    const days = goal.created_at ? daysSince(goal.created_at, now) : null;
    when = el('span', { class: 'rel-when' }, `opened ${isoDay(goal.created_at)}${days != null ? ` · ${days} day${days === 1 ? '' : 's'}` : ''}`);
  } else if (life === 'planned') {
    when = el('span', { class: 'rel-when' }, prev ? `opens when #${prev.ordinal ?? '?'} releases` : 'opens first');
  }

  const strip = gateStrip(gate);
  strip.setAttribute('title', [...(goal.gates ?? []).map((g) => `${g.title}: ${g.state}`), `Release approved: ${releaseApproved(goal) ? 'yes' : 'not yet'}`].join('\n'));
  strip.setAttribute('aria-label', `release gate ${green} of ${total} green`);

  const card = el('article', {
    // The release in play (lifecycle open = status current) wears the orange accent ('current');
    // 'needs' is the stronger glow when one of its open stage gates is red.
    class: `rel ${life}${life === 'open' ? ' current' : ''}${life === 'open' && redStageGates(goal) ? ' needs' : ''}`, 'data-goal': goal.goal_id,
    'aria-label': `${goal.title} — ${life}`,
  },
  el('div', { class: 'rel-top' },
    el('span', { class: 'rel-ord muted' }, `#${goal.ordinal ?? '–'}`),
    el('a', { class: 'ttl', href }, goal.title),
    verChip(goal.tag, life),
    lifecycleBadge(life, { gloss: true }),
    when),
  el('div', { class: 'rel-row' },
    el('span', { class: 'rel-req' }, 'requirements ', countsCell({
      text: `${pc.done}/${pc.total} plans${loose && loose.total ? ` · ${loose.done}/${loose.total} loose tasks` : ''}`,
      pct: Math.round((100 * pc.done) / Math.max(1, pc.total)), done: pc.done >= pc.total && pc.total > 0, title: `${pc.done} / ${pc.total}`, wide: true,
    })),
    el('span', { class: 'rel-gates' }, 'gates ', strip),
    el('span', {}, 'landed changes ', el('b', {}, String(goal.changeCounts?.landed ?? 0)))),
  life !== 'released' && goal.summary ? el('div', { class: 'rel-sum', title: goal.summary }, linkifyText(goal.summary, { fileLink: viewerFileLink })) : null);
  const chips = stageChips(goal);
  if (chips) card.append(chips);
  // A click on the card's own empty space opens the release page; links and buttons inside keep theirs.
  card.addEventListener('click', (ev) => {
    if (ev.target?.closest?.('a, button')) return;
    ctx.navigate(href);
  });
  return card;
}

// The tip card of the open release: the primary tip's sha, the last landed change's title, whether it is attested.
// `openCount` is how many releases are open (any number may be, there is one primary tip).
function tipTile(goal, openCount = goal ? 1 : 0) {
  const gate = (goal?.gates ?? []).find((g) => g.kind === 'tip_attested_full');
  let att;
  if (!gate) att = el('span', { class: 'chip att unknown' }, 'attestation unknown');
  else if (gate.state === 'green') {
    const id = /ga_\w+/.exec(gate.detail ?? '')?.[0];
    const cases = /([\d,]+) cases/.exec(gate.detail ?? '')?.[1];
    att = el('span', { class: 'chip att', title: gate.detail ?? '' }, `✓ ${[id, 'full', cases ? `${cases} cases` : null].filter(Boolean).join(' · ')}`);
  } else if (gate.state === 'red') att = el('span', { class: 'chip att bad', title: gate.detail ?? '' }, '✕ tip not attested');
  else att = el('span', { class: 'chip att unknown', title: gate.detail ?? '' }, 'attestation unknown');
  return el('div', { class: 'car tip' },
    el('div', { class: 'car-label' }, 'Release candidate · the primary tip'),
    el('div', { class: 'car-row' },
      goal?.tipSha ? shaChip(goal.tipSha) : el('b', { class: 'mono muted' }, goal ? 'tip unknown' : 'no open release'),
      goal ? att : null),
    el('div', { class: 'car-sub', title: goal?.tipNote ?? '' }, goal?.tipNote ?? (goal && !goal.tipSha ? 'the primary tip could not be resolved' : '')),
    goal ? el('div', { class: 'car-sub muted' }, `one primary tip, ${openCount} open release${openCount === 1 ? '' : 's'}`) : null);
}

const LEGEND = [
  ['passed', '1 passed ✓', 'gate green, reviewed, closed — its plans may still receive fixes, which re-run the gate'],
  ['open', '2 open •', 'the stage work happens here; its gate is evaluated on read'],
  ['planned', '3 locked ○', 'opens only when the stage before it passes'],
  ['open lane', '∥ lane •', 'no ordinal: runs beside the stages, gates the release, blocks no stage'],
];

function legendBody() {
  return el('div', { class: 'rel-legend' }, LEGEND.map(([cls, chip, why]) => el('div', { class: 'rel-legend-row' },
    el('span', { class: `stgchip ${cls}` }, chip), el('span', { class: 'muted small' }, why))));
}

export async function render(container, ctx) {
  const hq = hashQuery();
  const showDropped = hq.get('retiredGoals') === '1';
  const now = Date.now();
  const scope = workScope();

  let loaded;
  try {
    loaded = await loadSections(scope, async (ws) => ({ goals: cleanGoals(await api.get(withWorkspace('/api/work/goals', ws))) }));
    if (loaded.sections.length && loaded.sections.every((s) => s.error)) throw loaded.sections[0].error;
  } catch (e) {
    replace(container, pageHeader(ctx, { title: 'Releases' }), errorNotice(e));
    return undefined;
  }
  const single = loaded.shape !== 'all';
  const toggleHash = (on) => `#/work/releases${on ? '?retiredGoals=1' : ''}`;

  const msg = el('div', { class: 'rel-msg', role: 'status' });
  const hint = (text) => () => replace(msg, notice('info', text));
  const actions = el('div', { class: 'rel-actions' },
    el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': 'New release', title: 'Contributor — hint only: no dashboard route yet', onclick: hint(NEW_RELEASE_HINT) }, 'New release'),
    el('a', { class: 'btn btn-small', href: '#/work/plans', title: 'The plans board' }, 'Plans board'),
    el('button', { class: 'btn btn-small', type: 'button', 'aria-label': 'Reorder', title: 'Maintainer — hint only: no reorder route yet', onclick: hint(REORDER_HINT) }, 'Reorder'));

  function buildBoard(sec, { withHeader }) {
    const goals = [...(sec.data?.goals ?? [])].sort(byOrdinal);
    const open = openRelease(goals);
    const shown = goals.filter((g) => showDropped || g.status !== 'dropped');
    const dropped = goals.length - goals.filter((g) => g.status !== 'dropped').length;
    const headline = releaseHeadline(goals);

    const stages = open ? orderedStages(open) : [];
    const ordered = stages.filter((s) => !isLane(s));
    const passed = ordered.filter((s) => s.status === 'passed').length;
    const openOnes = stages.filter((s) => s.status === 'open');
    const reds = open ? redStages(open) : [];

    const tiles = [tipTile(open, goals.filter((g) => g.lifecycle === 'open').length)];
    tiles.push(open
      ? tile(`${releaseName(open)} · stages`, `${passed}/${ordered.length}`,
        ['passed', ...openOnes.map((s) => `${isLane(s) ? 'lane' : `stage ${s.ordinal}`} ${s.title} open`)].join(' · '),
        { href: `#/work/goals/${encodeURIComponent(open.goal_id)}/stages` })
      : tile('Stages', '—', 'no open release'));
    tiles.push(tile('Stage gates red', reds.length,
      reds.map((s) => { const c = stageGateCounts(s); return `${isLane(s) ? 'lane' : `stage ${s.ordinal}`}: ${c.total - c.green} of ${c.total} not green`; }).join(' · ') || 'none open',
      { needs: reds.length > 0 }));

    const ladder = el('div', { class: 'rel-ladder' }, shown.length
      ? shown.map((g, i) => releaseCard(g, shown.slice(0, i).reverse().find((x) => x.status !== 'dropped') ?? null, ctx, now))
      : el('p', { class: 'muted small' }, 'No releases yet — a release is a goal with a tag.'));
    const toggle = el('label', { class: 'check' }, el('input', { type: 'checkbox', checked: showDropped }),
      `Show dropped releases${dropped ? ` (${dropped})` : ''}`);
    toggle.querySelector('input').addEventListener('change', (e) => ctx.navigate(toggleHash(e.target.checked)));

    const page = panelPage({
      ctx, key: single ? 'work-releases' : `work-releases-${sec.slug}`, v2: true,
      header: withHeader ? { crumbs: [{ label: 'Work', onClick: () => ctx.navigate('#/work') }, { label: 'Releases' }], title: 'Releases', sub: headline } : null,
      panels: [
        { id: 'ladder', title: 'Ladder', icon: 'flag', keepMounted: true, noHide: true, mount(body) { replace(body, ladder); } },
        { id: 'legend', title: 'How a stage gate reads', icon: 'clipboard', mount(body) { replace(body, legendBody()); } },
      ],
    });
    page.element.classList.add('rel-page', 'releases-page');
    page.setSummary('ladder', 'release → stages → gates; a release releases when every stage passed and its own checks are green');
    if (reds.length) page.setBadge('ladder', { tone: 'critical', count: reds.length });
    page.setSummary('legend', 'the legend for the strip above');

    const hero = el('div', { class: 'rel-hero' }, tiles);
    const bar = page.element.childNodes[withHeader ? 1 : 0];
    const lead = [withHeader ? actions : null, withHeader ? msg : null, withHeader ? null : el('p', { class: 'muted small' }, headline), hero, toggle].filter(Boolean);
    for (const node of lead) page.element.insertBefore(node, bar);
    page.element.append(el('div', { class: 'rel-foot' },
      el('span', {}, 'a locked stage reads dashed · click a stage chip → the Stages page'),
      el('span', {}, 'the mock-up\'s fourth tile (live daemon / deploy state) is not drawn — kaarne records no deploy state')));
    return page;
  }

  if (single) {
    const page = buildBoard(loaded.sections[0], { withHeader: true });
    const hintRow = repoHint(scope);
    if (hintRow) page.element.insertBefore(hintRow, page.element.childNodes[1] ?? null);
    return mountPage(container, page);
  }
  const sections = allSections(loaded, {
    isEmpty: (d) => !d.goals.length,
    build: (sec) => { const page = buildBoard(sec, { withHeader: false }); return { element: page.element, destroy: () => page.destroy() }; },
  });
  const root = el('div', { class: 'work-ws-page' }, pageHeader(ctx, { title: 'Releases', sub: 'every workspace\'s releases, one board each' }), actions, msg, sections.element);
  return mountPage(container, { element: root, destroy: () => sections.destroy() });
}
