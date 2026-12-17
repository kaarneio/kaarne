// SPDX-License-Identifier: AGPL-3.0-or-later
// THE filter bar of the three Work list
// pages: one component, one anatomy, one set of URL keys:
//
//   [status tabs with live counts] [Release] [Stage] [Plan — Tasks and Questions] [search] [Group — Plans]
//   [extras] [Sort]  ........ Clear         (and, under the bar, one removable chip per narrowing filter)
//
// Only the tabs differ per page; every other slot is the same control in the same place with the same URL key.
// The state rides the URL (?status=&release=&stage=&plan=&q=&sort=&group=, only what differs from the default), so a
// reload, a copied link and the back button agree with the screen. The page repaints IN PLACE on a change and rewrites
// the address with replaceHash (no hashchange, no refetch); this module owns neither the data nor the repaint:
//
//   parseFilter(query, spec)              URL -> state
//   filterHash(query, state, path?)       state -> the hash (every param the bar does not own is kept: ?scope=…)
//   createFilterBar({ … onChange })       -> { element, chips, state, update({ options, counts, state? }) }
//
// Legacy links keep working: ?filter= is read as ?status= (Plans' old current/active mean Open, draft the Drafts tab), ?goal= as
// ?release=. The old ?retiredGoals / ?planPage / ?goalPage are dropped on the next write (there is no paging any more).
//
// Kit-ish: dom.js only. Untrusted strings (plan, stage and release titles) go in through el() text nodes.

import { el, replace } from '../dom.js';
import { routeHash } from '../ui/tabRoute.js';

export const FILTER_DEFAULTS = Object.freeze({ status: 'open', release: 'all', stage: 'any', plan: 'all', q: '', sort: 'smart', group: 'stage' });
export const FILTER_KEYS = Object.freeze(Object.keys(FILTER_DEFAULTS));
const LEGACY_KEYS = ['filter', 'goal', 'retiredGoals', 'planPage', 'goalPage'];

// Plans' old filter keys, read as the new status tabs (the old Draft filter is the Drafts tab again: ?filter=draft -> ?status=draft).
export const LEGACY_PLAN_STATUS = Object.freeze({ current: 'open', active: 'open' });

// The Release values that are not one release: a stage can only be picked inside a single release.
export const NO_STAGE_RELEASES = Object.freeze(['all', 'none', 'released']);

// spec: { tabs:[{key,label}], sorts:[{key,label}], groups?:[{key,label}], legacyStatus?:{old:new} }
export function parseFilter(query, spec) {
  const q = query instanceof URLSearchParams ? query : new URLSearchParams(query ?? '');
  let status = q.get('status') ?? q.get('filter');
  if (status != null && spec.legacyStatus?.[status]) status = spec.legacyStatus[status];
  const valid = (list, v, d) => (list?.some((x) => x.key === v) ? v : d);
  return {
    status: valid(spec.tabs, status, FILTER_DEFAULTS.status),
    release: q.get('release') || q.get('goal') || FILTER_DEFAULTS.release,
    stage: q.get('stage') || FILTER_DEFAULTS.stage,
    plan: q.get('plan') || FILTER_DEFAULTS.plan,
    q: q.get('q') ?? FILTER_DEFAULTS.q,
    sort: valid(spec.sorts, q.get('sort'), FILTER_DEFAULTS.sort),
    group: valid(spec.groups, q.get('group'), FILTER_DEFAULTS.group),
  };
}

// The hash for `state` on the current route: only non-default values are written; params the bar does not own stay.
export function filterHash(query, state, path = routeHash().split('?')[0]) {
  const params = new URLSearchParams(query instanceof URLSearchParams ? query : (query ?? ''));
  for (const k of [...FILTER_KEYS, ...LEGACY_KEYS]) params.delete(k);
  for (const k of FILTER_KEYS) {
    const v = state[k];
    if (v != null && v !== FILTER_DEFAULTS[k] && !(k === 'stage' && NO_STAGE_RELEASES.includes(state.release))) params.set(k, v);
  }
  const s = params.toString();
  return `${path}${s ? `?${s}` : ''}`;
}

// True when anything the bar owns differs from the default (the Clear button, the chips row).
export const isFiltered = (state) => FILTER_KEYS.some((k) => (state[k] ?? FILTER_DEFAULTS[k]) !== FILTER_DEFAULTS[k]);

// The narrowing filters that wear a removable chip (the tab, sort and group are visible in the bar itself).
export const CHIP_KEYS = Object.freeze(['release', 'stage', 'plan', 'q']);

// A change to `patch` can strand the stage on a release that no longer holds it.
export function applyPatch(state, patch) {
  const next = { ...state, ...patch };
  if ('release' in patch && patch.release !== state.release && !('stage' in patch)) next.stage = FILTER_DEFAULTS.stage;
  return next;
}

// createFilterBar({
//   kind        'plans' | 'tasks' | 'questions' (the aria-label, the placeholder, data-kind)
//   tabs        [{key,label}]                     sorts [{key,label}]           groups? [{key,label}]
//   withPlan    the Plan slot (Tasks, Questions)  state  the starting state     onChange(next, patch)
//   options     { releases:[{value,label}], stagesOf(release) -> [{value,label}] | null, plans:[{value,label}] }
//   counts      { <tab key>: n }
//   extras?     nodes between the Group and Sort slots (Plans: Expand all / Collapse all)
// })
export function createFilterBar({ kind, tabs, sorts, groups = null, withPlan = false, state, options, counts = {}, onChange, extras = [] }) {
  let cur = { ...FILTER_DEFAULTS, ...state };
  let opts = options;
  let cnt = counts;

  const tabButtons = new Map();
  const tabsNode = el('div', { class: 'tabs fb-tabs', role: 'tablist', 'aria-label': `${kind} status` },
    tabs.map((t) => {
      const small = el('small', {}, '0');
      const btn = el('button', {
        class: 'tab', type: 'button', role: 'tab', 'data-status': t.key,
        onclick: () => change({ status: t.key }),
      }, t.label, small);
      tabButtons.set(t.key, { btn, small });
      return btn;
    }));

  const selectSlot = (label, key, extraAttrs = {}) => {
    const select = el('select', { class: 'sort-select', 'data-f': key, 'aria-label': `${label} filter`, ...extraAttrs });
    select.addEventListener('change', () => change({ [key]: select.value }));
    return { select, node: el('label', { class: 'fb-sel', 'data-slot': key }, el('span', {}, label), select) };
  };
  const release = selectSlot('Release', 'release');
  const stage = selectSlot('Stage', 'stage');
  const plan = withPlan ? selectSlot('Plan', 'plan') : null;
  const group = groups ? selectSlot('Group', 'group') : null;
  const sort = selectSlot('Sort', 'sort');
  sort.select.setAttribute('aria-label', `sort ${kind}`);
  const search = el('input', {
    type: 'search', class: 'fb-q', 'data-f': 'q', placeholder: `Search ${kind}…`, 'aria-label': `Search ${kind}`,
  });
  search.addEventListener('input', () => change({ q: search.value }));
  const clear = el('button', { class: 'btn btn-small fb-clear', type: 'button', 'data-clear': '1', onclick: () => change({ ...FILTER_DEFAULTS }) }, 'Clear');
  const countSlot = el('span', { class: 'fb-count' }, clear);
  const chips = el('div', { class: 'fb-chips', 'aria-label': 'active filters' });

  const element = el('div', { class: 'fbar', 'data-kind': kind, role: 'search', 'aria-label': `Filter ${kind}` },
    tabsNode, release.node, stage.node, plan?.node, search, group?.node, ...extras, sort.node, countSlot);

  const fill = (select, list, value) => {
    replace(select, list.map((o) => {
      const option = el('option', { value: o.value }, o.label);
      if (o.value === value) option.selected = true;
      return option;
    }));
    select.value = value;
  };
  const labelOf = (list, value) => (list ?? []).find((o) => o.value === value)?.label ?? value;

  function sync() {
    for (const t of tabs) {
      const { btn, small } = tabButtons.get(t.key);
      const on = t.key === cur.status;
      btn.classList.toggle('active', on);
      btn.setAttribute('aria-selected', String(on));
      small.textContent = String(cnt[t.key] ?? 0);
    }
    fill(release.select, opts.releases, cur.release);
    const stages = opts.stagesOf ? opts.stagesOf(cur.release) : null;
    const stageList = [{ value: 'any', label: 'Any stage' }, ...(stages ?? [])];
    fill(stage.select, stageList, stages ? cur.stage : 'any');
    stage.select.disabled = !stages;
    if (!stages) stage.select.setAttribute('title', 'pick one release first'); else stage.select.removeAttribute('title');
    if (plan) fill(plan.select, opts.plans ?? [{ value: 'all', label: 'Every plan + loose' }], cur.plan);
    if (group) fill(group.select, groups.map((g) => ({ value: g.key, label: g.label })), cur.group);
    fill(sort.select, sorts.map((s) => ({ value: s.key, label: s.label })), cur.sort);
    if (search.value !== cur.q) search.value = cur.q;
    const dirty = isFiltered(cur);
    clear.hidden = !dirty;
    countSlot.dataset.dirty = dirty ? '1' : '0';
    replace(chips, CHIP_KEYS.filter((k) => cur[k] !== FILTER_DEFAULTS[k] && !(k === 'stage' && !stages)).map((k) => {
      const value = k === 'release' ? labelOf(opts.releases, cur.release)
        : k === 'stage' ? labelOf(stageList, cur.stage)
          : k === 'plan' ? labelOf(opts.plans, cur.plan) : cur.q;
      return el('span', { class: 'chip fb-chip', 'data-chip': k }, `${k === 'q' ? 'search' : k}: ${value}`,
        el('button', {
          type: 'button', 'aria-label': `remove the ${k === 'q' ? 'search' : k} filter`,
          onclick: () => change({ [k]: FILTER_DEFAULTS[k] }),
        }, '×'));
    }));
    chips.hidden = !chips.childNodes.length;
  }

  function change(patch) {
    const next = applyPatch(cur, patch);
    if (FILTER_KEYS.every((k) => next[k] === cur[k])) return;
    cur = next;
    sync();
    onChange(cur, patch);
  }

  sync();
  return {
    element, chips,
    get state() { return cur; },
    // A change made from outside the bar (the "Show" of the released line): the same path as a click on a control.
    set(patch) { change(patch); },
    // New options / counts after a repaint (the data moved), and optionally a state set from outside.
    update({ options: o = null, counts: c = null, state: s = null } = {}) {
      if (o) opts = o;
      if (c) cnt = c;
      if (s) cur = { ...cur, ...s };
      sync();
    },
  };
}
