// SPDX-License-Identifier: AGPL-3.0-or-later
// The Changes board,
// #/work/changes: every change (the thin PR/CL row the Verifier's attested ff-only merge leaves) newest
// first, with the columns: when · change · plan ·
// release · gate chip. A change is `gated` from the attestation and `landed` once the merge reply
// carried merged_tip — those are the only two statuses; "implementing" is a session with a
// branch, not a change, and is not on this board.
//
// Data: GET /api/changes?goal=&stage=&plan=&status=&workspace=&limit=&offset= (the row is
// { changeId, status, headSha, baseSha, mergedTip, branch, sessionId, createdAt, landedAt, workspace,
// task, plan, goal, stage, attestation }) and GET /api/work/goals for the release picker. The filters
// ride in the hash (?goal= is what the release page's "All changes of this release →" link sets),
// read per workspace under the one scope like the Releases board. Nothing here writes.
//
// The helpers at the top (parseActor, changeHref, gateChip, …) are shared with the change page
// (changeDetail.js). Server text is agent-authored and untrusted: every string goes in
// through el()'s text nodes.

import { api } from '../api.js';
import { el, replace, fmtAgo, fmtDateTime } from '../dom.js';
import { panelPage, pageHeader } from '../ui/page.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { pager } from '../ui/list.js';
import { hashQuery } from '../ui/util.js';
import { mountPage } from './workPagePanels.js';
import { workScope, loadSections, allSections, withWorkspace, repoHint } from './workScope.js';
import { verChip, shaChip } from './releaseParts.js';

const enc = encodeURIComponent;

export const PAGE_SIZE = 50;
export const STATUS_TABS = [['', 'All'], ['gated', 'Gated'], ['landed', 'Landed']];

// --- pure helpers --------------------------------------------------------------------------------

export const changeHref = (changeId) => `#/work/changes/${enc(changeId)}`;

// 'kaarne/session-1a2b3c4d' → '1a2b3c4d' (the Implementer's session: the branch is named for it); null otherwise.
export const branchSession = (branch) => /^kaarne\/session-([A-Za-z0-9]+)$/.exec(branch ?? '')?.[1] ?? null;

const ROLES = { implementer: 'Implementer', verifier: 'Verifier', overseer: 'Overseer', chief: 'Chief' };

// A principal slug the agents write under — 'overseer-51c0', 'verifier-1e9c' — as { role, id, human }.
// Anything else (a user's own slug) is a human.
export function parseActor(slug) {
  const m = /^(implementer|verifier|overseer|chief)-([A-Za-z0-9]+)$/i.exec(String(slug ?? ''));
  if (!m) return { role: null, id: null, human: true, name: slug ? String(slug) : 'someone' };
  const role = ROLES[m[1].toLowerCase()];
  return { role, id: m[2], human: false, name: `${role} ${m[2]}` };
}

export const changeIsLanded = (change) => change.status === 'landed';

// The moment a row sorts and reads by: when it landed, else when it was born (attested).
export const changeWhen = (change) => (changeIsLanded(change) ? change.landedAt : null) ?? change.createdAt ?? null;

export const casesWord = (n) => (n == null ? null : `${Number(n).toLocaleString('en-US')} cases`);

// The attestation as one chip: '✓ ga_2b9e · full · 2,711 cases' — null when there is none.
export function attChip(att) {
  if (!att) return null;
  const bits = [att.attestationId, att.scope, casesWord(att.casesTotal)].filter(Boolean).join(' · ');
  return el('span', { class: 'chip att', title: `gate attestation ${att.attestationId}${att.buildJobId ? ` · build job ${att.buildJobId}` : ''}` }, `✓ ${bits}`);
}

// The board's gate chip: landed ✓ (with its attestation), attested (waiting to merge), or gating.
export function gateChip(change) {
  const att = change.attestation;
  if (changeIsLanded(change)) {
    return el('span', { class: 'chg-gate landed' }, el('span', { class: 'badge badge-good' }, el('span', { class: 'badge-glyph', 'aria-hidden': 'true' }, '✓'), 'landed'), att ? attChip(att) : el('span', { class: 'chip att unknown' }, 'no attestation row'));
  }
  if (att) {
    return el('span', { class: 'chg-gate gated' }, el('span', { class: 'badge badge-info' }, el('span', { class: 'badge-glyph', 'aria-hidden': 'true' }, '▸'), 'attested'), attChip(att));
  }
  return el('span', { class: 'chg-gate gated' }, el('span', { class: 'badge badge-neutral' }, el('span', { class: 'badge-glyph', 'aria-hidden': 'true' }, '●'), 'gating'), el('span', { class: 'muted small' }, 'no attestation yet'));
}

export function whenCell(change) {
  const iso = changeWhen(change);
  return el('span', { class: 'chg-when', title: iso ? fmtDateTime(iso) : '' }, iso ? fmtAgo(iso) : '—');
}

// The filter query the page was asked for: { goal, stage, plan, status, page }.
export function readFilters(hq = hashQuery()) {
  const status = hq.get('status');
  const page = Math.max(1, Number.parseInt(hq.get('page') ?? '1', 10) || 1);
  return { goal: hq.get('goal') || '', stage: hq.get('stage') || '', plan: hq.get('plan') || '', status: status === 'gated' || status === 'landed' ? status : '', page };
}

export function apiQuery(f) {
  const q = new URLSearchParams();
  for (const k of ['goal', 'stage', 'plan', 'status']) if (f[k]) q.set(k, f[k]);
  q.set('limit', String(PAGE_SIZE));
  if (f.page > 1) q.set('offset', String((f.page - 1) * PAGE_SIZE));
  return `/api/changes?${q.toString()}`;
}

export function boardHash(f) {
  const q = new URLSearchParams();
  for (const k of ['goal', 'stage', 'plan', 'status']) if (f[k]) q.set(k, f[k]);
  if (f.page > 1) q.set('page', String(f.page));
  const s = q.toString();
  return `#/work/changes${s ? `?${s}` : ''}`;
}

// 'N changes · G gating · L landed' over the rows the page holds, "(page of total)" when paged.
export function boardSummary(rows, total) {
  const gated = rows.filter((c) => !changeIsLanded(c)).length;
  const landed = rows.length - gated;
  const head = `${total} change${total === 1 ? '' : 's'}`;
  const part = total > rows.length ? ` · showing ${rows.length}` : '';
  return `${head}${part} · ${gated} gating · ${landed} landed`;
}

// --- the page ------------------------------------------------------------------------------------

function stageOptions(goals) {
  const out = [];
  for (const g of goals) for (const s of g.stages ?? []) out.push({ id: s.stage_id, label: `${g.tag || g.title} · ${s.title}` });
  return out;
}

function row(change, f, ctx) {
  const href = changeHref(change.changeId);
  const plan = change.plan;
  return el('tr', { class: `chg-row ${change.status}`, 'data-change': change.changeId },
    el('td', { class: 'chg-c-when' }, whenCell(change)),
    el('td', { class: 'chg-c-change' },
      el('a', { class: 'chip chg-id', href, 'aria-label': `Open change ${change.changeId}` }, change.changeId),
      el('a', { class: 'chg-title', href }, change.task?.title ?? '(no task)'),
      el('div', { class: 'chg-sub muted small' },
        change.branch ?? 'no branch', ' · ', shaChip(change.headSha) ?? '—',
        change.mergedTip && change.mergedTip !== change.headSha ? [' → ', shaChip(change.mergedTip)] : null)),
    el('td', { class: 'chg-c-plan' }, plan
      ? [el('a', { href: `#/work/plans/${enc(plan.planId)}`, title: plan.title }, plan.title),
        el('button', {
          class: 'chg-pin', type: 'button', 'aria-label': `Only changes of plan ${plan.title}`, title: 'Only this plan\'s changes',
          onclick: () => ctx.navigate(boardHash({ ...f, plan: plan.planId, page: 1 })),
        }, '⌖')]
      : el('span', { class: 'muted' }, '—')),
    el('td', { class: 'chg-c-rel' }, change.goal
      ? [el('a', { class: 'chg-rel-link', href: `#/work/goals/${enc(change.goal.goalId)}`, title: change.goal.title }, verChip(change.goal.tag || change.goal.title, 'open')),
        change.stage ? el('span', { class: 'muted small chg-stage' }, change.stage.title) : null]
      : el('span', { class: 'muted' }, 'no release')),
    el('td', { class: 'chg-c-gate' }, gateChip(change)));
}

function table(rows, f, ctx) {
  if (!rows.length) return emptyState({ text: 'No changes match — a change appears when a Verifier attests a gate (gated) and flips when the ff-only merge lands.' });
  const sorted = [...rows].sort((a, b) => Date.parse(changeWhen(b) ?? 0) - Date.parse(changeWhen(a) ?? 0));
  return el('table', { class: 'chg-table' },
    el('thead', {}, el('tr', {}, ['when', 'change', 'plan', 'release', 'gate'].map((h) => el('th', { scope: 'col' }, h)))),
    el('tbody', {}, sorted.map((c) => row(c, f, ctx))));
}

export async function render(container, ctx) {
  const f = readFilters();
  const scope = workScope();

  let loaded;
  try {
    loaded = await loadSections(scope, async (ws) => ({
      res: await api.get(withWorkspace(apiQuery(f), ws)),
      goals: await api.get(withWorkspace('/api/work/goals', ws)).catch(() => []),
    }));
    if (loaded.sections.length && loaded.sections.every((s) => s.error)) throw loaded.sections[0].error;
  } catch (e) {
    replace(container, pageHeader(ctx, { title: 'Changes' }), errorNotice(e));
    return undefined;
  }
  const single = loaded.shape !== 'all';
  const goals = loaded.sections.flatMap((s) => s.data?.goals ?? []);
  const goalName = (id) => { const g = goals.find((x) => x.goal_id === id); return g ? (g.tag || g.title) : id; };
  const go = (next) => ctx.navigate(boardHash({ ...f, page: 1, ...next }));

  const tabs = el('div', { class: 'tabs chg-tabs', role: 'group', 'aria-label': 'status' },
    STATUS_TABS.map(([key, label]) => el('button', {
      class: `tab${f.status === key ? ' active' : ''}`, type: 'button', 'aria-pressed': f.status === key ? 'true' : 'false',
      onclick: () => go({ status: key }),
    }, label)));

  const relSelect = el('select', { class: 'sort-select', 'aria-label': 'release' },
    el('option', { value: '' }, 'All releases'),
    goals.filter((g) => g.status !== 'dropped').map((g) => {
      const o = el('option', { value: g.goal_id }, g.tag ? `${g.tag} — ${g.title}` : g.title);
      if (g.goal_id === f.goal) o.selected = true;
      return o;
    }));
  if (f.goal && !goals.some((g) => g.goal_id === f.goal)) relSelect.append(el('option', { value: f.goal, selected: true }, f.goal));
  relSelect.addEventListener('change', () => go({ goal: relSelect.value, stage: '' }));

  const stages = stageOptions(goals.filter((g) => !f.goal || g.goal_id === f.goal));
  const stageSelect = el('select', { class: 'sort-select', 'aria-label': 'stage' },
    el('option', { value: '' }, 'Any stage'),
    stages.map((s) => {
      const o = el('option', { value: s.id }, s.label);
      if (s.id === f.stage) o.selected = true;
      return o;
    }));
  if (f.stage && !stages.some((s) => s.id === f.stage)) stageSelect.append(el('option', { value: f.stage, selected: true }, f.stage));
  stageSelect.addEventListener('change', () => go({ stage: stageSelect.value }));

  const planChip = f.plan ? el('button', {
    class: 'chip chg-filter-chip', type: 'button', 'aria-label': `Clear the plan filter ${f.plan}`, title: 'Clear the plan filter', onclick: () => go({ plan: '' }),
  }, `plan ${loaded.sections.flatMap((s) => s.data?.res?.changes ?? []).find((c) => c.plan?.planId === f.plan)?.plan?.title ?? f.plan} ✕`) : null;

  const filterRow = el('div', { class: 'chg-filters' }, tabs, el('span', { class: 'tabs-spacer' }), planChip, relSelect, stageSelect);

  function buildBoard(sec, { withHeader }) {
    const rows = sec.data?.res?.changes ?? [];
    const total = sec.data?.res?.total ?? rows.length;
    const summary = boardSummary(rows, total);
    const body = el('div', { class: 'chg-board surf' }, table(rows, f, ctx), // The table's leaf card
      total > PAGE_SIZE || f.page > 1 ? pager(f.page, f.page * PAGE_SIZE < total, (n) => ctx.navigate(boardHash({ ...f, page: n }))) : null);
    const page = panelPage({
      ctx, key: single ? 'work-changes' : `work-changes-${sec.slug}`, v2: true,
      header: withHeader ? {
        crumbs: [{ label: 'Work', onClick: () => ctx.navigate('#/work') }, { label: 'Changes' }],
        title: 'Changes',
        sub: f.goal ? `${summary} · release ${goalName(f.goal)}` : summary,
      } : null,
      panels: [{ id: 'changes', title: 'Changes', icon: 'code', keepMounted: true, noHide: true, mount(b) { replace(b, body); } }],
    });
    page.element.classList.add('rel-page', 'changes-page');
    page.setSummary('changes', 'newest first · a change is born at the attestation and flips at the ff-only merge');
    const bar = page.element.childNodes[withHeader ? 1 : 0];
    const lead = [withHeader ? filterRow : null, withHeader ? null : el('p', { class: 'muted small' }, summary)].filter(Boolean);
    for (const node of lead) page.element.insertBefore(node, bar);
    page.element.append(el('div', { class: 'rel-foot' },
      el('span', {}, 'gated → landed are the only two statuses; "implementing" is a session with a branch, not a change'),
      el('span', {}, 'landing stays the Verifier\'s guarded git merge --ff-only — there is no merge button')));
    return page;
  }

  if (single) {
    const page = buildBoard(loaded.sections[0], { withHeader: true });
    const hintRow = repoHint(scope);
    if (hintRow) page.element.insertBefore(hintRow, page.element.childNodes[1] ?? null);
    return mountPage(container, page);
  }
  const sections = allSections(loaded, {
    isEmpty: (d) => !(d.res?.changes ?? []).length,
    build: (sec) => { const page = buildBoard(sec, { withHeader: false }); return { element: page.element, destroy: () => page.destroy() }; },
  });
  const root = el('div', { class: 'work-ws-page' }, pageHeader(ctx, { title: 'Changes', sub: 'every workspace\'s changes, one board each' }), filterRow, sections.element);
  return mountPage(container, { element: root, destroy: () => sections.destroy() });
}

