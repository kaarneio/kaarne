// SPDX-License-Identifier: AGPL-3.0-or-later
// The pure half of the session
// view's toolbar badges: what a hidden or collapsed panel signals on its
// toolbar button / header. Every function returns a panels.js badge
// ({ tone, count?, label?, pulse? }) or null. No DOM, no storage, no network —
// sessionView.js feeds these from the 5 s build-job list and the pane
// callbacks and hands the result to panelHost.setBadge().
//
// A badge only decorates: nothing here, and nothing in the
// view that consumes it, ever expands or un-hides a panel.

import { splitText } from '../lib/permissionFamilies.js';

function isLive(job) {
  return job?.status === 'queued' || job?.status === 'running';
}

// Epoch ms of a stamp, NaN when absent/unparseable.
function stampMs(stamp) {
  if (stamp == null || stamp === '') return NaN;
  return Date.parse(stamp);
}

// The newest `finishedAt` among jobs that ended `failed` (null when none): the
// stamp the view stores once the user has looked at the build panel.
export function latestFailedStamp(jobs) {
  let best = null;
  let bestMs = -Infinity;
  for (const j of jobs ?? []) {
    if (j?.status !== 'failed' || !j.finishedAt) continue;
    const ms = stampMs(j.finishedAt);
    if (Number.isNaN(ms)) continue;
    if (ms > bestMs) { bestMs = ms; best = j.finishedAt; }
  }
  return best;
}

// Build & logs.
//   a failure the user has not seen  -> { tone:'critical', count:n }
//   else a queued/running job        -> { tone:'info', pulse:true }
//   else (succeeded / cancelled / orphaned / only seen failures) -> null
// `lastSeenFinishedAt` is the finishedAt stamp stored when the user last had
// the panel open (null/undefined = never): a failed job counts while its
// finishedAt is later than that stamp (a failed job with no usable finishedAt
// counts until a stamp exists). An unseen failure outranks a running job: the
// failure is the thing that needs a human.
export function buildBadge(jobs, lastSeenFinishedAt) {
  const list = Array.isArray(jobs) ? jobs : [];
  const seenMs = stampMs(lastSeenFinishedAt);
  let failed = 0;
  for (const j of list) {
    if (j?.status !== 'failed') continue;
    const ms = stampMs(j.finishedAt);
    if (Number.isNaN(seenMs) || (!Number.isNaN(ms) && ms > seenMs)) failed += 1;
  }
  if (failed > 0) return { tone: 'critical', count: failed };
  if (list.some(isLive)) return { tone: 'info', pulse: true };
  return null;
}

// Transcript. The approve/deny controls live in the transcript's permission
// cards (orchestratorComposer.js gates the composer on them), so a hidden
// transcript must say so; a completed turn the user has not seen is the
// quieter info dot.
//
// ONE badge for every family of request that waits for a human
// (Claude's permission rows + Codex's approvals). `permissionSplit` {total, by}
// turns it into a count, and the split rides the spoken/tooltip form:
// "3 to approve · 2 Claude · 1 Codex". Without a split it is the old "approve".
export function transcriptBadge({ permissionPending = false, permissionSplit = null, unseenTurns = 0 } = {}) {
  if (permissionPending) {
    if (permissionSplit && permissionSplit.total > 0) {
      const parts = splitText(permissionSplit.by);
      return { tone: 'critical', pulse: true, count: permissionSplit.total, label: parts ? `to approve · ${parts}` : 'to approve' };
    }
    return { tone: 'critical', pulse: true, label: 'approve' };
  }
  if (unseenTurns > 0) return { tone: 'info', label: 'new' };
  return null;
}

// Report evidence. The by-id session row carries no report sequence number
// today, so the "sequence" is a signature of what the latest report filed /
// attached (`row.reportSeq` wins if a server ever adds it). `seenReportSeq` is
// the signature stored when the user last opened the panel.
export function reportSeq(row) {
  if (row == null) return null;
  if (row.reportSeq != null) return String(row.reportSeq);
  const filed = Array.isArray(row.filed) ? row.filed : [];
  const evidence = Array.isArray(row.evidence) ? row.evidence : [];
  if (filed.length === 0 && evidence.length === 0) return null;
  return JSON.stringify([filed, evidence]);
}

export function evidenceBadge(row, seenReportSeq) {
  const seq = reportSeq(row);
  if (seq == null) return null;
  return seq === (seenReportSeq == null ? null : String(seenReportSeq)) ? null : { tone: 'info', label: 'new' };
}
