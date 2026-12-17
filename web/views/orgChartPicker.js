// SPDX-License-Identifier: AGPL-3.0-or-later
// The pick-a-chart widgets of the Organisation page and the plan page:
//
//   loadOrgCharts(ws)      the workspace's charts (header rows) — [] when it has none or the read fails (unless strict)
//   chartSegment(...)      the Chart | Tree segment (Tree = the Orchestrator board, as today)
//   chartViewLinks(...)    Chart | Edit | File — the three views of one chart
//   turnOnTable(name)      what changes when a chart is made the workspace default, and what does not (inside the opened
//                          card of a chart that is in use nowhere; it was the body of the "Turn a chart on?" card)
//   loadFileButton(...)    "Load a chart file": a link to the file view for a Maintainer, else the same button disabled + the reason
//   noChartsCard(...)      the shipped state of a workspace that has no chart at all
//   resolutionCard()       task → plan → workspace default → none
//   planOrganisationField  the plan page's Organisation field: writes `organisation` (work update)
//
// The page has no "Organisation" select and no charts table: every chart is a row of the Organisation page that
// opens into a card (views/orgChart.js), and the workspace default is made or released from that card.
//
// The chart is never forced: "none" is a real, first-class pick. A workspace with no chart keeps the
// Organisation entry in the sidebar and reads noChartsCard on the page; the plan page hides its
// field when loadOrgCharts answers []. Pure option builders are exported for tests.

import { api, friendlyMessage } from '../api.js';
import { el } from '../dom.js';
import { orgPanel } from './orgPanel.js';
import { notify } from '../ui/notices.js';

// A small pill; the page and the picker widgets share it (orgChart.js re-exports it for the chart editor).
export function chip(text, kind = 'neutral', title = null) {
  return el('span', { class: `org-chip org-chip-${kind}`, title }, text);
}

export const NONE_LABEL = 'none — plain delegation tree';
export const ORG_PAGE_HASH = '#/orchestrator/organisation';
// The editor and the file view of one chart: <hash>?chart=<name>[&revision=N].
export const ORG_EDIT_HASH = '#/orchestrator/organisation/edit';
export const ORG_FILE_HASH = '#/orchestrator/organisation/file';
export const chartHref = (hash, name, revision = null) => `${hash}${name ? `?chart=${encodeURIComponent(name)}${revision ? `&revision=${revision}` : ''}` : ''}`;

// The workspace's charts, newest header each. A failed read is "no charts" for a decoration (the plan page);
// the Organisation page itself passes strict so it can say the read failed.
export async function loadOrgCharts(workspace, { strict = false, fresh = true } = {}) {
  if (!workspace) return [];
  try {
    const res = await api.get(`/api/workspaces/${encodeURIComponent(workspace)}/org-charts`, { fresh });
    return Array.isArray(res?.orgCharts) ? res.orgCharts : [];
  } catch (e) {
    if (strict) throw e;
    return [];
  }
}

export const defaultChart = (charts) => (charts ?? []).find((c) => c.workspaceDefault) ?? null;

// [{ value, label }] for a plan: '' inherits the workspace's pick, then each chart. A plan's current value that names no chart
// of the workspace anymore is still listed, so the select never silently shows another value.
export function planOrganisationOptions(charts, current) {
  const def = defaultChart(charts);
  const out = [
    { value: '', label: def ? `inherit workspace default — ${def.name}` : `inherit — ${NONE_LABEL}` },
    ...(charts ?? []).map((c) => ({ value: c.name, label: c.name })),
  ];
  if (current && !out.some((o) => o.value === current)) out.push({ value: current, label: `${current} (not in this workspace)` });
  return out;
}

function selectOf(options, value, attrs) {
  const sel = el('select', { class: 'field org-select', ...attrs },
    options.map((o) => el('option', { value: o.value }, o.label)));
  sel.value = value;
  // an environment without a live <select> (the unit-test DOM) keeps the choice on the option nodes
  options.forEach((o, i) => { if (sel.options?.[i]) sel.options[i].selected = o.value === value; });
  return sel;
}

export function chartSegment({ active = 'chart' } = {}) {
  const part = (key, label, href) => (key === active
    ? el('span', { class: 'on', 'aria-current': 'page' }, label)
    : el('a', { href }, label));
  return el('span', { class: 'org-seg', role: 'group', 'aria-label': 'View' }, part('chart', 'Chart', ORG_PAGE_HASH), part('tree', 'Tree', '#/orchestrator'));
}

// Chart | Edit | File — the three views of ONE chart (the Chart | Tree segment above is the board switch). The current
// view is a plain span, the others links carrying ?chart=. Without a chart there is only the file view (load the first one).
export function chartViewLinks({ chart = null, active = 'chart' } = {}) {
  const part = (key, label, hash) => (key === active
    ? el('span', { class: 'on', 'aria-current': 'page' }, label)
    : el('a', { href: chartHref(hash, chart) }, label));
  return el('span', { class: 'org-seg org-views', role: 'group', 'aria-label': 'This chart' },
    chart ? part('chart', 'Chart', ORG_PAGE_HASH) : null, chart ? part('edit', 'Edit', ORG_EDIT_HASH) : null, part('file', 'File', ORG_FILE_HASH));
}

function cmpRow(label, now, next) {
  return el('tr', {}, el('td', {}, label), ...(next === undefined ? [el('td', { colspan: '2', class: 'org-center' }, now)] : [el('td', {}, now), el('td', {}, next)]));
}

// What making `name` the workspace default changes, and what it does not (the comparison of the former "Turn a chart on?"
// card, drawn in the opened card of a chart that is in use nowhere; the act itself is that card's button).
export function turnOnTable(name) {
  return el('div', { class: 'org-turnon', 'data-org-turnon': name },
    el('p', { class: 'small' }, 'Making ', el('b', {}, name), ' the workspace default changes only these things, and only from the next launch / next question on:'),
    el('div', { class: 'org-tbl' }, el('table', {},
      el('thead', {}, el('tr', {}, el('th', {}, ''), el('th', {}, 'No chart (now)'), el('th', {}, name))),
      el('tbody', {},
        cmpRow('Running sessions', 'untouched — nothing is stopped or re-parented'),
        cmpRow('Launch checks', 'depth · can_delegate · instance caps', 'those plus the node’s max live, stop-at, children, variant share, budget'),
        cmpRow('A launch the chart does not know', 'allowed', el('span', {}, 'allowed, tagged ', chip('unassigned', 'neutral'), ' (enforce mode refuses only a cap, never an unknown)')),
        cmpRow('Questions', 'all to you', 'tier 1–2 per the chart, tier 3 to you, redirects to you'),
        cmpRow('The Chief’s standing rules', 'memories, read each rotation', 'chart rows, enforced by the daemon; the memories stay as history'),
        cmpRow('Board', 'this tree', 'this tree and the chart view; the bar switches')))),
    el('p', { class: 'help' }, 'Switching back is one click on “release the default” in the same card and takes effect the same way. There is no migration in either direction.'));
}

// The way to the first chart is the file view. A Maintainer gets the link; everyone else the same button, disabled, and
// the reason in words (canEdit = canApplyPolicies(me, workspace), as orgChartFile.js gates its own "Load a file").
export const LOAD_FILE_NEEDS = 'Loading a chart file changes the organisation, so it needs Maintainer in this workspace.';

// `attr` names the button for its place: data-org-load-file is the no-chart card's, the Charts section passes its own.
export function loadFileButton({ canEdit = false, primary = true, attr = 'data-org-load-file' } = {}) {
  const cls = `btn${primary ? ' btn-primary' : ''} btn-small`;
  return canEdit
    ? el('a', { class: cls, href: ORG_FILE_HASH, [attr]: '' }, 'Load a chart file')
    : el('button', { class: cls, type: 'button', disabled: true, title: LOAD_FILE_NEEDS, [attr]: '' }, 'Load a chart file');
}

export function noChartsCard({ canEdit = false } = {}) {
  const load = loadFileButton({ canEdit });
  return orgPanel({ key: 'none-declared',
    title: 'No organisation declared', chips: [chip('the default', 'good')],
    body: [
      el('p', { class: 'small' }, 'This workspace has no org chart, so the plain delegation tree governs every launch and every question — exactly the rules of today. Nothing is missing, and nothing needs one.'),
      el('div', { class: 'org-actions' }, load),
      canEdit ? null : el('p', { class: 'help', 'data-org-load-reason': '' }, LOAD_FILE_NEEDS),
      el('p', { class: 'help' }, 'The two shipped examples are engineering-v1.json and marketing-v1.json in the package’s charts/ folder (packaging/charts/ in a source tree). Loading a file governs nothing until a plan picks the chart or it is made the workspace default.'),
    ],
  });
}

// The Organisation page's chart list names it "Which chart governs a piece of work"; the title is a parameter.
export function resolutionCard({ title = 'Resolution order' } = {}) {
  return orgPanel({ key: 'resolution',
    title,
    body: [
      el('ol', { class: 'org-ol' },
        el('li', {}, 'the task’s own chart (rare; set when a task is moved to another kind of work)'),
        el('li', {}, 'the plan’s chart (the plan page’s Organisation field)'),
        el('li', {}, 'the workspace default chart'),
        el('li', {}, el('b', {}, 'none'), ' — the plain tree, exactly today’s behaviour')),
      el('p', { class: 'help' }, 'A launch with no origin task (an operator launch, Ask AI) uses step 3, then 4.'),
    ],
  });
}

// The plan page's field. onSave(value) writes `organisation` and returns when the plan was saved; a failure is told and the
// select goes back to the saved value. Not a Maintainer → the select is shown disabled with the saved choice.
export function planOrganisationField({ plan, charts, canEdit = false, onSave }) {
  const current = plan.organisation ?? '';
  const def = defaultChart(charts);
  const sel = selectOf(planOrganisationOptions(charts, current), current, {
    'aria-label': 'Organisation of this plan', 'data-plan-organisation': '',
    title: canEdit ? 'Pick the org chart for sessions launched from this plan' : 'Picking an organisation needs Maintainer in this workspace',
  });
  if (!canEdit) sel.disabled = true;
  sel.addEventListener('change', async () => {
    const value = sel.value;
    sel.disabled = true;
    try {
      await onSave(value);
      notify(value ? `Plan organisation set to ${value}.` : 'Plan organisation back to inheriting.', { variant: 'success', id: 'plan-organisation' });
    } catch (e) {
      sel.value = current;
      notify(friendlyMessage(e), { variant: 'critical', id: 'plan-organisation' });
    } finally {
      sel.disabled = !canEdit;
    }
  });
  const resolved = current || def?.name || null;
  return [
    el('span', { class: 'org-plan-field' }, sel, current && current !== def?.name ? chip('overrides the workspace default for this plan', 'warn') : null),
    el('div', { class: 'field-help' },
      'Sessions launched from a task of this plan resolve: task → ', el('b', {}, current ? `plan (${current})` : 'plan (inherit)'),
      ` → workspace (${def?.name ?? 'none'}) → none. Running sessions keep the chart they were launched with. Now: `,
      el('b', {}, resolved ?? NONE_LABEL), '. ',
      resolved ? el('a', { href: `${ORG_PAGE_HASH}?chart=${encodeURIComponent(resolved)}` }, 'Open chart') : null),
  ];
}
