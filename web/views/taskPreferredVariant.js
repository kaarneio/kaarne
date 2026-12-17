// SPDX-License-Identifier: AGPL-3.0-or-later
// A task's preferredVariant from the dashboard: the
// select a task row shows so a human can narrow which execution variant
// ("claude", "codex", ...) a launch for that task defaults to. It only narrows
// the workspace default; an explicit human launch choice still wins.
//
// SERVER GAP: today
// GET /api/work/tasks rows carry no preferred-variant field and PATCH
// /api/work/tasks/:id accepts only status/close_note/title/body/priority/
// plan_id -- the value is settable only through MCP work(action=update,
// preferredVariant). So the control is FEATURE-GATED on the row: it renders only
// when the task row carries `preferredVariant` (or `preferred_variant`), and the
// PATCH body is { preferredVariant: "<variantKey>" | "" }. The moment the server
// exposes the field the select appears with no further web change; until then
// nothing renders (and nothing is fetched), so no always-failing control ships.
//
// Pure functions plus one DOM builder (no fetch of its own: the caller injects
// `patch`), so node --test can pin them.

import { variantPick } from './settings/variantPick.js'; // The one variant control

// The task row's current preference as a string ('' = none), or null when the
// row has no such field (server does not expose it -> no control).
export function taskPreferredVariant(task) {
  if (task && Object.prototype.hasOwnProperty.call(task, 'preferredVariant')) return task.preferredVariant || '';
  if (task && Object.prototype.hasOwnProperty.call(task, 'preferred_variant')) return task.preferred_variant || '';
  return null;
}

export const supportsPreferredVariant = (task) => taskPreferredVariant(task) !== null;

// [{ value, label, available }] -- "No preference" first, then one option per
// distinct variantKey across the workspace's policies (a task's preference is a
// bare variant key, not policy/variant), listing which policies carry it.
export function preferredVariantOptions(policies) {
  const byKey = new Map();
  for (const policy of Array.isArray(policies) ? policies : []) {
    for (const v of Array.isArray(policy?.variants) ? policy.variants : []) {
      if (!v?.variantKey) continue;
      if (!byKey.has(v.variantKey)) byKey.set(v.variantKey, { harness: v.harness || '', policies: [], available: false });
      const entry = byKey.get(v.variantKey);
      entry.policies.push(policy.policyKey);
      if (v.available !== false) entry.available = true;
    }
  }
  const options = [{ value: '', label: 'No preference (workspace default)', available: true, key: 'role default', sub: 'no preference' }];
  for (const [key, e] of byKey) {
    options.push({
      value: key,
      label: `${key}${e.harness ? ` (${e.harness})` : ''} — ${e.policies.join(', ')}${e.available ? '' : ' — unavailable'}`,
      available: e.available,
      key,
      sub: [e.harness, e.policies.join(', ')].filter(Boolean).join(' · '),
    });
  }
  return options;
}

export const taskPreferredVariantPayload = (value) => ({ preferredVariant: String(value ?? '') });

// A Map<workspaceSlug, options[]> for the tasks that support the field. Fetches
// each workspace's policies once, and not at all when no row carries the field.
// `getPolicies(slug)` is injected; a failed fetch just leaves that workspace out.
export async function loadPreferredVariantOptions(tasks, getPolicies, fallbackWorkspace = null) {
  const slugs = new Set();
  for (const t of tasks ?? []) {
    if (supportsPreferredVariant(t)) {
      const slug = t.workspace_id ?? fallbackWorkspace;
      if (slug) slugs.add(slug);
    }
  }
  const out = new Map();
  await Promise.all([...slugs].map(async (slug) => {
    try { out.set(slug, preferredVariantOptions(await getPolicies(slug))); } catch { /* best-effort */ }
  }));
  return out;
}

// The picker for one task row, or null (field unsupported by the server, or no
// options loaded). The
// `.variant-pick` chip control the role cards use (not a <select> of bare
// keys) — first chip "role default" (= no preference), one chip per variant key,
// an unavailable one listed and dimmed with its reason as the tooltip. A pick
// PATCHes { preferredVariant }; `patch(body)` rejects on refusal, the pressed
// chip snaps back to the true value and `onError(e)` is called.
export function preferredVariantControl(task, options, { patch, onError } = {}) {
  const current = taskPreferredVariant(task);
  if (current === null || !Array.isArray(options) || options.length === 0 || typeof patch !== 'function') return null;
  const choices = options.some((o) => o.value === current) || !current
    ? options
    : [...options, { value: current, label: `${current} (not in this workspace's policies)`, available: false, key: current, sub: 'not in this workspace\'s policies' }];
  const node = variantPick({
    chips: choices.map((o) => ({
      value: o.value,
      key: o.key ?? (o.value || 'role default'),
      sub: o.sub ?? '',
      tone: o.available === false ? 'off' : 'good',
      title: o.label,
    })),
    value: current,
    label: `Preferred variant of ${task.title}`,
    onPick: (next) => patch(taskPreferredVariantPayload(next)),
    onError: (e) => onError?.(e),
    className: 'task-variant-pick',
    title: 'Narrows the workspace default variant for launches from this task. An explicit launch choice still overrides it.',
  });
  return node;
}
