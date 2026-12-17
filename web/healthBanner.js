// SPDX-License-Identifier: AGPL-3.0-or-later
// The shell's daemon-health banner.
//
// Hidden while the daemon is healthy. When the hang watchdog reports a stalled
// periodic thread, a slow-io span past escalation, or a lead over its context
// threshold with no successor, one strip at the top of the page content names
// each of them (what, how long, where, the minidump path): a drain-thread hang
// is otherwise visible only as server.log lines and leaves a lead's rotation
// silently undone.
//
// It READS the shared feed (healthStore.js, GET /api/version `health`); it
// never polls. `node()` returns the same persistent element on every shell
// repaint (the orchestratorBar.js pattern) and subscribes on first use.
//
// describeHealth() is pure: { severity: 'ok'|'warn'|'critical', items: [{ id, text, detail }] }.
// Every string is rendered through el()/text nodes (no innerHTML): the names and
// paths come from the daemon.

import { el, replace } from './dom.js';
import { healthStore } from './healthStore.js';

// 7003505 -> "1 h 56 min"; 45000 -> "45 s"; 600000 -> "10 min".
export function formatAge(ms) {
  const total = Math.max(0, Math.round(Number(ms) / 1000));
  if (!Number.isFinite(total)) return '?';
  if (total < 60) return `${total} s`;
  const minutes = Math.floor(total / 60);
  if (minutes < 60) return `${minutes} min`;
  const hours = Math.floor(minutes / 60);
  const rest = minutes % 60;
  return rest ? `${hours} h ${rest} min` : `${hours} h`;
}

// At most this many items, then one "and N more" line (so <= cap + 1 in all).
export const BANNER_ITEM_CAP = 5;

const shortId = (id) => String(id ?? '').slice(0, 8);

export function describeHealth(health) {
  const items = [];
  let severity = 'ok';
  const raise = (to) => { if (to === 'critical' || severity === 'ok') severity = to; };
  if (!health || typeof health !== 'object') return { severity, items };

  // One item per (kind, name, site): 84 identical slow-io spans are ONE line "x84, oldest 30 min".
  // Derived from the ungrouped list, so an older daemon renders grouped too;
  // a newer daemon's `count` / `oldestAgeMs` win over the derived ones when present.
  const groups = Object.create(null);
  for (const stall of Array.isArray(health.stalls) ? health.stalls : []) {
    if (!stall || typeof stall !== 'object') continue;
    const key = `${stall.kind}:${stall.name}:${stall.site || ''}`;
    let g = groups[key];
    if (!g) { g = { key, stall, count: 0, oldest: -Infinity, critical: false, dumpPath: '' }; groups[key] = g; }
    const n = Number(stall.count);
    g.count += Number.isFinite(n) && n >= 1 ? Math.floor(n) : 1;
    const age = Number(stall.oldestAgeMs ?? stall.ageMs);
    if (Number.isFinite(age) && age > g.oldest) g.oldest = age;
    if (stall.severity === 'critical') g.critical = true;
    if (!g.dumpPath && stall.dumpPath) g.dumpPath = stall.dumpPath;
  }
  for (const g of Object.values(groups)) {
    const { stall } = g;
    raise(g.critical ? 'critical' : 'warn');
    const age = g.oldest === -Infinity ? stall.ageMs : g.oldest;
    const many = g.count > 1;
    const where = `${stall.name}${stall.site ? ` (${stall.site})` : ''}`;
    let what;
    if (stall.kind === 'slow-io') {
      what = many
        ? `Slow I/O stuck: ${where} x${g.count}, oldest ${formatAge(age)}`
        : `Slow I/O stuck for ${formatAge(age)}: ${where}`;
    } else {
      what = many
        ? `Daemon thread “${stall.name}” has stalled x${g.count}, oldest: no tick for ${formatAge(age)}`
        : `Daemon thread “${stall.name}” has stalled: no tick for ${formatAge(age)}`;
    }
    const detail = g.dumpPath ? `Hang dump: ${g.dumpPath}` : '';
    items.push({ id: `${g.key}`, text: what, detail, severity: g.critical ? 'critical' : 'warn', count: g.count });
  }
  for (const lead of Array.isArray(health.leads) ? health.leads : []) {
    raise('critical');
    items.push({
      id: `lead:${lead.sessionId}`,
      text: `Lead ${lead.role || 'session'} (${shortId(lead.sessionId)}) is over its context threshold`
        + `${Number.isFinite(lead.contextTokens) ? ` (${Number(lead.contextTokens).toLocaleString('en-US')} tokens)` : ''}`
        + ` with no successor for ${formatAge(lead.ageMs)}`,
      detail: 'Its context rotation has not happened.',
      severity: 'critical',
    });
  }
  if (items.length <= BANNER_ITEM_CAP + 1) return { severity, items };
  const hidden = items.length - BANNER_ITEM_CAP;
  const kept = items.slice(0, BANNER_ITEM_CAP);
  kept.push({ id: 'more', text: `and ${hidden} more`, detail: '', severity: items.slice(BANNER_ITEM_CAP).some((i) => i.severity === 'critical') ? 'critical' : 'warn' });
  return { severity, items: kept };
}

// createHealthBanner({ store }) — for tests; the app uses the shared `healthBanner`.
export function createHealthBanner({ store = healthStore } = {}) {
  let built = null;
  let unsub = null;
  let last = { severity: 'ok', items: [] };

  function build() {
    const title = el('strong', { class: 'health-banner-title' }, 'Daemon health');
    const list = el('ul', { class: 'health-banner-list' });
    const root = el('div', { class: 'health-banner', 'data-health': 'ok' }, title, list);
    root.hidden = true;
    built = { root, title, list };
  }

  function paint(snap) {
    if (!built) build();
    last = describeHealth(snap?.health);
    const { root, title, list } = built;
    root.hidden = last.severity === 'ok';
    root.setAttribute('data-health', last.severity);
    root.className = `health-banner health-banner-${last.severity}`;
    // The strip announces itself: an alert for critical, a polite status otherwise.
    root.setAttribute('role', last.severity === 'critical' ? 'alert' : 'status');
    replace(title, last.severity === 'critical' ? 'Daemon health: stalled' : 'Daemon health: warning');
    replace(list, ...last.items.map((item) => el('li', { class: `health-banner-item health-banner-item-${item.severity}` },
      el('span', { class: 'health-banner-text' }, item.text),
      item.detail ? el('span', { class: 'health-banner-detail muted' }, ` — ${item.detail}`) : null)));
  }

  // The persistent element; the first call subscribes to the shared feed.
  function node() {
    if (!built) { build(); paint(null); }
    if (!unsub) unsub = store.subscribe(paint);
    return built.root;
  }

  function destroy() {
    unsub?.();
    unsub = null;
  }

  return { node, destroy, paint, current: () => last };
}

export const healthBanner = createHealthBanner();
