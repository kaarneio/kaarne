// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/reapNotices.js — the words and the toast rule of a reap run's
// notice, shared by the desktop rail (views/notificationsTenant.js), the phone Feed (m/notifications.js),
// the Settings "Reaping" card's Runs section (views/settings/reaping.js) and the mock (api.js).
//
// A reap run is ONE item of the notifications feed (GET /api/workspaces/all/notifications, kind 'reap',
// id 'reap-run-<id>', admin only): its title is the START wording while the run is going and the END
// wording once it ended — the server builds it (Storage::reap_run_notice_text, ReapRunStore.cpp);
// reapNoticeText below is its exact twin, for the mock and the card's run rows.
//
//   running      "Reap run started — worktrees ≥24 h, builds ≥24 h"
//   ok | error   "Reap run finished — 3 worktrees, 2 build dirs reaped, 1 held; 0 errors"
//   interrupted  "Reap run interrupted — 1 worktree, 0 build dirs reaped, 0 held; 0 errors"
//   silent       "Reap run finished — nothing reaped" (+ ", 1 held")
//
// SILENT: a run that ENDED having reaped nothing with 0 errors is a
// compact feed line that never pops a notice, never opens the rail and never counts as unread — the
// feed item carries `silent: true` (the server's Storage::reap_run_is_silent; reapIsSilent is its twin).
// Every start, and every end that reaped something or errored, is announced. The feed had no silent
// notion before this: any item without `silent: true` behaves exactly as it always did.
//
// Pure: no DOM, no imports.

const plural = (n, one, many) => `${n} ${n === 1 ? one : many}`;
const hours = (h) => String(Number(h)); // 24 -> "24", 0.5 -> "0.5" (the C++ prints the same)

/** An ended run that reaped nothing with 0 errors: the silent compact line (Storage::reap_run_is_silent). */
export function reapIsSilent(run) {
  if (!run || run.status === 'running') return false;
  const c = run.counts ?? {};
  const n = (k) => Number(c[k] ?? 0);
  return n('worktreesReaped') === 0 && n('buildDirsReaped') === 0 && n('scratchDirsReaped') === 0 && n('errors') === 0;
}

/** A feed item that must stay quiet: no notice, no rail auto-open, not unread. */
export const isSilentItem = (item) => item?.silent === true;

/** The notice wording of a run (the API's run shape: status, settings, counts). */
export function reapNoticeText(run) {
  if (!run) return '';
  if (run.status === 'running') {
    return `Reap run started — worktrees ≥${hours(run.settings?.worktreeAfterHours ?? 0)} h, builds ≥${hours(run.settings?.buildAfterHours ?? 0)} h`;
  }
  const c = run.counts ?? {};
  const n = (k) => Number(c[k] ?? 0);
  let text = run.status === 'interrupted' ? 'Reap run interrupted — ' : 'Reap run finished — ';
  if (reapIsSilent(run)) return `${text}nothing reaped${n('worktreesHeld') > 0 ? `, ${n('worktreesHeld')} held` : ''}`;
  text += `${plural(n('worktreesReaped'), 'worktree', 'worktrees')}, ${plural(n('buildDirsReaped'), 'build dir', 'build dirs')}`;
  if (n('scratchDirsReaped') > 0) text += `, ${plural(n('scratchDirsReaped'), 'scratch dir', 'scratch dirs')}`;
  text += ` reaped, ${n('worktreesHeld')} held; ${plural(n('errors'), 'error', 'errors')}`;
  return text;
}

/** The phase of a feed item: 'started' while the run is going, 'finished' once it ended. */
export function reapPhase(item) {
  return item?.reap?.phase ?? (item?.reap?.status === 'running' ? 'started' : 'finished');
}

/** The notice variant (ui/notices.js) of a run: started = info, clean end = success, errors / interrupted = warning. */
export function reapVariant(item) {
  if (reapPhase(item) === 'started') return 'info';
  const status = item?.reap?.status;
  return status === 'ok' ? 'success' : 'warning';
}

/** The run's passes as words: ['quick_chat','session_age','sweep'] -> "quick-chat · session-age · sweep". */
export function reapPassesLabel(passes) {
  const list = Array.isArray(passes) ? passes : String(passes ?? '').split('+').filter(Boolean);
  return list.map((p) => p.replace(/_/g, '-')).join(' · ');
}

/**
 * Which reap notices to pop after a feed poll. `previous` is the id -> phase map of the previous
 * poll (null before the first poll: opening the dashboard is a baseline, never news); `items` the
 * feed. A run pops once when it is first seen started, and once more when it is first seen finished
 * (a run that started and ended between two polls pops only its end) — unless that end is silent.
 * Returns the toasts and the map to keep for the next poll.
 */
export function reapToasts(previous, items) {
  const phases = new Map();
  const toasts = [];
  for (const item of items ?? []) {
    if (item?.kind !== 'reap') continue;
    const phase = reapPhase(item);
    phases.set(item.id, phase);
    if (!previous) continue;
    if (previous.get(item.id) === phase) continue;
    if (isSilentItem(item)) continue; // a nothing-reaped end: a compact line in the feed, never a pop
    toasts.push({ id: `reap-notice-${item.id}`, message: item.title, variant: reapVariant(item) });
  }
  return { toasts, phases };
}
