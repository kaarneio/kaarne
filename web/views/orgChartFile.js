// SPDX-License-Identifier: AGPL-3.0-or-later
// A chart as a file. The raw JSON of the selected revision, the revision
// list (each with the sha256 of its stored bytes) with a line diff against the revision before it, Download (GET …/export: the stored
// bytes, CRLF/BOM/key order kept) and Load a file (POST …/validate, then POST …/import: a new revision of the chart the file names, or a
// new chart). Everyone reads and downloads; loading a file needs Maintainer in the workspace.
//
// The bytes are the point: the daemon hashes exactly what it is sent, so a file read from disk goes back out unchanged (a ArrayBuffer
// decoded with the BOM kept, sent through api.js rawBody) — export → import gives a new revision whose sha256 equals the exported one's.
// The diff is the plan-88 prompt-revision precedent (a unified, line-by-line diff with add / del / context lines, views/settings/
// rolePolicyTransfer.js): here computed in the page from two exports, because the route serves bytes, not diffs.
//
// MODULE BOUNDARY: lineDiff / diffRows / diffStats / readFileText / downloadName are pure and exported; the page below only draws.

import { api, friendlyMessage, rawBody } from '../api.js';
import { el, replace, notice, fmtAgo } from '../dom.js';
import { orgPanel } from './orgPanel.js';
import { pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { errorNotice, loading } from '../ui/states.js';
import { notify } from '../ui/notices.js';
import { pageScope, pickWorkspace } from './codeScope.js';
import { chip, loadOrgCharts, defaultChart, chartViewLinks, ORG_PAGE_HASH, ORG_FILE_HASH, chartHref, LOAD_FILE_NEEDS } from './orgChartPicker.js';
import { canApplyPolicies, saveDownload } from './settings/rolePolicyTransfer.js';

// --- the diff -----------------------------------------------------------------------------------------------------------------

const MAX_CELLS = 4_000_000; // an LCS table of more than this many cells is not worth drawing: the file is shown replaced

// Line-by-line diff of two texts: [{ kind: 'ctx' | 'add' | 'del', text }]. Common head and tail are peeled off first, the middle is
// an LCS; a middle too large for that is one deletion block and one addition block.
export function lineDiff(before, after) {
  const a = String(before ?? '').split('\n');
  const b = String(after ?? '').split('\n');
  let head = 0;
  while (head < a.length && head < b.length && a[head] === b[head]) head++;
  let tail = 0;
  while (tail < a.length - head && tail < b.length - head && a[a.length - 1 - tail] === b[b.length - 1 - tail]) tail++;
  const midA = a.slice(head, a.length - tail);
  const midB = b.slice(head, b.length - tail);
  const out = a.slice(0, head).map((text) => ({ kind: 'ctx', text }));
  if (midA.length * midB.length > MAX_CELLS) {
    out.push(...midA.map((text) => ({ kind: 'del', text })), ...midB.map((text) => ({ kind: 'add', text })));
  } else {
    const w = midB.length + 1;
    const t = new Uint32Array((midA.length + 1) * w);
    for (let i = midA.length - 1; i >= 0; i--) {
      for (let j = midB.length - 1; j >= 0; j--) {
        t[i * w + j] = midA[i] === midB[j] ? t[(i + 1) * w + j + 1] + 1 : Math.max(t[(i + 1) * w + j], t[i * w + j + 1]);
      }
    }
    let i = 0;
    let j = 0;
    while (i < midA.length && j < midB.length) {
      if (midA[i] === midB[j]) { out.push({ kind: 'ctx', text: midA[i] }); i++; j++; }
      else if (t[(i + 1) * w + j] >= t[i * w + j + 1]) out.push({ kind: 'del', text: midA[i++] });
      else out.push({ kind: 'add', text: midB[j++] });
    }
    while (i < midA.length) out.push({ kind: 'del', text: midA[i++] });
    while (j < midB.length) out.push({ kind: 'add', text: midB[j++] });
  }
  out.push(...a.slice(a.length - tail).map((text) => ({ kind: 'ctx', text })));
  return out;
}

export const diffStats = (ops) => ({ added: ops.filter((o) => o.kind === 'add').length, removed: ops.filter((o) => o.kind === 'del').length });

// The ops with long unchanged stretches folded: `context` lines kept around each change, the rest one { kind: 'skip', count } row.
export function diffRows(ops, context = 3) {
  const keep = new Array(ops.length).fill(false);
  ops.forEach((o, i) => { if (o.kind !== 'ctx') for (let k = Math.max(0, i - context); k <= Math.min(ops.length - 1, i + context); k++) keep[k] = true; });
  const rows = [];
  let skipped = 0;
  ops.forEach((o, i) => {
    if (keep[i]) {
      if (skipped) { rows.push({ kind: 'skip', count: skipped }); skipped = 0; }
      rows.push(o);
    } else skipped++;
  });
  if (skipped) rows.push({ kind: 'skip', count: skipped });
  return rows;
}

// A file the user picked → its text, exactly: UTF-8 decoded with the BOM kept (Blob.text() would drop it and change the sha256).
export async function readFileText(file) {
  if (typeof file?.arrayBuffer === 'function') return new TextDecoder('utf-8', { ignoreBOM: true, fatal: true }).decode(await file.arrayBuffer());
  return file.text();
}

export const downloadName = (name, revision, latest) => (revision === latest ? `${name}.json` : `${name}-rev${revision}.json`);
const MARK = { add: '+', del: '−', ctx: ' ' };

// --- the header of the editor and of the file view, on two lines ---------------------------------------------------------------------
// Line 1: the chart's name, its state chips, previous / next chart with "i / n" (only when the workspace holds more than one), the
// Chart | Edit | File segment (orgChartPicker.js chartViewLinks, as it is) and the page's actions. Line 2: where it is (workspace ›
// Orchestrator › Organisation › name › Edit) and what a save or a load does, then the page's secondary buttons. The forms, the diff and
// the import path below the header are not part of it. Both pages draw it through chartHeader; the editor imports it from here.

// The chart's place among the workspace's charts, in the list's own order: { index (1-based, 0 = not listed), count, prev, next } —
// prev / next are chart names, null at either end (no wrap: the first chart has no previous one).
export function chartPlace(charts, name) {
  const names = (charts ?? []).map((c) => c.name);
  const i = names.indexOf(name);
  if (i < 0) return { index: 0, count: names.length, prev: null, next: null };
  return { index: i + 1, count: names.length, prev: names[i - 1] ?? null, next: names[i + 1] ?? null };
}

const VIEW_WORD = { edit: 'Edit', file: 'File' };

// A chip that cuts its text to one line (the full text in its tooltip): the last chip of line 1.
export const shrinkChip = (text) => { const c = chip(text, 'neutral', text); c.classList.add('org-h2l-shrink'); return c; };

// chartHeader(ctx, { workspace, name, view: 'edit' | 'file', title, chips, charts, actions, what, more, go }) → the header element.
// go(name) is what previous / next call with the chart to open (the page decides whether it may leave); `guard(hash)`, when given, is
// asked before a Chart | Edit | File link is followed (the editor asks before leaving unsaved edits): true follows the link as it is,
// anything else holds it and a Promise that resolves true then navigates.
export function chartHeader(ctx, { workspace, name = null, view, title, chips = [], charts = [], actions = [], what = '', more = [], go = null, guard = null }) {
  const word = VIEW_WORD[view];
  const crumbs = [{ label: 'Orchestrator', onClick: () => ctx.navigate('#/orchestrator') }, { label: 'Organisation', onClick: () => ctx.navigate(ORG_PAGE_HASH) }, { label: name ? `${name} › ${view}` : word }];
  const head = pageHeader(ctx, { crumbs, title });
  head.classList.add('org-h2l');
  head.setAttribute('data-org-head', view);
  const row = head.querySelector('.page-title-row');
  const h1 = row.querySelector('h1');
  row.insertBefore(el('span', { class: 'org-h2l-chips' }, chips), h1.nextSibling);

  const place = chartPlace(charts, name);
  const step = (dir, glyph, label, target) => el('button', {
    class: 'btn btn-small org-h2l-step', type: 'button', 'data-org-step': dir, disabled: !target || !go,
    'aria-label': target ? `${label}: ${target}` : label, title: target ? `${label}: ${target}` : `${label}: none`,
    onclick: () => { if (target && go) go(target); },
  }, glyph);
  const set = name && place.count > 1 && place.index > 0
    ? el('span', { class: 'org-h2l-set', role: 'group', 'aria-label': 'Charts of this workspace', 'data-org-place': `${place.index}/${place.count}` },
        step('prev', '‹', 'Previous chart', place.prev),
        el('span', { class: 'org-h2l-cnt' }, el('b', {}, String(place.index)), ` / ${place.count}`),
        step('next', '›', 'Next chart', place.next))
    : null;
  const views = chartViewLinks({ chart: name, active: view });
  if (guard) {
    for (const a of views.querySelectorAll('a')) {
      a.addEventListener('click', (ev) => {
        const href = a.getAttribute('href');
        const ok = guard(href);
        if (ok === true) return;
        ev.preventDefault?.();
        Promise.resolve(ok).then((yes) => { if (yes === true) ctx.navigate(href); });
      });
    }
  }
  row.append(el('span', { class: 'org-h2l-acts' }, set, views, actions));

  const path = [workspace, 'Orchestrator', 'Organisation', name, word].filter(Boolean).join(' › ');
  head.append(el('div', { class: 'org-h2l-2' },
    el('span', { class: 'org-h2l-path', 'data-org-path': '' }, path, what ? ` · ${what}` : ''),
    more.some(Boolean) ? el('span', { class: 'org-h2l-more' }, more) : null));
  return head;
}

// --- the page -----------------------------------------------------------------------------------------------------------------

const hashParam = (hash, key) => new URLSearchParams(String(hash ?? '').split('?')[1] ?? '').get(key);
const bytesText = (n) => (n == null ? '' : n < 1024 ? `${n} B` : `${(n / 1024).toFixed(1)} KB`);

export async function render(container, ctx) {
  const { workspace } = pageScope(ctx);
  const root = (...children) => el('div', { class: `${CARDS_V2_CLASSES} org-page org-file` }, ...children);
  const crumbs = (name) => [{ label: 'Orchestrator', onClick: () => ctx.navigate('#/orchestrator') }, { label: 'Organisation', onClick: () => ctx.navigate(ORG_PAGE_HASH) }, { label: name ? `${name} › file` : 'File' }];
  if (!workspace) {
    replace(container, root(pageHeader(ctx, { crumbs: crumbs(null), title: 'Organisation file' }), await pickWorkspace(ctx, { text: 'Pick a workspace — an organisation is declared per workspace.' })));
    return undefined;
  }
  const wsUrl = `/api/workspaces/${encodeURIComponent(workspace)}/org-charts`;
  const canEdit = canApplyPolicies(ctx.state?.me, workspace);
  const saveFile = ctx.orgSaveFile ?? saveDownload;

  let charts;
  try {
    charts = await loadOrgCharts(workspace, { strict: true });
  } catch (e) {
    replace(container, root(pageHeader(ctx, { crumbs: crumbs(null), title: 'Organisation file' }), errorNotice(e)));
    return undefined;
  }
  const asked = hashParam(ctx.hash, 'chart');
  let name = (charts.find((c) => c.name === asked) ?? defaultChart(charts) ?? charts[0])?.name ?? null;
  let selected = Number(hashParam(ctx.hash, 'revision')) || null;
  let mode = hashParam(ctx.hash, 'diff') ? 'diff' : 'raw';
  let detail = null;
  const raws = new Map(); // revision → text of the current chart
  let loadFailed = null;
  let pending = null;     // the file chosen for loading: { fileName, text, check } | null
  let imported = null;    // the last import this page made: { name, revision, sha256, created }
  let importNote = '';
  let busy = false;

  const body = el('div', { class: 'org-body' });
  const exportUrl = (rev) => `${wsUrl}/${encodeURIComponent(name)}/export?revision=${rev}`;

  async function loadChart(revision = null) {
    if (!name) { detail = null; return; }
    detail = await api.get(`${wsUrl}/${encodeURIComponent(name)}`, { fresh: true });
    raws.clear();
    const latest = detail.chart.latestRevision;
    selected = revision && detail.revisions.some((r) => r.revision === revision) ? revision : (selected && detail.revisions.some((r) => r.revision === selected) ? selected : latest);
  }

  async function rawOf(rev) {
    if (!raws.has(rev)) raws.set(rev, await api.getText(exportUrl(rev), { keepBom: true }));
    return raws.get(rev);
  }

  async function download(rev) {
    try {
      const text = await rawOf(rev);
      saveFile(downloadName(name, rev, detail.chart.latestRevision), text, 'application/json');
    } catch (e) {
      notify(`Could not download: ${friendlyMessage(e)}`, { variant: 'critical', id: 'org-download' });
    }
  }

  // --- the file card (raw | diff) ---
  async function fileCard() {
    const rev = detail.revisions.find((r) => r.revision === selected);
    const latest = detail.chart.latestRevision;
    let content;
    let stats = null;
    try {
      const raw = await rawOf(selected);
      if (mode === 'diff' && selected > 1) {
        const ops = lineDiff(await rawOf(selected - 1), raw);
        stats = diffStats(ops);
        content = stats.added + stats.removed === 0
          ? el('p', { class: 'help' }, `Revision ${selected} has the same bytes as revision ${selected - 1}.`)
          : el('div', { class: 'org-diff', role: 'group', 'aria-label': `Changes from revision ${selected - 1} to ${selected}` },
              diffRows(ops).map((r) => (r.kind === 'skip'
                ? el('div', { class: 'org-diff-skip' }, `… ${r.count} unchanged line${r.count === 1 ? '' : 's'}`)
                : el('div', { class: `org-diff-line org-diff-${r.kind}` }, el('span', { class: 'org-diff-mark' }, MARK[r.kind]), r.text))));
      } else {
        content = el('pre', { class: 'org-raw', tabindex: '0', 'aria-label': `${name} revision ${selected} as JSON` }, raw);
      }
    } catch (e) {
      content = errorNotice(e);
    }
    const tab = (key, label, disabled = false) => el('button', { class: `btn btn-small${mode === key ? ' btn-primary' : ''}`, type: 'button', 'aria-pressed': mode === key ? 'true' : 'false', 'data-org-mode': key, disabled, onclick: () => { mode = key; paintBody(); } }, label);
    return orgPanel({ key: 'file',
      title: `${name}.json`, chips: [chip(`rev ${selected}${selected === latest ? ' · newest' : ''}`, selected === latest ? 'good' : 'neutral'), rev ? chip(`sha256 ${rev.sha256.slice(0, 12)}…`, 'neutral', rev.sha256) : null, rev?.bytes != null ? chip(bytesText(rev.bytes), 'neutral') : null, stats ? chip(`+${stats.added} −${stats.removed}`, 'info') : null],
      actions: [el('span', { class: 'org-seg', role: 'group', 'aria-label': 'Show' }, tab('raw', 'JSON'), tab('diff', selected > 1 ? `Diff vs rev ${selected - 1}` : 'Diff', selected <= 1))],
      body: [content, el('p', { class: 'help' }, 'Strict JSON; an unknown key is refused when a file is loaded. No secret can appear in a chart: models, endpoints and credentials stay on the roster, and the file holds no paths.')],
    });
  }

  // --- the revision list ---
  function revisionsCard() {
    const latest = detail.chart.latestRevision;
    const rows = [...detail.revisions].sort((a, b) => b.revision - a.revision).map((r) => el('tr', { 'data-revision': String(r.revision), class: r.revision === selected ? 'org-row-sel' : '' },
      el('td', { class: 'num' }, `rev ${r.revision}`, r.revision === latest ? chip('newest', 'good') : null),
      el('td', { class: 'mono org-sha', 'data-sha': r.sha256 }, r.sha256),
      el('td', {}, r.authorId ?? '—'),
      el('td', {}, r.createdAt ? fmtAgo(r.createdAt) : '—'),
      el('td', { class: 'org-note' }, r.note ?? el('span', { class: 'muted' }, '—')),
      el('td', { class: 'num' }, bytesText(r.bytes)),
      el('td', { class: 'org-row-actions' },
        el('button', { class: 'btn btn-small', type: 'button', 'data-org-view': String(r.revision), onclick: () => { selected = r.revision; mode = 'raw'; paintBody(); } }, 'View'),
        el('button', { class: 'btn btn-small', type: 'button', 'data-org-diff': String(r.revision), disabled: r.revision <= 1, title: r.revision <= 1 ? 'the first revision has nothing before it' : `changes from rev ${r.revision - 1}`, onclick: () => { selected = r.revision; mode = 'diff'; paintBody(); } }, 'Diff'),
        el('button', { class: 'btn btn-small', type: 'button', 'data-org-download': String(r.revision), onclick: () => download(r.revision) }, 'Download'))));
    return orgPanel({ key: 'revisions',
      title: 'Revisions', chips: [chip(`${detail.revisions.length} revision${detail.revisions.length === 1 ? '' : 's'}`, 'neutral')],
      body: [el('div', { class: 'org-tbl org-scroll' }, el('table', {},
        el('thead', {}, el('tr', {}, ['Revision', 'sha256 of the stored bytes', 'By', 'When', 'Note', 'Size', ''].map((h) => el('th', {}, h)))),
        el('tbody', {}, rows))),
        el('p', { class: 'help' }, 'A save or a loaded file adds a revision; none is ever rewritten. Running sessions keep the chart they were launched with; the newest revision applies to the next launch and the next question.')],
    });
  }

  // --- load a file ---
  async function chooseFile(file) {
    if (!file) return;
    try {
      const text = await readFileText(file);
      pending = { fileName: file.name ?? 'chart.json', text, check: { state: 'checking' } };
      imported = null;
      paintBody();
      try {
        const res = await api.post(`${wsUrl}/validate`, rawBody(text));
        pending.check = res?.ok ? { state: 'ok', ...res } : { state: 'refused', problems: res?.problems?.length ? res.problems : [res?.message ?? 'The daemon refused this file.'] };
      } catch (e) {
        pending.check = { state: 'error', message: friendlyMessage(e) };
      }
    } catch (e) {
      pending = { fileName: file.name ?? 'chart.json', text: '', check: { state: 'error', message: `The file could not be read: ${friendlyMessage(e)}` } };
    }
    paintBody();
  }

  async function doImport() {
    if (!pending || pending.check.state !== 'ok' || busy || !canEdit) return;
    busy = true; paintBody();
    try {
      const res = await api.post(`${wsUrl}/import${importNote.trim() ? `?note=${encodeURIComponent(importNote.trim())}` : ''}`, rawBody(pending.text));
      imported = { name: res.name, revision: res.revision, sha256: res.sha256, created: res.created === true };
      pending = null; importNote = '';
      charts = await loadOrgCharts(workspace, { strict: true });
      if (!name || res.name === name) {
        const first = !name;
        name = res.name;
        await loadChart(res.revision);
        if (first) paintHead();
      } else { mode = 'raw'; }
      notify(res.created ? `Created ${res.name} (revision 1).` : `Imported as ${res.name} revision ${res.revision}.`, { variant: 'success', id: 'org-import' });
    } catch (e) {
      if (Array.isArray(e?.problems) && e.problems.length) pending.check = { state: 'refused', problems: e.problems };
      else notify(friendlyMessage(e), { variant: 'critical', id: 'org-import' });
    } finally {
      busy = false;
      paintBar();
      paintBody();
    }
  }

  function loadCard() {
    const input = el('input', { type: 'file', accept: '.json,application/json', class: 'org-file-input', 'aria-label': 'Choose a chart file to load', 'data-org-file': '', disabled: !canEdit });
    input.addEventListener('change', () => chooseFile(input.files?.[0]));
    let result = null;
    if (pending) {
      const c = pending.check;
      if (c.state === 'checking') result = el('p', { class: 'muted small' }, `Checking ${pending.fileName} with the daemon…`);
      else if (c.state === 'refused') {
        result = [notice('critical', `The daemon refuses ${pending.fileName} (${c.problems.length} problem${c.problems.length === 1 ? '' : 's'}). Nothing is loaded.`),
          el('ul', { class: 'org-checks', 'data-checks': 'refused' }, c.problems.map((l) => el('li', { class: 'org-bad' }, '✗ ', l)))];
      } else if (c.state === 'error') result = notice('warning', c.message);
      else {
        const sameName = name && c.name === name;
        result = [el('ul', { class: 'org-checks', 'data-checks': 'ok' },
          el('li', { class: 'org-ok' }, `✓ ${pending.fileName} is a valid chart: ${c.created ? `a new chart “${c.name}”, revision 1` : `revision ${c.wouldBeRevision} of “${c.name}”`}.`),
          el('li', { class: 'org-ok' }, `✓ sha256 ${c.sha256.slice(0, 12)}… · ${bytesText(c.bytes)}${sameName ? '' : name ? ` · not the chart shown (${name})` : ''}`)),
        el('div', { class: 'org-save-row' },
          el('input', { class: 'field', type: 'text', 'aria-label': 'Note for this revision', placeholder: 'note for this revision (optional)', value: importNote, onchange: (ev) => { importNote = ev.target.value; } }),
          el('button', { class: 'btn btn-primary btn-small', type: 'button', 'data-org-import': '', disabled: busy, onclick: doImport }, busy ? 'Loading…' : (c.created ? 'Create chart' : `Load as rev ${c.wouldBeRevision}`)))];
      }
    }
    const done = imported ? notice('success', imported.created ? `Created ${imported.name} — revision 1 · sha256 ${imported.sha256.slice(0, 12)}… ` : `Loaded as ${imported.name} revision ${imported.revision} · sha256 ${imported.sha256.slice(0, 12)}… `,
      imported.name !== name ? el('a', { href: chartHref(ORG_PAGE_HASH, imported.name) }, `Open ${imported.name}`) : null) : null;
    return orgPanel({ key: 'load',
      title: 'Load a file', chips: [chip(canEdit ? 'Maintainer' : 'needs Maintainer', canEdit ? 'neutral' : 'warn')],
      body: [el('p', { class: 'small' }, 'A chart file is the JSON this page shows. The daemon checks it first (nothing is stored); then it becomes a new revision of the chart it names — or a new chart, revision 1.'),
        el('div', { class: 'org-actions' }, el('label', { class: 'btn btn-small' }, 'Choose a file…', input)),
        result, done,
        canEdit ? null : el('p', { class: 'help' }, 'Loading a file changes the organisation, so it needs Maintainer in this workspace. You can still download any revision.')],
    });
  }

  async function paintBody() {
    const mine = ++paintSeq;
    if (detail) paintHead(); // The header's "rev n of m" follows the revision shown
    const parts = [];
    if (detail) { parts.push(await fileCard(), revisionsCard()); }
    else parts.push(orgPanel({ key: 'nochart', title: 'No chart yet', body: [el('p', { class: 'small' }, 'This workspace has no org chart, so there is no file to show. The plain delegation tree governs every launch; nothing needs one. Load a chart file below to create the first.')] }));
    parts.push(loadCard());
    if (mine !== paintSeq) return;
    replace(body, loadFailed ? errorNotice(loadFailed) : null, el('div', { class: 'org-file-grid' }, parts));
  }
  let paintSeq = 0;

  // The header on two lines (chartHeader above). Line 1: the name, rev n of m · kind · mode · size · who loaded it, previous /
  // next chart, Chart | Edit | File, Download and Load a file; line 2: where it is, the file's name and sha256, what a load does. It is
  // painted again whenever the shown revision or the chart changes. The first chart loaded on a workspace that had none gives
  // the page its name without a reload — the title, the crumbs and the Chart | Edit | File links of the chart that now exists.
  function paintHead() {
    const latest = detail?.chart.latestRevision;
    const rev = detail?.revisions.find((r) => r.revision === selected) ?? null;
    const chips = detail ? [
      (() => { const c = chip(`rev ${selected} of ${latest}`, selected === latest ? 'good' : 'neutral'); c.setAttribute('data-org-state', selected === latest ? 'newest' : 'older'); return c; })(),
      chip(detail.chart.kind, 'neutral'),
      chip(detail.chart.enforcement === 'advise' ? 'advise' : 'enforce', detail.chart.enforcement === 'advise' ? 'neutral' : 'warn'),
      rev?.bytes != null ? chip(bytesText(rev.bytes), 'neutral') : null,
      rev ? shrinkChip(`loaded ${String(rev.createdAt ?? '').slice(0, 10) || '—'} by ${rev.authorId ?? '—'}`) : null,
    ] : [];
    const input = el('input', { type: 'file', accept: '.json,application/json', class: 'org-file-input', 'aria-label': 'Load a chart file', 'data-org-head-file': '', disabled: !canEdit });
    input.addEventListener('change', () => chooseFile(input.files?.[0]));
    const actions = [
      detail ? el('button', { class: 'btn btn-small', type: 'button', 'data-org-download-main': '', title: `Download ${downloadName(name, selected, latest)}`, onclick: () => download(selected) }, 'Download') : null,
      el('label', { class: `btn btn-small${detail ? '' : ' btn-primary'}${canEdit ? '' : ' org-h2l-off'}`, title: canEdit ? 'Choose a chart file: the daemon checks it before anything is stored' : LOAD_FILE_NEEDS }, 'Load a file', input),
    ];
    const what = detail
      ? `${downloadName(name, selected, latest)} · sha256 ${rev ? `${rev.sha256.slice(0, 12)}…` : '—'} of the stored bytes · a loaded file becomes a new revision of the chart it names, or a new chart`
      : name ? '' : 'no chart yet · a loaded file becomes a new chart, revision 1';
    replace(headSlot, chartHeader(ctx, { workspace, name, view: 'file', title: name ?? 'Organisation file', chips, charts, actions, what,
      go: (other) => ctx.navigate(chartHref(ORG_FILE_HASH, other)) }));
  }
  const paintBar = paintHead;

  const headSlot = el('div', { class: 'org-head-slot' });
  replace(container, root(headSlot, body));
  replace(body, loading('Loading the chart file…'));
  paintHead();
  try { await loadChart(); } catch (e) { loadFailed = e; }
  paintBar();
  await paintBody();
  return () => { paintSeq++; };
}
