// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/sessionGraphTitles.js
// The words a graph node card shows, kept apart from sessionGraph.js so they are unit-testable without a DOM:
//   roleWord(row)          the ROLE half of the title line ("Overseer", "Senior Implementer"; "Session" when the row has none)
//   shortItem(title, role) the short item half: the title's segments split at ' — ', ': ', ' · ', ' (' taken until the text
//                          is >= 10 characters, cut at 36 with an ellipsis; a title that starts with the role word drops it
//   harnessName(harness)   'claude_code' -> 'Claude Code' (the old provider node's own wording)
//   bindingParts(row)      { harness, rest } for the folded binding line: harness · model · effort <level>
// The rule is the mock-up's own, ported verbatim in behaviour.

export function roleWord(row) {
  const role = typeof row?.role === 'string' ? row.role.trim() : '';
  return role ? role.replace(/[_]+/g, ' ') : 'Session';
}

export function shortItem(title, role = '') {
  let t = String(title ?? '').trim();
  if (role && t.toLowerCase().startsWith(role.toLowerCase())) t = t.slice(role.length).replace(/^[\s—–:·-]+/, '') || t;
  const parts = t.split(/\s+[—–]\s+|:\s+|\s+·\s+|\s+\(/).map((s) => s.trim()).filter(Boolean);
  let out = '';
  for (const p of parts) {
    out = out ? `${out} — ${p}` : p;
    if (out.length >= 10) break;
  }
  if (out.length > 36) out = `${out.slice(0, 35).replace(/[\s,;:—–-]+\S*$/, '').replace(/[\s,;:—–-]+$/, '')}…`;
  return out;
}

export function harnessName(harness) {
  if (!harness) return 'Unknown provider';
  return String(harness).replace(/[_-]+/g, ' ').replace(/\b\w/g, (c) => c.toUpperCase());
}

export function bindingParts(row) {
  const rest = [row?.model || null, row?.effort ? `effort ${row.effort}` : null].filter(Boolean);
  return { harness: harnessName(row?.harness), rest };
}
