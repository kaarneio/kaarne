// SPDX-License-Identifier: AGPL-3.0-or-later
// The session's Git panel: read-only status + diff stat; per-file diffs are not shown.
//
// GET /api/agent-sessions/:id/changes answers
//   { sessionId, workingDir, status, diffStat, touchedFiles }
// where `status` is `git status --porcelain` text, `diffStat` is
// `git diff HEAD --stat` text (both null when the session has no working
// dir) and `touchedFiles` the files the agent's transcript edited.
//
// The panel (registered by sessionView.js as `git`, hidden by default, NOT
// keepMounted) fetches when it is expanded (its mount), on its Refresh button
// and — while it is expanded — on each live turn boundary the view reports
// through refreshIfOpen(). A collapsed or hidden panel has no body and so
// never fetches; a response that lands after the body went away is dropped.
// Badge-only rule: this panel only ever sets its own header summary,
// it never changes the layout.
//
// CSP: no el(..., {style:'…'}) strings; layout is style.css's GIT-PANEL block.

import { api as defaultApi, friendlyMessage } from '../api.js';
import { el, replace, notice, copyButton } from '../dom.js';

// --- pure: `git status --porcelain` (v1) -----------------------------------

const OCTAL = /^[0-7]{1,3}/;
const SIMPLE_ESCAPES = { a: 7, b: 8, f: 12, n: 10, r: 13, t: 9, v: 11, '"': 34, '\\': 92 };

// Reads ONE path token at `pos`. git quotes a path (C-string style: "a b",
// \" \\ \t \n, \303\244 octal bytes for non-ASCII) when it holds a space, a
// control character or — unless core.quotePath is off — a non-ASCII byte.
// An unquoted token runs to the next space (a rename's " -> " separator) or
// to the end of the line.
function readPathToken(line, pos) {
  if (line[pos] !== '"') {
    let end = pos;
    while (end < line.length && line[end] !== ' ') end += 1;
    return { value: line.slice(pos, end), end };
  }
  const bytes = [];
  const enc = new TextEncoder();
  let i = pos + 1;
  while (i < line.length && line[i] !== '"') {
    const ch = line[i];
    if (ch !== '\\') {
      bytes.push(...enc.encode(ch.codePointAt(0) > 0xffff ? line.slice(i, i + 2) : ch));
      i += ch.codePointAt(0) > 0xffff ? 2 : 1;
      continue;
    }
    const rest = line.slice(i + 1);
    const oct = rest.match(OCTAL);
    if (oct) {
      bytes.push(parseInt(oct[0], 8) & 0xff);
      i += 1 + oct[0].length;
    } else if (rest[0] in SIMPLE_ESCAPES) {
      bytes.push(SIMPLE_ESCAPES[rest[0]]);
      i += 2;
    } else {
      bytes.push(...enc.encode(rest[0] ?? '\\'));
      i += 2;
    }
  }
  return { value: new TextDecoder('utf-8').decode(new Uint8Array(bytes)), end: i + 1 };
}

// parsePorcelain(text) -> [{ code, path, renamedFrom? }]
//   code        — git's two-character XY status, kept exactly (' M', 'M ',
//                 'A ', ' D', 'R ', '??', 'UU', …)
//   path        — the (unquoted) path; for a rename/copy the NEW path
//   renamedFrom — for a rename/copy, the old path
// Pure, tolerant: blank and malformed lines are skipped, never thrown on.
export function parsePorcelain(text) {
  if (typeof text !== 'string') return [];
  const out = [];
  for (let line of text.split('\n')) {
    line = line.replace(/\r$/, '');
    if (line.trim() === '') continue;
    // A caller that trimmed the text strips the first line's leading blank
    // (" M a.js" -> "M a.js"): XY's second char would then be the path's first.
    if (line.length > 2 && line[2] !== ' ' && line[1] === ' ') line = ` ${line}`;
    if (line.length < 4 || line[2] !== ' ') continue;
    const code = line.slice(0, 2);
    const first = readPathToken(line, 3);
    if (first.value === '') continue;
    const entry = { code, path: first.value };
    if ((code[0] === 'R' || code[0] === 'C' || code[1] === 'R' || code[1] === 'C') && line.startsWith(' -> ', first.end)) {
      const second = readPathToken(line, first.end + 4);
      if (second.value !== '') {
        entry.renamedFrom = first.value;
        entry.path = second.value;
      }
    }
    out.push(entry);
  }
  return out;
}

// One display letter + a class kind + words, from the XY code.
export function statusInfo(code) {
  if (code === '??') return { letter: '?', kind: 'untracked', label: 'Untracked' };
  if (code === '!!') return { letter: '!', kind: 'ignored', label: 'Ignored' };
  const x = code[0] ?? ' ';
  const y = code[1] ?? ' ';
  if (x === 'U' || y === 'U' || (x === 'A' && y === 'A') || (x === 'D' && y === 'D')) return { letter: 'U', kind: 'conflict', label: 'Unmerged (conflict)' };
  const l = y !== ' ' ? y : x;
  const staged = y === ' ';
  const names = { M: ['modified', 'Modified'], A: ['added', 'Added'], D: ['deleted', 'Deleted'], R: ['renamed', 'Renamed'], C: ['renamed', 'Copied'], T: ['modified', 'Type changed'] };
  const [kind, label] = names[l] ?? ['other', 'Changed'];
  return { letter: l, kind, label: staged ? `${label} (staged)` : label };
}

// --- pure: touched files vs dirty files ------------------------------------

const toPosix = (p) => String(p ?? '').replace(/\\/g, '/');

// Path normalised for comparison: forward slashes, the working dir prefix and
// any leading "./" removed (git's paths are repo-root relative; the transcript's
// are usually absolute).
function relativeTo(path, workingDir) {
  let p = toPosix(path).replace(/^\.\//, '');
  const wd = toPosix(workingDir).replace(/\/+$/, '');
  if (wd && p.toLowerCase().startsWith(`${wd.toLowerCase()}/`)) p = p.slice(wd.length + 1);
  return p;
}

// touchedRows(touchedFiles, entries, workingDir) -> [{ path, dirty }] — each
// transcript-touched file, `dirty` when it is among the changed files.
export function touchedRows(touchedFiles, entries, workingDir) {
  const dirty = (entries ?? []).map((e) => relativeTo(e.path, '').toLowerCase());
  const seenPaths = new Set();
  const rows = [];
  for (const raw of Array.isArray(touchedFiles) ? touchedFiles : []) {
    if (typeof raw !== 'string' || raw === '' || seenPaths.has(raw)) continue;
    seenPaths.add(raw);
    const rel = relativeTo(raw, workingDir).toLowerCase();
    rows.push({ path: raw, dirty: dirty.some((d) => d === rel || rel.endsWith(`/${d}`)) });
  }
  return rows;
}

export function changedSummary(entries) {
  return entries.length === 0 ? 'clean' : `${entries.length} changed`;
}

// --- the panel -----------------------------------------------------------------

const TOUCHED_LIMIT = 200;

function fileList(entries) {
  return el('ul', { class: 'git-files' }, entries.map((e) => {
    const info = statusInfo(e.code);
    return el('li', { class: 'git-file' },
      el('span', { class: `git-status git-status-${info.kind}`, title: `${info.label} (${e.code.replace(/ /g, '·')})` }, info.letter),
      el('span', { class: 'git-file-path mono' }, e.renamedFrom ? `${e.renamedFrom} → ${e.path}` : e.path));
  }));
}

function touchedList(rows) {
  const shown = rows.slice(0, TOUCHED_LIMIT);
  return el('ul', { class: 'git-touched-list' }, [
    ...shown.map((r) => el('li', {
      class: `git-touched-item mono${r.dirty ? '' : ' git-touched-clean'}`,
      title: r.dirty ? 'Still has uncommitted changes' : 'Not among the uncommitted changes (committed, reverted or untouched since)',
    }, r.path)),
    rows.length > shown.length ? el('li', { class: 'muted' }, `+${rows.length - shown.length} more`) : null,
  ]);
}

// gitPanel({ sessionId, api?, onSummary? }) -> { mount(body) -> handle,
//   refresh(), refreshIfOpen(), destroy() }. `mount` is the panel def's mount.
export function gitPanel({ sessionId, api = defaultApi, onSummary = () => {} }) {
  let body = null;
  let data = null; // the last good response
  let errorText = null;
  let busy = false;
  let again = false;
  let reqId = 0; // bumped whenever the body goes away: an older request then drops its result
  let destroyed = false;
  const refreshBtn = el('button', { class: 'btn btn-small git-refresh', type: 'button', title: 'Re-read git status' }, 'Refresh');
  refreshBtn.addEventListener('click', () => { load(); });

  function paint() {
    if (!body) return;
    refreshBtn.disabled = busy;
    refreshBtn.textContent = busy ? 'Refreshing…' : 'Refresh';
    const bar = el('div', { class: 'git-bar' }, refreshBtn);
    if (!data) {
      replace(body, bar, errorText ? notice('critical', errorText) : el('p', { class: 'muted' }, 'Loading…'));
      return;
    }
    const entries = parsePorcelain(data.status);
    const parts = [bar];
    if (errorText) parts.push(notice('critical', `Could not refresh: ${errorText}`));
    if (data.workingDir) {
      parts.push(el('div', { class: 'git-workdir' },
        el('span', { class: 'muted' }, 'Working dir'),
        el('span', { class: 'git-workdir-path mono', title: data.workingDir }, data.workingDir),
        copyButton(data.workingDir, 'Copy')));
      if (entries.length === 0) parts.push(el('p', { class: 'git-clean muted' }, 'No uncommitted changes'));
      else parts.push(el('h3', { class: 'git-heading' }, `Changed files (${entries.length})`), fileList(entries));
      if (typeof data.diffStat === 'string' && data.diffStat.trim() !== '') {
        parts.push(el('h3', { class: 'git-heading' }, 'Diff stat (vs HEAD)'), el('pre', { class: 'git-diffstat' }, data.diffStat.replace(/\s+$/, '')));
      }
    } else {
      parts.push(el('p', { class: 'muted' }, 'This session has no recorded working directory, so there is no git status to show.'));
    }
    const touched = touchedRows(data.touchedFiles, entries, data.workingDir);
    if (touched.length > 0) {
      parts.push(el('h3', { class: 'git-heading' }, `Touched per transcript (${touched.length})`), touchedList(touched));
    }
    replace(body, ...parts);
  }

  async function load() {
    if (destroyed || !body) return;
    if (busy) { again = true; return; }
    busy = true;
    const id = reqId;
    paint();
    let fresh = null;
    let failure = null;
    try {
      fresh = await api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/changes`);
    } catch (e) {
      failure = friendlyMessage(e);
    }
    // The panel collapsed (or the view went away) while the request ran:
    // nothing to paint, and the summary stays what it was.
    if (id !== reqId) return;
    busy = false;
    if (failure != null || !fresh || typeof fresh !== 'object') {
      errorText = failure ?? 'The server answered with nothing.';
    } else {
      errorText = null;
      data = fresh;
      onSummary(changedSummary(parsePorcelain(fresh.status)));
    }
    paint();
    if (again) { again = false; load(); }
  }

  return {
    mount(b) {
      body = b;
      reqId += 1; // a request from an earlier expand drops its result
      busy = false;
      again = false;
      paint();
      load();
      return { unmount() { body = null; reqId += 1; busy = false; again = false; } };
    },
    refresh: load,
    // A live turn boundary: refetch only while the panel is expanded.
    refreshIfOpen() { if (body) load(); },
    destroy() { destroyed = true; body = null; reqId += 1; },
  };
}
