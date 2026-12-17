// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE header of a chart node in the "Group by → Org chart"
// ordering, plus the two lines that sit above a chart's nodes. DOM builders only: no fetch, no storage, no
// state. The Cockpit tree (boardTree.js) draws them now; the Graph's regions and the Agent sessions table reuse them.
//
//   orgGroupHead(group, opts?) -> div.org-ghead
//     group   a NodeGroup of boardOrgGroups.groupByOrg (a chart node, or the Unassigned group: node === null).
//     opts    folded      the node's rows are hidden (the chevron points right, a "… folded" slot says how many)
//             onToggle()  given: the chevron is a button (aria-expanded); absent: an inert glyph (an empty node has
//                         nothing to unfold: a node nobody sits on is shown, folded)
//             inertMark   default true; false (the Graph's regions): with no onToggle the head carries NO chevron at
//                         all, so nothing on it promises a fold that is not there. The tree and the table keep the glyph.
//             needs       how many of the node's sessions need the user (named on a folded head, so a fold hides none)
//             titleOf(id) the title of another chart node (for "≤ 3 per Overseer", "launch needs Chief OK"); default: the id
//     Slots, left to right: chevron · title · policy key · the chips (stop line, sleeping / launching / unbound, per-parent,
//     variant share, launch-needs-OK, "N to rule", "nobody on this node") · the budget bar · the slot strip · live / max.
//     The sleeping chip reads "☾ N sleeping · M ready" from the node's rows (counts.asleep / ready) when one sleeps
//     there, else the daemon's "☾ N sleeping"; "N to rule" = counts.toRule (the open questions ruled_by the node).
//   orgChartLine(chartGroup, opts?) -> div.org-gline   workspace · chart name · mode · revision · sessions · "Organisation"
//     opts    onOpen(chartGroup)  called on a click of the Organisation link (the board points the scope at that workspace)
//   orgUserBand(chartGroup) -> div.org-guser | null    the chart's user node: the top of every chart (null: no document);
//                                                      ends in "N waiting for you" (user.toRule) when N > 0
//
// Reuse of orgChart.js (the Organisation page): chip() and fmtTokens() are imported; the slot plan and the budget use arrive
// computed on the group (boardOrgGroups calls orgChart's slotPlan / budgetUse). The strip and the bar are drawn here with the
// page's own classes (.org-slots / .org-slot-<kind>, .org-bar / .org-bar-fill / .org-bar-<level>), because orgChart.js keeps
// its slotStrip() / budgetBar() module-private.
//
// Long titles: every text slot is ONE line that ends in "…" (style.css GRAPH-BY-ORG) and carries its
// full text in a title attribute. The head itself may wrap its slots onto a second line; a slot never wraps its own text.
// CSP: no style strings — the bar's width goes through the CSSOM.

import { el } from '../dom.js';
import { chip, fmtTokens } from './orgChart.js';
import { ORG_PAGE_HASH, chartHref } from './orgChartPicker.js';

const sessionWord = (n) => `${n} session${n === 1 ? '' : 's'}`;

// One text slot: one line, the full text in the title.
function slot(cls, text, title = text) {
  return el('span', { class: `org-ghead-slot ${cls}`, title }, text);
}

// A chip that is a slot. Its title always STARTS with its full text (a chip cut by the ellipsis stays readable), then says more.
function slotChip(text, kind, more = '') {
  return chip(text, kind, more ? `${text} — ${more}` : text);
}

function slotStrip(plan, title) {
  const wrap = el('span', { class: 'org-slots org-ghead-slots', role: 'img', 'aria-label': title, title });
  for (const kind of plan.slots) wrap.append(el('i', { class: `org-slot org-slot-${kind}` }));
  if (plan.truncated) wrap.append(el('span', { class: 'org-slot-more' }, `+${plan.max - plan.slots.length}`));
  return wrap;
}

const BUDGET_WORD = { ok: '', warn: ' — past the warn share', refuse: ' — at the refuse share: launches under this node are refused' };

function budgetSlot(use) {
  const fill = el('span', { class: `org-bar-fill org-bar-${use.level}` });
  fill.style.width = `${use.pct}%`;
  const text = `Σ ${fmtTokens(use.used)} / ${fmtTokens(use.limit)}`;
  const full = `${text} — token budget today: ${fmtTokens(use.used)} of ${fmtTokens(use.limit)} (${use.pct} %)${use.per === 'session' ? ', the busiest session' : ''}${BUDGET_WORD[use.level] ?? ''}`;
  return el('span', { class: `org-ghead-budget org-ghead-budget-${use.level}`, title: full },
    el('span', { class: 'org-ghead-slot org-ghead-budget-text' }, text),
    el('span', { class: 'org-bar', role: 'progressbar', 'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-valuenow': String(use.pct), 'aria-label': 'Token budget used today' }, fill),
    el('span', { class: 'org-ghead-budget-pct' }, `${use.pct} %`));
}

function chevron(folded, onToggle, inertMark = true) {
  if (!onToggle) return inertMark ? el('span', { class: 'org-ghead-chev', 'aria-hidden': 'true' }, '▸') : null;
  return el('button', {
    class: 'org-ghead-chev', type: 'button', 'aria-expanded': folded ? 'false' : 'true',
    title: folded ? 'Show the sessions on this node' : 'Hide the sessions on this node',
    onclick: (ev) => { ev.preventDefault?.(); onToggle(); },
  }, folded ? '▸' : '▾');
}

// The chips of a chart node, in the order they are drawn.
function nodeChips(g, titleOf) {
  const n = g.node;
  const c = g.counts;
  const out = [];
  if (n.stopLaunchingAt != null && n.stopLaunchingAt < n.maxLive) out.push(slotChip(`launches stop at ${n.stopLaunchingAt}`, 'warn', `the chart stops launching here; the slots up to ${n.maxLive} are reserved`));
  // The sleepers among the node's rows and the ready events held for them; with none on screen, the
  // daemon's count as before (a sleeper of another scope, or the filter)
  if (c.asleep > 0) {
    out.push(slotChip(`☾ ${c.asleep} sleeping · ${c.ready ?? 0} ready`, 'neutral',
      `a sleeping session holds its slot; ${c.ready ?? 0} event${c.ready === 1 ? ' waits' : 's wait'} to wake ${c.asleep === 1 ? 'it' : 'them'} (the Wake button is on the card)`));
  } else if (c.sleeping > 0) out.push(slotChip(`☾ ${c.sleeping} sleeping`, 'neutral', 'a sleeping session holds its slot'));
  if (c.launching > 0) out.push(slotChip(`${c.launching} launching`, 'info'));
  if (c.unbound > 0) out.push(slotChip(`${c.unbound} from before the chart`, 'neutral', `launched before the chart: the launch gate counts ${c.unbound === 1 ? 'it' : 'them'} on this node`));
  if (n.maxPerParent != null) out.push(slotChip(`≤ ${n.maxPerParent} per ${titleOf(n.reportsTo)}`, 'neutral', `at most ${n.maxPerParent} under one ${titleOf(n.reportsTo)}`));
  for (const v of n.variants ?? []) {
    if (v.maxShare != null) out.push(slotChip(`${v.key} ≤ ${Math.round(v.maxShare * 100)} %`, v.key === 'codex' ? 'codex' : 'neutral', `variant ${v.key} is at most ${Math.round(v.maxShare * 100)} % of this node's live sessions`));
  }
  if (n.launchNeedsOkFrom) out.push(slotChip(`launch needs ${titleOf(n.launchNeedsOkFrom)} OK`, 'info', `a launch on this node needs the OK of ${titleOf(n.launchNeedsOkFrom)}`));
  // The open questions this node rules (their ruled_by)
  if (c.toRule > 0) out.push(slotChip(`${c.toRule} to rule`, 'info', `${c.toRule} open question${c.toRule === 1 ? ' is' : 's are'} ruled by this node (by its tier and the chart's question classes)`));
  // A node with no row here: nobody sits on it — or the daemon counts sessions on it that are not among the rows on screen
  // (another scope, the filter, a quick chat), and then the head says that instead of "nobody".
  // The ended sessions the "Hide ended" toggle left out of this node; an empty node with some says that
  // instead of "nobody on this node".
  if (c.hidden > 0) out.push(slotChip(`${c.hidden} hidden`, 'neutral', `${c.hidden} ended (killed or exited) session${c.hidden === 1 ? ' is' : 's are'} left out of this node by the "Hide ended" toggle`));
  if (g.empty) {
    const held = g.slots.held;
    if (held > 0) {
      out.push(slotChip(`${held} not shown here`, 'neutral', `the daemon counts ${held} on this node; ${held === 1 ? 'it is' : 'they are'} not among the sessions on this board (the scope, the filter, or a quick chat)`));
    } else if (!(c.hidden > 0)) out.push(slotChip('nobody on this node', 'neutral'));
  }
  return out;
}

export function orgGroupHead(g, opts = {}) {
  const { folded = false, onToggle = null, needs = 0, titleOf = (id) => id, inertMark = true } = opts;
  const n = g.node;
  const shown = g.entries.length;
  const cls = ['org-ghead'];
  let parts;
  if (!n) {
    cls.push('org-ghead-unassigned');
    parts = [
      slot('org-ghead-title', 'Unassigned'),
      slot('org-ghead-policy', 'no chart node fits'),
      slotChip('tagged, never refused', 'info', 'a launch the chart has no node for is tagged unassigned and allowed'),
    ];
  } else {
    if (g.empty) cls.push('org-ghead-empty');
    if (g.over.cap) cls.push('org-ghead-over');
    parts = [
      slot('org-ghead-title', n.title || n.id),
      slot('org-ghead-policy', n.policy ?? '', `policy ${n.policy ?? '—'} · node ${n.id}`),
      ...nodeChips(g, titleOf),
      g.budget ? budgetSlot(g.budget) : null,
    ];
  }
  if (folded && shown) parts.push(slot('org-ghead-fold', `${sessionWord(shown)} folded${needs ? ` · ${needs} need you` : ''}`));
  if (n) {
    const c = g.counts;
    const held = g.slots.held;
    const say = `${c.live} live · ${c.sleeping} sleeping · ${c.launching} launching of max ${g.slots.max}${g.over.cap ? ' — over the cap' : ''}`;
    // the strip and its number are ONE unit at the header's right end: when the header wraps, they wrap together
    parts.push(el('span', { class: 'org-ghead-held' },
      slotStrip(g.slots, `${held} of ${g.slots.max} slots held`),
      el('span', { class: 'org-ghead-count', title: say }, `${held} / ${g.slots.max}`)));
  } else {
    parts.push(el('span', { class: 'org-ghead-count', title: `${sessionWord(shown)} on no chart node` }, String(shown)));
  }
  const head = el('div', { class: cls.join(' ') }, chevron(folded, onToggle, inertMark), parts);
  head.dataset.node = n ? n.id : 'unassigned';
  return head;
}

export function orgChartLine(group, opts = {}) {
  const name = group.chart?.name ?? '';
  const mode = group.document?.enforcement ?? group.chart?.enforcement;
  const rev = group.chart?.latestRevision;
  const link = el('a', {
    class: 'org-gline-link', href: chartHref(ORG_PAGE_HASH, name), title: `Open ${name} on the Organisation page`,
    onclick: () => opts.onOpen?.(group),
  }, 'Organisation');
  return el('div', { class: 'org-gline' },
    slot('org-gline-ws', group.workspaceSlug ?? '(unknown workspace)'),
    slot('org-gline-name', name, `org chart ${name}`),
    mode ? slotChip(mode === 'advise' ? 'advise' : 'enforce', mode === 'advise' ? 'info' : 'warn', mode === 'advise' ? 'the chart warns, it refuses nothing' : 'the chart refuses a launch over a cap') : null,
    rev != null ? slotChip(`rev ${rev}`, 'neutral', 'the newest revision governs') : null,
    el('span', { class: 'org-gline-count' }, sessionWord(group.count)),
    link);
}

export function orgUserBand(group) {
  const u = group.user;
  if (!u) return null;
  const who = u.principal || u.id;
  return el('div', { class: 'org-guser' },
    slotChip('you', 'user', 'the user node, the top of the chart'),
    slot('org-guser-name', who, `${who} — the user node (${u.id})`),
    slotChip('rules tier 3 · always', 'crit', 'tier 3 never leaves the user node'),
    (u.rules ?? []).includes('tier2') ? slotChip('rules tier 2 here too', 'info', 'tier 2 questions are ruled by the user in this chart') : null,
    u.toRule > 0 ? waitingChip(u.toRule) : null);
}

// The open questions the user rules, at the band's end.
function waitingChip(n) {
  const c = slotChip(`${n} waiting for you`, 'user', `${n} open question${n === 1 ? ' is' : 's are'} yours to rule (ruled_by you, tier 3 always)`);
  c.classList.add('org-guser-waiting');
  return c;
}
