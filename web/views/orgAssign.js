// SPDX-License-Identifier: AGPL-3.0-or-later
// The Assign control: a Maintainer puts a running session that
// has no node onto a node of the chart that governs it (POST /api/workspaces/:slug/org-charts/:name/assign, OrgChartRoutes.cpp;
// docs/org-chart.md "Assigning a running session to a node"). The daemon decides; this module only offers the nodes a
// session's policy can sit on, sends the one write, and shows what came back: the node's name once bound, the daemon's own
// sentence when refused.
//
// MODULE BOUNDARY: policyKeyOf / canAssign / assignTargets / boundChipText / assignPath are pure; assignControl draws (one
// <select> when there is a choice, one button) and takes the post function as an argument, so a test drives it without a
// network. No unassign and no move (holds them).

import { el, replace } from '../dom.js';

export const assignPath = (workspace, chart) =>
  `/api/workspaces/${encodeURIComponent(workspace)}/org-charts/${encodeURIComponent(chart)}/assign`;

// The session's role policy key: the binding's, else the "policy/variant" badge's, else its role words (the daemon's
// legacy-name rule: lower case, words joined by '-'). '' = none.
export function policyKeyOf(row) {
  if (row?.binding?.policyKey) return String(row.binding.policyKey);
  if (typeof row?.policyVariant === 'string' && row.policyVariant.includes('/')) return row.policyVariant.split('/')[0];
  return String(row?.role ?? '').trim().toLowerCase().replace(/\s+/g, '-');
}

// May this session be assigned at all: live (running or sleeping) and on no node (none, or "unassigned").
export function canAssign(row) {
  if (row?.status !== 'running' && row?.status !== 'sleeping') return false;
  return row.orgNode == null || row.orgNode === '' || row.orgNode === 'unassigned';
}

// The nodes the control offers: the chart's nodes of the session's policy, the one the daemon already counts it on first.
// [{ id, title }]; empty = nothing to offer (the control is not drawn).
export function assignTargets(doc, row, countedNode = null) {
  const key = policyKeyOf(row);
  if (!key) return [];
  const nodes = (doc?.nodes ?? []).filter((n) => n.policy === key).map((n) => ({ id: n.id, title: n.title || n.id }));
  const at = nodes.findIndex((n) => n.id === countedNode);
  if (at > 0) nodes.unshift(...nodes.splice(at, 1));
  return nodes;
}

// The chip of a card: 'unbound' before, the node's name once bound (title, else id).
export function boundChipText(doc, nodeId) {
  if (!nodeId) return 'unbound';
  const node = (doc?.nodes ?? []).find((n) => n.id === nodeId);
  return node?.title || nodeId;
}

// The control. post(path, body) -> Promise<answer> (api.post); onBound(answer) after a 200. A refusal stays on the control
// as one line with the daemon's sentence; the control stays usable (the Maintainer may pick another node).
export function assignControl({ row, doc, workspace, chart, countedNode = null, post, onBound = null, messageOf = (e) => e?.message ?? String(e) }) {
  const targets = canAssign(row) ? assignTargets(doc, row, countedNode) : [];
  if (!targets.length || !workspace || !chart) return null;
  const status = el('span', { class: 'org-assign-status', role: 'status' });
  const picker = targets.length > 1
    ? el('select', { class: 'org-assign-pick', 'aria-label': 'Node to assign this session to' },
      ...targets.map((t) => el('option', { value: t.id }, t.title)))
    : null;
  const chosen = () => (picker ? picker.value || targets[0].id : targets[0].id);
  const button = el('button', {
    type: 'button', class: 'btn btn-small org-assign-btn',
    title: 'Put this session on the node (a Maintainer\'s act; the daemon checks the node\'s policy and maxLive)',
  }, targets.length > 1 ? 'Assign' : `Assign to ${targets[0].title}`);
  const box = el('span', { class: 'org-assign', 'data-session': row.sessionId }, picker, button, status);
  // The graph canvas captures the pointer on every press to pan (web/ui/graph.js bindPanZoom) and retargets the click to
  // itself; a press inside the control is kept from it (the wikiTree.js precedent), and its click and keys from the card.
  const stop = (ev) => { ev?.stopPropagation?.(); };
  box.addEventListener('pointerdown', stop);
  box.addEventListener('click', stop);
  box.addEventListener('keydown', stop);
  button.addEventListener('click', async (ev) => {
    ev?.preventDefault?.();
    const node = chosen();
    button.disabled = true;
    status.className = 'org-assign-status';
    replace(status, 'assigning…');
    try {
      const answer = await post(assignPath(workspace, chart), { sessionId: row.sessionId, node });
      status.className = 'org-assign-status org-assign-ok';
      replace(status, `on ${boundChipText(doc, answer?.orgNode ?? node)}`);
      onBound?.(answer);
    } catch (e) {
      button.disabled = false;
      status.className = 'org-assign-status org-assign-refused';
      replace(status, messageOf(e));
    }
  });
  return box;
}
