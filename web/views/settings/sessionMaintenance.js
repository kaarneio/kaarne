// SPDX-License-Identifier: AGPL-3.0-or-later
// Settings -> Instance -> Sessions
// maintenance: the finished sessions the daemon calls STALE (exited/killed, closed
// more than N hours ago, no held branch, no live successor — the rule is the
// daemon's, GET /api/agent-sessions/stale), listed with age, role, origin,
// worktree and build-dir size, and purged on request.
//
// Purge is two steps, never one: POST /api/agent-sessions/purge {ids, dryRun:true}
// deletes nothing and returns exactly what a purge would remove plus a fingerprint
// of that set; the kit's confirm() (danger) then lists it — rows, worktrees, build
// dirs, sizes — and says evidence dirs are never deleted; only on confirm is
// {ids, fingerprint} posted for real. The daemon answers 409 "stale-set-changed"
// when the set moved in between: the list is refreshed and the user told, nothing
// is deleted. There is no automatic purge and no setting for one.
//
// A section of the Instance tier, rendered by settings/index.js — no route of its
// own. Admin only (the purge route is): for anyone else this renders nothing and
// makes no request. No timer: it loads on mount and after a Refresh or a purge.
//
// Built from the kit: ui/card.js, ui/list.js (dataTable), ui/dialog.js (confirm,
// toast), ui/states.js and dom.js.

import { api, ApiError, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, fmtBytes } from '../../dom.js';
import { titledSection } from './subPanel.js'; // Header bar above, one titleless card below
import { dataTable } from '../../ui/list.js';
import { sessionStateOf } from '../../ui/sessionStateWords.js'; // The one state -> word table
import { confirm, toast } from '../../ui/dialog.js';
import { loading, errorNotice } from '../../ui/states.js';

// No olderThanHours: the threshold is the daemon's own setting (session_reap_after_hours);
// the answer carries it back and the purge calls send THAT value, so list, dry run and
// purge (whose fingerprint covers it) always agree.
export const STALE_LIST_PATH = '/api/agent-sessions/stale';
export const PURGE_PATH = '/api/agent-sessions/purge';

/** "5 h" under two days, "3 d" after. */
export function fmtAgeHours(hours) {
  if (hours == null || !Number.isFinite(Number(hours))) return '—';
  const h = Number(hours);
  return h < 48 ? `${Math.max(1, Math.round(h))} h` : `${Math.floor(h / 24)} d`;
}

const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;
const sumBytes = (sessions, pick) => sessions.reduce((n, s) => n + (pick(s) ?? 0), 0);

/**
 * The body of the confirm dialog, from the DRY-RUN answer (not from the list on
 * screen): exactly what the real purge will remove.
 */
export function purgeSummary(dry) {
  const sessions = dry?.sessions ?? [];
  const worktrees = dry?.worktrees ?? [];
  const buildDirs = dry?.buildDirs ?? [];
  const checkoutBytes = sumBytes(sessions, (s) => s.worktree?.checkoutBytes);
  const buildBytes = sumBytes(sessions, (s) => s.buildDir?.bytes);
  const refused = dry?.refused ?? [];
  // sizesComplete:false = the daemon's size walk gave up on some dir: the sums are a floor.
  const atLeast = dry?.totals?.sizesComplete === false ? 'at least ' : '';
  const list = (items) => el('ul', { class: 'session-maint-list' }, items.map((t) => el('li', {}, t)));
  return el('div', { class: 'session-maint-confirm' },
    el('p', {}, `This permanently deletes ${sessions.length} session row${sessions.length === 1 ? '' : 's'}, `
      + `${worktrees.length} worktree${worktrees.length === 1 ? '' : 's'} (${fmtBytes(checkoutBytes)}) and `
      + `${buildDirs.length} build dir${buildDirs.length === 1 ? '' : 's'} (${fmtBytes(buildBytes)}) — ${atLeast}${fmtBytes(checkoutBytes + buildBytes)} in all.`),
    el('p', { class: 'session-maint-rows-label' }, 'Session rows:'),
    list(sessions.map((s) => `${s.title || s.sessionId}${s.role ? ` (${s.role})` : ''}`)),
    worktrees.length ? el('p', { class: 'session-maint-worktrees-label' }, 'Worktrees:') : null,
    worktrees.length ? list(worktrees) : null,
    buildDirs.length ? el('p', { class: 'session-maint-builddirs-label' }, 'Build dirs:') : null,
    buildDirs.length ? list(buildDirs) : null,
    refused.length ? el('p', { class: 'session-maint-refused' }, `Not purged (${refused.length}): ${refused.map((r) => `${r.id} — ${r.reason}`).join('; ')}.`) : null,
    el('p', { class: 'session-maint-evidence' }, 'Evidence directories (the evidence folder under the build root) are never deleted.'));
}

// renderSessionMaintenance(container, ctx) — returns { reload } (tests drive it).
export async function renderSessionMaintenance(container, ctx) {
  if (!ctx?.state?.me?.isAdmin) { replace(container); return null; }

  let data = null; // the last GET /stale answer
  const selected = new Set();
  let busy = false;
  const message = el('div', {});
  const body = el('div', {});

  const sessionsOf = () => data?.sessions ?? [];
  // The threshold the list was built with (the daemon's), sent back on both purge calls.
  const thresholdField = (answer = data) => (Number.isInteger(answer?.olderThanHours) ? { olderThanHours: answer.olderThanHours } : {});

  async function reload() {
    replace(body, loading());
    try {
      // fresh: sizes and the stale set move with every close / purge — never the 10 s read cache.
      data = await api.get(STALE_LIST_PATH, { fresh: true });
    } catch (e) {
      data = null;
      replace(body, errorNotice(e));
      return;
    }
    const present = new Set(sessionsOf().map((s) => s.sessionId));
    for (const id of [...selected]) if (!present.has(id)) selected.delete(id);
    draw();
  }

  function toggle(id, on) {
    if (on) selected.add(id); else selected.delete(id);
    draw();
  }

  function setAll(on) {
    selected.clear();
    if (on) for (const s of sessionsOf()) selected.add(s.sessionId);
    draw();
  }

  async function purge() {
    if (busy || !selected.size) return;
    busy = true;
    draw();
    replace(message);
    try {
      const ids = sessionsOf().map((s) => s.sessionId).filter((id) => selected.has(id));
      let dry;
      try {
        dry = await api.post(PURGE_PATH, { ids, dryRun: true, ...thresholdField() });
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
        return;
      }
      const toPurge = (dry.sessions ?? []).map((s) => s.sessionId);
      if (!toPurge.length) {
        const why = (dry.refused ?? []).map((r) => `${r.id} — ${r.reason}`).join('; ');
        toast(`Nothing to purge${why ? `: ${why}` : '.'}`, { kind: 'warning', duration: 8000 });
        await reload();
        return;
      }
      const ok = await confirm({
        title: `Purge ${toPurge.length} stale session${toPurge.length === 1 ? '' : 's'}?`,
        body: purgeSummary(dry),
        confirmLabel: `Purge ${toPurge.length} session${toPurge.length === 1 ? '' : 's'}`,
        danger: true,
      });
      if (!ok) return;
      let result;
      try {
        result = await api.post(PURGE_PATH, { ids: toPurge, fingerprint: dry.fingerprint, ...thresholdField(dry) });
      } catch (e) {
        if (e instanceof ApiError && e.status === 409) {
          selected.clear();
          toast('The stale list changed while you were reviewing it — it has been refreshed. Nothing was deleted; review and purge again.',
            { kind: 'warning', duration: 10000 });
          await reload();
          return;
        }
        replace(message, notice('critical', friendlyMessage(e)));
        return;
      }
      const purged = result?.purged ?? [];
      const failed = result?.failed ?? [];
      selected.clear();
      if (failed.length) {
        toast(`Purged ${purged.length}; ${failed.length} failed: ${failed.map((f) => `${f.id} — ${f.error}`).join('; ')}`,
          { kind: 'critical', duration: 0 });
      } else {
        toast(`Purged ${purged.length} session${purged.length === 1 ? '' : 's'} `
          + `(${plural((result?.worktreesRemoved ?? []).length, 'worktree')}, ${plural((result?.buildDirsRemoved ?? []).length, 'build dir')} removed).`,
        { kind: 'good', duration: 6000 });
      }
      await reload();
    } finally {
      busy = false;
      draw();
    }
  }

  function originText(s) {
    return s.origin ? `${s.origin.kind} ${String(s.origin.id ?? '').slice(0, 8)}` : '—';
  }

  function dirSize(dir, bytesOf, exists = true) {
    if (!dir) return '—';
    if (exists === false) return 'gone';
    return fmtBytes(bytesOf(dir));
  }

  function draw() {
    if (!data) return;
    const rows = sessionsOf();
    const totals = data.totals ?? {};
    const excluded = data.excluded ?? {};
    const allOn = rows.length > 0 && rows.every((s) => selected.has(s.sessionId));
    const selectAll = el('input', { type: 'checkbox', 'aria-label': 'Select all stale sessions', checked: allOn });
    selectAll.checked = allOn;
    selectAll.addEventListener('change', () => setAll(selectAll.checked));

    const purgeBtn = el('button', {
      class: 'btn btn-danger', type: 'button', disabled: busy || selected.size === 0, onclick: purge,
    }, selected.size ? `Purge ${selected.size} selected…` : 'Purge selected…');
    const refreshBtn = el('button', { class: 'btn', type: 'button', disabled: busy, onclick: () => reload() }, 'Refresh');

    const kept = [];
    if (excluded.heldBranch) kept.push(`${excluded.heldBranch} kept: unmerged commits`);
    if (excluded.liveSuccessor) kept.push(`${excluded.liveSuccessor} kept: live successor`);
    if (excluded.liveDescendant) kept.push(`${excluded.liveDescendant} kept: live descendant`);
    if (excluded.liveProcess) kept.push(`${excluded.liveProcess} kept: still running`);

    replace(body,
      el('p', { class: 'session-maint-summary' },
        `${data.count ?? rows.length} stale session${(data.count ?? rows.length) === 1 ? '' : 's'} (finished more than ${data.olderThanHours ?? 24} h ago)`,
        rows.length ? ` · ${totals.worktrees ?? 0} worktrees (${totals.sizesComplete === false ? 'at least ' : ''}${fmtBytes(totals.checkoutBytes)}) · ${totals.buildDirs ?? 0} build dirs (${totals.sizesComplete === false ? 'at least ' : ''}${fmtBytes(totals.buildBytes)})` : ''),
      kept.length ? el('p', { class: 'session-maint-kept muted' }, kept.join(' · ')) : null,
      dataTable({
        rows,
        emptyText: 'No stale sessions.',
        columns: [
          { label: selectAll, render: (s) => {
            const box = el('input', { type: 'checkbox', 'aria-label': `Select ${s.title || s.sessionId}`, 'data-session-id': s.sessionId });
            box.checked = selected.has(s.sessionId);
            box.addEventListener('change', () => toggle(s.sessionId, box.checked));
            return box;
          } },
          { label: 'Session', render: (s) => el('a', { href: `#/orchestrator/${encodeURIComponent(s.sessionId)}` }, s.title || s.sessionId) },
          { label: 'Role', render: (s) => (s.role ? badge('neutral', s.role) : '—') },
          { label: 'Origin', render: (s) => el('span', { class: 'mono' }, originText(s)) },
          { label: 'Status', render: (s) => { const st = sessionStateOf({ status: 'exited', ...s }); return badge(st.tone, st.word); } }, // The state word
          { label: 'Age', render: (s) => el('span', { title: s.closedAt ?? '' }, fmtAgeHours(s.ageHours)) },
          { label: 'Worktree', render: (s) => dirSize(s.worktree, (w) => w.checkoutBytes, s.worktree?.exists) },
          { label: 'Build dir', render: (s) => dirSize(s.buildDir, (b) => b.bytes) },
          { label: 'Why stale', render: (s) => el('span', { class: 'muted' }, s.staleReason ?? '') },
        ],
      }),
      el('div', { class: 'session-maint-actions' }, purgeBtn, refreshBtn,
        el('span', { class: 'field-help' }, 'Purge asks first and lists exactly what it deletes. Evidence directories are never deleted.')));
  }

  replace(container, titledSection({
    key: 'session-maintenance', title: 'Sessions maintenance',
    body: el('div', {},
      el('p', { class: 'field-help' },
        'Finished sessions pile up under their lead. The board keeps the old ones out of the way; here you can remove them — '
        + 'their rows, worktrees and build dirs. A worktree holding unmerged commits is never listed.'),
      body, message),
  }));
  await reload();
  return { reload };
}
