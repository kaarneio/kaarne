// SPDX-License-Identifier: AGPL-3.0-or-later
// The change page,
// #/work/changes/:id (a change, reviewed against the release): the one unit the Verifier reviews and merges — one
// Implementer branch, one attested gate, one ff-only merge. The page reads rows that exist today
// (GET /api/changes/:id → the change row, its task with notes, the attestation, the build job, the
// session report of the change's session, the task's review rows) and says so wherever a number is
// not a row yet:
//
//   Files        = session_report.files_changed. The per-file +/− and the diff itself need a
//                  diff route, so no +/− is drawn (a hint says why) — never an invented number.
//   Gate results = the build job for the change's head, the attestation, the report gate's outcome
//                  (the session report's outcome / mergedTip / gateLog) and the report's tests_run.
//   Chain        = Implement → Gate → Review → READY → CLEAR → OK → ff-only. READY / CLEAR / OK are
//                  orchestrator MESSAGES today (not rows): they are read from the task's notes and the
//                  session report's summary — the text the Overseer / Chief filed there — and every one of
//                  them is marked derived; a step with no such text on a landed change reads "implied by
//                  the landing", never "seen". (The mailbox is not read: nothing keys a message to a change.)
//   Reviewers    = the task's review rows; Approve / Request changes write one (POST /api/work/reviews,
//                  subject = the change's task, Maintainer on the server).
//   Provenance   = task → plan → stage (when the row carries one) → release → sessions. No row links a
//                  change to the decision that followed it, so none is drawn.
//
// NO merge button, on purpose: landing stays the Verifier's guarded `git merge --ff-only` behind the
// guard hook; the change row flips to landed when the merge reply carries merged_tip. The page says so.
// Server text is agent-authored and untrusted: every string goes in through el()'s text nodes.

import { api } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { el, replace, notice, badge, fmtAgo, fmtDateTime, fmtDuration } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { panelPage, pageHeader } from '../ui/page.js';
import { errorNotice } from '../ui/states.js';
import { paintSet, mountPage } from './workPagePanels.js';
import { checkRow, shaChip, shortSha, tile, verChip, askNote, canWriteGoal } from './releaseParts.js';
import { branchSession, parseActor, changeIsLanded, attChip, casesWord } from './changes.js';

const enc = encodeURIComponent;

// --- pure helpers (exported for the tests) -----------------------------------------------------------

// 'YYYY-MM-DD HH:MMZ' out of an ISO stamp.
export const stampZ = (iso) => (iso ? `${String(iso).slice(0, 10)} ${String(iso).slice(11, 16)}Z` : '');

// The session of each role this change is known by: the Implementer is the branch's session (the
// branch is named for it), the Verifier is the change's own session (the one that attested and
// merged); an Overseer / Chief appear only where they wrote something (a task note, a review row).
export function participants(change) {
  const out = [];
  // A slug carries a short prefix of the session id ('verifier-1e9c' for the session whose id starts 1e9c): the same session.
  const add = (role, id) => { if (id && !out.some((p) => p.role === role && (p.id.startsWith(id) || id.startsWith(p.id)))) out.push({ role, id }); };
  add('Implementer', branchSession(change.branch));
  add('Verifier', change.sessionId);
  const actors = [...(change.task?.notes ?? []).map((n) => n.editedBy), ...(change.reviews ?? []).map((r) => r.reviewer)];
  for (const a of actors.map(parseActor)) if (!a.human) add(a.role, a.id);
  return out;
}
const sessionOf = (change, role) => participants(change).find((p) => p.role === role)?.id ?? null;

// The files the session reported: strings, or { path, status? } objects.
export function filesOf(change) {
  const raw = change.sessionReport?.filesChanged;
  if (!Array.isArray(raw)) return null;
  return raw.map((f) => (typeof f === 'string' ? { path: f, status: null } : { path: String(f?.path ?? f?.file ?? ''), status: f?.status ?? null })).filter((f) => f.path);
}

// The message-shaped steps of the chain and the text each is read from. A note that merely talks
// about a later step ("… waits for CLEAR") is not that step: CLEAR needs "CLEAR TO MERGE" or a note
// that opens with CLEAR, OK needs a note that opens with OK (capitals) or "OK TO MERGE".
export const MESSAGE_STEPS = [
  { key: 'ready', title: 'READY', who: 'Overseer reports', test: (t) => /READY TO MERGE/i.test(t) },
  { key: 'clear', title: 'CLEAR', who: 'Chief rules', test: (t) => /CLEAR TO MERGE/i.test(t) || /^\s*CLEAR\b/i.test(t) },
  { key: 'ok', title: 'OK', who: 'Overseer confirms', test: (t) => /^\s*OK\b/.test(t) || /\bOK TO MERGE\b/i.test(t) },
];

// What the chain reads from: task notes and the session report's summary, newest first.
function messageSources(change) {
  const rep = change.sessionReport;
  const notes = (change.task?.notes ?? []).map((n) => ({ text: String(n.note ?? ''), at: n.editedAt, actor: parseActor(n.editedBy) }));
  if (rep?.summary) notes.push({ text: String(rep.summary), at: rep.createdAt, actor: parseActor(`verifier-${change.sessionId}`) });
  return notes.sort((a, b) => Date.parse(b.at ?? 0) - Date.parse(a.at ?? 0));
}

// The seven steps: { key, title, who, detail, state, derived } — state done | implied | now | todo.
export function deriveChain(change) {
  const landed = changeIsLanded(change);
  const att = change.attestation;
  const impl = branchSession(change.branch);
  const sources = messageSources(change);
  const seen = {};
  for (const m of MESSAGE_STEPS) seen[m.key] = sources.find((s) => m.test(s.text)) ?? null;
  const lastSeen = Math.max(-1, ...MESSAGE_STEPS.map((m, i) => (seen[m.key] ? i : -1)));

  const steps = [
    { key: 'implement', title: 'Implement', who: impl ? `Implementer ${impl}` : 'Implementer', detail: change.branch ?? '', state: 'done', derived: false },
    { key: 'gate', title: 'Gate', who: att ? [att.scope, att.attestationId].filter(Boolean).join(' · ') : 'gate not attested yet', detail: att ? casesWord(att.casesTotal) ?? '' : '', state: att ? 'done' : 'todo', derived: false },
    { key: 'review', title: 'Review', who: `Verifier ${change.sessionId ?? ''}`.trim(), detail: att ? 'the attestation is its verdict' : '', state: att ? 'done' : 'todo', derived: false },
  ];
  MESSAGE_STEPS.forEach((m, i) => {
    const hit = seen[m.key];
    let state = 'todo';
    let who = m.who;
    let detail = 'an orchestrator message today';
    if (hit) {
      state = 'done';
      who = hit.actor.human ? `${m.who.split(' ')[0]} · ${hit.actor.name}` : hit.actor.name;
      detail = hit.at ? stampZ(hit.at) : detail;
    } else if (landed || i < lastSeen) {
      state = 'implied';
      detail = 'no message found — implied by the ' + (landed ? 'landing' : 'later step');
    }
    steps.push({ key: m.key, title: m.title, who, detail, state, derived: true, quote: hit?.text ?? null });
  });
  steps.push({
    key: 'merge', title: 'ff-only', who: `Verifier ${change.sessionId ?? ''}`.trim(),
    detail: landed ? `${stampZ(change.landedAt)}${change.mergedTip ? ` · merged ${shortSha(change.mergedTip)}` : ''}` : 'the Verifier\'s shell command',
    state: landed ? 'done' : 'todo', derived: false,
  });
  const now = steps.find((s) => s.state === 'todo');
  if (now) now.state = 'now';
  return steps;
}

const jobPassed = (job) => job.status === 'succeeded' && (job.verdict == null || job.verdict === 'green' || job.verdict === 'green_after_rerun');
const jobDone = (job) => ['succeeded', 'failed', 'cancelled', 'crashed', 'timed_out'].includes(job.status);

// The word the Gate tile and the panel summary read: the build job's verdict, else its status, else attested / gating.
export function gateWord(change) {
  const job = change.buildJob;
  if (job) return job.verdict && jobDone(job) ? job.verdict : job.status;
  return change.attestation ? 'attested' : 'gating';
}

// The rows of the Gate results panel: { state, title, sub, right } for releaseParts' checkRow.
export function gateRows(change) {
  const rows = [];
  const job = change.buildJob;
  const att = change.attestation;
  const rep = change.sessionReport;
  if (job) {
    const sameHead = !job.headSha || !change.headSha || job.headSha === change.headSha;
    const secs = job.startedAt && job.finishedAt ? Math.round((Date.parse(job.finishedAt) - Date.parse(job.startedAt)) / 1000) : null;
    const tail = (job.summary?.tail ?? []).filter(Boolean);
    const state = !sameHead ? 'bad' : !jobDone(job) ? 'run' : jobPassed(job) ? 'ok' : 'bad';
    rows.push({
      state, title: `Gate run — ${job.jobId}`,
      sub: [`build action=${job.action}`, `on ${shortSha(job.headSha)}`, secs != null && secs >= 0 ? (secs < 60 ? `${secs} s` : fmtDuration(secs)) : null, ...tail,
        !sameHead ? `head differs from the change's head ${shortSha(change.headSha)}` : null, job.logPath ? `log ${job.logPath}` : null].filter(Boolean).join(' · '),
      right: job.verdict && jobDone(job) ? job.verdict : job.status,
    });
  } else {
    rows.push({ state: att ? 'wait' : 'run', title: 'Gate run', sub: att?.buildJobId ? `${att.buildJobId} — the job row could not be read` : 'no build job for this head yet', right: att ? '—' : 'gating' });
  }
  rows.push(att
    ? { state: 'ok', title: 'Attestation written', sub: ['scope ' + (att.scope ?? '?'), casesWord(att.casesTotal), change.baseSha ? `base ${shortSha(change.baseSha)}` : null, att.createdAt ? stampZ(att.createdAt) : null].filter(Boolean).join(' · '), right: att.attestationId }
    : { state: 'wait', title: 'Attestation', sub: 'a change is gated from its attestation — none yet', right: '—' });
  if (rep) {
    const landed = changeIsLanded(change);
    const stood = rep.outcome === 'done' && Boolean(rep.gateLog) && (!landed || rep.mergedTip === change.mergedTip);
    rows.push({
      state: stood ? 'ok' : rep.outcome === 'done' ? 'bad' : 'wait', title: 'REPORT-GATE — the session report',
      sub: [`outcome ${rep.outcome}`, rep.mergedTip ? `mergedTip ${shortSha(rep.mergedTip)}` : 'no mergedTip', rep.gateLog ? `gateLog ${rep.gateLog}` : 'no gateLog'].join(' · '),
      right: stood ? 'stood' : rep.outcome,
    });
    if (rep.testsRun) rows.push({ state: 'rev', title: 'Tests run', sub: rep.testsRun, right: 'as the session wrote it' });
  } else {
    rows.push({ state: 'wait', title: 'REPORT-GATE — the session report', sub: 'no session report on file for this change\'s session', right: '—' });
  }
  return rows;
}

// Newest verdict per reviewer, newest first.
export function reviewRows(change) {
  const seen = new Set();
  return [...(change.reviews ?? [])].sort((a, b) => Date.parse(b.createdAt ?? 0) - Date.parse(a.createdAt ?? 0))
    .filter((r) => (seen.has(r.reviewer) ? false : seen.add(r.reviewer)));
}

// --- drawing -------------------------------------------------------------------------------------------

const initial = (name) => String(name ?? '?').trim().charAt(0).toUpperCase() || '?';
const avatar = (name) => el('span', { class: 'rel-avatar', 'aria-hidden': 'true' }, initial(name));

function sessionLink(role, id) {
  return el('span', { class: 'chg-who' }, role, ' ', el('a', { class: 'mono', href: `#/orchestrator/${enc(id)}`, title: `Open the ${role} session` }, id));
}

function chainStepper(change) {
  const steps = deriveChain(change);
  return el('div', { class: 'steps seven chg-chain', role: 'list', 'aria-label': 'merge chain' }, steps.map((s) => el('div', {
    class: `step ${s.state}${s.derived ? ' skip' : ''}`, role: 'listitem', 'data-step': s.key,
    title: s.quote ? `read from: ${s.quote}` : undefined,
  }, el('b', {}, s.title),
  el('span', { class: 'w' }, s.who),
  s.detail ? el('span', { class: 'chg-step-note' }, linkifyText(s.detail, { fileLink: viewerFileLink })) : null,
  s.derived ? el('span', { class: 'chg-derived' }, 'derived') : null)));
}

function hero(change) {
  const att = change.attestation;
  const files = filesOf(change);
  const reviews = reviewRows(change);
  const approvals = reviews.filter((r) => r.verdict === 'approve').length;
  const asked = reviews.filter((r) => r.verdict === 'request_changes').length;
  const word = gateWord(change);
  const job = change.buildJob;
  const cases = att?.casesTotal != null ? casesWord(att.casesTotal) : null;
  const gateNote = [cases, job?.jobId ?? att?.buildJobId].filter(Boolean).join(' · ');
  const goal = change.goal;

  const summary = el('div', { class: 'car tip chg-summary' },
    el('div', { class: 'car-label' }, `Change · ${change.branch ?? 'no branch'} → primary`),
    el('div', { class: 'car-row' },
      el('span', { class: 'mono small' }, 'base'), shaChip(change.baseSha) ?? el('span', { class: 'muted' }, '—'),
      el('span', { class: 'muted' }, '→'), el('span', { class: 'mono small' }, 'head'), shaChip(change.headSha),
      change.mergedTip ? [el('span', { class: 'muted' }, '→ tip'), shaChip(change.mergedTip)] : el('span', { class: 'muted small' }, 'not merged yet'),
      attChip(att) ?? el('span', { class: 'chip att unknown' }, 'no attestation')),
    el('div', { class: 'car-sub chg-files-count' }, files ? `${files.length} file${files.length === 1 ? '' : 's'} · from the session report — no per-file +/− until the diff route` : 'files: no session report yet'));

  return el('div', { class: 'rel-hero chg-hero' },
    summary,
    tile('Gate', word, gateNote || 'no gate run yet', { needs: ['failed', 'red', 'crashed'].includes(word) }),
    tile('Reviewers', approvals, `approved · ${reviews.length} review row${reviews.length === 1 ? '' : 's'}${asked ? ` · ${asked} asking for changes` : ''} · owner optional`, { needs: asked > 0 }),
    tile(changeIsLanded(change) ? 'Landed in' : 'Lands in', goal ? (goal.tag || goal.title) : '—',
      goal ? ['task', change.plan ? `plan ${change.plan.title.split(' — ')[0]}` : null, `goal ${goal.title.split(' — ')[0]}`].filter(Boolean).join(' → ') : 'no release', goal ? { href: `#/work/goals/${enc(goal.goalId)}` } : {}));
}

function gatePanelBody(change) {
  return el('div', { class: 'checks surf' }, gateRows(change).map(checkRow)); // The rows' leaf card
}

function filesPanelBody(change) {
  const files = filesOf(change);
  if (!files) return el('p', { class: 'muted small' }, 'No session report yet — the files come from the report the change\'s session files.');
  return [
    files.length
      ? el('div', { class: 'chg-files surf' }, files.map((f) => el('div', { class: 'chg-file' },
        el('span', { class: 'mk mono', 'aria-hidden': 'true' }, f.status ? String(f.status).charAt(0).toUpperCase() : ''),
        el('span', { class: 't mono small' }, f.path))))
      : el('p', { class: 'muted small' }, 'The session report lists no files.'),
    el('div', { class: 'note chg-hint' }, 'from session_report.files_changed — the per-file +/− and the diff view need a diff route; nothing is estimated here.'),
  ];
}

function remarksBody(change) {
  const notes = change.task?.notes ?? [];
  if (!notes.length) return el('p', { class: 'muted small' }, 'No notes on the task.');
  const more = (change.task?.notesTotal ?? notes.length) - notes.length;
  // The note rows sit in one leaf card (a package holds a card, never rows on the page)
  return el('div', { class: 'surf chg-remarks' },
    notes.map((n) => {
      const a = parseActor(n.editedBy);
      return el('div', { class: 'rel-thread' },
        avatar(a.role ?? a.name),
        el('span', { class: 't' }, el('b', {}, a.name), ': ', linkifyText(n.note, { fileLink: viewerFileLink })),
        el('span', { class: 'muted small', title: n.editedAt ? fmtDateTime(n.editedAt) : '' }, n.editedAt ? fmtAgo(n.editedAt) : ''));
    }),
    more > 0 ? el('p', { class: 'rel-hint' }, `${more} older note${more === 1 ? '' : 's'} on the task not shown`) : null);
}

function provenanceBody(change) {
  const rep = change.sessionReport;
  const people = participants(change);
  const kv = [];
  const add = (k, ...v) => kv.push(el('dt', {}, k), el('dd', {}, ...v));
  if (change.task) add('task', el('span', { class: 'mono small' }, change.task.taskId), ' · ', change.task.title, change.task.status ? el('span', { class: 'muted small' }, ` · ${change.task.status}`) : null);
  else add('task', el('span', { class: 'muted' }, 'none — a change without a task'));
  if (change.plan) add('plan', el('a', { href: `#/work/plans/${enc(change.plan.planId)}` }, change.plan.title));
  if (change.stage) add('stage', change.stage.title, ' ', el('a', { class: 'muted small', href: `#/work/changes?stage=${enc(change.stage.stageId)}` }, 'its changes'));
  if (change.goal) add('release', el('a', { href: `#/work/goals/${enc(change.goal.goalId)}` }, change.goal.title), ' ', verChip(change.goal.tag, 'open'));
  else add('release', el('span', { class: 'muted' }, 'none'));
  add('sessions', people.length ? people.map((p, i) => [i ? ' · ' : null, sessionLink(p.role, p.id)]) : el('span', { class: 'muted' }, 'none known'));
  if (rep?.testsRun) add('tests_run', el('span', { class: 'small' }, rep.testsRun));
  add('decision', el('span', { class: 'muted small' }, 'no row links a change to the decision that followed it'));
  return el('dl', { class: 'chg-kv surf' }, kv);
}

export async function render(container, ctx) {
  const changeId = ctx.params?.[0];
  const detailPath = `/api/changes/${enc(changeId)}`;
  let change;
  try {
    change = await api.get(detailPath);
  } catch (e) {
    const missing = e?.status === 404;
    replace(container, pageHeader(ctx, { crumbs: [{ label: 'Work', onClick: () => ctx.navigate('#/work') }, { label: 'Changes', onClick: () => ctx.navigate('#/work/changes') }, { label: changeId }], title: 'Change' }),
      missing ? notice('critical', `No change ${changeId}.`) : errorNotice(e));
    return undefined;
  }

  const canWrite = canWriteGoal(ctx, { workspace_id: change.workspace });
  let current = null;

  async function review(verdict, note) {
    const echoed = await api.post('/api/work/reviews', {
      subjectKind: 'task', subjectId: change.task.taskId, verdict, ...(note ? { note } : {}),
    });
    notify(verdict === 'approve' ? 'Review recorded — approved.' : 'Review recorded — changes requested.', { variant: 'success' }); // UX-NOTICES
    let fresh = null;
    try { fresh = await api.get(detailPath); } catch { /* keep what is on the page */ }
    if (fresh) change = fresh;
    // The server's own echo stays visible even when the re-read answers from a lagging cache.
    if (echoed?.reviewId && !(change.reviews ?? []).some((r) => r.reviewId === echoed.reviewId)) {
      change = { ...change, reviews: [echoed, ...(change.reviews ?? []).filter((r) => r.reviewer !== echoed.reviewer)] };
    }
    draw();
  }

  function reviewersBody(msg) {
    const rows = reviewRows(change);
    const humans = rows.filter((r) => parseActor(r.reviewer).human);
    const noTask = !change.task;
    const why = noTask ? 'this change has no task to review' : !canWrite ? 'Needs a Maintainer' : null;
    const approve = el('button', {
      class: 'btn btn-small', type: 'button', 'aria-label': 'Approve', disabled: Boolean(why), title: why ?? 'Add your approve to the task (Maintainer)',
      onclick: () => review('approve').catch((e) => replace(msg, errorNotice(e))),
    }, 'Approve');
    const ask = el('button', {
      class: 'btn btn-small', type: 'button', 'aria-label': 'Request changes', disabled: Boolean(why), title: why ?? 'Ask for changes — says why (Maintainer)',
      onclick: () => askNote({ title: 'Request changes', label: 'What has to change?', confirm: 'Request changes', onSubmit: (note) => review('request_changes', note) }),
    }, 'Request changes');
    // The verdict rows, the two buttons and the no-merge inset are ONE leaf card (R2: the panel holds a
    // card; R5: an inset sits inside a card, never straight in the panel)
    return el('div', { class: 'surf chg-reviewers' },
      rows.length ? rows.map((r) => {
        const a = parseActor(r.reviewer);
        const tone = r.verdict === 'approve' ? 'good' : 'warning';
        return el('div', { class: 'rel-thread chg-review', 'data-reviewer': r.reviewer },
          avatar(a.role ?? a.name),
          el('span', { class: 't' }, el('b', {}, a.name), ' — ', badge(tone, r.verdict === 'approve' ? 'approve' : 'request changes'), r.note ? [' ', el('span', { class: 'muted small' }, linkifyText(r.note, { fileLink: viewerFileLink }))] : null),
          el('span', { class: 'muted small', title: r.createdAt ? fmtDateTime(r.createdAt) : '' }, r.createdAt ? fmtAgo(r.createdAt) : ''));
      }) : el('p', { class: 'muted small' }, 'No review rows yet.'),
      humans.length ? null : el('div', { class: 'rel-thread chg-review chg-owner' },
        avatar('owner'),
        el('span', { class: 't' }, el('b', {}, 'the owner'), ' ', el('span', { class: 'chip' }, 'optional'), ' — a human verdict is not required on a change inside an open release; required on every change once the release is frozen'),
        el('span', { class: 'muted small' }, '—')),
      el('div', { class: 'rel-btns' }, approve, ask),
      // The notice sits in an L3 inset — under .cards-v3 a notice inside an inset is a glyph line (a
      // flex row of the glyph and the text), so the text is ONE span: bare inline pieces would each become a flex column
      el('div', { class: 'inset chg-nomerge-inset' },
        el('div', { class: 'notice notice-info chg-nomerge' }, el('span', { class: 'chg-nomerge-text' }, el('b', {}, 'No merge button.'), ' Landing stays the Verifier\'s guarded ', el('code', {}, 'git merge --ff-only'),
          ' after OK; this page only shows the chain. The change row flips to landed when the merge reply carries merged_tip.'))));
  }

  function draw() {
    if (current) current.page.destroy();
    const msg = el('div', { class: 'rel-msg', role: 'status' });
    const ps = paintSet();
    const landed = changeIsLanded(change);
    const title = change.task?.title ?? '(no task)';
    const verifier = sessionOf(change, 'Verifier');
    const impl = sessionOf(change, 'Implementer');
    const overseer = sessionOf(change, 'Overseer');

    const subBits = [];
    if (change.task) subBits.push(['task ', el('span', { class: 'mono' }, change.task.taskId)]);
    if (change.plan) subBits.push(['plan ', el('b', {}, change.plan.title)]);
    if (change.goal) subBits.push(['release ', verChip(change.goal.tag || change.goal.title, 'open')]);
    if (impl) subBits.push(sessionLink('Implementer', impl));
    if (verifier) subBits.push(sessionLink('Verifier', verifier));
    if (overseer) subBits.push(sessionLink('Overseer', overseer));

    const page = panelPage({
      ctx, key: 'change', v2: true,
      header: {
        crumbs: [{ label: 'Work', onClick: () => ctx.navigate('#/work') }, { label: 'Changes', onClick: () => ctx.navigate('#/work/changes') }, { label: change.changeId }],
        title: [el('span', { class: 'chip chg-id mono' }, change.changeId), title],
        sub: subBits.map((b, i) => [i ? ' · ' : null, b]),
      },
      panels: [
        ps.def('gate', 'Gate results', (b) => replace(b, gatePanelBody(change)), { icon: 'clipboard' }),
        ps.def('files', 'Files', (b) => replace(b, filesPanelBody(change)), { icon: 'folder' }),
        ps.def('remarks', 'Remarks', (b) => replace(b, remarksBody(change)), { icon: 'book' }),
        ps.def('reviewers', 'Reviewers', (b) => replace(b, reviewersBody(msg)), { icon: 'person' }),
        ps.def('provenance', 'Provenance', (b) => replace(b, provenanceBody(change)), { icon: 'hub' }),
      ],
      defaults: { remarks: 'collapsed' },
      columns: { detail: ['reviewers', 'provenance'] },
    });
    page.element.classList.add('rel-page', 'change-page');
    const files = filesOf(change);
    page.setSummary('gate', `build_job + gate_attestation for head ${shortSha(change.headSha)}`);
    page.setSummary('files', files ? `${files.length} from session_report.files_changed · per-file diff waits for a diff route` : 'no session report yet');
    page.setSummary('remarks', `task notes${change.task ? ` on ${change.task.taskId}` : ''} · ${change.task?.notesTotal ?? (change.task?.notes ?? []).length}`);
    page.setSummary('reviewers', 'verdicts as rows · a human verdict is optional on a change');
    page.setSummary('provenance', 'task → plan → ' + (change.stage ? 'stage → ' : '') + 'release → sessions');

    const steps = deriveChain(change);
    const readyOnly = steps.find((s) => s.key === 'ready')?.state === 'done' && steps.find((s) => s.key === 'clear')?.state !== 'done' && !landed;
    const statusBadge = landed ? badge('good', `landed ${stampZ(change.landedAt)}`)
      : readyOnly ? badge('warning', 'READY — waits for CLEAR (derived)') : badge('neutral', 'gated — not landed');
    const actions = el('div', { class: 'rel-actions' },
      statusBadge,
      change.plan ? el('a', { class: 'btn btn-small', href: `#/work/plans/${enc(change.plan.planId)}`, title: 'The plan\'s page, where its tasks are' }, 'Open plan') : null,
      verifier ? el('a', { class: 'btn btn-small', href: `#/orchestrator/${enc(verifier)}` }, 'Open session') : null,
      el('a', { class: 'btn btn-small', href: '#/work/changes' }, 'All changes'));

    const bar = page.element.childNodes[1];
    for (const node of [actions, msg, hero(change), chainStepper(change)]) page.element.insertBefore(node, bar);
    page.element.append(el('div', { class: 'rel-foot' },
      el('span', {}, 'gated → landed are the only two statuses; "implementing" is a session with a branch, not a change'),
      el('span', {}, 'READY / CLEAR / OK are orchestrator messages today — derived from notes, never a record'),
      el('span', {}, 'landing stays the Verifier\'s ff-only: no merge button')));
    current = { page, msg };
    mountPage(container, page);
  }

  draw();
  return () => { current?.page.destroy(); current = null; };
}

