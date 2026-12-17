// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/tagChip.js — the ONE tag chip and its colour rule.
//
// A tag is a word. The page draws the word, always: the colour never carries the meaning alone.
// The colour follows from the word by the rule the mock-up SITE-work-plans.html states:
//   1. normalise: trimmed, lower-cased, runs of white space made one space (the store does the same);
//   2. FNV-1a, 32 bit, over the UTF-8 bytes of the normalised word;
//   3. hue step = hash mod 24 (a hue of step x 15 degrees on the OKLCH wheel);
//   4. the 24 colours are the .tag-chip.hNN rules of style.css (block TAG-CHIP), light and dark.
// A tag that carries a stored colour (a git label's, later: work_tag.colour) wins over the rule.
//
// Kit-only: imports dom.js, nothing from a view.
//
//   tagChip(tag, { onClick })      -> one chip; tag = 'word' or { name, colour? }; a <button> when onClick is given, else a <span>
//   tagChips(tags, { max, onClick }) -> the row: at most `max` chips, then "+n" with the names of the rest in its tooltip; null for no tags

import { el } from '../dom.js';

export const TAG_HUES = 24;
const HEX_COLOUR = /^#(?:[0-9a-f]{3}|[0-9a-f]{6})$/i;

export function normalise(name) {
  return String(name ?? '').trim().toLowerCase().replace(/\s+/g, ' ');
}

// FNV-1a, 32 bit, over the UTF-8 bytes.
export function fnv1a(word) {
  let h = 0x811c9dc5;
  for (const b of new TextEncoder().encode(word)) { h ^= b; h = Math.imul(h, 0x01000193) >>> 0; }
  return h >>> 0;
}

// The hue step 0..23 of a tag name (the name is normalised first, so "Flake " and "flake" agree).
export function hue(name) {
  return fnv1a(normalise(name)) % TAG_HUES;
}

export const hueClass = (name) => `h${String(hue(name)).padStart(2, '0')}`;

const nameOf = (tag) => normalise(tag != null && typeof tag === 'object' ? tag.name : tag);
const colourOf = (tag) => (tag != null && typeof tag === 'object' && typeof tag.colour === 'string' && HEX_COLOUR.test(tag.colour.trim()) ? tag.colour.trim() : null);

export function tagChip(tag, { onClick = null } = {}) {
  const name = nameOf(tag);
  if (!name) return null;
  const colour = colourOf(tag);
  // A stored colour is the chip's border and (as a wash) its ground, in both themes; the word keeps the page's own text colour,
  // so a colour nobody checked cannot make the word unreadable. Set through the CSSOM (the dashboard CSP forbids a style attribute).
  const style = colour ? {
    '--d': colour, '--dk': colour,
    '--g': `color-mix(in srgb, ${colour} 16%, transparent)`, '--gk': `color-mix(in srgb, ${colour} 24%, transparent)`,
    '--t': 'var(--text-primary)', '--tk': 'var(--text-primary)',
  } : null;
  const attrs = { class: `tag-chip ${colour ? 'tag-chip-stored' : hueClass(name)}`, style, 'data-tag': name };
  if (typeof onClick === 'function') {
    return el('button', { ...attrs, type: 'button', onClick: (ev) => onClick(name, ev) }, name);
  }
  return el('span', attrs, name);
}

export function tagChips(tags, { max = 3, onClick = null } = {}) {
  const seen = new Set();
  const list = [];
  for (const t of Array.isArray(tags) ? tags : []) {
    const n = nameOf(t);
    if (!n || seen.has(n)) continue;
    seen.add(n);
    list.push(t);
  }
  if (!list.length) return null;
  const limit = Math.max(0, Math.floor(Number(max)) || 0);
  const shown = list.slice(0, limit);
  const rest = list.slice(limit);
  const kids = shown.map((t) => tagChip(t, { onClick }));
  if (rest.length) {
    kids.push(el('span', { class: 'tag-more', title: rest.map(nameOf).join(', ') }, `+${rest.length}`));
  }
  return el('span', { class: 'tag-chips' }, kids);
}
