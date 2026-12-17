// SPDX-License-Identifier: AGPL-3.0-or-later
// web/render/patch.js — a unified-patch colourer.
//
// Input is the TEXT of a patch as git writes it (`git diff`, `git format-patch`, a plain
// `diff -u`): file headers, `@@ -a,b +c,d @@` hunk headers, then lines that start with
// '+', '-' or ' '. This module only classifies and colours those lines. It is NOT
// render/diff.js: that one computes a diff from two texts (an Edit tool call's old and new
// string); a patch already is the diff.
//
// Lines inside a hunk are counted against the hunk header (b old lines, d new lines), so a
// removed line whose own text starts with "-- " (it reads "--- …") or an added line that
// reads "+++ …" is still a removed / added line, never mistaken for a file header.
//
// Untrusted input: everything goes through el()/text nodes, never innerHTML. The +/-/context
// rows reuse render/diff.js's classes (.diff-line/.diff-marker/.diff-text/.diff-add/
// .diff-remove/.diff-context, style.css), so a patch and a tool-call diff are coloured by the
// same rules; only the hunk and file-header rows are new (.viewer-patch-*).

import { el } from '../dom.js';

const HUNK_RE = /^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@/;

// text -> { lines: [{ kind, text }], files, added, removed }
//   kind: 'file'  a file header line (diff --git, index, ---, +++, mode / rename / binary lines)
//         'hunk'  a @@ header
//         'add' | 'del' | 'ctx'   a line of a hunk ('text' is the line without its marker)
//         'meta'  anything else: a mail header of git format-patch, "\ No newline at end of
//                 file", the "-- " signature, free text between files
// files counts the files the patch touches (one per `diff --git`, or per `--- ` header in a
// plain unified diff).
export function parsePatch(source) {
  const raw = String(source ?? '').replace(/\r\n/g, '\n');
  const rows = raw === '' ? [] : raw.split('\n');
  if (rows.length && rows[rows.length - 1] === '') rows.pop(); // the file's final newline
  const lines = [];
  let files = 0;
  let added = 0;
  let removed = 0;
  let oldLeft = 0;
  let newLeft = 0;
  let inGitFile = false; // a `diff --git` block is open: its own ---/+++ lines are not new files

  for (const row of rows) {
    if (oldLeft > 0 || newLeft > 0) {
      const mark = row[0];
      if (mark === '+') { lines.push({ kind: 'add', text: row.slice(1) }); newLeft -= 1; added += 1; continue; }
      if (mark === '-') { lines.push({ kind: 'del', text: row.slice(1) }); oldLeft -= 1; removed += 1; continue; }
      if (mark === '\\') { lines.push({ kind: 'meta', text: row }); continue; }
      if (mark === ' ' || row === '') { lines.push({ kind: 'ctx', text: row.slice(1) }); oldLeft -= 1; newLeft -= 1; continue; }
      // Anything else ends the hunk early (a patch cut short, or wrong counts): classify it as a header below.
      oldLeft = 0;
      newLeft = 0;
    }
    const hunk = HUNK_RE.exec(row);
    if (hunk) {
      oldLeft = hunk[2] === undefined ? 1 : Number(hunk[2]);
      newLeft = hunk[4] === undefined ? 1 : Number(hunk[4]);
      lines.push({ kind: 'hunk', text: row });
      continue;
    }
    if (row.startsWith('diff --git ') || row.startsWith('diff -')) {
      files += 1;
      inGitFile = true;
      lines.push({ kind: 'file', text: row, first: true });
      continue;
    }
    if (row.startsWith('--- ')) {
      const first = !inGitFile;
      if (first) files += 1;
      lines.push({ kind: 'file', text: row, first });
      continue;
    }
    if (row.startsWith('+++ ')) {
      inGitFile = false; // the block's header is complete; a later bare `--- ` starts another file
      lines.push({ kind: 'file', text: row });
      continue;
    }
    if (/^(index [0-9a-f]+\.\.|new file mode |deleted file mode |old mode |new mode |similarity index |dissimilarity index |rename from |rename to |copy from |copy to |Binary files |GIT binary patch)/.test(row)) {
      lines.push({ kind: 'file', text: row });
      continue;
    }
    lines.push({ kind: 'meta', text: row });
  }
  return { lines, files, added, removed };
}

const MARK = { add: '+', del: '-', ctx: ' ' };
const ROW_CLASS = { add: 'diff-line diff-add', del: 'diff-line diff-remove', ctx: 'diff-line diff-context' };

// parsed (from parsePatch) or the patch text -> a detached <div class="viewer-patch"> with one row per line.
export function renderPatch(input) {
  const parsed = typeof input === 'string' ? parsePatch(input) : input;
  const rows = parsed.lines.map((line) => {
    if (line.kind === 'add' || line.kind === 'del' || line.kind === 'ctx') {
      return el('div', { class: ROW_CLASS[line.kind] },
        el('span', { class: 'diff-marker', 'aria-hidden': 'true' }, MARK[line.kind]),
        el('span', { class: 'diff-text' }, line.text));
    }
    if (line.kind === 'hunk') return el('div', { class: 'viewer-patch-row viewer-patch-hunk' }, line.text);
    if (line.kind === 'file') return el('div', { class: line.first ? 'viewer-patch-row viewer-patch-file viewer-patch-file-first' : 'viewer-patch-row viewer-patch-file' }, line.text);
    return el('div', { class: 'viewer-patch-row viewer-patch-meta' }, line.text === '' ? ' ' : line.text);
  });
  return el('div', { class: 'viewer-patch', role: 'group', 'aria-label': 'patch' }, rows);
}
