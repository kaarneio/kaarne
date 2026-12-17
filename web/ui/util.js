// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/util.js — small stateless helpers extracted from repeated,
// near-identical per-view copies: hashQuery()/withQuery()
// duplicated in browse.js, wiki.js and journalDetail.js under the same
// shape; buildTree() duplicated in browse.js and wiki.js. debounce() is new
// here — the input-throttling `let timer; addEventListener('input', () => {
// clearTimeout(timer); timer = setTimeout(...) })` triplet search.js/
// browse.js/workLedger.js each hand-roll inline.
//
// Kit-only: zero view imports, zero dom.js dependency even —
// this file is pure data/string manipulation, nothing here builds a DOM node.

import { routeHash } from './tabRoute.js';

export function debounce(fn, ms = 250) {
  let timer;
  function debounced(...args) {
    clearTimeout(timer);
    timer = setTimeout(() => fn(...args), ms);
  }
  debounced.cancel = () => clearTimeout(timer);
  return debounced;
}

// The URL is the single source of truth for "where am I" —
// hashQuery() reads the query string riding after the route's own
// hash path; withQuery() patches it, dropping a key entirely when its
// update is null/undefined rather than writing the literal string "null".
// "the address" is the pinned tab's own while one is being drawn (ui/tabRoute.js).
export function hashQuery() {
  const hash = routeHash();
  const i = hash.indexOf('?');
  return new URLSearchParams(i === -1 ? '' : hash.slice(i + 1));
}

export function withQuery(base, updates) {
  const q = new URLSearchParams(base);
  for (const [k, v] of Object.entries(updates)) {
    if (v == null) q.delete(k); else q.set(k, v);
  }
  const s = q.toString();
  return s ? `?${s}` : '';
}

// A flat path list folded into on-disk directory structure — browse.js's
// Tree mode and wiki.js's own map both built this identically. Returns
// { dirs: Map<name, node>, files: [{name, path}] }, recursively.
export function buildTree(paths) {
  const root = { dirs: new Map(), files: [] };
  for (const path of paths) {
    const parts = path.split('/');
    let node = root;
    for (let i = 0; i < parts.length - 1; i++) {
      if (!node.dirs.has(parts[i])) node.dirs.set(parts[i], { dirs: new Map(), files: [] });
      node = node.dirs.get(parts[i]);
    }
    node.files.push({ name: parts[parts.length - 1], path });
  }
  return root;
}
