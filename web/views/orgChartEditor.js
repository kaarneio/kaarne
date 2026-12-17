// SPDX-License-Identifier: AGPL-3.0-or-later
// The chart editor. A Maintainer edits one chart as an indented list of
// nodes (drag a node onto another to re-parent it, or pick "Reports to"), the question-class table and the chart settings; every
// change is checked by the daemon (POST .../org-charts/validate) before anything is saved, and a save is a PUT: a NEW revision.
// Anyone else sees the same screen read-only.
//
// Rulings that bind this file: the chart is never forced — the editor is reached from the Organisation page and
// exists only for a workspace that holds a chart (a workspace without one is sent to the file view, where the first one is loaded);
// agents never edit a chart (a chart change is tier 3), so there is no agent path here — a Maintainer in the workspace, nobody else.
//
// What the daemon fixes at creation and a revision may not change (OrgChartStore.cpp `differs`): kind, enforcement and the
// workspaceDefault the first revision declared. The editor shows them, locked, rather than offering an edit the PUT would refuse;
// "use for plans that pick nothing" is the separate pick route (PUT .../default), applied at once and not part of a revision.
//
// The file written is `JSON.stringify(draft, null, 2)` + a newline — strict JSON, the bytes the daemon hashes (api.js rawBody).
// MODULE BOUNDARY: everything above `render` is a pure, exported model function (tested without a DOM); the builders below draw.

import { api, friendlyMessage, rawBody } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { orgPanel } from './orgPanel.js';
import { pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { notify } from '../ui/notices.js';
import { confirm as confirmDialog } from '../ui/dialog.js';
import { pageScope, pickWorkspace } from './codeScope.js';
import { chip, loadOrgCharts, defaultChart, ORG_PAGE_HASH, ORG_EDIT_HASH, ORG_FILE_HASH, chartHref } from './orgChartPicker.js';
import { chartTree, TIER_WORDS } from './orgChart.js';
import { canApplyPolicies } from './settings/rolePolicyTransfer.js';
import { readFileText, chartHeader, shrinkChip } from './orgChartFile.js';

// --- the model: pure functions over the chart document ------------------------------------------------------------------------

export const cloneDoc = (doc) => JSON.parse(JSON.stringify(doc));
export const serializeChart = (doc) => `${JSON.stringify(doc, null, 2)}\n`;
export const sameChart = (a, b) => serializeChart(a) === serializeChart(b);
export const DEFAULT_POLICIES = ['chief', 'overseer', 'planner', 'implementer', 'senior-implementer', 'verifier', 'investigator', 'senior-investigator'];
export const DEFAULT_VARIANTS = ['claude', 'codex'];

const nodesOf = (doc) => doc?.nodes ?? [];
export const findNode = (doc, id) => nodesOf(doc).find((n) => n.id === id) ?? null;
export const sumMaxLive = (doc) => nodesOf(doc).reduce((s, n) => s + (Number.isInteger(n.maxLive) ? n.maxLive : 0), 0);

// The nodes below `id` (the ids it would be a cycle to report to).
export function descendantIds(doc, id) {
  const out = new Set();
  const walk = (parent) => { for (const n of nodesOf(doc)) if (n.reportsTo === parent && !out.has(n.id)) { out.add(n.id); walk(n.id); } };
  walk(id);
  return out;
}

// Depth-first rows under the user node, document order among siblings: [{ id, node, depth }] — the user first (node null), then
// every node, then any node the tree could not reach (a hand-edited file) at depth 1 so it is never dropped from the list.
export function treeRows(doc) {
  const rows = [{ id: doc.user.id, node: null, depth: 0 }];
  const seen = new Set([doc.user.id]);
  const walk = (entry, depth) => { seen.add(entry.node.id); rows.push({ id: entry.node.id, node: entry.node, depth }); entry.children.forEach((c) => walk(c, depth + 1)); };
  const tree = chartTree(doc);
  tree.roots.forEach((r) => walk(r, 1));
  for (const n of nodesOf(doc)) if (!seen.has(n.id)) rows.push({ id: n.id, node: n, depth: 1 });
  return rows;
}

// Re-parent `id` under `parentId` (the user node or any node that is not `id` nor below it). { ok, reason }.
export function reparent(doc, id, parentId) {
  const node = findNode(doc, id);
  if (!node) return { ok: false, reason: 'No such node.' };
  if (parentId !== doc.user.id && !findNode(doc, parentId)) return { ok: false, reason: 'No such parent.' };
  if (parentId === id || descendantIds(doc, id).has(parentId)) return { ok: false, reason: 'A node cannot report to itself or to one of its own reports.' };
  node.reportsTo = parentId;
  return { ok: true };
}

// A node id from a policy key that nothing in the chart uses: overseer, overseer-2, overseer-3 …
export function freshNodeId(doc, base) {
  const taken = new Set([doc.user.id, ...nodesOf(doc).map((n) => n.id)]);
  if (!taken.has(base)) return base;
  let n = 2;
  while (taken.has(`${base}-${n}`)) n++;
  return `${base}-${n}`;
}

export function addNode(doc, { policy, parentId = doc.user.id, title = null, variant = null }) {
  const id = freshNodeId(doc, String(policy).replace(/[^A-Za-z0-9_-]/g, '-'));
  const node = { id, title: title ?? (policy.charAt(0).toUpperCase() + policy.slice(1).replace(/-/g, ' ')), policy, reportsTo: findNode(doc, parentId) || parentId === doc.user.id ? parentId : doc.user.id, maxLive: 1 };
  if (variant) node.variants = [{ key: variant }];
  doc.nodes = [...nodesOf(doc), node];
  return node;
}

// Remove a node: its reports move up to its own parent; every list that named it forgets it. A question class it ruled is left
// pointing at it on purpose — the daemon's check names it and the Maintainer picks the new ruler (a silent re-route is worse).
export function removeNode(doc, id) {
  const node = findNode(doc, id);
  if (!node) return false;
  for (const n of nodesOf(doc)) {
    if (n.reportsTo === id) n.reportsTo = node.reportsTo;
    if (n.mayLaunch) n.mayLaunch = n.mayLaunch.filter((x) => x !== id);
    if (n.mayLaunch && !n.mayLaunch.length) delete n.mayLaunch;
    if (n.launchNeedsOkFrom === id) delete n.launchNeedsOkFrom;
  }
  if (doc.user?.no_answer?.escalate_to === id) setNoAnswerThen(doc.user, 'hold');
  for (const c of doc.questionClasses ?? []) c.tell = (c.tell ?? []).filter((x) => x !== id);
  doc.flows = (doc.flows ?? []).filter((f) => f.at !== id);
  if (!doc.flows.length) delete doc.flows;
  doc.nodes = nodesOf(doc).filter((n) => n.id !== id);
  return true;
}

// --- user.no_answer: { after_seconds: int >= 0, then: escalate | default | hold, escalate_to?: node id } ---
// Optional: absent = today's behaviour (the question waits in the Inbox). escalate_to travels with then = escalate and only then.
export const NO_ANSWER_THEN = ['hold', 'default', 'escalate'];
export const NO_ANSWER_UNITS = [{ key: 'hours', seconds: 3600 }, { key: 'minutes', seconds: 60 }, { key: 'seconds', seconds: 1 }];
export const NO_ANSWER_DEFAULT_SECONDS = 86400;
export const NO_ANSWER_MAX_SECONDS = 31536000;

// The largest unit that divides `seconds` evenly, so a value from a file is shown and re-saved without loss.
export function splitSeconds(seconds) {
  const n = Number.isInteger(seconds) && seconds >= 0 ? seconds : 0;
  const unit = n === 0 ? NO_ANSWER_UNITS[0] : NO_ANSWER_UNITS.find((u) => n % u.seconds === 0);
  return { value: n / unit.seconds, unit: unit.key };
}

// '' = no deadline: the key is dropped. Otherwise the object is kept in the daemon's key order (after_seconds, then, escalate_to).
// `target` is the node to escalate to when none is named yet (the editor passes the first node).
export function setNoAnswerThen(user, then, target = '') {
  if (!then) { delete user.no_answer; return true; }
  if (!NO_ANSWER_THEN.includes(then)) return false;
  const prev = user.no_answer ?? {};
  const next = { after_seconds: Number.isInteger(prev.after_seconds) ? prev.after_seconds : NO_ANSWER_DEFAULT_SECONDS, then };
  if (then === 'escalate') next.escalate_to = prev.escalate_to || target;
  user.no_answer = next;
  return true;
}

export function setNoAnswerTarget(user, nodeId) {
  if (user.no_answer?.then !== 'escalate' || !nodeId) return false;
  user.no_answer.escalate_to = nodeId;
  return true;
}

// `text` is what was typed, `unitSeconds` the unit chosen. Anything but a whole number in range is refused and nothing changes.
export function setNoAnswerAfter(user, text, unitSeconds = 3600) {
  if (!user.no_answer || !/^\d+$/.test(String(text).trim())) return false;
  const seconds = Number(String(text).trim()) * unitSeconds;
  if (!Number.isSafeInteger(seconds) || seconds > NO_ANSWER_MAX_SECONDS) return false;
  user.no_answer.after_seconds = seconds;
  return true;
}

// '' / not a number clears an optional field; a whole number ≥ 0 sets it. Returns the stored value.
export function setCount(obj, key, text, { required = false } = {}) {
  const t = String(text ?? '').trim();
  const n = Number(t);
  if (t === '' || !Number.isFinite(n)) {
    if (!required) delete obj[key];
    return obj[key];
  }
  obj[key] = Math.max(0, Math.floor(n));
  return obj[key];
}

// A list field: a value in or out; an emptied list leaves the key out (the parser reads absent as "none").
export function toggleIn(obj, key, value, on) {
  const list = new Set(obj[key] ?? []);
  if (on) list.add(value); else list.delete(value);
  if (list.size) obj[key] = [...list]; else delete obj[key];
}

// variants: [{ key, maxShare? }] — the file may also hold bare strings; both read the same.
export const variantList = (node) => (node.variants ?? []).map((v) => (typeof v === 'string' ? { key: v } : { key: v.key, ...(v.maxShare != null ? { maxShare: v.maxShare } : {}) }));

export function toggleVariant(node, key, on) {
  const list = variantList(node).filter((v) => v.key !== key);
  if (on) list.push({ key });
  if (list.length) node.variants = list; else delete node.variants;
}

// pct: '' removes the cap; 1..100 sets maxShare (a share above 0 and at most 1). A bad number is left out, the caller keeps the old one.
export function setVariantShare(node, key, pct) {
  const t = String(pct ?? '').trim();
  const list = variantList(node);
  const v = list.find((x) => x.key === key);
  if (!v) return false;
  if (t === '') delete v.maxShare;
  else {
    const n = Number(t);
    if (!(n > 0 && n <= 100)) return false;
    v.maxShare = Math.round(n) / 100;
  }
  node.variants = list;
  return true;
}

// The node's budget as the form edits it: { tokens (millions or ''), per, warn (% or ''), refuse (% or ''), perTier }. perTier = the
// chart uses the four-tier perDay shape, which the form leaves alone (the file view edits it).
export function budgetForm(node) {
  const b = node.budget;
  if (!b) return { tokens: '', per: 'node', warn: '', refuse: '', perTier: false };
  const pct = (x) => (x == null ? '' : String(Math.round(x * 100)));
  return { tokens: b.tokensPerDay != null ? String(b.tokensPerDay / 1e6) : '', per: b.per ?? 'node', warn: pct(b.warnAt), refuse: pct(b.refuseAt), perTier: b.perDay != null };
}

export function setBudget(node, { tokens, per, warn, refuse }) {
  const m = Number(String(tokens ?? '').trim());
  if (String(tokens ?? '').trim() === '' || !(m > 0)) { delete node.budget; return; }
  const budget = { tokensPerDay: Math.round(m * 1e6), per: per === 'session' ? 'session' : 'node' };
  const share = (text) => { const n = Number(String(text ?? '').trim()); return String(text ?? '').trim() !== '' && n > 0 && n <= 100 ? n / 100 : null; };
  if (share(warn) != null) budget.warnAt = share(warn);
  if (share(refuse) != null) budget.refuseAt = share(refuse);
  node.budget = budget;
}

export function setRunCap(node, key, text) {
  const run = { ...(node.run ?? {}) };
  setCount(run, key, text);
  if (Object.keys(run).length) node.run = run; else delete node.run;
}

// A flow's steps as one line (a → b → c) and back.
export const stepsText = (steps) => (steps ?? []).join(' → ');
export const parseSteps = (text) => String(text ?? '').split(/\s*(?:→|->|,)\s*/).map((s) => s.trim()).filter(Boolean);

// The daemon's refusal lines ("nodes[overseer].stopLaunchingAt: 7 is over maxLive 6") sorted to the node or class they name; the
// rest (the Σ maxLive line, a cycle, the file header) are the chart's own.
export function sortProblems(problems) {
  const byNode = new Map();
  const byTier = new Map();
  const general = [];
  for (const line of problems ?? []) {
    const node = /^nodes\[([^\]]+)\]/.exec(line);
    const tier = /^questionClasses\[(\d+)\]/.exec(line);
    if (node && !/^nodes\[\d+\]/.test(line)) byNode.set(node[1], [...(byNode.get(node[1]) ?? []), line]);
    else if (tier) byTier.set(Number(tier[1]), [...(byTier.get(Number(tier[1])) ?? []), line]);
    else general.push(line);
  }
  return { byNode, byTier, general };
}

// The roster the policy select and the roster card list: the workspace's role policies (GET .../role-policies) when the route answered,
// else the standard eight; every policy the chart already uses is kept either way. [{ key, variants: [keys] }]
export function rosterOf(rows, doc) {
  const out = new Map();
  for (const p of Array.isArray(rows) ? rows : []) {
    const key = p.policyKey ?? p.key;
    if (key) out.set(key, { key, variants: (p.variants ?? []).map((v) => v.variantKey ?? v.key).filter(Boolean) });
  }
  if (!out.size) DEFAULT_POLICIES.forEach((key) => out.set(key, { key, variants: [...DEFAULT_VARIANTS] }));
  for (const n of nodesOf(doc)) {
    const used = variantList(n).map((v) => v.key);
    const have = out.get(n.policy) ?? { key: n.policy, variants: [] };
    out.set(n.policy, { key: n.policy, variants: [...new Set([...have.variants, ...used])] });
  }
  return [...out.values()];
}

// --- small DOM builders ---------------------------------------------------------------------------------------------------------

const fieldBox = (label, control, help = null, cls = '') => el('label', { class: `org-f${cls ? ` ${cls}` : ''}` }, el('span', { class: 'org-f-l' }, label), control, help ? el('span', { class: 'help' }, help) : null);

function selectEl(options, value, { label, disabled = false, onChange }) {
  const sel = el('select', { class: 'field', 'aria-label': label, disabled }, options.map((o) => el('option', { value: o.value }, o.label)));
  sel.value = value;
  options.forEach((o, i) => { if (sel.options?.[i]) sel.options[i].selected = o.value === value; });
  sel.addEventListener('change', () => onChange(sel.value));
  return sel;
}

function numEl(value, { label, disabled = false, placeholder = '', step = '1', onChange }) {
  const input = el('input', { class: 'field org-num', type: 'number', min: '0', step, placeholder, 'aria-label': label, value: value == null ? '' : String(value), disabled });
  input.addEventListener('change', () => onChange(input.value));
  return input;
}

function textEl(value, { label, disabled = false, placeholder = '', onChange }) {
  const input = el('input', { class: 'field', type: 'text', placeholder, 'aria-label': label, value: value ?? '', disabled });
  input.addEventListener('change', () => onChange(input.value));
  return input;
}

function checkEl(text, checked, { label = text, disabled = false, onChange }) {
  const box = el('input', { type: 'checkbox', 'aria-label': label, checked: !!checked, disabled });
  box.addEventListener('change', () => onChange(box.checked));
  return el('label', { class: 'org-check' }, box, ' ', text);
}

// ---- the page -----------------------------------------------------------------------------------------------------------------------

const hashParam = (hash, key) => new URLSearchParams(String(hash ?? '').split('?')[1] ?? '').get(key);
export const VALIDATE_MS = 350;
const short = (sha) => `${String(sha ?? '').slice(0, 12)}…`;

export async function render(container, ctx) {
  const { workspace } = pageScope(ctx);
  const root = (...children) => el('div', { class: `${CARDS_V2_CLASSES} org-page org-editor` }, ...children);
  const crumbs = (name) => [{ label: 'Orchestrator', onClick: () => ctx.navigate('#/orchestrator') }, { label: 'Organisation', onClick: () => ctx.navigate(ORG_PAGE_HASH) }, { label: name ? `${name} › edit` : 'Edit' }];
  if (!workspace) {
    replace(container, root(pageHeader(ctx, { crumbs: crumbs(null), title: 'Edit organisation' }), await pickWorkspace(ctx, { text: 'Pick a workspace — an organisation is declared per workspace.' })));
    return undefined;
  }
  const wsUrl = `/api/workspaces/${encodeURIComponent(workspace)}/org-charts`;
  let charts;
  try {
    charts = await loadOrgCharts(workspace, { strict: true });
  } catch (e) {
    replace(container, root(pageHeader(ctx, { crumbs: crumbs(null), title: 'Edit organisation' }), errorNotice(e)));
    return undefined;
  }
  if (!charts.length) {
    replace(container, root(chartHeader(ctx, { workspace, view: 'edit', title: 'Edit organisation', what: 'nobody declared an organisation — nothing to edit; a loaded file becomes the first chart' }),
      emptyState({ text: 'This workspace has no org chart, so there is nothing to edit. Load a chart file to create the first one.', action: el('a', { class: 'btn btn-primary btn-small', href: ORG_FILE_HASH }, 'Load a file…') })));
    return undefined;
  }

  const asked = hashParam(ctx.hash, 'chart');
  const header0 = charts.find((c) => c.name === asked) ?? defaultChart(charts) ?? charts[0];
  const name = header0.name;
  const canEdit = canApplyPolicies(ctx.state?.me, workspace);
  const validateMs = ctx.orgValidateMs ?? VALIDATE_MS;

  let detail;
  let policyRows = null;
  try {
    [detail, policyRows] = await Promise.all([
      api.get(`${wsUrl}/${encodeURIComponent(name)}`, { fresh: true }),
      api.get(`/api/workspaces/${encodeURIComponent(workspace)}/role-policies`).catch(() => null),
    ]);
  } catch (e) {
    replace(container, root(pageHeader(ctx, { crumbs: crumbs(name), title: `Edit ${name}` }), errorNotice(e)));
    return undefined;
  }
  if (!detail.document) {
    replace(container, root(pageHeader(ctx, { crumbs: crumbs(name), title: `Edit ${name}` }), notice('warning', 'This revision’s document could not be read — open the file view to see its bytes.')));
    return undefined;
  }

  // --- state ---
  let chartRow = detail.chart;
  let revisions = detail.revisions ?? [];
  let base = cloneDoc(detail.document);
  let draft = cloneDoc(detail.document);
  const roster = () => rosterOf(policyRows, draft);
  const expanded = new Set();
  const latest = () => chartRow.latestRevision;
  let check = { state: 'idle' };        // idle | checking | ok | refused | error
  let lastSaved = null;                 // { revision, sha256 } of the save this page made
  let saving = false;
  let note = '';
  let timer = null;
  let seq = 0;
  let drag = null;                      // { kind: 'node' | 'policy', id }
  const isDirty = () => !sameChart(draft, base);
  const revisionNow = () => latest() + 1;

  const headSlot = el('div', { class: 'org-head-slot' });
  const readOnly = canEdit ? null : notice('info', 'Read-only: editing an organisation needs Maintainer in this workspace. You can read every field, and the file view downloads any revision.');
  const nodesSlot = el('div', {});
  const classesSlot = el('div', {});
  const rosterSlot = el('div', {});
  const todaySlot = el('div', {});
  const settingsSlot = el('div', {});
  const checksSlot = el('div', {});

  // --- the daemon's check ---
  function problemsNow() { return sortProblems(check.state === 'refused' ? check.problems : []); }

  async function runCheck() {
    clearTimeout(timer);
    const mine = ++seq;
    check = { state: 'checking' };
    paintChecks();
    let next;
    try {
      const res = await api.post(`${wsUrl}/validate`, rawBody(serializeChart(draft)));
      next = res?.ok ? { state: 'ok', wouldBeRevision: res.wouldBeRevision, sha256: res.sha256, bytes: res.bytes }
        : { state: 'refused', problems: res?.problems?.length ? res.problems : [res?.message ?? 'The daemon refused this chart.'] };
    } catch (e) {
      next = { state: 'error', message: friendlyMessage(e) };
    }
    if (mine !== seq) return check; // a newer edit asked again; its answer wins
    check = next;
    paintChecks();
    paintNodeProblems();
    return check;
  }

  function scheduleCheck() {
    if (!canEdit) return;
    clearTimeout(timer);
    seq++;
    check = { state: 'idle', pending: true };
    paintChecks();
    paintNodeProblems();
    timer = setTimeout(runCheck, validateMs);
  }

  function touch() { paintBar(); scheduleCheck(); }

  // --- drag and drop ---
  function dropOn(targetId) {
    if (!drag || !canEdit) return;
    const d = drag; drag = null;
    if (d.kind === 'policy') {
      const n = addNode(draft, { policy: d.id, variant: d.variant ?? null, parentId: targetId });
      expanded.add(n.id);
      paintNodes(); touch();
      return;
    }
    const res = reparent(draft, d.id, targetId);
    if (!res.ok) { notify(res.reason, { variant: 'warning', id: 'org-reparent' }); return; }
    paintNodes(); touch();
  }

  function startDrag(d, ev) {
    drag = d;
    // Firefox starts no drag without data on the transfer; the page keeps the real payload in `drag`.
    try { ev?.dataTransfer?.setData('text/plain', `${d.kind}:${d.id}`); if (ev?.dataTransfer) ev.dataTransfer.effectAllowed = 'copyMove'; } catch { /* the page keeps `drag` */ }
    nodesSlot.classList.add('org-dragging');
  }
  function endDrag() { drag = null; nodesSlot.classList.remove('org-dragging'); }

  function dropTarget(row, id) {
    if (!canEdit) return;
    row.addEventListener('dragover', (ev) => { if (!drag) return; ev.preventDefault?.(); row.classList.add('org-drop'); });
    row.addEventListener('dragleave', () => row.classList.remove('org-drop'));
    row.addEventListener('drop', (ev) => { ev.preventDefault?.(); row.classList.remove('org-drop'); nodesSlot.classList.remove('org-dragging'); dropOn(id); });
  }

  // --- nodes ---
  // "When no answer for N h → ..." on the user node. Chart key user.no_answer; the choice
  // "no deadline" drops the key, which is today's behaviour (the question waits in the Inbox until you answer).
  const noAnswerUnit = { key: null };
  function noAnswerField() {
    const u = draft.user;
    const na = u.no_answer ?? null;
    const dis = !canEdit;
    const split = splitSeconds(na?.after_seconds);
    const unitKey = noAnswerUnit.key && NO_ANSWER_UNITS.some((x) => x.key === noAnswerUnit.key) && split.value === 0 ? noAnswerUnit.key : split.unit;
    const unitSeconds = NO_ANSWER_UNITS.find((x) => x.key === unitKey).seconds;
    const nodeOptions = nodesOf(draft).map((n) => ({ value: n.id, label: n.title || n.id }));
    const unitSel = selectEl(NO_ANSWER_UNITS.map((x) => ({ value: x.key, label: x.key })), unitKey, { label: 'Unit of the time without an answer', disabled: dis || !na,
      onChange: (k) => { noAnswerUnit.key = k; const secs = NO_ANSWER_UNITS.find((x) => x.key === k).seconds; if (na) setNoAnswerAfter(u, String(split.value), secs); paintNodes(); touch(); } });
    const thenSel = selectEl([{ value: '', label: 'no deadline — keep waiting in Threads' }, { value: 'hold', label: 'keep it held' }, { value: 'default', label: 'take the default' }, { value: 'escalate', label: 'escalate to…' }],
      na?.then ?? '', { label: 'What happens when you do not answer', disabled: dis,
        onChange: (v) => { setNoAnswerThen(u, v, nodeOptions[0]?.value ?? ''); paintNodes(); touch(); } });
    const after = numEl(na ? split.value : '', { label: 'Time without an answer from you', disabled: dis || !na, placeholder: 'none',
      onChange: (t) => { if (!setNoAnswerAfter(u, t, unitSeconds)) notify('A whole number of up to a year, please.', { variant: 'warning', id: 'org-noanswer' }); paintNodes(); touch(); } });
    const target = na?.then === 'escalate'
      ? selectEl(nodeOptions, nodeOptions.some((o) => o.value === na.escalate_to) ? na.escalate_to : (nodeOptions[0]?.value ?? ''), { label: 'Who a question escalates to', disabled: dis, onChange: (v) => { setNoAnswerTarget(u, v); touch(); } })
      : null;
    return el('div', { class: 'org-f org-wide org-noanswer', 'data-no-answer': '' }, el('span', { class: 'org-f-l' }, 'When no answer for'),
      el('span', { class: 'org-inline' }, after, unitSel, ' → ', thenSel, target),
      el('span', { class: 'help' }, 'Saved as user.no_answer in the chart. With no deadline a question waits for you in Threads until you answer, as it does today.'));
  }

  function userRow() {
    const u = draft.user;
    const row = el('div', { class: 'org-ed-node org-ed-user', 'data-node': u.id },
      el('span', { class: 'org-handle', title: 'the user node cannot be removed or moved' }, '⋮⋮'),
      el('div', { class: 'org-ed-main' },
        el('div', { class: 'org-ed-title' }, chip('you', 'user'), el('b', {}, u.principal || u.id), el('span', { class: 'muted tiny' }, `${u.id} · top of the chart`), el('span', { class: 'org-grow' }), chip('rules tier 3 · locked', 'crit')),
        el('div', { class: 'org-ed-fields' },
          fieldBox('Also rules on', checkEl('tier 2', (u.rules ?? []).includes('tier2'), { label: 'The user also rules tier 2', disabled: !canEdit, onChange: (on) => { u.rules = on ? ['tier2', 'tier3'] : ['tier3']; touch(); } })),
          fieldBox('Reach', selectEl([{ value: 'inbox', label: 'Threads' }, { value: 'push', label: 'Threads + push' }], u.reach ?? 'inbox', { label: 'How the user is reached', disabled: !canEdit, onChange: (v) => { u.reach = v; touch(); } })),
          noAnswerField())));
    dropTarget(row, u.id);
    return row;
  }

  function nodeRow(node, depth) {
    const open = expanded.has(node.id);
    const cls = `org-ed-node org-depth-${Math.min(depth, 7)}${open ? ' org-open' : ''}`;
    const summary = el('span', { class: 'muted tiny org-ed-sum' });
    const heading = el('b', { class: 'org-ed-name' });
    const refresh = () => {
      heading.textContent = node.title || node.id;
      const v = variantList(node).map((x) => (x.maxShare != null ? `${x.key} ≤ ${Math.round(x.maxShare * 100)} %` : x.key)).join(' | ');
      summary.textContent = `max ${node.maxLive}${node.stopLaunchingAt != null && node.stopLaunchingAt < node.maxLive ? ` · stop at ${node.stopLaunchingAt}` : ''} · ${v || 'any variant'}${(node.rules ?? []).length ? ` · rules ${node.rules.join(', ')}` : ' · asks, never rules'}`;
    };
    refresh();
    const problemSlot = el('div', { class: 'org-ed-problems', 'data-problems': node.id });
    const toggle = el('button', { class: 'btn btn-small', type: 'button', 'aria-expanded': open ? 'true' : 'false', 'aria-label': `${open ? 'Collapse' : 'Expand'} ${node.title || node.id}`, onclick: () => { if (open) expanded.delete(node.id); else expanded.add(node.id); paintNodes(); } }, open ? '▾ collapse' : '▸ edit');
    const remove = canEdit ? el('button', { class: 'btn btn-small btn-danger', type: 'button', 'aria-label': `Remove ${node.title || node.id}`, onclick: () => { removeNode(draft, node.id); expanded.delete(node.id); paintNodes(); touch(); } }, 'remove') : null;
    const handle = el('span', { class: 'org-handle', title: canEdit ? 'drag onto another node to re-parent' : 'moving a node needs Maintainer', 'aria-hidden': 'true', draggable: canEdit ? 'true' : null }, '⋮⋮');
    if (canEdit) {
      handle.addEventListener('dragstart', (ev) => startDrag({ kind: 'node', id: node.id }, ev));
      handle.addEventListener('dragend', endDrag);
    }
    const main = el('div', { class: 'org-ed-main' },
      el('div', { class: 'org-ed-title' }, heading, chip(`policy ${node.policy}`, 'good'), el('span', { class: 'org-grow' }), summary, el('span', { class: 'org-ed-actions' }, toggle, remove)),
      problemSlot,
      open ? nodeFields(node, refresh) : null);
    const row = el('div', { class: cls, 'data-node': node.id }, handle, main);
    dropTarget(row, node.id);
    return row;
  }

  function nodeFields(node, refresh) {
    const dis = !canEdit;
    const rosterEntry = roster().find((p) => p.key === node.policy) ?? { key: node.policy, variants: [] };
    const others = nodesOf(draft).filter((n) => n.id !== node.id);
    const below = descendantIds(draft, node.id);
    const parents = [{ value: draft.user.id, label: `you (${draft.user.principal || draft.user.id})` }, ...others.filter((n) => !below.has(n.id)).map((n) => ({ value: n.id, label: n.title || n.id }))];
    const set = (fn) => { fn(); refresh(); touch(); };
    const bf = budgetForm(node);
    const budgetEdit = (patch) => { setBudget(node, { ...budgetForm(node), ...patch }); refresh(); touch(); };
    const variantRow = (key) => {
      const v = variantList(node).find((x) => x.key === key);
      const parts = [checkEl(key, !!v, { label: `Allow variant ${key}`, disabled: dis, onChange: (on) => { toggleVariant(node, key, on); paintNodes(); touch(); } })];
      if (v) {
        parts.push(el('span', { class: 'org-share' }, 'at most ',
          numEl(v.maxShare != null ? Math.round(v.maxShare * 100) : '', { label: `Share cap of ${key} in percent`, disabled: dis, placeholder: 'any', onChange: (t) => { if (setVariantShare(node, key, t)) { refresh(); touch(); } else paintNodes(); } }), ' %'));
      }
      return el('div', { class: 'org-variant' }, parts);
    };
    const knownKeys = [...new Set([...rosterEntry.variants, ...variantList(node).map((v) => v.key)])];
    return el('div', { class: 'org-ed-fields' },
      fieldBox('Title', textEl(node.title ?? '', { label: 'Title', disabled: dis, onChange: (t) => set(() => { if (t.trim()) node.title = t.trim(); else delete node.title; }) })),
      fieldBox('Policy', selectEl(roster().map((p) => ({ value: p.key, label: p.key })), node.policy, { label: 'Policy (from the roster)', disabled: dis, onChange: (v) => { node.policy = v; refresh(); paintNodes(); touch(); } }), 'a roster policy; its approved variants are the choices'),
      fieldBox('Reports to', selectEl(parents, parents.some((p) => p.value === node.reportsTo) ? node.reportsTo : draft.user.id, { label: 'Reports to', disabled: dis, onChange: (v) => { const r = reparent(draft, node.id, v); if (r.ok) { paintNodes(); touch(); } else notify(r.reason, { variant: 'warning', id: 'org-reparent' }); } })),
      fieldBox('Max live', numEl(node.maxLive, { label: 'Max live', disabled: dis, onChange: (t) => set(() => setCount(node, 'maxLive', t, { required: true })) })),
      fieldBox('Stop launching at', numEl(node.stopLaunchingAt ?? '', { label: 'Stop launching at', disabled: dis, placeholder: 'max live', onChange: (t) => set(() => setCount(node, 'stopLaunchingAt', t)) }), 'slots from here on are reserved'),
      fieldBox('Children cap', numEl(node.maxChildren ?? '', { label: 'Children cap', disabled: dis, placeholder: 'instance cap', onChange: (t) => set(() => setCount(node, 'maxChildren', t)) }), 'the lower of this and the instance cap wins'),
      fieldBox('Per parent', numEl(node.maxPerParent ?? '', { label: 'Max per parent', disabled: dis, placeholder: 'none', onChange: (t) => set(() => setCount(node, 'maxPerParent', t)) })),
      el('div', { class: 'org-f org-wide' }, el('span', { class: 'org-f-l' }, 'Variants allowed'), el('div', { class: 'org-variants' }, knownKeys.length ? knownKeys.map(variantRow) : el('span', { class: 'help' }, 'the roster lists no variant for this policy')),
        el('span', { class: 'help' }, 'none ticked = the policy’s own approved variants; a share cap limits how many of this node’s live sessions may use it')),
      bf.perTier
        ? fieldBox('Budget / day', el('span', { class: 'help' }, 'per-tier budget (input / cache / output) — edit it in the file view'), null, 'org-wide')
        : el('div', { class: 'org-f org-wide' }, el('span', { class: 'org-f-l' }, 'Budget / day'),
            el('span', { class: 'org-inline' },
              numEl(bf.tokens, { label: 'Budget in million tokens per day', disabled: dis, placeholder: 'none', step: 'any', onChange: (t) => budgetEdit({ tokens: t }) }), ' M tokens ',
              selectEl([{ value: 'node', label: 'per node' }, { value: 'session', label: 'per session' }], bf.per, { label: 'Budget counted per', disabled: dis || !bf.tokens, onChange: (v) => budgetEdit({ per: v }) }),
              ' warn at ', numEl(bf.warn, { label: 'Warn at percent', disabled: dis || !bf.tokens, placeholder: '—', onChange: (t) => budgetEdit({ warn: t }) }), ' % · refuse at ',
              numEl(bf.refuse, { label: 'Refuse at percent', disabled: dis || !bf.tokens, placeholder: '—', onChange: (t) => budgetEdit({ refuse: t }) }), ' %'),
            el('span', { class: 'help' }, 'raw tokens, all four tiers; at the warn share the lead is told, at the refuse share a launch under this node is refused (enforce mode)')),
      el('div', { class: 'org-f org-wide' }, el('span', { class: 'org-f-l' }, 'May launch'),
        el('div', { class: 'org-chips' }, others.length ? others.map((n) => checkEl(n.title || n.id, (node.mayLaunch ?? []).includes(n.id), { label: `May launch ${n.title || n.id}`, disabled: dis, onChange: (on) => { toggleIn(node, 'mayLaunch', n.id, on); refresh(); touch(); } })) : el('span', { class: 'help' }, 'no other node'))),
      fieldBox('Launch needs OK from', selectEl([{ value: '', label: 'nobody' }, ...others.map((n) => ({ value: n.id, label: n.title || n.id }))], node.launchNeedsOkFrom ?? '', { label: 'Launch needs OK from', disabled: dis, onChange: (v) => set(() => { if (v) node.launchNeedsOkFrom = v; else delete node.launchNeedsOkFrom; }) })),
      el('div', { class: 'org-f' }, el('span', { class: 'org-f-l' }, 'Rules on'),
        el('div', { class: 'org-chips' }, ['tier1', 'tier2'].map((t) => checkEl(`tier ${t.slice(4)}`, (node.rules ?? []).includes(t), { label: `Rules ${t}`, disabled: dis, onChange: (on) => { toggleIn(node, 'rules', t, on); if (node.rules) node.rules.sort(); refresh(); touch(); } })),
          checkEl('may redirect up', node.mayRedirectUp === true, { label: 'May redirect up', disabled: dis, onChange: (on) => set(() => { if (on) node.mayRedirectUp = true; else delete node.mayRedirectUp; }) })),
        el('span', { class: 'help' }, 'none ticked: asks the node it reports to; tier 3 always goes to you')),
      fieldBox('Residency', selectEl([{ value: '', label: 'resident (default)' }, { value: 'resident', label: 'resident' }, { value: 'heartbeat', label: 'heartbeat' }], node.residency ?? '', { label: 'Residency', disabled: dis, onChange: (v) => set(() => { if (v) node.residency = v; else delete node.residency; }) })),
      el('div', { class: 'org-f' }, el('span', { class: 'org-f-l' }, 'Run caps'),
        el('span', { class: 'org-inline' },
          numEl(node.run?.maxTurns ?? '', { label: 'Max turns per run', disabled: dis, placeholder: 'turns', onChange: (t) => set(() => setRunCap(node, 'maxTurns', t)) }),
          numEl(node.run?.maxMinutes ?? '', { label: 'Max minutes per run', disabled: dis, placeholder: 'min', onChange: (t) => set(() => setRunCap(node, 'maxMinutes', t)) }),
          numEl(node.run?.maxTokensW ?? '', { label: 'Max weighted tokens per run', disabled: dis, placeholder: 'tokens', onChange: (t) => set(() => setRunCap(node, 'maxTokensW', t)) }))));
  }

  // The empty slot at the foot of the list (screen 2: "＋ add a node here — pick a roster policy, or drop a profile from the right"):
  // a roster profile dropped here becomes a node that reports to you; a node dropped here moves up to report to you.
  function dropZone() {
    if (!canEdit) return null;
    const zone = el('div', { class: 'org-dropzone', 'data-org-dropzone': '' }, '＋ add a node here — drop a profile from the roster, or pick one below');
    dropTarget(zone, draft.user.id);
    return zone;
  }

  function paintNodes() {
    const rows = treeRows(draft);
    const addPolicy = el('select', { class: 'field', 'aria-label': 'Policy of the new node' }, roster().map((p) => el('option', { value: p.key }, p.key)));
    const addParent = el('select', { class: 'field', 'aria-label': 'Parent of the new node' }, [el('option', { value: draft.user.id }, `you (${draft.user.principal || draft.user.id})`), ...nodesOf(draft).map((n) => el('option', { value: n.id }, n.title || n.id))]);
    const add = canEdit
      ? el('div', { class: 'org-add' }, el('span', { class: 'muted small' }, '＋ add a node'), addPolicy, el('span', { class: 'muted small' }, 'under'), addParent,
          el('button', { class: 'btn btn-small', type: 'button', 'data-org-add': '', onclick: () => { const n = addNode(draft, { policy: addPolicy.value || roster()[0].key, parentId: addParent.value }); expanded.add(n.id); paintNodes(); touch(); } }, 'Add'))
      : null;
    replace(nodesSlot, orgPanel({ key: 'nodes',
      title: 'Nodes', chips: [chip(`${nodesOf(draft).length} nodes · Σ max live ${sumMaxLive(draft)}`, 'neutral')],
      body: [el('p', { class: 'help' }, canEdit ? 'Drag a node’s handle onto another node to re-parent it, or pick “Reports to”; drag a roster profile onto a node to add one under it. A node that reports to no one reports to you.' : 'The nodes of this chart, top to bottom.'),
        el('div', { class: 'org-ed-general', 'data-general-problems': '' }),
        el('div', { class: 'org-ed-list' }, rows.map((r) => (r.node ? nodeRow(r.node, r.depth) : userRow()))), dropZone(), add],
    }));
    paintNodeProblems();
  }

  function paintNodeProblems() {
    const { byNode, general } = problemsNow();
    const gen = nodesSlot.querySelector('[data-general-problems]');
    if (gen) replace(gen, general.map((l) => el('div', { class: 'org-bad' }, '✗ ', l)));
    for (const slot of nodesSlot.querySelectorAll('.org-ed-problems')) {
      const id = slot.getAttribute('data-problems');
      const lines = byNode.get(id) ?? [];
      replace(slot, lines.length ? lines.map((l) => el('div', { class: 'org-bad' }, '✗ ', l.replace(/^nodes\[[^\]]+\]\.?/, ''))) : null);
      const row = slot.closest('.org-ed-node');
      row?.classList.toggle('org-has-problem', lines.length > 0);
    }
    for (const t of [1, 2, 3]) {
      const slot = classesSlot.querySelector(`[data-class-problems="${t}"]`);
      if (slot) replace(slot, (problemsNow().byTier.get(t) ?? []).map((l) => el('div', { class: 'org-bad' }, '✗ ', l)));
    }
  }

  // --- question classes ---
  function paintClasses() {
    const dis = !canEdit;
    draft.questionClasses ??= [];
    const rulers = [{ value: draft.user.id, label: `you (${draft.user.principal || draft.user.id})` }, ...nodesOf(draft).map((n) => ({ value: n.id, label: n.title || n.id }))];
    const told = (c) => rulers.filter((r) => r.value !== c.ruledBy);
    const rows = [1, 2, 3].map((tier) => {
      const c = draft.questionClasses.find((x) => x.tier === tier);
      if (!c) {
        return el('tr', { 'data-class': String(tier) }, el('td', {}, chip(String(tier), tier === 3 ? 'crit' : tier === 2 ? 'info' : 'neutral')), el('td', { colspan: '5' },
          el('span', { class: 'muted small' }, 'no class declared '), canEdit ? el('button', { class: 'btn btn-small', type: 'button', onclick: () => { draft.questionClasses.push({ tier, name: TIER_WORDS[tier], matches: [], ruledBy: tier === 3 ? draft.user.id : (nodesOf(draft)[0]?.id ?? draft.user.id), tell: [] }); draft.questionClasses.sort((a, b) => a.tier - b.tier); paintClasses(); touch(); } }, `Add tier ${tier}`) : null));
      }
      const locked = tier === 3;
      return el('tr', { 'data-class': String(tier) },
        el('td', {}, chip(String(tier), tier === 3 ? 'crit' : tier === 2 ? 'info' : 'neutral')),
        el('td', {}, textEl(c.name, { label: `Name of tier ${tier}`, disabled: dis, onChange: (t) => { c.name = t.trim() || TIER_WORDS[tier]; touch(); } })),
        el('td', {}, el('textarea', { class: 'field org-matches', rows: '3', 'aria-label': `What tier ${tier} matches, one per line`, disabled: dis, value: (c.matches ?? []).join('\n'),
          onchange: (ev) => { c.matches = String(ev.target?.value ?? '').split('\n').map((s) => s.trim()).filter(Boolean); touch(); } })),
        el('td', {}, locked
          ? el('span', { class: 'org-lock' }, selectEl([{ value: draft.user.id, label: 'you' }], draft.user.id, { label: 'Tier 3 is ruled by you', disabled: true, onChange: () => {} }), chip('locked', 'crit'))
          : selectEl(rulers, c.ruledBy, { label: `Who rules tier ${tier}`, disabled: dis, onChange: (v) => { c.ruledBy = v; c.tell = (c.tell ?? []).filter((x) => x !== v); paintClasses(); touch(); } })),
        el('td', {}, locked ? '—' : el('div', { class: 'org-chips' }, told(c).map((r) => checkEl(r.label, (c.tell ?? []).includes(r.value), { label: `Also tell ${r.label} about tier ${tier}`, disabled: dis, onChange: (on) => { const l = new Set(c.tell ?? []); if (on) l.add(r.value); else l.delete(r.value); c.tell = [...l]; touch(); } })))),
        el('td', {}, el('div', { 'data-class-problems': String(tier) })));
    });
    replace(classesSlot, orgPanel({ key: 'classes',
      title: 'Question classes', chips: [chip('what a tier means here, and who rules', 'neutral')],
      body: [el('div', { class: 'org-tbl org-scroll org-classes' }, el('table', {}, el('thead', {}, el('tr', {}, ['Tier', 'Name', 'Matches (one per line)', 'Ruled by', 'Also tell', ''].map((h) => el('th', {}, h)))), el('tbody', {}, rows))),
        el('p', { class: 'help' }, 'Tier words are free text per chart; tier 3 is ruled by you in every chart and cannot be handed to a node.')],
    }));
    paintNodeProblems();
  }

  // --- roster + settings ---
  function paintRoster() {
    const addFromRoster = (policy, variant) => { const n = addNode(draft, { policy, variant }); expanded.add(n.id); paintNodes(); touch(); };
    const chipFor = (policy, variant) => {
      const label = variant ? `${policy} · ${variant}` : policy;
      const c = chip(label, variant === 'codex' ? 'info' : 'neutral', canEdit ? 'drag onto a node to add one under it, or click to add under you' : null);
      if (canEdit) {
        c.setAttribute('draggable', 'true');
        c.setAttribute('role', 'button'); c.setAttribute('tabindex', '0');
        c.setAttribute('aria-label', `Add ${label} to the chart`);
        c.setAttribute('data-roster', variant ? `${policy}:${variant}` : policy);
        c.addEventListener('dragstart', (ev) => startDrag({ kind: 'policy', id: policy, variant }, ev));
        c.addEventListener('dragend', endDrag);
        c.addEventListener('click', () => addFromRoster(policy, variant));
        c.addEventListener('keydown', (ev) => { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault?.(); addFromRoster(policy, variant); } });
      }
      return c;
    };
    // one chip per policy, and a "policy · variant" chip for every variant after the first ("Overseer", "Overseer · codex")
    const chips = roster().flatMap((p) => [chipFor(p.key, null), ...p.variants.slice(1).map((v) => chipFor(p.key, v))]);
    replace(rosterSlot, orgPanel({ key: 'roster',
      title: 'Roster', chips: [chip(policyRows ? 'from the workspace’s roles' : 'standard roles', 'good')],
      body: [el('div', { class: 'org-chips org-roster' }, chips),
        canEdit ? el('p', { class: 'help' }, 'Drag a profile onto a node (or onto the empty slot at the foot of the list) to add it under that node; a click adds it under you. A “· variant” profile starts with only that variant allowed.') : null,
        el('p', { class: 'help' }, 'A node binds a POLICY; its allowed variants are that policy’s approved ones. Model, effort, permission mode and capabilities stay on the roster — the chart never overrides them.')],
    }));
  }

  // --- "where these rules live today" (screen 2's last card): the places the chart replaces or sits above ---
  function paintToday() {
    replace(todaySlot, orgPanel({ key: 'today',
      title: 'Where these rules live today', chips: [chip('today', 'good')],
      body: [el('ul', { class: 'org-today' },
        el('li', {}, 'Caps on running sessions and children per parent → ', el('a', { href: '#/settings' }, 'Settings › Instance')),
        el('li', {}, 'Delegation depth and who may delegate → the roster profile columns (', el('a', { href: '#/settings' }, 'Settings › Roles'), ')'),
        el('li', {}, 'Counts per role and variant shares (“six Overseers, at most half on codex”) → memories and standing rules the Chief applies by hand'),
        el('li', {}, '“Never answer on the user’s behalf” → a sentence in the Chief’s prompt')),
        el('p', { class: 'help' }, 'The chart turns those into rows of this document. The memories stay as history; once a chart is the default, the daemon reads the chart, and an instance cap still wins when it is lower.')],
    }));
  }

  async function pickDefault(on) {
    try {
      await api.put(`${wsUrl}/${encodeURIComponent(name)}/default`, { default: on });
      charts = await loadOrgCharts(workspace, { strict: true });
      chartRow = charts.find((c) => c.name === name) ?? chartRow;
      notify(on ? `${name} is now the default organisation.` : 'Back to the plain delegation tree.', { variant: 'success', id: 'org-pick' });
    } catch (e) {
      notify(friendlyMessage(e), { variant: 'critical', id: 'org-pick' });
    }
    paintSettings();
  }

  function paintSettings() {
    const dis = !canEdit;
    const flows = draft.flows ?? [];
    const lockHelp = 'fixed when the chart is created — the daemon refuses a revision that changes it';
    replace(settingsSlot, orgPanel({ key: 'settings',
      title: 'Chart settings', chips: [chip(`${draft.kind} · ${draft.enforcement ?? 'enforce'}`, 'neutral')],
      body: [el('dl', { class: 'kv org-kv' },
        el('dt', {}, 'Name'), el('dd', {}, textEl(draft.name, { label: 'Name', disabled: true, onChange: () => {} }), chip('locked', 'neutral')),
        el('dt', {}, 'Kind'), el('dd', {}, selectEl(['engineering', 'marketing', 'research', 'custom'].map((k) => ({ value: k, label: k })), draft.kind, { label: 'Kind', disabled: true, onChange: () => {} }), el('span', { class: 'help' }, lockHelp)),
        el('dt', {}, 'Enforcement'), el('dd', {}, ...['enforce', 'advise'].map((m) => {
          const r = el('input', { type: 'radio', name: 'org-enforcement', 'aria-label': m, checked: (draft.enforcement ?? 'enforce') === m, disabled: true });
          return el('div', { class: 'org-radio' }, el('label', { class: 'org-check' }, r, ' ', el('b', {}, m)), el('span', { class: 'help' }, m === 'enforce' ? 'a launch over a node cap is refused, naming the node' : 'launch allowed, a warning on the board and in the reply'));
        })),
        el('dt', {}, 'Workspace default'), el('dd', {}, checkEl('use for plans that pick nothing', chartRow.workspaceDefault, { label: 'Use as the workspace default', disabled: dis, onChange: (on) => pickDefault(on) }), el('span', { class: 'help' }, 'applies at once; not part of a revision')),
        el('dt', {}, 'Flow'), el('dd', {}, flows.length ? flows.map((f, i) => el('div', { class: 'org-flow-ed', 'data-flow': String(i) },
          selectEl(nodesOf(draft).map((n) => ({ value: n.id, label: n.title || n.id })), f.at, { label: 'Flow runs at', disabled: dis, onChange: (v) => { f.at = v; touch(); } }),
          textEl(stepsText(f.steps), { label: 'Flow steps', disabled: dis, placeholder: 'implement → verify → merge', onChange: (t) => { const s = parseSteps(t); if (s.length) f.steps = s; paintSettings(); touch(); } }),
          checkEl('daemon advances', f.daemonAdvances === true, { label: 'The daemon advances the flow', disabled: dis, onChange: (on) => { f.daemonAdvances = on; touch(); } }))) : el('span', { class: 'help' }, 'no flow declared'))),
        el('p', { class: 'help' }, 'Saving a revision does not touch running sessions; it applies to the next launch and the next question. The previous revision stays readable in the file view.')],
    }));
  }

  // --- the checks card + save ---
  async function save() {
    if (!canEdit || saving || !isDirty()) return;
    saving = true; paintBar(); paintChecks();
    try {
      const verdict = check.state === 'ok' && !check.pending ? check : await runCheck();
      if (verdict.state !== 'ok') return;
      const res = await api.put(`${wsUrl}/${encodeURIComponent(name)}${note.trim() ? `?note=${encodeURIComponent(note.trim())}` : ''}`, rawBody(serializeChart(draft)));
      lastSaved = { revision: res.revision, sha256: res.sha256 };
      base = cloneDoc(draft);
      note = '';
      const fresh = await api.get(`${wsUrl}/${encodeURIComponent(name)}`, { fresh: true });
      chartRow = fresh.chart; revisions = fresh.revisions ?? revisions;
      check = { state: 'idle' };
      notify(`Saved ${name} as revision ${res.revision}.`, { variant: 'success', id: 'org-save' });
    } catch (e) {
      if (Array.isArray(e?.problems) && e.problems.length) check = { state: 'refused', problems: e.problems };
      else check = { state: 'error', message: friendlyMessage(e) };
      notify(friendlyMessage(e), { variant: 'critical', id: 'org-save' });
    } finally {
      saving = false;
      paintBar(); paintChecks(); paintNodeProblems(); paintSettings();
    }
  }

  function paintChecks() {
    const dirty = isDirty();
    let status;
    if (check.state === 'refused') {
      const { general, byNode, byTier } = sortProblems(check.problems);
      const where = (id) => nodesOf(draft).find((n) => n.id === id)?.title || id;
      status = [notice('critical', `The daemon refuses this chart (${check.problems.length} problem${check.problems.length === 1 ? '' : 's'}). Nothing is saved.`),
        el('ul', { class: 'org-checks', 'data-checks': 'refused' },
          general.map((l) => el('li', { class: 'org-bad' }, '✗ ', l)),
          [...byNode].flatMap(([id, lines]) => lines.map((l) => el('li', { class: 'org-bad' }, '✗ ', el('b', {}, `${where(id)}: `), l.replace(/^nodes\[[^\]]+\]\.?/, '')))),
          [...byTier].flatMap(([, lines]) => lines.map((l) => el('li', { class: 'org-bad' }, '✗ ', l))))];
    } else if (check.state === 'ok') {
      status = [el('ul', { class: 'org-checks', 'data-checks': 'ok' },
        el('li', { class: 'org-ok' }, '✓ The daemon accepts this chart: every reference resolves, no cycle, tier 3 is yours.'),
        el('li', { class: 'org-ok' }, `✓ Σ max live ${sumMaxLive(draft)} fits the instance cap.`),
        el('li', { class: 'org-ok' }, `✓ Saving makes revision ${check.wouldBeRevision ?? revisionNow()} · sha256 ${short(check.sha256)}`))];
    } else if (check.state === 'checking' || check.pending) {
      status = [el('p', { class: 'muted small', 'data-checks': 'checking' }, 'Checking with the daemon…')];
    } else if (check.state === 'error') {
      status = [notice('warning', `Could not check: ${check.message}`)];
    } else {
      status = [el('p', { class: 'muted small', 'data-checks': 'idle' }, dirty ? 'Edited — the daemon checks it as you go.' : 'No changes yet. Every edit is checked by the daemon before you can save.')];
    }
    const saved = lastSaved ? notice('success', `Saved as revision ${lastSaved.revision} · sha256 ${short(lastSaved.sha256)}. `, el('a', { href: chartHref(ORG_FILE_HASH, name, lastSaved.revision) }, 'File view'), ' · ', el('a', { href: chartHref(ORG_PAGE_HASH, name) }, 'Chart')) : null;
    const noteInput = el('input', { class: 'field', type: 'text', 'aria-label': 'Note for this revision', placeholder: 'note for this revision (optional)', value: note, disabled: !canEdit });
    noteInput.addEventListener('change', () => { note = noteInput.value; });
    replace(checksSlot, orgPanel({ key: 'checks',
      title: 'Checks before save', chips: [chip('live — the daemon', 'neutral')],
      body: [...status, saved,
        canEdit ? el('div', { class: 'org-save-row' }, noteInput,
          el('button', { class: 'btn btn-primary btn-small', type: 'button', 'data-org-save': '', disabled: !dirty || saving || check.state === 'refused', onclick: save }, saving ? 'Saving…' : `Save as rev ${revisionNow()}`)) : null,
        el('p', { class: 'help' }, `Saving makes revision ${revisionNow()}. Running sessions are not touched; the new revision applies to the next launch and the next question. The previous revision stays readable.`)],
    }));
    syncHead();
  }

  // --- the header (two lines, orgChartFile.js chartHeader) + load from file ---
  // Line 1: the name, editing · rev n → n+1 (· unsaved), kind, mode, previous / next chart, Chart | Edit | File, Validate and Save as
  // rev n; line 2: where it is, what a save and a load do, then Load from file… and Discard. Validate and Save are the same two buttons
  // across repaints (syncHead keeps them in step with the check); Save calls the page's own save().
  const ask = (opts) => (ctx.confirm ?? confirmDialog)(opts); // ctx.confirm: the tests' seam (the releaseBuilder.js precedent), Promise<boolean>
  const confirmLeave = () => ask({
    title: 'Leave the unsaved edits?', body: `The edits to ${name} are not saved; leaving this page drops them.`,
    confirmLabel: 'Leave without saving', cancelLabel: 'Stay', danger: true,
  });
  const mayLeave = () => (!isDirty() ? true : confirmLeave());
  // The router's one leave guard (app.js ctx.guardLeave) asks this same question before EVERY way out —
  // breadcrumb, side menu, any link, Back / Forward, reload / tab close; previous / next and Chart | Edit | File then just navigate
  // and the router asks once. Where no router guard is offered (a pinned tab, a bare ctx) the local guard stays.
  const unguard = typeof ctx.guardLeave === 'function' ? ctx.guardLeave({ isDirty, ask: confirmLeave }) : null;
  async function leaveTo(hash) { if (unguard) ctx.navigate(hash); else if ((await mayLeave()) === true) ctx.navigate(hash); }
  const validateBtn = el('button', { class: 'btn btn-small', type: 'button', 'data-org-validate': '', title: 'Ask the daemon to check the draft now', onclick: () => { if (!saving) runCheck(); } }, 'Validate');
  const headSave = el('button', { class: 'btn btn-primary btn-small', type: 'button', 'data-org-head-save': '', onclick: save });
  function syncHead() {
    headSave.disabled = !isDirty() || saving || check.state === 'refused';
    headSave.textContent = saving ? 'Saving…' : `Save as rev ${revisionNow()}`;
    validateBtn.disabled = saving;
  }

  function paintBar() {
    const dirty = isDirty();
    const fileInput = el('input', { type: 'file', accept: '.json,application/json', 'aria-label': 'Load a chart file into the editor', class: 'org-file-input', 'data-org-load': '' });
    fileInput.addEventListener('change', async () => {
      const f = fileInput.files?.[0];
      if (!f) return;
      try {
        const text = await readFileText(f);
        const doc = JSON.parse(text.replace(/^﻿/, ''));
        if (!doc || doc.name !== name) { notify(`That file is chart ${doc?.name ? `“${doc.name}”` : 'without a name'}, not ${name}. Use the file view to import another chart.`, { variant: 'warning', id: 'org-load' }); return; }
        draft = cloneDoc(doc);
        paintAll(); scheduleCheck();
      } catch (e) {
        notify(`That file could not be read: ${friendlyMessage(e)}`, { variant: 'critical', id: 'org-load' });
      }
    });
    const state = canEdit ? chip(`editing · rev ${latest()} → rev ${revisionNow()}${dirty ? ' · unsaved' : ''}`, dirty ? 'warn' : 'info') : chip(`rev ${latest()} · read-only`, 'neutral');
    state.setAttribute('data-org-state', canEdit ? (dirty ? 'unsaved' : 'saved') : 'read-only');
    const advise = chartRow.enforcement === 'advise';
    syncHead();
    replace(headSlot, chartHeader(ctx, {
      workspace, name, view: 'edit', title: name, charts,
      chips: [state, chip(chartRow.kind, 'neutral'), chip(advise ? 'advise' : 'enforce', advise ? 'neutral' : 'warn'), shrinkChip('kind, enforcement and the declared default are fixed at revision 1')],
      actions: canEdit ? [validateBtn, headSave] : [],
      what: canEdit
        ? `a save is revision ${revisionNow()}, checked by the daemon first; running sessions keep the revision they were launched under · a loaded file of this chart becomes the draft, nothing is saved until you save`
        : 'read-only: editing an organisation needs Maintainer in this workspace',
      more: [
        canEdit ? el('label', { class: 'btn btn-small' }, 'Load from file…', fileInput) : null,
        canEdit ? el('button', { class: 'btn btn-small', type: 'button', 'data-org-discard': '', disabled: !dirty, onclick: () => { draft = cloneDoc(base); check = { state: 'idle' }; paintAll(); } }, 'Discard') : null],
      go: (other) => leaveTo(chartHref(ORG_EDIT_HASH, other)),
      guard: unguard ? null : mayLeave,
    }));
  }

  function paintAll() { paintBar(); paintNodes(); paintClasses(); paintRoster(); paintSettings(); paintChecks(); paintToday(); }

  // the nodes with something to look at start open: the top of the chart and (once the daemon names them) the ones in trouble
  for (const n of nodesOf(draft)) if (n.reportsTo === draft.user.id) expanded.add(n.id);
  replace(container, root(
    headSlot, readOnly,
    el('div', { class: 'org-ed-grid' }, el('div', {}, nodesSlot, classesSlot), el('div', {}, checksSlot, settingsSlot, rosterSlot, todaySlot))));
  paintAll();
  return () => { clearTimeout(timer); seq++; unguard?.(); };
}
