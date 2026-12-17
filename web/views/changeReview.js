// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/changeReview.js — the change-review overlay of the wiki's Tree mode.
// "Changes since <ref>": which symbols changed between a base ref and the working tree, which callers
// they impact, and a reviewed tick per changed symbol.
//
// This view DRAWS THE OVERLAY, the Git page shows diffs. So nothing here renders diff text or before/after
// source (no renderDiff); a changed card only LINKS OUT to the commit on #/git, and renders no link at all until that
// route exists (see gitCommitHref).
//
// Data: GET /api/provenance/changes?repo=<id>&base=<ref> (the mock fixture mirrors it). The pure half here turns
// that JSON into an index the tree reads (indexChanges), matches its symbols to the tree's symbol cards (matchFile),
// derives the chips (changedChips) and keeps the reviewed ticks in the browser (reviewedStore: web/ui/prefs.js, one key
// per repo and base ref, no server state). createChangeBar() is the bar's DOM; wikiTree.js owns the cards and calls
// into both.

import { el, replace } from '../dom.js';
import { pref } from '../ui/prefs.js';

export const DEFAULT_BASE = 'HEAD~1';
export const BASE_PRESETS = ['HEAD~1', 'HEAD~3', 'HEAD~5', 'HEAD~10'];
export const FOLD_FILE_LIMIT = 40; // "fold unchanged" opens at most this many files' symbols at once (a read each)

// The ref the route accepts (Storage::is_safe_git_ref): 1..200 chars of [A-Za-z0-9._/~^@{}-], never leading '-', no "..".
export function isSafeRef(ref) {
  return typeof ref === 'string' && ref.length >= 1 && ref.length <= 200 && /^[A-Za-z0-9._/~^@{}-]+$/.test(ref)
    && !ref.startsWith('-') && !ref.includes('..');
}

// ---- the link out ---------------------------------------------------------------------------------------------
// The Git page owns diffs. Until its route exists a changed card renders NO commit link; when it lands, flip
// GIT_PAGE_EXISTS (and fix the query name if it differs) and every changed card links there. A test seam
// (`gitHref` on createCodeTree) overrides this.
export const GIT_PAGE_EXISTS = false;
export const gitCommitHref = (sha) => (GIT_PAGE_EXISTS && sha ? `#/git?commit=${encodeURIComponent(sha)}` : null);

// ---- the model (pure) -----------------------------------------------------------------------------------------

const segs = (path) => path.split('/');
// Tree order: at every level directories come before files, each by name — the order the cards are drawn in.
export function treeOrder(a, b) {
  const x = segs(a);
  const y = segs(b);
  for (let i = 0; i < Math.min(x.length, y.length); i++) {
    if (x[i] === y[i]) continue;
    const xDir = i < x.length - 1;
    const yDir = i < y.length - 1;
    if (xDir !== yDir) return xDir ? -1 : 1;
    return x[i] < y[i] ? -1 : 1;
  }
  return x.length - y.length;
}

const ancestorsOf = (path) => {
  const parts = segs(path);
  const out = [''];
  for (let i = 1; i < parts.length; i++) out.push(parts.slice(0, i).join('/'));
  return out; // '' (the repo), then every directory above the path
};

const emptySummary = () => ({ added: 0, modified: 0, removed: 0, impacted: 0, files: 0 }); // files = changed files at or below

// indexChanges(payload) → the index the tree reads. `items` are the reviewable changed symbols (added | modified), in
// tree order, each { key, path, file, sym, status, label }; the key is stable across heads (path + qualified name +
// kind, #n for a repeat) so a tick survives the code moving. Removed symbols are counted, not reviewable: they are not
// in the head tree, so there is no card to tick.
export function indexChanges(payload) {
  const files = [...(payload?.files ?? [])].sort((a, b) => treeOrder(a.path, b.path));
  const items = [];
  const itemByKey = new Map();
  const itemsByPath = new Map();
  const byQualified = new Map(); // "path::qualifiedName" → items (what an impacted caller's `calls` names)
  const seen = new Map();
  const summaries = new Map(); // '' | dir path | file path → { added, modified, removed, impacted }
  const bump = (path, field) => {
    for (const key of [...ancestorsOf(path), path]) {
      if (!summaries.has(key)) summaries.set(key, emptySummary());
      summaries.get(key)[field] += 1;
    }
  };
  const changedFiles = new Map();
  for (const file of files) {
    changedFiles.set(file.path, file);
    bump(file.path, 'files');
    const syms = [...(file.symbols ?? [])].sort((a, b) => (a.startLine ?? 0) - (b.startLine ?? 0));
    for (const s of syms) {
      if (s.status === 'removed') { bump(file.path, 'removed'); continue; }
      if (s.status !== 'added' && s.status !== 'modified') continue;
      let key = `${file.path}::${s.qualifiedName || s.name}::${s.kind}`;
      const n = (seen.get(key) ?? 0) + 1;
      seen.set(key, n);
      if (n > 1) key += `#${n}`;
      const item = { key, path: file.path, file, sym: s, status: s.status, label: s.name };
      items.push(item);
      itemByKey.set(key, item);
      if (!itemsByPath.has(file.path)) itemsByPath.set(file.path, []);
      itemsByPath.get(file.path).push(item);
      const q = `${file.path}::${s.qualifiedName || s.name}`;
      if (!byQualified.has(q)) byQualified.set(q, []);
      byQualified.get(q).push(item);
      bump(file.path, s.status);
    }
  }
  const impacted = payload?.impacted ?? [];
  const impactedByPath = new Map();
  for (const entry of impacted) {
    bump(entry.path, 'impacted');
    if (!impactedByPath.has(entry.path)) impactedByPath.set(entry.path, []);
    impactedByPath.get(entry.path).push(entry);
  }
  // Every file and directory that holds a change or an impacted caller: what "fold unchanged" keeps.
  const relevantFiles = new Set([...changedFiles.keys(), ...impactedByPath.keys()]);
  const relevantDirs = new Set();
  for (const path of relevantFiles) for (const a of ancestorsOf(path)) relevantDirs.add(a);

  const matchCache = new WeakMap();
  const index = {
    payload, items, itemByKey, itemsByPath, impacted, impactedByPath, changedFiles, relevantFiles, relevantDirs,
    counts: payload?.counts ?? { added: 0, modified: 0, removed: 0, files: 0, impacted: 0 },
    warnings: payload?.warnings ?? [],
    truncated: payload?.truncated ?? {},
    summaryOf: (path) => summaries.get(path) ?? null,
    itemsCalledBy: (entry) => (entry.calls ?? []).flatMap((c) => byQualified.get(c) ?? []),
    // Which of the file's symbol cards stand for which changed / impacted symbol. `symbols` is the tree's own list for
    // the file ({symbolId, name, startLine}). Identity first (symbolId, compared as text: the changes route sends it as
    // a string), then the same name at the nearest line. An item without a card (the index is behind the tree) is in
    // `missing`.
    matchFile(path, symbols) {
      const cached = matchCache.get(symbols);
      if (cached && cached.path === path) return cached;
      const byCard = new Map(); // String(card symbolId) → { item, impacted }
      const cardOfItem = new Map();
      const cardOfImpacted = new Map();
      const taken = new Set();
      const claim = (cardKey, field, thing, store) => {
        taken.add(cardKey);
        if (!byCard.has(cardKey)) byCard.set(cardKey, { item: null, impacted: null });
        byCard.get(cardKey)[field] = thing;
        store.set(thing, cardKey);
      };
      const entries = [
        ...(itemsByPath.get(path) ?? []).map((thing) => ({ thing, sym: thing.sym, field: 'item', store: cardOfItem })),
        ...(impactedByPath.get(path) ?? []).map((thing) => ({ thing, sym: thing, field: 'impacted', store: cardOfImpacted })),
      ];
      const pending = [];
      for (const e of entries) {
        const hit = e.sym.symbolId != null ? (symbols ?? []).find((s) => String(s.symbolId) === String(e.sym.symbolId)) : null;
        if (hit) claim(String(hit.symbolId), e.field, e.thing, e.store); else pending.push(e);
      }
      const missing = [];
      for (const e of pending) {
        let best = null;
        for (const s of symbols ?? []) {
          if (s.name !== e.sym.name) continue;
          if (e.field === 'item' ? byCard.get(String(s.symbolId))?.item : byCard.get(String(s.symbolId))?.impacted) continue;
          if (!best || Math.abs((s.startLine ?? 0) - (e.sym.startLine ?? 0)) < Math.abs((best.startLine ?? 0) - (e.sym.startLine ?? 0))) best = s;
        }
        if (best) claim(String(best.symbolId), e.field, e.thing, e.store); else if (e.field === 'item') missing.push(e.thing);
      }
      const result = { path, byCard, cardOfItem, cardOfImpacted, missing };
      if (symbols) matchCache.set(symbols, result);
      return result;
    },
  };
  return index;
}

// The base refs worth offering besides the typed one: a few HEAD~N, then the commits the work overlay already names
// (each file's newest referenced commit), newest first, as `<sha7>~1` — "this commit and everything after it". The
// option's label is the task or plan it belongs to.
export function recentRefs(overlay, { limit = 8 } = {}) {
  const out = BASE_PRESETS.map((value) => ({ value, label: value === 'HEAD~1' ? 'the last commit' : `the last ${value.slice(5)} commits` }));
  const seen = new Set();
  const refs = Object.values(overlay?.files ?? {}).map((f) => f.lastRef).filter((r) => r?.sha);
  refs.sort((a, b) => (a.date < b.date ? 1 : a.date > b.date ? -1 : 0));
  for (const r of refs) {
    const sha = r.sha.slice(0, 7);
    if (seen.has(sha) || out.length >= BASE_PRESETS.length + limit) continue;
    seen.add(sha);
    out.push({ value: `${sha}~1`, label: `${r.title || `${r.kind} ${r.id}`} (${sha}${r.date ? `, ${r.date}` : ''})` });
  }
  return out;
}

// ---- reviewed ticks (the browser's, per repo and base ref) ---------------------------------------------------------

export const reviewedKey = (repoId, base) => `kaarne.wiki.reviewed.${repoId}.${base}`;

export function reviewedStore(repoId, base) {
  const p = pref(reviewedKey(repoId, base));
  let set;
  try {
    const raw = JSON.parse(p.get() ?? '[]');
    set = new Set(Array.isArray(raw) ? raw.filter((x) => typeof x === 'string') : []);
  } catch { set = new Set(); }
  const save = () => p.set(set.size ? JSON.stringify([...set]) : null);
  return {
    has: (key) => set.has(key),
    set(key, on) {
      if (on) set.add(key); else set.delete(key);
      save();
    },
    toggle(key) {
      this.set(key, !set.has(key));
      return set.has(key);
    },
    // How many of `keys` are ticked (keys no longer changed do not count).
    countIn: (keys) => keys.reduce((n, k) => n + (set.has(k) ? 1 : 0), 0),
  };
}

// ---- chips (pure) ------------------------------------------------------------------------------------------------

const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;
const summaryLabel = (s) => [s.added ? `+${s.added}` : null, s.modified ? `~${s.modified}` : null, s.removed ? `−${s.removed}` : null].filter(Boolean).join(' ');
const summaryTitle = (s) => [s.added ? plural(s.added, 'symbol') + ' added' : null, s.modified ? plural(s.modified, 'symbol') + ' modified' : null, s.removed ? plural(s.removed, 'symbol') + ' removed' : null].filter(Boolean).join(', ');

export const refChipLabel = (ref) => `${ref.kind} ${ref.token || (ref.id ?? '').slice(0, 8)}`;
export const refChipTitle = (ref) => `${ref.title || ref.token}${ref.date ? ` · ${ref.date}` : ''}${ref.id ? '' : ' (not visible to you)'}`;

// The newest commit citing the file, newest first by date: the one a changed card's link goes to.
export function newestCommit(file) {
  const refs = [...(file?.refs ?? [])].filter((r) => r.sha);
  refs.sort((a, b) => (a.date < b.date ? 1 : a.date > b.date ? -1 : 0));
  return refs[0]?.sha ?? null;
}

// What the matched card is: { item, impacted } for a symbol card, null otherwise. `review` = { index, symbolsOf(path) }.
export function symbolInfo(node, review) {
  if (node.kind !== 'symbol' || !review) return null;
  const m = review.index.matchFile(node.path, review.symbolsOf(node.path) ?? null);
  return m.byCard.get(String(node.sym?.symbolId)) ?? null;
}

// The 'changed' overlay's chips for a card — see OVERLAY_PROVIDERS in wikiTree.js. Task chips come from the file's
// commit references (the route sends them per file, not per symbol).
export function changedChips(node, review) {
  if (!review) return [];
  const { index } = review;
  const out = [];
  const taskChips = (file, limit, asChip = true) => {
    const refs = (file?.refs ?? []);
    const shown = [...refs.filter((r) => r.kind === 'task'), ...refs.filter((r) => r.kind !== 'task')].slice(0, limit);
    const rest = refs.length - shown.length;
    const restTitle = refs.filter((r) => !shown.includes(r)).map(refChipTitle).join('\n');
    shown.forEach((r, i) => out.push({
      key: 'changed-ref', label: refChipLabel(r), tone: 'neutral',
      title: refChipTitle(r) + (!asChip && rest > 0 && i === shown.length - 1 ? `\nand ${rest} more:\n${restTitle}` : ''),
    }));
    // A file card has room for a "+N more" chip; a symbol card keeps it in the tooltip.
    if (asChip && rest > 0) out.push({ key: 'changed-ref', label: `+${rest} more`, tone: 'neutral', title: restTitle });
  };
  if (node.kind === 'symbol') {
    const info = symbolInfo(node, review);
    if (info?.item) {
      const it = info.item;
      out.push(it.status === 'added'
        ? { key: 'changed', label: '+ added', tone: 'good', title: `${it.label} was added since ${review.base}` }
        : { key: 'changed', label: '~ modified', tone: 'warning', title: `${it.label} was modified since ${review.base}` });
      taskChips(it.file, 1, false);
    }
    if (info?.impacted) {
      const e = info.impacted;
      const callees = index.itemsCalledBy(e).map((i) => i.label);
      out.push({ key: 'impacted', label: e.test ? 'impacted · test' : 'impacted', tone: 'warning', title: `${e.qualifiedName || e.name} calls ${callees.length ? callees.join(', ') : 'a changed symbol'}${e.test ? ' (a test)' : ''}` });
    }
    return out;
  }
  if (node.kind === 'more') return out;
  const path = node.kind === 'repo' ? '' : node.path;
  const s = index.summaryOf(path);
  if (!s) return out;
  const changed = s.added + s.modified + s.removed;
  const file = node.kind === 'file' ? index.changedFiles.get(node.path) : null;
  if (changed > 0) out.push({ key: 'changed', label: summaryLabel(s), tone: 'info', title: summaryTitle(s) });
  else if (node.kind !== 'file' && s.files > 0) out.push({ key: 'changed', label: `${plural(s.files, 'file')} changed`, tone: 'info', title: 'changed files here; their symbols could not be read' });
  else if (file) out.push({ key: 'changed', label: file.status, tone: file.status === 'removed' ? 'critical' : file.status === 'added' ? 'good' : 'warning', title: file.symbolsNote ? `${file.status}; symbols not read: ${file.symbolsNote}` : `${file.status} since ${review.base}` });
  if (s.impacted > 0) out.push({ key: 'impacted', label: node.kind === 'file' ? plural(s.impacted, 'impacted caller') : `${s.impacted} impacted`, tone: 'warning', title: `${plural(s.impacted, 'caller')} here call a changed symbol` });
  if (file) taskChips(file, 2);
  return out;
}

// ---- the bar (DOM) -------------------------------------------------------------------------------------------------

let barSeq = 0;

// createChangeBar({ base, onBase, onPrev, onNext, onFold }) → { element, update(view), setRecent(options), input }.
// view = { status: 'idle'|'loading'|'ready'|'error', error, counts, filesTotal, reviewed, total, folded, position, hidden, note, canStep }.
export function createChangeBar({ base = DEFAULT_BASE, onBase = () => {}, onPrev = () => {}, onNext = () => {}, onFold = () => {} } = {}) {
  const listId = `wt-refs-${++barSeq}`;
  const input = el('input', {
    class: 'input wt-ref-input', type: 'text', value: base, list: listId, spellcheck: 'false', autocomplete: 'off',
    'aria-label': 'Base ref for the change review', placeholder: DEFAULT_BASE, size: 18,
  });
  const datalist = el('datalist', { id: listId });
  const commit = () => { const v = input.value.trim(); if (v) onBase(v); };
  input.addEventListener('change', commit);
  input.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); commit(); } });

  const summary = el('span', { class: 'wt-changes-summary', 'aria-live': 'polite' });
  const reviewedEl = el('span', { class: 'wt-changes-reviewed' });
  const position = el('span', { class: 'muted small wt-changes-pos', 'aria-live': 'polite' });
  const prev = el('button', { class: 'btn btn-small wt-prev', type: 'button', title: 'Previous changed symbol', onclick: () => onPrev() }, '◀ previous');
  const next = el('button', { class: 'btn btn-small wt-next', type: 'button', title: 'Next changed symbol: opens the tree down to it and brings it into view', onclick: () => onNext() }, 'next change ▶');
  const fold = el('button', {
    class: 'btn btn-small wt-fold', type: 'button', 'aria-pressed': 'false',
    title: 'Keep only the changed symbols, the callers they impact, and the cards on the way to them', onclick: () => onFold(),
  }, 'fold unchanged');
  const note = el('div', { class: 'muted small wt-changes-note' });
  note.hidden = true;
  const element = el('div', { class: 'wt-changes', role: 'group', 'aria-label': 'Changes since a ref' },
    el('div', { class: 'wt-changes-row' },
      el('label', { class: 'wt-changes-since' }, el('strong', {}, 'Changes since'), ' ', input),
      datalist, summary, reviewedEl, prev, next, fold, position),
    note);
  element.hidden = true;

  return {
    element, input,
    setRecent(options) {
      replace(datalist, options.map((o) => {
        const opt = el('option', {}, o.label);
        opt.setAttribute('value', o.value);
        return opt;
      }));
    },
    show(on) { element.hidden = !on; },
    update(v) {
      if (document.activeElement !== input && v.base != null) input.value = v.base;
      const c = v.counts;
      if (v.status === 'loading') summary.textContent = `reading the changes since ${v.base}…`;
      else if (v.status === 'error') summary.textContent = `could not read the changes since ${v.base}: ${v.error?.message ?? v.error ?? 'error'}`;
      else if (v.status === 'ready' && c) {
        const parts = [`+${c.added} added`, `~${c.modified} modified`];
        if (c.removed) parts.push(`−${c.removed} removed`);
        summary.textContent = `${parts.join('  ')}  in ${plural(c.files, 'file')}${c.impacted ? ` · ${c.impacted} impacted` : ''}`;
      } else summary.textContent = '';
      const ready = v.status === 'ready';
      reviewedEl.textContent = ready ? `${v.reviewed}/${v.total} reviewed` : '';
      reviewedEl.classList.toggle('wt-changes-done', ready && v.total > 0 && v.reviewed >= v.total);
      prev.disabled = !v.canStep;
      next.disabled = !v.canStep;
      fold.disabled = !ready;
      fold.setAttribute('aria-pressed', v.folded ? 'true' : 'false');
      position.textContent = v.position ?? '';
      const text = [v.note, v.folded && v.hidden ? `${plural(v.hidden, 'unchanged card')} folded away` : null].filter(Boolean).join(' · ');
      note.textContent = text;
      note.hidden = !text;
    },
  };
}
