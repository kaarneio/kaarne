// SPDX-License-Identifier: AGPL-3.0-or-later
// The board's "Gate & build jobs" panel: the machine-
// wide test gate as two facts (Gate lock, Held by) over three groups of job rows —
// Running, Queued, Last finished — each row opening in place (see createGatePanel
// below), drawn from GET /api/build-jobs only (build jobs, no merge
// record — nothing here says a branch is "ready to merge"). The same module is
// mounted in all three board modes, so it knows nothing about the panel layout:
// like boardAttention.js it imports neither ui/panelLayout.js nor
// ui/panels.js. The mount decorates its panel through the host's
// setBadge/setSummary, which orchestratorBoard.js feeds from the controller's
// onChange({ jobs, train, badge, summary }).
//
// Three halves:
//   gateTrain / gateSummary / gateWho / jobView   pure
//   jobLine / drawings                            DOM (jobLine: the short line of a lane and the Peek)
//   createGatePanel()                             I/O: reads the shared build-jobs
//                                                 feed (../buildJobsStore.js owns
//                                                 the one request),
//                                                 Cancel (after a confirm), the live tail
//
// WHO HOLDS THE GATE — the rule, taken from the server. The machine-wide gate
// lock is taken by `test` and `all` jobs only (build_job_takes_gate_lock,
// ToolsBuild.cpp: attempt_of empty && action is "test" or "all"); every other
// action, and every gate-driven rerun child, runs beside it. The per-repo
// scheduler class is a different thing (build_job_class_for_action_http,
// ApiRoutes.cpp: only "test" is class Test, "all" is Build class) — it decides
// who may START, not who holds the lock, so it is not what the slot follows.
// A test/all job is phased: its CONCURRENT phase runs without the
// lock and only the EXCLUSIVE phase holds it. The list row carries `phase`, and a
// running row that is waiting for the lock carries a `queueReason` (which can
// also name a stale owner: "… -- stale (owner pid dead)"). So:
//   a RUNNING job holds the gate iff it takes the gate lock AND
//     - its queueReason is empty, or starts with "GATE-SLICES: holds the gate
//       lock" (the drain wait — it already holds the lock), AND
//     - its phase is not "concurrent".
//   (an older row without a phase is assumed to hold it.)
// When more than one running job qualifies (a stale row), the one that started
// first is the slot and the rest are drawn beside it. A QUEUED job is never the
// slot; when no job holds the gate but a queued job's queueReason names a lock
// holder ("manual gate lock held by …", "gate lock held by …", with or without
// the stale note), `heldBy` carries that text — the gate is not free, its holder
// is just not a job in this list.

import { api, friendlyMessage } from '../api.js';
import { el, replace, badge, fmtAgo, fmtDuration, fmtDateTime, fmtCaseProgress, reconcileChildren } from '../dom.js';
import { buildBadge, latestFailedStamp } from './sessionActivity.js';
import { streamBuildJobLog } from './buildJobLog.js';
import { pref } from '../ui/prefs.js';
import { rowGroup, rowCard } from '../ui/rowCard.js';
import { confirm } from '../ui/dialog.js';
import { viewLink } from '../ui/viewerLink.js';
import { buildJobsStore, GATE_POLL_MS, GATE_JOBS_LIMIT } from '../buildJobsStore.js';
import { readBuildMachine, machineFacts, machineHolder, verdictOf } from '../buildMachine.js';

// The poll's interval and size live with the store that owns it.
export { GATE_POLL_MS, GATE_JOBS_LIMIT };
export const GATE_SEEN_KEY = 'kaarne.orchestratorBoard.gateSeen';
export const RECENT_LIMIT = 10;
export const NOT_ON_PAGE = 'session not on this page';

const HOLDS_PREFIX = 'GATE-SLICES: holds the gate lock';
const STALE_NOTE = ' -- stale (owner pid dead)';

function isLive(job) { return job?.status === 'queued' || job?.status === 'running'; }
function takesGateLock(job) { return job?.action === 'test' || job?.action === 'all'; }
function stampMs(stamp) {
  if (stamp == null || stamp === '') return NaN;
  return Date.parse(stamp);
}

export function holdsGate(job) {
  if (job?.status !== 'running' || !takesGateLock(job)) return false;
  const reason = job.queueReason;
  if (reason && !String(reason).startsWith(HOLDS_PREFIX)) return false;
  return job.phase !== 'concurrent';
}

// "manual gate lock held by <owner>[ -- stale (owner pid dead)]" and its
// siblings -> { text, stale } | null. The wrapped GATE-SLICES form ends in ")".
function lockHolderOf(reason) {
  const text = String(reason ?? '');
  const at = text.indexOf('gate lock held by ');
  if (at === -1) return null;
  let rest = text.slice(at + 'gate lock held by '.length);
  const wrapped = at > 0 && text[at - 1] === '(';
  let stale = false;
  if (rest.endsWith(STALE_NOTE)) { stale = true; rest = rest.slice(0, -STALE_NOTE.length); }
  else if (wrapped && rest.endsWith(`${STALE_NOTE})`)) { stale = true; rest = rest.slice(0, -STALE_NOTE.length - 1); }
  else if (wrapped && rest.endsWith(')') && (rest.split('(').length < rest.split(')').length)) rest = rest.slice(0, -1);
  rest = rest.trim();
  return rest ? { text: rest, stale } : null;
}

// Pure. jobs (GET /api/build-jobs) -> { slot, queue, beside, recent, heldBy }.
//   slot   the running job that holds the gate (see the rule above) | null
//   queue  queued jobs by queuePosition, [{ job, position, reason }] (position is
//          1-based within this list; reason = the row's queueReason | null)
//   beside running jobs that do not hold the gate
//   recent the last 10 finished, newest first
//   heldBy { text, stale } | null — a lock holder that is not a job in the list
export function gateTrain(jobs) {
  const list = Array.isArray(jobs) ? jobs.filter(Boolean) : [];
  const byStart = (a, b) => {
    const x = stampMs(a.startedAt ?? a.queuedAt);
    const y = stampMs(b.startedAt ?? b.queuedAt);
    if (Number.isNaN(x) && Number.isNaN(y)) return 0;
    if (Number.isNaN(x)) return 1;
    if (Number.isNaN(y)) return -1;
    return x - y;
  };
  const running = list.filter((j) => j.status === 'running').sort(byStart);
  const slot = running.find(holdsGate) ?? null;
  const beside = running.filter((j) => j !== slot);
  const queued = list.filter((j) => j.status === 'queued').sort((a, b) => {
    const d = (a.queuePosition ?? 0) - (b.queuePosition ?? 0);
    return d !== 0 ? d : byStart(a, b);
  });
  const queue = queued.map((job, i) => ({ job, position: i + 1, reason: job.queueReason ?? null }));
  const recent = list.filter((j) => !isLive(j)).sort((a, b) => {
    const x = stampMs(a.finishedAt);
    const y = stampMs(b.finishedAt);
    if (Number.isNaN(x) && Number.isNaN(y)) return 0;
    if (Number.isNaN(x)) return 1;
    if (Number.isNaN(y)) return -1;
    return y - x;
  }).slice(0, RECENT_LIMIT);
  let heldBy = null;
  if (!slot) {
    for (const q of queue) {
      heldBy = lockHolderOf(q.reason);
      if (heldBy) break;
    }
  }
  return { slot, queue, beside, recent, heldBy };
}

function elapsedSec(job) {
  const at = stampMs(job?.startedAt || job?.queuedAt);
  return Number.isNaN(at) ? null : Math.max(0, (Date.now() - at) / 1000);
}

function verdictWord(job) { return job?.verdict ?? (job?.status === 'succeeded' ? 'done' : job?.status ?? '—'); }

// "gate: doctest 1412/2812 (~2m left) · 1 queued · last verdict: red 41 min ago".
// The progress text is fmtCaseProgress's (dom.js); a running slot without a
// counter says "<action> running (<elapsed>)". Nothing holds it -> "gate: free"
// (and nothing else: the verdicts have their own row in the body).
export function gateSummary(jobs) {
  const { slot, queue, recent, heldBy } = gateTrain(jobs);
  let head;
  if (slot) {
    const progress = fmtCaseProgress(slot);
    if (progress) head = `gate: ${progress}`;
    else {
      const sec = elapsedSec(slot);
      head = `gate: ${slot.action} running${sec != null ? ` (${fmtDuration(sec)})` : ''}`;
    }
  } else if (heldBy) {
    head = `gate: held by ${heldBy.text}${heldBy.stale ? ' (stale)' : ''}`;
  } else {
    return 'gate: free';
  }
  const parts = [head];
  if (queue.length) parts.push(`${queue.length} queued`);
  const last = recent.find((j) => j.verdict) ?? recent[0]; // the newest that carries a verdict
  if (last) parts.push(`last verdict: ${verdictWord(last)}${last.finishedAt ? ` ${fmtAgo(last.finishedAt)}` : ''}`);
  return parts.join(' · ');
}

function worktreeLabel(workingDir) {
  if (!workingDir) return '(unknown)';
  const parts = workingDir.split(/[\\/]/).filter(Boolean);
  return parts.length ? parts[parts.length - 1] : workingDir;
}

// "Implementer · Overseer P — board build": the role of the job's
// session and the lane it sits in (its depth-1 ancestor-or-self's title, left
// out for a lane lead or a root), or NOT_ON_PAGE when that row is not in the
// store. Same rule as boardAttention.js's own whoOf (kept private there).
export function gateWho(job, rows) {
  const { role, lane } = gateWhoParts(job, rows);
  return [role, lane].filter(Boolean).join(' · ');
}

// The same words in their two parts — the role (short, always shown) and the lane's own title (the long one, cut when it
// does not fit). A session that is not on the page is all role.
export function gateWhoParts(job, rows) {
  const list = Array.isArray(rows) ? rows : [];
  const byId = new Map(list.map((r) => [r.sessionId, r]));
  const row = job?.sessionId ? byId.get(job.sessionId) : null;
  if (!row) return { role: NOT_ON_PAGE, lane: null };
  let lane = null;
  if (row.parentSessionId) {
    let node = row;
    for (let hops = 0; hops < 64; hops += 1) {
      const parent = byId.get(node.parentSessionId);
      if (!parent || !parent.parentSessionId) { lane = node; break; }
      node = parent;
    }
  }
  const laneName = lane && lane.sessionId !== row.sessionId ? (lane.title || lane.sessionId) : null;
  if (!row.role && !laneName) return { role: NOT_ON_PAGE, lane: null };
  return { role: row.role || null, lane: laneName };
}

function statusTone(job) {
  if (job.status === 'running') return 'info';
  if (job.status === 'queued') return 'warning';
  if (job.verdict === 'red' || job.status === 'failed') return 'critical';
  if (job.verdict === 'green' || job.status === 'succeeded') return 'good';
  return 'neutral';
}

// The scope a gate job ran at: a `scope=<x>` target ("quick", "touched", "cases", "web", "browser"), else a plain
// `test` is the full gate. "" for every other action.
function scopeOf(job) {
  const targets = Array.isArray(job?.targets) ? job.targets : [];
  const hit = targets.map((t) => /^scope=(.+)$/.exec(String(t))).find(Boolean);
  if (hit) return hit[1];
  return job?.action === 'test' ? 'full' : '';
}

// The one line of what a job is doing, as the opened-in-place row prints it.
function detailOf(job, v, position) {
  const parts = [];
  if (job.status === 'running') parts.push(v.progress || (v.elapsed ? `running for ${v.elapsed}` : 'running'));
  else if (job.status === 'queued') parts.push(`#${position}${v.reason ? ` · ${v.reason}` : ''}`);
  else {
    const ran = (stampMs(job.finishedAt) - stampMs(job.startedAt)) / 1000;
    parts.push(Number.isFinite(ran) && ran >= 0 ? `ran ${fmtDuration(ran)}` : 'finished');
    if (job.exitCode != null && job.exitCode !== 0) parts.push(`exit ${job.exitCode}`);
  }
  if (v.sha) parts.push(`commit ${v.sha}`);
  parts.push(v.worktree);
  return parts.join(' · ');
}

// Everything a job's nodes print, as plain strings: a node is only rewritten when
// this changes (the signature), so a poll that changes nothing touches no DOM.
// `holds` (the panel's slot) words the running badge "holds the gate"; `position` is the 1-based place in the
// gate queue the panel computed (the row's own queuePosition is the scheduler's).
export function jobView(job, { who = '', holds = false, position = null } = {}) {
  const sec = elapsedSec(job);
  const total = Number(job.casesTotal);
  const done = Number(job.casesDone);
  const sha = job.headSha ? String(job.headSha).slice(0, 7) : '';
  const scope = scopeOf(job);
  const view = {
    id: job.jobId,
    status: job.status,
    tone: statusTone(job),
    action: job.action ?? 'job',
    scope,
    name: scope ? `${job.action ?? 'job'} · ${scope}` : (job.action ?? 'job'),
    sha,
    worktree: worktreeLabel(job.workingDir),
    who,
    pid: job.osPid ?? '',
    progress: fmtCaseProgress(job),
    ratio: total > 0 && Number.isFinite(done) ? Math.max(0, Math.min(1, done / total)) : null,
    elapsed: sec != null ? fmtDuration(sec) : '',
    waiting: job.status === 'queued' && job.queuedAt ? fmtDuration(elapsedSec({ queuedAt: job.queuedAt })) : '',
    position: job.queuePosition ?? 0,
    reason: job.status === 'queued' ? (job.queueReason ?? '') : '',
    verdict: job.verdict ?? null,
    word: job.status === 'running' ? (holds ? 'holds the gate' : 'running') : job.status === 'queued' ? 'queued' : verdictWord(job),
    finished: job.finishedAt ? fmtAgo(job.finishedAt) : '',
  };
  view.detail = detailOf(job, view, position ?? view.position);
  view.when = job.status === 'running' ? view.elapsed : job.status === 'queued' ? view.waiting : view.finished;
  view.edge = job.verdict === 'red' || job.status === 'failed' ? 'failed' : isLive(job) ? (holds || job.status === 'queued' ? 'gated' : 'live') : 'done';
  return view;
}

// --- DOM ---------------------------------------------------------------------

const sigOf = (...parts) => JSON.stringify(parts);

// One job as one wrapping line (used by the panel, Peek and the lanes).
// `actions` is an optional node/array appended at the end (Watch/Cancel in the
// panel; nothing in Peek).
function lineChildren(v, actions) {
  return [
    badge(v.tone, v.word),
    el('span', { class: 'gate-line-action' }, v.action),
    v.sha ? el('span', { class: 'gate-line-sha mono' }, v.sha) : null,
    el('span', { class: 'gate-line-wt mono' }, v.worktree),
    v.who ? el('span', { class: 'gate-line-who muted' }, v.who) : null,
    v.status === 'running' && v.progress ? el('span', { class: 'gate-line-note mono' }, v.progress) : null,
    v.status === 'running' && !v.progress && v.elapsed ? el('span', { class: 'gate-line-note muted' }, `for ${v.elapsed}`) : null,
    v.status === 'queued' ? el('span', { class: 'gate-line-note muted' }, v.reason || `#${v.position}`) : null,
    v.finished ? el('span', { class: 'gate-line-note muted' }, v.finished) : null,
    actions ?? null,
  ];
}

export function jobLine(job, { who = '', actions = null } = {}) {
  const v = jobView(job, { who });
  return el('div', { class: 'gate-line', 'data-status': v.status }, ...lineChildren(v, actions));
}

// --- the panel (drawn after SITE-orchestrator-next-cockpit-final-cockpit.html, card "Gate & build jobs") ---
//
// One block of FACTS (Gate lock, Held by), then three groups — Running, Queued, Last finished — of one-line job
// rows from the kit's rowCard (ui/rowCard.js: the plan page's classes). A row opens in place into its facts,
// Watch and Cancel (a running or queued job) or Open the log (a finished one). The gate's strip of queue cards is
// gone: the rows replace it. The whole panel is the ONE card (.surf, like the Needs you panel's): the facts, the groups (a line
// each) and the rows stand unframed inside it, so the card is its panel body's only child and the one frame above any control. Cancel asks first with the same confirm Stop and Delete use (ui/dialog.js confirm)
// and sends nothing until its red button is pressed.
//
// The job rows come from GET /api/build-jobs. The six further gate facts (kaarne_tests.exe, concurrent phases, web test
// slots, ninja.exe, node processes, last reclaim) and a finished job's phases and verdict lines come from
// GET /api/build-machine (read by ../buildMachine.js): drawn when the route answers, and "not read" when it does
// not (404 on a daemon that predates it, or any failed read) — never an empty slot and never a made-up value.

const sessionHref = (sessionId) => `#/orchestrator/${encodeURIComponent(sessionId)}`;
const shortId = (jobId) => { const s = String(jobId ?? ''); return s.length > 11 ? `${s.slice(0, 11)}…` : s; };

// `title`: the tile's whole text on hover, for the gate's fixed-size tiles that cut a long value off.
function fact(label, value, title = null) {
  return el('div', { class: 'ppr-fact', 'data-fact': label, title }, el('span', { class: 'ppr-k' }, label), el('div', { class: 'ppr-v' }, value));
}

const emptyNote = (text) => el('p', { class: 'muted small gate-none' }, text);

// jobsStore: the page's one build-jobs feed (../buildJobsStore.js) —
// the panel subscribes while started and sends no request for the list itself.
// confirmCancel: the confirm Cancel asks first (ui/dialog.js confirm; a test hands its own).
export function createGatePanel({
  api: http = api, getRows = () => [], onChange = () => {}, jobsStore = buildJobsStore,
  streamLog = streamBuildJobLog, seen = pref(GATE_SEEN_KEY), confirmCancel = confirm,
} = {}) {
  const state = { jobs: [], loaded: false, error: false };
  let started = false;
  let expanded = false;
  let compact = false;
  let unsubscribe = null;
  let stream = null;
  let watching = null; // the jobId whose live output is open
  const cancelling = new Set(); // jobIds whose Cancel was confirmed and not yet seen terminal
  const asking = new Set(); // jobIds with a Cancel confirm open
  const cancelFailed = new Map(); // jobId -> the message of a failed cancel request
  const entries = new Map(); // jobId -> { sig, rc } — the row kit's item, rebuilt only when what it prints changed
  const machine = { result: null, at: 0, busy: false }; // GET /api/build-machine: the last answer (null: not asked yet)
  const verdicts = new Map(); // jobId -> { state: 'loading' | 'read' | 'not-read', verdict?, reason? } — read when a finished row opens

  const factsHost = el('div', { class: 'ppr-facts gate-facts' });
  const runHost = el('div', { class: 'gate-rows' });
  const queHost = el('div', { class: 'gate-rows' });
  const finHost = el('div', { class: 'gate-rows' });
  const runNone = emptyNote('Nothing running.');
  const queNone = emptyNote('Nothing queued.');
  const finNone = emptyNote('No finished jobs yet.');
  const runGroup = rowGroup({ key: 'g-run', title: 'Running', count: 0, why: 'the gate is free', dot: 'work' });
  const queGroup = rowGroup({ key: 'g-que', title: 'Queued', count: 0, why: 'no one else is waiting', dot: 'prov' });
  const finGroup = rowGroup({ key: 'g-fin', title: 'Last finished', count: 0, why: 'newest first; a row opens into its facts', dot: 'good' });
  runGroup.append(runNone, runHost);
  queGroup.append(queNone, queHost);
  finGroup.append(finNone, finHost);

  const tail = el('div', { class: 'gate-tail' });
  const note = el('p', { class: 'muted small gate-note' });
  note.hidden = true;
  const node = el('div', { class: 'gate-panel surf', 'data-mode': 'train' }, note, factsHost, runGroup, queGroup, finGroup, tail);

  // --- the live tail (only while the panel is expanded) -----------------------
  // The tail stands inside the opened job's card (its .gate-job-watch slot); a repaint that rebuilt the card
  // puts it back there, and with no card to hold it it rests at the panel's foot.
  function placeTail() {
    const slot = watching ? entries.get(watching)?.rc.card()?.querySelector('.gate-job-watch') : null;
    if (slot) { if (tail.parentNode !== slot) slot.appendChild(tail); } else if (tail.parentNode !== node) node.appendChild(tail);
  }

  function stopTail() {
    if (stream) { try { stream.stop(); } catch { /* already stopped */ } }
    stream = null;
    watching = null;
    replace(tail);
    placeTail();
  }

  function watch(job) {
    if (!expanded) return;
    if (stream) { try { stream.stop(); } catch { /* already stopped */ } }
    const pre = el('pre', { class: 'build-job-tail' });
    replace(tail,
      el('h3', {}, `Live output — ${worktreeLabel(job.workingDir)} · ${job.action}`,
        el('button', { class: 'btn btn-small gate-tail-close', type: 'button', onclick: (ev) => { ev.preventDefault(); stopTail(); } }, 'Close')),
      pre);
    watching = job.jobId;
    stream = streamLog(job.jobId, pre);
    placeTail();
  }

  // --- actions ---------------------------------------------------------------
  function watchButton(job) {
    if (job.status !== 'running') return null;
    return el('button', {
      class: 'btn btn-small', type: 'button', title: 'Stream this job’s output',
      onclick: (ev) => { ev.preventDefault(); watch(job); },
    }, 'Watch');
  }

  function cancelBody(job) {
    const what = `${job.action ?? 'job'}${job.headSha ? ` ${String(job.headSha).slice(0, 7)}` : ''} in ${worktreeLabel(job.workingDir)}`;
    return job.status === 'queued'
      ? `The queued ${what} leaves the queue and does not run.`
      : `The running ${what} is stopped. A test that holds the gate lock gives it up, and the next job in line takes it; what the job did so far is not undone.`;
  }

  // The click only asks. Nothing is sent until the confirm's red button; Keep it running, Escape, the × and a click on
  // the backdrop all end it with no request.
  async function cancelJob(job) {
    const id = job.jobId;
    if (cancelling.has(id) || asking.has(id)) return;
    asking.add(id);
    let ok = false;
    try {
      ok = await confirmCancel({
        title: 'Cancel this build job?', body: cancelBody(job), confirmLabel: 'Cancel the job', cancelLabel: 'Keep it running', danger: true,
      });
    } finally { asking.delete(id); }
    if (!ok) return;
    const now = state.jobs.find((j) => j.jobId === id);
    if (!now || !isLive(now)) return; // it ended while the confirm was open: nothing left to cancel
    cancelFailed.delete(id);
    cancelling.add(id);
    paint();
    try {
      await http.post(`/api/build-jobs/${encodeURIComponent(job.jobId)}/cancel`, {});
      jobsStore.refresh(); // one refetch: the row is still running/queued until the job's own thread observes the exit
    } catch (e) {
      cancelling.delete(id);
      cancelFailed.set(id, friendlyMessage(e));
      paint();
    }
  }

  function cancelButton(job) {
    if (!isLive(job)) return null;
    const pending = cancelling.has(job.jobId);
    const failed = cancelFailed.get(job.jobId);
    const btn = el('button', { class: 'btn btn-small btn-danger', type: 'button', title: failed ?? 'Cancel this build job' },
      pending ? 'Cancelling…' : failed ? 'Failed' : 'Cancel');
    btn.disabled = pending;
    btn.addEventListener('click', (ev) => { ev.preventDefault(); cancelJob(job); });
    return btn;
  }

  const logLink = (job) => (job.logPath
    ? viewLink({ logPath: job.logPath }, 'Open the log', { className: 'btn btn-small btn-primary', title: 'Open the whole log in the viewer' })
    : null);

  // --- the rows ----------------------------------------------------------------
  function factsOf(job, v) {
    const stamp = (iso) => (iso ? fmtDateTime(iso) : '');
    const sessionName = v.who && v.who !== NOT_ON_PAGE ? v.who : (job.sessionId ? String(job.sessionId).slice(0, 8) : '');
    return el('div', { class: 'ppr-facts' }, [
      stamp(job.queuedAt) ? fact('Queued', stamp(job.queuedAt)) : null,
      job.startedAt ? fact(job.finishedAt ? 'Ran' : 'Started', job.finishedAt ? `${stamp(job.startedAt)} to ${stamp(job.finishedAt)}` : stamp(job.startedAt)) : null,
      !job.startedAt && job.finishedAt ? fact('Finished', stamp(job.finishedAt)) : null,
      v.sha ? fact('Commit', el('span', { class: 'mono', title: job.headSha }, v.sha)) : null,
      job.sessionId ? fact('Session', el('a', { href: sessionHref(job.sessionId), title: job.sessionId }, sessionName)) : null,
      fact('Worktree', el('span', { class: 'mono', title: job.workingDir || null }, v.worktree)),
      v.pid !== '' && job.status === 'running' ? fact('Process', el('span', { class: 'mono' }, String(v.pid))) : null,
      v.status === 'queued' && v.reason ? fact('Why it waits', v.reason) : null,
      job.logPath ? fact('Log file', el('span', { class: 'mono', title: job.logPath }, job.logPath)) : null,
    ]);
  }

  // A finished job's phases and the lines that decide its verdict (GET /api/build-machine?job=), or why they are not there.
  function verdictNodes(job) {
    if (isLive(job)) return [];
    const got = verdicts.get(job.jobId);
    if (!got) return [];
    if (got.state === 'loading') return [el('p', { class: 'muted small gate-verdict-note' }, 'Reading the verdict lines…')];
    if (got.state === 'not-read') return [el('p', { class: 'muted small gate-verdict-note', title: got.reason }, `Phases and verdict lines: not read — ${got.reason}.`)];
    const v = got.verdict;
    if (!v) return [];
    return [
      v.web ? el('div', { class: 'ppr-facts' }, fact('Web tests', v.web)) : null,
      v.phases.length ? el('table', { class: 'gate-table gate-phases' },
        el('thead', {}, el('tr', {}, el('th', {}, 'Phase'), el('th', {}, 'Result'), el('th', {}, 'Took'))),
        el('tbody', {}, v.phases.map((p) => el('tr', {}, el('td', {}, p.name), el('td', {}, p.status), el('td', {}, p.took))))) : null,
      v.lines.length ? [el('span', { class: 'ppr-k' }, 'The lines that decide the verdict'), el('pre', { class: 'gate-verdict-lines' }, v.lines.join('\n'))] : null,
    ];
  }

  async function loadVerdict(job) {
    if (isLive(job)) return;
    const had = verdicts.get(job.jobId);
    if (had && had.state !== 'not-read') return; // read once; a failed read is asked again on the next open
    verdicts.set(job.jobId, { state: 'loading' });
    paint();
    const r = await readBuildMachine({ http, jobId: job.jobId });
    if (!started) { verdicts.delete(job.jobId); return; }
    verdicts.set(job.jobId, r.read ? { state: 'read', verdict: verdictOf(r.job) } : { state: 'not-read', reason: r.reason });
    paint();
  }

  function buildRow(job, view, open) {
    const live = isLive(job);
    return rowCard({
      id: `gate-${job.jobId}`,
      open,
      onToggle: (now) => { if (now) loadVerdict(job); },
      ord: badge(view.tone, view.word),
      title: view.name,
      rest: el('span', {}, el('span', { class: 'mono' }, shortId(job.jobId)), view.who ? ` · ${view.who}` : ''),
      line: view.detail,
      when: view.when,
      state: view.edge,
      card: {
        chips: [],
        actions: live ? [watchButton(job), cancelButton(job)] : [logLink(job)],
        body: () => [factsOf(job, view), verdictNodes(job), el('div', { class: 'gate-job-watch' })],
      },
    });
  }

  // A keyed wrapper per host; the row item itself is kept across hosts and polls and rebuilt only when what it prints
  // changed (its signature), keeping an opened row open. A repaint that changes nothing touches no node.
  function paintHost(host, items) {
    reconcileChildren(host, items, (it) => it.job.jobId, {
      create: () => el('div', { class: 'gate-job' }),
      update: () => {},
    });
    for (const wrapper of host.children) {
      const it = items.find((x) => x.job.jobId === wrapper.dataset.rkey);
      if (!it) continue;
      const id = it.job.jobId;
      // what the opened card prints beyond the row's own words is part of the signature too
      const j = it.job;
      const sig = sigOf(it.view, cancelling.has(id), cancelFailed.get(id) ?? null, verdicts.get(id) ?? null, j.sessionId, j.headSha, j.workingDir, j.queuedAt, j.startedAt, j.finishedAt, j.logPath);
      let entry = entries.get(id);
      if (!entry || entry.sig !== sig) {
        const wasOpen = entry?.rc.isOpen() ?? false;
        const rc = buildRow(it.job, it.view, wasOpen);
        entry = { sig, rc };
        entries.set(id, entry);
      }
      if (wrapper.firstChild !== entry.rc.element) replace(wrapper, entry.rc.element);
      wrapper.setAttribute('data-status', it.job.status);
    }
  }

  const withView = (job, rows, extra = {}) => ({ job, view: jobView(job, { who: gateWho(job, rows), ...extra }) });

  function paintFacts(train, rows) {
    const { slot, heldBy } = train;
    const got = machine.result;
    const named = heldBy ?? (got?.read ? machineHolder(got.machine) : null); // a lock holder that is not a job in the list
    const held = Boolean(slot || named || (got?.read && got.machine?.gateLock?.held));
    const slotView = slot ? jobView(slot, { who: gateWho(slot, rows) }) : null;
    const more = got?.read ? machineFacts(got.machine) : [];
    const sig = sigOf(held, slotView, named, more, got ? got.read : null, got && !got.read ? got.reason : null);
    if (factsHost.dataset.sig === sig) return;
    factsHost.dataset.sig = sig;
    // The tiles keep one size (style.css): Held by is two lines — the job id and the role on the first, the lane's
    // title (the part that gets cut) and the running time on the second — and its whole text is the tile's title.
    let by;
    let byTitle = null;
    if (slotView) {
      const { role, lane } = gateWhoParts(slot, rows);
      const running = slotView.elapsed ? `running ${slotView.elapsed}` : '';
      byTitle = `${slot.jobId} ${slotView.who}${running ? ` · ${running}` : ''}`;
      by = el('span', { class: 'gate-held' },
        el('span', { class: 'gate-held-who' }, el('span', { class: 'mono', title: slot.jobId }, shortId(slot.jobId)), role ? el('span', { class: 'gate-held-role' }, ` ${role}`) : null),
        lane || running ? el('span', { class: 'gate-held-rest' },
          lane ? el('span', { class: 'gate-held-lane' }, lane) : null,
          running ? el('span', { class: 'gate-held-time' }, lane ? ` · ${running}` : running) : null) : null);
    } else if (named) {
      by = `${named.text}${named.stale ? ' (stale — its owner pid is dead)' : ''}`;
      byTitle = by;
    } else by = 'no one';
    replace(factsHost,
      fact('Gate lock', badge(held ? 'warning' : 'good', held ? 'held' : 'free')),
      fact('Held by', by, byTitle),
      more.map((f) => fact(f.label, f.text, f.text)),
      got && !got.read ? el('div', { class: 'ppr-fact', 'data-fact': 'Machine facts', title: got.reason },
        el('span', { class: 'ppr-k' }, 'Machine facts'), el('div', { class: 'ppr-v muted' }, `not read — ${got.reason}`)) : null);
  }

  function paintGroup(group, none, why, n) {
    none.hidden = n > 0;
    const num = group.querySelector('.ppr-n');
    if (num) num.textContent = String(n);
    const w = group.querySelector('.ppr-why');
    if (w) { w.textContent = why; w.setAttribute('title', why); }
  }

  function paint() {
    const train = gateTrain(state.jobs);
    const rows = getRows() ?? [];
    for (const id of [...cancelling]) {
      const j = state.jobs.find((x) => x.jobId === id);
      if (!j || !isLive(j)) cancelling.delete(id);
    }
    for (const id of [...cancelFailed.keys()]) {
      const j = state.jobs.find((x) => x.jobId === id);
      if (!j || !isLive(j)) cancelFailed.delete(id);
    }
    paintFacts(train, rows);
    const running = [...(train.slot ? [withView(train.slot, rows, { holds: true })] : []), ...train.beside.map((j) => withView(j, rows))];
    const queued = train.queue.map((q) => withView(q.job, rows, { position: q.position }));
    const finishedItems = train.recent.map((j) => withView(j, rows));
    paintHost(runHost, running);
    paintHost(queHost, queued);
    paintHost(finHost, finishedItems);
    const present = new Set([...running, ...queued, ...finishedItems].map((it) => it.job.jobId));
    for (const id of [...entries.keys()]) if (!present.has(id)) entries.delete(id);
    paintGroup(runGroup, runNone, train.slot ? 'it holds the gate' : train.heldBy ? 'the gate is held, not by a job in this list' : 'the gate is free', running.length);
    paintGroup(queGroup, queNone, queued.length ? 'in the order they get the gate; a browser test waits for kaarne_tests.exe to end, not for the lock' : 'no one else is waiting', queued.length);
    paintGroup(finGroup, finNone, 'newest first; a row opens into its facts', finishedItems.length);
    placeTail();
    note.hidden = !state.error;
    note.textContent = state.error ? 'Could not refresh the build jobs — showing the last list.' : '';
  }

  function setMode() {
    node.setAttribute('data-mode', compact ? 'lines' : 'train');
  }

  // --- the machine facts (GET /api/build-machine): only while the panel is open, at most every 15 s (60 s after a failed read)
  const MACHINE_EVERY_MS = 15000;
  const MACHINE_RETRY_MS = 60000;
  async function readMachine({ force = false } = {}) {
    if (!started || !expanded || machine.busy) return;
    const every = machine.result && !machine.result.read ? MACHINE_RETRY_MS : MACHINE_EVERY_MS;
    if (!force && machine.at && Date.now() - machine.at < every) return;
    machine.busy = true;
    const r = await readBuildMachine({ http });
    machine.busy = false;
    if (!started) return;
    machine.result = r;
    machine.at = Date.now();
    paint();
  }

  // --- data ------------------------------------------------------------------
  function stampSeen() {
    if (!expanded) return;
    const latest = latestFailedStamp(state.jobs);
    if (!latest) return;
    const stored = seen.get();
    if (!stored || !(stampMs(stored) >= stampMs(latest))) seen.set(latest);
  }

  function publish() {
    stampSeen();
    const lastSeen = seen.get();
    onChange({ jobs: state.jobs, train: gateTrain(state.jobs), badge: buildBadge(state.jobs, lastSeen), summary: gateSummary(state.jobs) });
  }

  // One answer of the shared feed. A success replaces the list; a failure keeps
  // it (the store keeps the last list) and says so once a list was shown — a
  // first-load failure just leaves the panel empty.
  function onJobs({ jobs, loaded, error }) {
    if (!started) return;
    const first = !state.loaded;
    if (loaded) {
      state.jobs = Array.isArray(jobs) ? jobs : [];
      state.loaded = true;
    }
    state.error = Boolean(error) && state.loaded;
    paint();
    if (state.loaded && (!error || first)) publish();
    readMachine();
  }

  // "Now", through the store (it coalesces an overlapping call).
  function refresh() { return started ? jobsStore.refresh() : undefined; }

  function start() {
    if (started) return;
    started = true;
    unsubscribe = jobsStore.subscribe(onJobs);
  }

  function stop() {
    started = false;
    unsubscribe?.();
    unsubscribe = null;
    stopTail();
  }

  // The panel being open is "the user has looked at the jobs" (buildBadge's rule):
  // the newest failed finish is stamped, so the badge and the failed-job row drop it.
  function setExpanded(on) {
    const next = Boolean(on);
    if (next === expanded) return;
    expanded = next;
    if (!expanded) stopTail();
    else {
      if (state.loaded) publish();
      readMachine({ force: !machine.result });
    }
  }

  // The board's panel layout still says wide or narrow (data-mode); the drawing is the same in both — facts, groups,
  // rows that open in place — and the rows wrap by their own container width. No request.
  function setCompact(on) {
    const next = Boolean(on);
    if (next === compact) return;
    compact = next;
    setMode();
  }

  // The rows the "who" labels read changed (the session store polled).
  function repaint() { if (state.loaded) paint(); }

  setMode();
  return {
    node, state, start, stop, refresh, setExpanded, setCompact, repaint,
    seenAt: () => seen.get(),
    isCompact: () => compact,
  };
}
