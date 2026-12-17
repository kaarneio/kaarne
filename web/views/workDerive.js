// SPDX-License-Identifier: AGPL-3.0-or-later
// The pure derivations of the single-plan page and the Tasks board, with no DOM (its one import is the pure time formatter, web/localTime.js).
//
// They cover short names, the
// sub-state of a task, state groups, the guessed kind/headline/role of a note, ids inside note text, the merged plan and
// task timelines, the brief's sections, outcome facts, the stale "blocked on Qn" hint, the five glance tiles and the
// document outline. Every function is total: null, undefined, a wrong type, '' or 10 KB of text give an empty result,
// never a throw.
//
// DATA CONTRACT (additive, every field optional — a payload without them still derives):
//   note row        { edited_at|at, edited_by, text|note|preview, note_kind, note_title }   (a SERVED note_kind /
//                   note_title wins over the guess; a bare string is a note too)
//   task            { id, title, status, priority, created_at, updated_at, closed_at, close_note, last_attestation,
//                     body, lane, laneAt, edit_history:[{field, kind, old_value, new_value, preview, edited_by, edited_at}] }
//                   (edit_history rows of field "status" become timeline entries when present)
//   change row      { changeId, status:'gated'|'landed', headSha, mergedTip, createdAt, landedAt, task:{taskId}|taskId,
//                     attestation:{attestationId, scope, casesTotal, buildJobId} }
//   session         { id, role, state:'working'|…, task_id|task }
//   question        { id, title, status:'open'|'answered'|'withdrawn', options, chosen_option|chosenIdx, answered_at|at }
// The short spellings (added / closed / u / tip / at) are accepted as aliases so mock data can serve as a fixture.

import { dayKeyIn, dayNameIn } from '../localTime.js';

const str = (v) => (typeof v === 'string' ? v : v == null ? '' : String(v));
const arr = (v) => (Array.isArray(v) ? v : []);
const obj = (v) => (v && typeof v === 'object' ? v : {});
const iso = (v) => (typeof v === 'string' && v ? v : null);
const ms = (v) => { const t = Date.parse(str(v)); return Number.isNaN(t) ? null : t; };
const newestFirst = (a, b) => (a.at < b.at ? 1 : a.at > b.at ? -1 : 0);

// ---- field readers (real names first, the mock's spellings as aliases) --------------------------------------------------
const tCreated = (t) => iso(t?.created_at) ?? iso(t?.added);
const tUpdated = (t) => iso(t?.updated_at) ?? iso(t?.u);
const tClosed = (t) => iso(t?.closed_at) ?? iso(t?.closed);
const tTip = (t) => str(t?.merged_tip ?? t?.tip) || null;
const tNote = (t) => str(t?.close_note ?? (t?.last && typeof t.last === 'object' ? t.last.text : '')) || '';
const tGate = (t) => {
  const a = t?.last_attestation;
  return str((a && typeof a === 'object' ? a.line : a) ?? t?.gate) || '';
};
const qStatus = (q) => str(q?.status);
const qAt = (q) => iso(q?.answered_at) ?? iso(q?.at);
const qChosenIdx = (q) => {
  const c = q?.chosenIdx ?? q?.chosen_option;
  return typeof c === 'number' ? c : null;
};
const cId = (c) => str(c?.changeId ?? c?.id);
const cHead = (c) => str(c?.headSha ?? c?.head);
const cLandedAt = (c) => iso(c?.landedAt) ?? iso(c?.landed_at);
const cAt = (c) => cLandedAt(c) ?? iso(c?.createdAt) ?? iso(c?.created_at) ?? iso(c?.at);
const cTask = (c) => {
  const t = c?.task ?? c?.taskId ?? c?.task_id;
  return str(t && typeof t === 'object' ? (t.taskId ?? t.id) : t);
};
const cLanded = (c) => c?.status === 'landed' || !!cLandedAt(c) || !!c?.mergedTip;
const same = (a, b) => !!a && !!b && (a === b || (a.length >= 8 && b.length >= 8 && a.slice(0, 8) === b.slice(0, 8)));
const sessTask = (s) => str(s?.task_id ?? s?.task ?? s?.taskId);

// ---- shortName ------------------------------------------------------------------------------------------------------------
// The part of a title before " — " (or ": "). KNOWN MISS: a category prefix ("MARKETING — …") becomes the name.
const SPLIT = /^(.*?)( — |: )/;
export function shortName(title) {
  const s = str(title);
  const m = SPLIT.exec(s);
  return m && m[1].length >= 2 ? m[1] : s;
}
// What follows the short name ('' when the title has no split).
export function titleRest(title) {
  const s = str(title);
  const m = SPLIT.exec(s);
  return m && m[1].length >= 2 ? s.slice(m[0].length) : '';
}

// ---- notes: kind, headline, role --------------------------------------------------------------------------------------------
const ROLE_WORDS = /^(CHIEF|Chief|OVERSEER|Overseer|VERIFIER|Verifier|IMPLEMENTER|Implementer)\b/;
const ROLE_PREFIX = /^(?:CHIEF|Chief|OVERSEER|Overseer|VERIFIER|Verifier|IMPLEMENTER|Implementer)\b((?:[^:—]|:(?=\d))*?)(?::\s|\s—\s)/;
const CLOCK = /^(?:\d{4}-\d{2}-\d{2}\s+)?\d{1,2}:[\dx]{2}Z\s+/;
const SERVED_KINDS = { landing: 'landing', ruling: 'ruling', blocked: 'blocked', handoff: 'handoff', status: 'note', note: 'note' };
const SEPARATORS = [' — ', '. ', '; ', ' → '];

export const NOTE_KINDS = ['landing', 'ruling', 'blocked', 'handoff', 'note'];

const noteText = (n) => (typeof n === 'string' ? n : str(obj(n).text ?? obj(n).note ?? obj(n).preview));

// parseNote(note) → { kind: landing|ruling|blocked|handoff|note, head, rest, role, ctx, served }
//  - role: Chief|Overseer|Verifier|Implementer from the note's opening word, else null (an unsigned note is NOT "operator")
//  - the "who + when" prefix is dropped from the headline only while it carries no words of its own
//    ("VERIFIER READY (…)" keeps READY), and a clock time the note opens with ("13:05Z …") is stripped
//  - the first clause is cut outside parentheses; a head over 110 characters is cut at its first " (" or at 104
//  - a served note_kind / note_title wins over the guess for kind / head
export function parseNote(note) {
  const n = obj(note);
  let text = noteText(note);
  const stamp = CLOCK.exec(text);
  if (stamp) text = text.slice(stamp[0].length);
  let body = text;
  let role = null;
  let ctx = '';
  const r = ROLE_WORDS.exec(text);
  if (r) {
    role = r[1][0].toUpperCase() + r[1].slice(1).toLowerCase();
    const p = ROLE_PREFIX.exec(text);
    if (p && p[0].length <= 64 && !/[A-Z]{3,}/.test(p[1])) { ctx = p[1].trim(); body = text.slice(p[0].length); }
    else body = text.slice(r[0].length).replace(/^[\s:—]+/, '');
  }
  let cut = body.length;
  let depth = (body.slice(0, 12).match(/\(/g) || []).length - (body.slice(0, 12).match(/\)/g) || []).length;
  for (let i = 12; i < body.length && i < 200; i++) {
    const ch = body[i];
    if (ch === '(') depth++;
    else if (ch === ')') depth = Math.max(0, depth - 1);
    else if (depth <= 0 && (SEPARATORS.some((sep) => body.startsWith(sep, i)) || (i >= 14 && body.startsWith(': ', i)))) { cut = i; break; }
  }
  if (cut > 110) { const i = body.indexOf(' ('); cut = i >= 12 && i < 110 ? i : 104; }
  let head = body.slice(0, cut).replace(/[.:;,]$/, '');
  let rest = body.slice(cut).replace(/^( — |\. |; | → |: )/, '').trimStart();
  const probe = body.slice(0, 170);
  let kind = 'note';
  if (/\bRULINGS?\b|\bruled\b/.test(head)) kind = 'ruling';
  else if (/HANDOFF|CLEAN POINT|RELAUNCHED|CONTINUATION|STOPPED FOR REDEPLOY|rotating at|end-of-day|bounded run/i.test(probe)) kind = 'handoff';
  else if (/BLOCKED|STOPPED|\bred on\b|\bRED\b|NOT READY/.test(head)) kind = 'blocked';
  else if (/\bmerged\b|\blanded\b|merge Chief-verified|^(MERGED|DONE|LANDED)\b|\bDONE$/i.test(head)) kind = 'landing';

  let served = false;
  const sk = SERVED_KINDS[str(n.note_kind)];
  if (sk) { kind = sk; served = true; }
  const st = str(n.note_title).trim();
  if (st) {
    served = true;
    head = st;
    // the full text stays the body; the served title replaces the guessed headline
    rest = text.startsWith(st) ? text.slice(st.length).replace(/^[\s.:;—→-]+/, '') : body;
  }
  return { kind, head, rest, role, ctx, served };
}

// ---- entities ----------------------------------------------------------------------------------------------------------------
const TOKEN = /\b(bj_[0-9a-f]{8,32}|ga_[0-9a-f]{8,32}|ch_[0-9a-f]{8,32}|[0-9a-f]{40}|[0-9a-f]{32}|[0-9a-f]{12}|[0-9a-f]{8})\b/g;
const ROLE_BEFORE = /(Verifiers?|Overseers?|Implementers?|Investigator|Planner|Chief|session|Impl|successor of|closed by Overseer)[ ']*$/i;

// entities(text, { tasks, questions }) → [{ kind, text, start, end, id, short }] in text order.
//   kind: job (bj_) | attestation (ga_) | change (ch_) | task | question | session | sha
//   task / question need the plan's own tasks / questions (matched on the first 8 characters of the id); a hex word
//   without a letter or without a digit is not an id; a hex word right after a role word is a session.
export function entities(text, ctx) {
  const s = str(text);
  const c = obj(ctx);
  const taskBy8 = new Map(arr(c.tasks).filter((t) => str(t?.id).length >= 8).map((t) => [str(t.id).slice(0, 8), t]));
  const qBy8 = new Map(arr(c.questions).filter((q) => str(q?.id).length >= 8).map((q) => [str(q.id).slice(0, 8), q]));
  const out = [];
  for (const m of s.matchAll(TOKEN)) {
    const tok = m[1];
    const start = m.index;
    const e = { kind: 'sha', text: tok, start, end: start + tok.length, id: tok, short: tok.slice(0, 8) };
    if (tok.startsWith('bj_')) Object.assign(e, { kind: 'job', short: tok.slice(0, 11) });
    else if (tok.startsWith('ga_')) Object.assign(e, { kind: 'attestation', short: tok.slice(0, 11) });
    else if (tok.startsWith('ch_')) Object.assign(e, { kind: 'change', short: tok.slice(0, 11) });
    else {
      if (!/[a-f]/.test(tok) || !/\d/.test(tok)) continue;
      const k = tok.slice(0, 8);
      if (taskBy8.has(k)) { const t = taskBy8.get(k); Object.assign(e, { kind: 'task', id: str(t.id), short: k, title: str(t.title) }); }
      else if (qBy8.has(k)) { const q = qBy8.get(k); Object.assign(e, { kind: 'question', id: str(q.id), short: k, title: str(q.title) }); }
      else if (ROLE_BEFORE.test(s.slice(Math.max(0, start - 26), start))) e.kind = 'session';
    }
    out.push(e);
  }
  return out;
}

// ---- sub-state, groups ---------------------------------------------------------------------------------------------------------
const DONE_STATUSES = new Set(['done', 'cancelled', 'deferred']);

// taskSubState(task, sessions, changes) → 'live' | 'blocked' | 'idle' | 'gated' | 'todo' | 'done'
//   live  = in progress and a working session is on it; gated = in progress, no live session, its newest change row is
//   gated (or the task names a lane); idle = in progress and nobody on it; deferred / cancelled count as done.
export function taskSubState(task, sessions, changes) {
  const t = obj(task);
  const status = str(t.status);
  if (DONE_STATUSES.has(status)) return 'done';
  if (status === 'blocked') return 'blocked';
  if (status !== 'in_progress') return 'todo';
  const id = str(t.id);
  if (id && arr(sessions).some((s) => same(sessTask(s), id) && str(s?.state ?? s?.status) === 'working')) return 'live';
  const rows = arr(changes).filter((c) => id && same(cTask(c), id)).sort((a, b) => ((cAt(b) ?? '') < (cAt(a) ?? '') ? -1 : 1));
  if (rows.length ? !cLanded(rows[0]) : !!t.lane) return 'gated';
  return 'idle';
}

// The moment a task last moved: closed, else its newest note, else updated, else created.
export function taskActivity(task) {
  const t = obj(task);
  const notes = arr(t.edit_history).filter((h) => str(h?.kind) === 'note' || str(h?.field) === 'note').map((h) => iso(h.edited_at)).filter(Boolean).sort();
  return tClosed(t) ?? notes[notes.length - 1] ?? iso(obj(t.last).at) ?? tUpdated(t) ?? tCreated(t) ?? null;
}

export const STATE_GROUPS = [
  { key: 'live', label: 'In work now', tone: 'work', why: 'a session is on it right now' },
  { key: 'blocked', label: 'Blocked', tone: 'warn', why: 'status blocked' },
  { key: 'idle', label: 'In progress, nobody on it', tone: 'warn', why: 'in progress, no live session and no gated change' },
  { key: 'gated', label: 'Gated — waits to land', tone: 'prov', why: 'in progress, newest change row is gated' },
  { key: 'todo', label: 'Not started', tone: '', why: 'pending' },
  { key: 'done', label: 'Done', tone: 'good', why: 'done / cancelled / deferred' },
];
// The day a task was added is the viewer's own day (the browser's zone; ctx.zone overrides it, web/localTime.js).
const dayLabel = (isoStr, zone) => dayNameIn(Date.parse(isoStr), zone);

// groupTasks(tasks, mode, { sessions, changes }) → [{ key, label, tone, why, tasks }], newest activity first inside a group.
//   mode 'state' (default): the six state groups in fixed order, empty ones left out.
//   mode 'added': one group per local day of created_at (ctx.zone: web/localTime.js), newest day first; tasks with no creation time go last as 'x'.
export function groupTasks(tasks, mode, ctx) {
  const c = obj(ctx);
  const list = arr(tasks).filter((t) => t && typeof t === 'object');
  if (mode === 'added') {
    const days = new Map();
    for (const t of [...list].sort((a, b) => ((tCreated(a) ?? '') < (tCreated(b) ?? '') ? 1 : -1))) {
      const at = tCreated(t) ?? tUpdated(t);
      const key = at && ms(at) != null ? dayKeyIn(ms(at), c.zone) : 'x';
      if (!days.has(key)) days.set(key, []);
      days.get(key).push(t);
    }
    const groups = [...days].map(([key, ts]) => ({ key, label: key === 'x' ? 'Time added unknown' : `Added ${dayLabel(tCreated(ts[0]) ?? tUpdated(ts[0]), c.zone)}`, tone: '', why: '', tasks: ts }));
    return groups.sort((a, b) => (a.key === 'x' ? 1 : b.key === 'x' ? -1 : a.key < b.key ? 1 : -1));
  }
  const byKey = new Map(STATE_GROUPS.map((g) => [g.key, []]));
  for (const t of list) byKey.get(taskSubState(t, c.sessions, c.changes)).push(t);
  return STATE_GROUPS.map((g) => ({ ...g, tasks: byKey.get(g.key).sort((a, b) => ((taskActivity(b) ?? '') < (taskActivity(a) ?? '') ? -1 : (taskActivity(b) ?? '') > (taskActivity(a) ?? '') ? 1 : 0)) })).filter((g) => g.tasks.length);
}

// ---- timelines ------------------------------------------------------------------------------------------------------------------
const noteAt = (n) => iso(obj(n).edited_at) ?? iso(obj(n).at) ?? iso(obj(n).created_at);
const nameRe = (word) => new RegExp(`(^|[^A-Za-z0-9])${word.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')}(?![A-Za-z0-9])`);

// Does this note head name this task? (id prefix, the whole short name, or the short name's first word as a token)
function namesTask(head, t) {
  if (!head) return false;
  const id8 = str(t?.id).slice(0, 8);
  if (id8.length === 8 && head.includes(id8)) return true;
  const short = shortName(t?.title);
  if (short && head.includes(short)) return true;
  const first = short.split(' ')[0];
  return first.length >= 2 && nameRe(first).test(head);
}

// planTimeline(plan, tasks, questions, changes) → entries newest first:
//   { at, kind: 'landing'|'gated'|'ruling'|'task_added'|'task_closed'|'plan_status'|'plan_created'|'note',
//     task?, change?, question?, note?, parsed?, text?, by? }
//   A note guessed to be a landing and written within 30 minutes of a landing of the task it names is folded under that
//   landing as entry.note (a guess: same task named, within 30 min) and is not repeated as an entry of its own.
export function planTimeline(plan, tasks, questions, changes) {
  const p = obj(plan);
  const ts = arr(tasks).filter((t) => t && typeof t === 'object');
  const planCreated = iso(p.created_at) ?? iso(p.created);
  const notes = arr(p.notes).map((n) => ({ raw: n, at: noteAt(n), parsed: parseNote(n), taken: false })).filter((n) => n.at);
  const ev = [];
  const landedOf = new Map(); // task id → landed change row
  const gatedOnly = [];
  for (const c of arr(changes)) {
    if (!c || typeof c !== 'object') continue;
    if (cLanded(c)) { const k = cTask(c); if (k && !landedOf.has(k)) landedOf.set(k, c); } else gatedOnly.push(c);
  }
  const taskOf = (id) => ts.find((t) => same(str(t.id), id)) ?? null;
  const fold = (task, at) => {
    const hit = notes.find((n) => !n.taken && n.parsed.kind === 'landing' && ms(n.at) != null && ms(at) != null && Math.abs(ms(n.at) - ms(at)) < 30 * 60000 && namesTask(n.parsed.head, task));
    if (hit) hit.taken = true;
    return hit ? { raw: hit.raw, at: hit.at, parsed: hit.parsed, text: noteText(hit.raw) } : null;
  };
  for (const t of ts) {
    const added = tCreated(t);
    if (added && added !== planCreated) ev.push({ at: added, kind: 'task_added', task: t });
    const closed = tClosed(t);
    if (!closed) continue;
    const ch = [...landedOf].find(([k]) => same(k, str(t.id)))?.[1] ?? null;
    if (ch || tTip(t)) ev.push({ at: cLandedAt(ch) ?? closed, kind: 'landing', task: t, change: ch, tip: str(ch?.mergedTip) || tTip(t), note: fold(t, cLandedAt(ch) ?? closed) });
    else ev.push({ at: closed, kind: 'task_closed', task: t });
  }
  for (const [k, c] of landedOf) if (!ev.some((e) => e.kind === 'landing' && e.change === c) && !ts.some((t) => same(str(t.id), k))) ev.push({ at: cAt(c) ?? '', kind: 'landing', task: taskOf(k), change: c, tip: str(c.mergedTip) || null, note: null });
  for (const c of gatedOnly) if (cAt(c)) ev.push({ at: cAt(c), kind: 'gated', change: c, task: taskOf(cTask(c)) });
  for (const q of arr(questions)) { const at = qAt(q); if (q && at && qStatus(q) === 'answered') ev.push({ at, kind: 'ruling', question: q }); }
  // a status row says where the plan came FROM; where it went is the next row's old_value (the last one's = the plan's current status)
  const pStatuses = arr(p.edit_history).filter((h) => str(h?.field) === 'status' && noteAt(h)).sort((x, y) => (noteAt(x) < noteAt(y) ? -1 : noteAt(x) > noteAt(y) ? 1 : 0));
  pStatuses.forEach((h, i) => ev.push({ at: noteAt(h), kind: 'plan_status', from: str(h.old_value), to: str(h.new_value) || str(pStatuses[i + 1]?.old_value) || str(p.status), by: str(h.edited_by) || null }));
  if (planCreated) ev.push({ at: planCreated, kind: 'plan_created', count: ts.filter((t) => !tCreated(t) || tCreated(t) === planCreated).length });
  for (const n of notes) if (!n.taken) ev.push({ at: n.at, kind: 'note', noteKind: n.parsed.kind, parsed: n.parsed, text: noteText(n.raw), by: str(obj(n.raw).edited_by) || null });
  return ev.filter((e) => e.at).sort(newestFirst);
}

const GREEN = /\bgreen\b/i;
const RED = /\bred\b|\bfailed\b/i;

// taskTimeline(task, changes) → entries newest first:
//   { at, kind: 'note'|'gate'|'status'|'gated'|'landing'|'closed'|'created', … }
//   status rows of the edit history ({field:'status', old_value, edited_at}) become kind 'status' entries with
//   from / to (`to` = the next row's old_value, the last one's = the task's current status); with no such rows there are none.
export function taskTimeline(task, changes) {
  const t = obj(task);
  const id = str(t.id);
  const hist = arr(t.edit_history).filter((h) => h && typeof h === 'object' && iso(h.edited_at));
  const ev = [];
  const noteRows = hist.filter((h) => str(h.kind) === 'note' || str(h.field) === 'note');
  const newestNote = noteRows.reduce((a, h) => (!a || h.edited_at > a.edited_at ? h : a), null);
  const full = tNote(t);
  for (const h of noteRows) {
    const text = h === newestNote && full && (!str(h.preview) || full.startsWith(str(h.preview).replace(/…$/, ''))) ? full : str(h.preview ?? h.new_value ?? h.text);
    ev.push({ at: h.edited_at, kind: 'note', parsed: parseNote({ ...h, text }), text, by: str(h.edited_by) || null, full: text === full && !!full });
  }
  if (!noteRows.length && full) ev.push({ at: tClosed(t) ?? tUpdated(t) ?? obj(t.last).at ?? '', kind: 'note', parsed: parseNote({ text: full, note_kind: obj(t.last).note_kind, note_title: obj(t.last).note_title }), text: full, by: null, full: true });
  for (const h of hist.filter((x) => str(x.field) === 'attestation')) {
    const line = str(h.reason ?? h.line ?? h.preview ?? h.new_value); // the route serves a gate line in `reason` (work_task_edit_history_json)
    ev.push({ at: h.edited_at, kind: 'gate', line, verdict: RED.test(line) ? 'red' : GREEN.test(line) ? 'green' : 'pending', jobs: entities(line).filter((e) => e.kind === 'job').map((e) => e.id) });
  }
  const statuses = hist.filter((x) => str(x.field) === 'status').sort((a, b) => (a.edited_at < b.edited_at ? -1 : 1));
  statuses.forEach((h, i) => ev.push({ at: h.edited_at, kind: 'status', from: str(h.old_value), to: str(h.new_value) || str(statuses[i + 1]?.old_value) || str(t.status), by: str(h.edited_by) || null }));
  const own = arr(changes).filter((c) => c && typeof c === 'object' && id && same(cTask(c), id));
  for (const c of own) {
    if (cLanded(c)) ev.push({ at: cLandedAt(c) ?? cAt(c) ?? '', kind: 'landing', change: c, head: cHead(c), tip: str(c.mergedTip) || null });
    else if (cAt(c)) ev.push({ at: cAt(c), kind: 'gated', change: c, head: cHead(c) });
  }
  if (!own.some(cLanded) && tTip(t) && tClosed(t)) ev.push({ at: tClosed(t), kind: 'landing', change: null, head: null, tip: tTip(t) });
  if (tClosed(t)) ev.push({ at: tClosed(t), kind: 'closed' });
  if (tCreated(t)) ev.push({ at: tCreated(t), kind: 'created' });
  return ev.filter((e) => e.at).sort(newestFirst);
}

// ---- brief, facts, hint -----------------------------------------------------------------------------------------------------------
const LABELS = ['MUST NOT TOUCH', 'MAY TOUCH', 'NAMED CASES', 'BACK TO ME', 'ACCEPTANCE', 'EVIDENCE', 'SCOPE', 'KIND', 'CHANGE', 'NOTES'];
const LABEL_RE = new RegExp(`(^|\\s)(${LABELS.join('|')})\\s*:`, 'g');

// briefSections(body) → { lead, sections: [{ label, key, text }] } from the brief's own upper-case labels
// (SCOPE: … MAY TOUCH: … MUST NOT TOUCH: … ACCEPTANCE: …). `lead` is the text before the first label.
export function briefSections(body) {
  const s = str(body);
  const hits = [...s.matchAll(LABEL_RE)];
  if (!hits.length) return { lead: s.trim(), sections: [] };
  const sections = hits.map((m, i) => {
    const from = m.index + m[0].length;
    const to = i + 1 < hits.length ? hits[i + 1].index : s.length;
    return { label: m[2], key: m[2].replace(/\s+/g, '').toLowerCase(), text: s.slice(from, to).trim() };
  });
  return { lead: s.slice(0, hits[0].index).trim(), sections };
}

const CASES = /(\d{3,4})\s*\|\s*\d{3,4} passed\s*\|\s*(\d+) failed/g;

// outcomeFacts(task, change) → [{ key, label, value, kind }] — only the facts that exist, in reading order.
//   kind says how to draw the value: sha | text | attestation | time. Times are the raw ISO strings.
export function outcomeFacts(task, change) {
  const t = obj(task);
  const c = obj(change);
  const note = tNote(t);
  const f = [];
  const tip = str(c.mergedTip) || tTip(t);
  if (tip) f.push({ key: 'mergedTip', label: 'Merged tip', value: tip.slice(0, 8), kind: 'sha' });
  if (t.lane) f.push({ key: 'lane', label: 'In lane', value: `${str(t.lane)}${t.laneAt ? ` at ${str(t.laneAt)}` : ''}`, kind: 'text' });
  const gate = tGate(t);
  if (gate) f.push({ key: 'lastGate', label: 'Last gate', value: gate, kind: 'text' });
  const att = str(obj(c.attestation).attestationId) || (/ga_[0-9a-f]{8}/.exec(note) ?? [])[0] || '';
  if (att) f.push({ key: 'attestation', label: 'Attestation', value: att.slice(0, 11), kind: 'attestation' });
  const cases = [...note.matchAll(CASES)].map((m) => `${m[1]} passed / ${m[2]} failed`).slice(0, 3);
  if (cases.length) f.push({ key: 'cases', label: 'Cases', value: cases.join(' · '), kind: 'text' });
  if (tClosed(t)) f.push({ key: 'closed', label: 'Closed', value: tClosed(t), kind: 'time' });
  else if (tUpdated(t)) f.push({ key: 'lastTouched', label: 'Last touched', value: tUpdated(t), kind: 'time' });
  return f;
}

const BLOCKED_ON = /\bblocked\s+(?:on|by|pending|until|after|behind)\s+(Q[\w-]*?\d+(?:\s*[/,&+]\s*Q?\d+)*)/i;
export const questionCode = (q) => (/^Q[\w-]*\d+/.exec(str(q?.title)) ?? [''])[0];

// staleBlockedHint(title, questions) → null when the title does not say "blocked on Qn", else
//   { says, codes, ruled: [{ code, id, at, chosen }], open: [code…], stale }  — stale = at least one named question is ruled.
export function staleBlockedHint(title, questions) {
  const m = BLOCKED_ON.exec(str(title));
  if (!m) return null;
  const says = m[1];
  const codes = [...says.matchAll(/Q?(\d+)/gi)].map((x) => `Q${x[1]}`);
  const byCode = new Map(arr(questions).filter((q) => q && typeof q === 'object').map((q) => [questionCode(q), q]));
  const ruled = [];
  const open = [];
  for (const code of codes) {
    const q = byCode.get(code);
    if (q && qStatus(q) === 'answered') ruled.push({ code, id: str(q.id), at: qAt(q), chosen: chosenLabel(q) });
    else open.push(code);
  }
  return { says, codes, ruled, open, stale: ruled.length > 0 };
}
function chosenLabel(q) {
  const i = qChosenIdx(q);
  return i != null ? str(arr(q?.options)[i]?.label) : '';
}

// ---- glance -----------------------------------------------------------------------------------------------------------------------
// glance(plan, tasks, questions, sessions, changes) → the five tiles
//   { progress:{ done, total, segments:[{key,n}], text },
//     inWork:{ sessions, tasks:[task id…], roles:[…] },
//     waiting:{ kind:'question'|'blocked'|'todo'|'none', n, question?, task? },
//     lastLanding:{ tip, task, at }|null  (+ lastGated when nothing has landed),
//     questions:{ open, ruled, last:{ code, chosen, at }|null } }
export function glance(plan, tasks, questions, sessions, changes) {
  const ts = arr(tasks).filter((t) => t && typeof t === 'object');
  const qs = arr(questions).filter((q) => q && typeof q === 'object');
  const ss = arr(sessions).filter((s) => s && typeof s === 'object');
  const cs = arr(changes).filter((c) => c && typeof c === 'object');
  const sub = new Map(ts.map((t) => [t, taskSubState(t, ss, cs)]));
  const n = (k) => ts.filter((t) => sub.get(t) === k).length;
  const segments = [['done', n('done')], ['gated', n('gated')], ['live', n('live')], ['stalled', n('blocked') + n('idle')], ['todo', n('todo')]].filter((x) => x[1]).map(([key, c]) => ({ key, n: c }));
  const label = { done: 'done', gated: 'gated, waiting', live: 'in work', todo: 'not started' };
  const text = ['done', 'gated', 'live', 'todo'].filter((k) => n(k)).map((k) => `${n(k)} ${label[k]}`).join(' · ');
  const live = ss.filter((s) => str(s.state ?? s.status) === 'working');
  const liveTasks = [...new Set(live.map(sessTask).filter(Boolean))];
  const openQ = qs.filter((q) => qStatus(q) === 'open');
  const todo = ts.filter((t) => sub.get(t) === 'todo');
  const blocked = ts.filter((t) => sub.get(t) === 'blocked');
  let waiting = { kind: 'none', n: 0 };
  if (openQ.length) waiting = { kind: 'question', n: openQ.length, question: openQ[0] };
  else if (blocked.length) waiting = { kind: 'blocked', n: blocked.length, task: blocked[0] };
  else if (todo.length) waiting = { kind: 'todo', n: todo.length, task: todo[0] };
  const landed = cs.filter(cLanded).sort((a, b) => ((cAt(b) ?? '') < (cAt(a) ?? '') ? -1 : 1))[0];
  const closedTip = ts.filter((t) => tTip(t) && tClosed(t)).sort((a, b) => (tClosed(a) < tClosed(b) ? 1 : -1))[0];
  let lastLanding = null;
  if (landed && (!closedTip || (cAt(landed) ?? '') >= tClosed(closedTip))) lastLanding = { tip: str(landed.mergedTip).slice(0, 8) || null, task: ts.find((t) => same(str(t.id), cTask(landed))) ?? null, at: cAt(landed), change: landed };
  else if (closedTip) lastLanding = { tip: tTip(closedTip).slice(0, 8), task: closedTip, at: tClosed(closedTip), change: null };
  const gated = cs.filter((c) => !cLanded(c)).sort((a, b) => ((cAt(b) ?? '') < (cAt(a) ?? '') ? -1 : 1))[0];
  const ruled = qs.filter((q) => qStatus(q) === 'answered' && qAt(q)).sort((a, b) => (qAt(b) < qAt(a) ? -1 : 1));
  const lastQ = ruled[0];
  return {
    progress: { done: n('done'), total: ts.length, segments, text },
    inWork: { sessions: live.length, tasks: liveTasks, roles: [...new Set(live.map((s) => str(s.role)).filter(Boolean))] },
    waiting,
    lastLanding,
    lastGated: lastLanding || !gated ? null : { head: cHead(gated).slice(0, 8), task: ts.find((t) => same(str(t.id), cTask(gated))) ?? null, at: cAt(gated), change: gated },
    questions: { open: openQ.length, ruled: qs.filter((q) => qStatus(q) === 'answered').length, last: lastQ ? { code: questionCode(lastQ), chosen: chosenLabel(lastQ), at: qAt(lastQ) } : null },
    plan: str(obj(plan).id) || null,
  };
}

// ---- document outline --------------------------------------------------------------------------------------------------------------
// docOutline(markdown) → [{ level 1-4, text, id: 'doc-h-<n>', line }] for the ATX headings, skipping a front-matter block
// and fenced code. The ids count every heading, so the renderer can number its own headings the same way.
export function docOutline(markdown) {
  const lines = str(markdown).replace(/\r/g, '').split('\n');
  const out = [];
  let i = 0;
  if (lines[0] === '---') { i = 1; while (i < lines.length && lines[i] !== '---') i++; i++; }
  let fence = false;
  for (; i < lines.length; i++) {
    const ln = lines[i];
    if (ln.startsWith('```')) { fence = !fence; continue; }
    if (fence) continue;
    const m = /^(#{1,4})\s+(.*)$/.exec(ln);
    if (m) out.push({ level: m[1].length, text: m[2].replace(/`/g, '').replace(/\*\*/g, '').replace(/\s+#+\s*$/, '').trim(), id: `doc-h-${out.length}`, line: i + 1 });
  }
  return out;
}
