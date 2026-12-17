// SPDX-License-Identifier: AGPL-3.0-or-later
// A small, hand-rolled line diff for the Edit/Write tool-call blocks of the
// transcript. No vendored dependency: it is small enough to own directly,
// and it matches the project's own "keep the frontend small and
// dependency-free" lean (the same security reasoning that keeps this a
// no-bundler vanilla SPA).
//
// The algorithm is an LCS backtrace (classic O(n*m) dynamic programming),
// not Myers' own O(ND) greedy-edit-graph walk — a deliberate simplicity
// tradeoff: both compute the SAME shortest edit script, and Edit tool
// calls' old_string/new_string are tool-call-sized (a handful to a few
// hundred lines), never whole-file diffs (that's GitWorks' job,
// firmly parked) — O(n*m) is invisible at this scale and the DP table is
// far easier to read/audit than a hand-rolled Myers walk would be.
//
// Deliberately NOT hunk-windowed (no "@@ -x,y +a,b @@" headers, no
// collapsing long unchanged runs behind a "show more"): that's a whole-
// file-diff concern git tooling needs and this doesn't — old_string/
// new_string are already the exact snippet Claude chose to show, so every
// line of the computed diff is worth rendering, not just a window around
// each change.
//
// Transcript-agnostic on purpose: this module knows nothing about
// tool_use/toolCallBlock.js — computeDiff/renderDiff take plain old/new
// text and hand back data/DOM, so a GitWorks diff view can import this SAME
// module later instead of writing its own.

import { el } from '../dom.js';
import { highlightText } from './highlight.js';

function splitLines(text) {
  return text === '' ? [] : text.split('\n');
}

// table[i][j] = length of the LCS of oldLines[i:] and newLines[j:].
// Filled bottom-up (i, j descending) so the backtrace in computeDiff can
// walk forward from [0,0] deciding "keep / delete / insert" at each step
// by comparing table[i+1][j] vs table[i][j+1], the standard LCS-diff
// technique.
function lcsTable(oldLines, newLines) {
  const n = oldLines.length;
  const m = newLines.length;
  const table = Array.from({ length: n + 1 }, () => new Uint32Array(m + 1));
  for (let i = n - 1; i >= 0; i--) {
    for (let j = m - 1; j >= 0; j--) {
      table[i][j] = oldLines[i] === newLines[j]
        ? table[i + 1][j + 1] + 1
        : Math.max(table[i + 1][j], table[i][j + 1]);
    }
  }
  return table;
}

// Line-level diff (exact string equality per line — word-level refinement
// WITHIN a changed line is a nice-to-have, not built).
// Returns a flat, ordered list of {type: 'context'|'remove'|'add', text}
// — 'context' lines are identical in both and emitted ONCE, matching the
// unified-diff shape.
export function computeDiff(oldText, newText) {
  const oldLines = splitLines(oldText);
  const newLines = splitLines(newText);
  const table = lcsTable(oldLines, newLines);

  const result = [];
  let i = 0;
  let j = 0;
  while (i < oldLines.length && j < newLines.length) {
    if (oldLines[i] === newLines[j]) {
      result.push({ type: 'context', text: oldLines[i] });
      i += 1;
      j += 1;
    } else if (table[i + 1][j] >= table[i][j + 1]) {
      result.push({ type: 'remove', text: oldLines[i] });
      i += 1;
    } else {
      result.push({ type: 'add', text: newLines[j] });
      j += 1;
    }
  }
  while (i < oldLines.length) {
    result.push({ type: 'remove', text: oldLines[i] });
    i += 1;
  }
  while (j < newLines.length) {
    result.push({ type: 'add', text: newLines[j] });
    j += 1;
  }
  return result;
}

const MARKER_BY_TYPE = { add: '+', remove: '-', context: ' ' };
const CLASS_BY_TYPE = { add: 'diff-add', remove: 'diff-remove', context: 'diff-context' };

function renderLine({ type, text }, language) {
  // highlightText returns null for an unregistered/omitted language or a
  // highlighting failure — the fallback is the plain line text, appended
  // as-is (dom.js's el() wraps a non-Node child in a text node, never
  // innerHTML, so an unhighlighted line is exactly as safe as a
  // highlighted one, just uncolored).
  const highlighted = language ? highlightText(text, language) : null;
  return el('div', { class: `diff-line ${CLASS_BY_TYPE[type]}` },
    el('span', { class: 'diff-marker' }, MARKER_BY_TYPE[type]),
    el('span', { class: 'diff-text' }, highlighted || text));
}

// `language` (optional) is a highlight.js tag from render/highlight.js's
// own registered set (python/cpp/javascript/sql) — the caller's job to
// resolve (e.g. from a file_path extension), not this module's; an
// unregistered/omitted value degrades to plain text per line, same
// "never guess, never blank" discipline highlight.js itself follows.
// No CSS ships with this module (its scope is compute+render, not
// styling) — the class names above (diff-block/diff-line/diff-add/
// diff-remove/diff-context/diff-marker/diff-text) are the contract the
// styling (and the toolCallBlock.js integration) works against.
export function renderDiff(oldText, newText, { language } = {}) {
  const lines = computeDiff(oldText, newText);
  return el('pre', { class: 'diff-block' }, lines.map((line) => renderLine(line, language)));
}
