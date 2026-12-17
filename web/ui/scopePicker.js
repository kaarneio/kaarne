// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/scopePicker.js — the scope tree and the picker around it.
//
// ONE tree, drawn in two places: inline in the side menu's Workspaces card (variant A) and
// inside the picker (variant B) — a popover under its anchor above 800 px, a bottom sheet at
// 800 px and below (style.css's SIDE-MENU block does the switch; this file only builds nodes).
// The picker opens from the header's scope chip, the Workspaces card's compact button, the
// collapsed menu's tile and Ctrl+K; whoever opens it hands over its anchor, and the picker keeps
// that anchor's aria-expanded true while it is open.
//
// Kit-only: imports dom.js and nothing from a view. The model it draws is made by the caller
// (views/sideMenu.js scopeTree()): [{ key: 'all', label, needsYou, state },
//   { key: 'kaarne', slug, label, needsYou, state, expanded, loaded, repos: [{ key: 'kaarne/mcp',
//   repoKey, vault, id }] }]. The tree reports a pick with a descriptor { key, kind: 'all' |
//   'workspace' | 'repo', slug?, ws?, repo?, id? } and never writes the scope itself.
//
// Keyboard (role=tree, roving tabindex): Up/Down move, Right expands (or steps into the first
// child), Left collapses (or steps to the parent), Enter/Space pick, Shift+Enter opens the
// workspace's page, Home/End, and type-ahead on the row labels. A click on a row's name picks, a
// click on its twisty only expands, the gear opens the workspace page.

import { el, replace } from '../dom.js';
import { stateWord } from './sessionStateWords.js'; // The one state -> word table

export const SCOPE_TREE_LABEL = 'Scope';
export const PICKER_LABEL = 'Pick a scope';
const TYPEAHEAD_MS = 700;

// --- pure: the filter box -------------------------------------------------------

// The model reduced to what matches `needle` (case-insensitive substring): an entry that matches by
// its own name or slug stays whole; a workspace whose repos match stays, open, with only the
// matching repos. An empty needle returns the model itself.
export function filterScopeTree(model, needle) {
  const n = String(needle ?? '').trim().toLowerCase();
  if (!n) return model;
  const has = (t) => String(t ?? '').toLowerCase().includes(n);
  const out = [];
  for (const e of model) {
    if (has(e.label) || has(e.key) || (e.key === 'all' && has('every workspace'))) { out.push(e); continue; }
    const repos = (e.repos ?? []).filter((r) => has(r.repoKey));
    if (repos.length) out.push({ ...e, expanded: true, repos });
  }
  return out;
}

// --- the tree -----------------------------------------------------------------

const STATE_WORD = { 'needs-you': stateWord('needs-you'), working: stateWord('working'), idle: stateWord('idle') }; // a workspace's state, worded as a session's

function workspaceDesc(e) { return { key: e.key, kind: 'workspace', slug: e.key, ws: e.key }; }
function repoDesc(e, r) { return { key: r.key, kind: 'repo', slug: e.key, ws: e.key, repo: r.repoKey, id: r.id ?? null }; }

function spoken(e) {
  return e.needsYou > 0 ? `${e.label}: ${e.needsYou} need you` : `${e.label}, ${STATE_WORD[e.state] ?? 'idle'}`;
}

// createScopeTree({ onSelect(desc, via), onToggle(slug, open), onConfigure(slug), label })
//   -> { element, render(model, currentKey), focusNode(key), focusRoving(), pickFirst() }
// `via` is 'key' for Enter/Space, else 'pointer'. render() may be called as often as the data
// changes: focus that sat inside the tree stays on the same row.
export function createScopeTree({ onSelect, onToggle, onConfigure, label = SCOPE_TREE_LABEL } = {}) {
  const list = el('ul', { class: 'ws-scope-tree', role: 'tree', 'aria-label': label });
  const descs = new Map(); // key -> descriptor
  let focusKey = null;
  let buffer = '';
  let bufferTimer = null;

  const nodes = () => [...list.querySelectorAll('[role="treeitem"]')]; // a NodeList has no find/indexOf/slice
  const keyOf = (li) => li.getAttribute('data-scope');
  const levelOf = (li) => Number(li.getAttribute('aria-level'));
  function nodeOf(target) {
    for (let n = target; n && n !== list; n = n.parentNode) if (n.getAttribute?.('role') === 'treeitem') return n;
    return null;
  }

  function focusNode(key) {
    const li = nodes().find((n) => keyOf(n) === key);
    if (!li) return false;
    for (const n of nodes()) n.setAttribute('tabindex', n === li ? '0' : '-1');
    focusKey = key;
    li.focus();
    return true;
  }
  function focusRoving() {
    const li = nodes().find((n) => n.getAttribute('tabindex') === '0') ?? nodes()[0];
    if (li) focusNode(keyOf(li));
  }
  function pickFirst() {
    const li = nodes()[0];
    if (li) pick(descs.get(keyOf(li)), 'key');
  }

  function pick(desc, via) {
    if (!desc) return;
    focusKey = desc.key;
    onSelect?.(desc, via);
  }

  function row(e, desc, { level, isLeaf, current, ancestor }) {
    const twisty = isLeaf
      ? el('span', { class: 'ws-scope-twisty is-leaf', 'aria-hidden': 'true' })
      : el('span', {
        class: 'ws-scope-twisty', 'aria-hidden': 'true',
        onclick: (ev) => { ev.stopPropagation(); onToggle?.(desc.slug, !e.expanded); },
      }, e.expanded ? '▾' : '▸');
    let glyph;
    if (desc.kind === 'all') glyph = el('span', { class: 'ws-scope-star', 'aria-hidden': 'true' }, '∗');
    else if (desc.kind === 'workspace') glyph = el('span', { class: 'ws-scope-dot', 'data-state': e.state, title: STATE_WORD[e.state], 'aria-hidden': 'true' });
    else glyph = el('span', { class: 'ws-scope-dot', 'data-state': 'idle', 'aria-hidden': 'true' });
    const name = desc.kind === 'repo' ? e.repoKey : e.label;
    return el('div', {
      class: 'ws-scope-row' + (current ? ' is-current' : '') + (ancestor ? ' is-ancestor' : ''),
      'data-level': String(level),
      onclick: () => pick(desc, 'pointer'),
    },
    twisty, glyph,
    el('span', { class: 'ws-scope-name' }, name, e.vault ? el('span', { class: 'ws-scope-vault', title: 'A vault repo', 'aria-hidden': 'true' }, ' ⌂') : null),
    e.needsYou > 0 ? el('span', { class: 'ws-scope-count', title: `${e.needsYou} need you` }, String(e.needsYou)) : null,
    current ? el('span', { class: 'ws-scope-check', 'aria-hidden': 'true' }, '✓') : null,
    desc.kind === 'workspace'
      ? el('a', {
        class: 'ws-scope-gear', href: `#/workspaces/${desc.slug}`, tabindex: '-1',
        title: `Configure ${e.label}`, 'data-tooltip': `Configure ${e.label}`, 'aria-label': `Configure ${e.label}`,
        onclick: (ev) => { ev.preventDefault(); ev.stopPropagation(); onConfigure?.(desc.slug); },
      }, '⚙')
      : null);
  }

  function node(e, desc, o) {
    descs.set(desc.key, desc);
    const attrs = {
      class: 'ws-scope-node', role: 'treeitem', 'data-scope': desc.key, 'data-label': (desc.kind === 'repo' ? e.repoKey : e.label).toLowerCase(),
      'aria-level': String(o.level), 'aria-selected': o.current ? 'true' : 'false',
      'aria-label': desc.kind === 'repo' ? e.repoKey : spoken(e),
      tabindex: desc.key === o.roving ? '0' : '-1',
    };
    if (!o.isLeaf) attrs['aria-expanded'] = String(Boolean(e.expanded));
    return el('li', attrs, row(e, desc, o), o.group ?? null);
  }

  function render(model, currentKey) {
    const keys = [];
    for (const e of model) { keys.push(e.key); for (const r of e.repos ?? []) keys.push(r.key); }
    const ae = globalThis.document?.activeElement;
    const focusedLi = ae && list.contains(ae) ? nodeOf(ae) : null;
    const focused = focusedLi ? keyOf(focusedLi) : null;
    const roving = [focusKey, currentKey, keys[0]].find((k) => k != null && keys.includes(k)) ?? null;
    descs.clear();
    const items = model.map((e) => {
      if (e.key === 'all') {
        return node(e, { key: 'all', kind: 'all' }, { level: 1, isLeaf: true, current: currentKey === 'all', roving });
      }
      const repos = e.expanded ? e.repos ?? [] : [];
      const ancestor = repos.some((r) => r.key === currentKey);
      const group = e.expanded
        ? el('ul', { role: 'group', class: 'ws-scope-group' },
          repos.map((r) => node(r, repoDesc(e, r), { level: 2, isLeaf: true, current: r.key === currentKey, roving })),
          repos.length === 0
            ? el('li', { role: 'none', class: 'ws-scope-note' }, e.loaded ? 'No repos registered' : 'Loading…')
            : null)
        : null;
      return node(e, workspaceDesc(e), { level: 1, isLeaf: false, current: e.key === currentKey, ancestor, roving, group });
    });
    replace(list, items);
    if (focused != null && !focusNode(focused)) focusNode(roving);
  }

  function move(items, to) {
    const li = items[Math.max(0, Math.min(items.length - 1, to))];
    if (li) focusNode(keyOf(li));
  }

  function typeAhead(items, i, ch) {
    clearTimeout(bufferTimer);
    buffer += ch.toLowerCase();
    bufferTimer = setTimeout(() => { buffer = ''; }, TYPEAHEAD_MS);
    const order = [...items.slice(buffer.length === 1 ? i + 1 : i), ...items.slice(0, buffer.length === 1 ? i + 1 : i)];
    const hit = order.find((li) => (li.getAttribute('data-label') ?? '').startsWith(buffer));
    if (hit) focusNode(keyOf(hit));
  }

  list.addEventListener('keydown', (ev) => {
    if (ev.ctrlKey || ev.metaKey || ev.altKey) return;
    const li = nodeOf(ev.target);
    if (!li) return;
    const items = nodes();
    const i = items.indexOf(li);
    const desc = descs.get(keyOf(li));
    const expandable = li.hasAttribute('aria-expanded');
    const open = li.getAttribute('aria-expanded') === 'true';
    switch (ev.key) {
      case 'ArrowDown': ev.preventDefault(); move(items, i + 1); return;
      case 'ArrowUp': ev.preventDefault(); move(items, i - 1); return;
      case 'Home': ev.preventDefault(); move(items, 0); return;
      case 'End': ev.preventDefault(); move(items, items.length - 1); return;
      case 'ArrowRight':
        ev.preventDefault();
        if (expandable && !open) onToggle?.(desc.slug, true);
        else if (expandable && open && items[i + 1] && levelOf(items[i + 1]) > levelOf(li)) move(items, i + 1);
        return;
      case 'ArrowLeft':
        ev.preventDefault();
        if (expandable && open) onToggle?.(desc.slug, false);
        else if (levelOf(li) > 1) { const parent = items.slice(0, i).reverse().find((n) => levelOf(n) < levelOf(li)); if (parent) focusNode(keyOf(parent)); }
        return;
      case 'Enter':
        ev.preventDefault();
        if (ev.shiftKey && desc.kind === 'workspace') onConfigure?.(desc.slug);
        else pick(desc, 'key');
        return;
      case ' ':
        ev.preventDefault();
        pick(desc, 'key');
        return;
      default:
        if (ev.key && ev.key.length === 1) { ev.preventDefault(); typeAhead(items, i, ev.key); }
    }
  });
  list.addEventListener('focusin', (ev) => {
    const li = nodeOf(ev.target);
    if (li) { focusKey = keyOf(li); for (const n of nodes()) n.setAttribute('tabindex', n === li ? '0' : '-1'); }
  });

  return { element: list, render, focusNode, focusRoving, pickFirst };
}

// --- the picker -----------------------------------------------------------------

let active = null; // { anchor, close }

export function closeWorkspaceScopePicker() { active?.close(); }
export function scopePickerOpen() { return active != null; }

// openWorkspaceScopePicker({ anchor, source, onSelect(desc, via), onConfigure(slug) })
//   -> { element, close } — or null when the click on the same anchor closed the open picker.
// source = { model(filtering) -> model, currentKey() -> 'all' | 'ws' | 'ws/repo' | null,
//   subscribe(fn) -> unsubscribe (fn: the data changed, draw again), setExpanded(slug, open),
//   destroy?() }. `filtering` is true while the filter box holds text: the source then returns
// every workspace opened, so a repo anywhere can be found.
export function openWorkspaceScopePicker({ anchor = null, source, onSelect, onConfigure } = {}) {
  if (active && anchor && active.anchor === anchor) { active.close(); return null; }
  active?.close();

  const doc = globalThis.document;
  const tree = createScopeTree({
    onSelect: (desc, via) => { close(false); onSelect?.(desc, via); },
    onToggle: (slug, open) => source.setExpanded(slug, open),
    onConfigure: (slug) => { close(false); onConfigure?.(slug); },
  });
  const filter = el('input', {
    type: 'search', class: 'ws-scope-filter', placeholder: 'Find workspace or repo…', 'aria-label': 'Find workspace or repo', autocomplete: 'off',
  });
  const closeBtn = el('button', { class: 'ws-scope-sheet-close', type: 'button', 'aria-label': 'Close the scope picker', onclick: () => close(true) }, '✕');
  const panel = el('div', { class: 'ws-scope-picker', role: 'dialog', 'aria-label': PICKER_LABEL },
    el('div', { class: 'ws-scope-grab', 'aria-hidden': 'true' }),
    el('div', { class: 'ws-scope-sheet-head' }, el('b', {}, 'Scope'), el('span', { class: 'ws-scope-sheet-hint' }, 'tap a row'), closeBtn),
    filter,
    tree.element,
    el('div', { class: 'ws-scope-foot' },
      el('span', { class: 'ws-scope-keys' }, el('kbd', { class: 'ui-kbd' }, 'Esc'), ' closes · ', el('kbd', { class: 'ui-kbd' }, 'Ctrl'), '+', el('kbd', { class: 'ui-kbd' }, 'K'), ' opens')));
  const scrim = el('div', { class: 'ws-scope-scrim', 'aria-hidden': 'true' });

  function draw() {
    const needle = filter.value ?? '';
    tree.render(filterScopeTree(source.model(needle.trim() !== ''), needle), source.currentKey());
  }
  const unsubscribe = source.subscribe(draw);

  function onDocClick(ev) {
    if (panel.contains(ev.target) || anchor?.contains?.(ev.target)) return;
    close(false);
  }
  function onKeydown(ev) {
    if (ev.key !== 'Escape') return;
    ev.preventDefault?.();
    close(true);
  }
  function close(refocus) {
    if (active?.panel !== panel) return;
    active = null;
    unsubscribe?.();
    panel.remove();
    scrim.remove();
    doc.removeEventListener('click', onDocClick, true);
    doc.removeEventListener('keydown', onKeydown);
    anchor?.setAttribute?.('aria-expanded', 'false');
    source.destroy?.();
    if (refocus && anchor?.isConnected !== false) anchor?.focus?.();
  }

  filter.addEventListener('input', draw);
  filter.addEventListener('keydown', (ev) => {
    if (ev.key === 'ArrowDown') { ev.preventDefault(); tree.focusRoving(); }
    else if (ev.key === 'Enter') { ev.preventDefault(); tree.pickFirst(); }
  });

  // Placed by custom properties, not inline geometry: the bottom sheet of 800 px and below
  // (style.css) ignores them.
  const r = anchor?.getBoundingClientRect?.();
  const width = Number.isFinite(globalThis.innerWidth) ? globalThis.innerWidth : 1280;
  const top = Number.isFinite(r?.bottom) ? r.bottom + 6 : 72;
  const left = Number.isFinite(r?.left) ? Math.max(8, Math.min(r.left, width - 336)) : 16;
  panel.style.setProperty?.('--ws-scope-top', `${top}px`);
  panel.style.setProperty?.('--ws-scope-left', `${left}px`);

  active = { anchor, panel, close };
  anchor?.setAttribute?.('aria-expanded', 'true');
  doc.body.append(scrim, panel);
  doc.addEventListener('click', onDocClick, true);
  doc.addEventListener('keydown', onKeydown);
  draw();
  filter.focus();
  return { element: panel, close: () => close(true) };
}

// Ctrl+K (⌘K) from anywhere: opens the picker through `open()`, or closes the open one. The
// chord is the one key of the page that is taken even while typing in a field.
export function bindWorkspaceScopeShortcut(open, doc = globalThis.document) {
  const onKey = (ev) => {
    if (!(ev.ctrlKey || ev.metaKey) || ev.altKey || ev.shiftKey || String(ev.key).toLowerCase() !== 'k') return;
    ev.preventDefault();
    if (active) active.close(true); else open();
  };
  doc.addEventListener('keydown', onKey);
  return () => doc.removeEventListener('keydown', onKey);
}
