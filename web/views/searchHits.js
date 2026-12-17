// SPDX-License-Identifier: AGPL-3.0-or-later
// Search hit renderers — moved verbatim out of search.js so the #/search page and the right rail's Search
// section (searchTenant.js) render a hit through the SAME functions, never a
// second rendering of the same shape. No behaviour change on the page.
//
// Rule from search.js still holds: hit titles/bodies are agent-authored,
// untrusted input — everything renders through dom.js's el()/textContent.

import { el, badge, fmtAgo } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { askAIBadge } from '../ui/chips.js';
import { fileHitPrompt } from './askAiTemplates.js';
import { planStatusBadge, taskStatusBadge, questionStatusBadge, goalStatusBadge } from './workShared.js';
import { askAI } from './quickChat.js';

export const VISIBILITY_STATUS = { team: 'good', personal: 'neutral', private: 'warning' };

// --- shared row renderers (used by a scope's own tab AND by the All tab's
// per-scope section, so the "all" tab never invents a second rendering for
// the same hit shape) ---------------------------------------------------

export function symbolsTable(hits) {
  return hits.length
    ? el('table', {},
        el('thead', {}, el('tr', {},
          el('th', {}, 'Symbol'), el('th', {}, 'Kind'), el('th', {}, 'Path'), el('th', { class: 'num' }, 'Score'))),
        el('tbody', {}, hits.map((r) => el('tr', {},
          el('td', {}, el('span', { class: 'mono' }, r.symbol)),
          el('td', {}, r.kind),
          el('td', {}, el('span', { class: 'mono' }, r.path)),
          el('td', { class: 'num' }, r.score.toFixed(2))))))
    : el('p', { class: 'muted' }, 'No matches.');
}

// A lighter read of a memory hit than the Memories tab's own accordion
// (importance control, supersession chain, provenance) — those are that
// tab's job; here a hit is just enough to recognize and jump toward.
export function memoriesList(hits) {
  return hits.length
    ? el('ul', { class: 'search-hit-list' }, hits.map((m) => el('li', {},
        el('span', { class: 'mono' }, m.scope), ' ',
        el('strong', {}, m.title), ' ',
        badge(VISIBILITY_STATUS[m.visibility] ?? 'neutral', m.visibility),
        el('div', { class: 'muted small' },
          m.author ? `by ${m.author} · ` : '',
          el('span', { title: m.createdAt ?? '' }, fmtAgo(m.createdAt))))))
    : el('p', { class: 'muted' }, 'No matches.');
}

function workHitBadge(hit) {
  if (hit.workKind === 'plan') return planStatusBadge(hit.workStatus);
  if (hit.workKind === 'task') return taskStatusBadge(hit.workStatus);
  if (hit.workKind === 'question') return questionStatusBadge(hit.workStatus);
  if (hit.workKind === 'goal') return goalStatusBadge(hit.workStatus);
  return badge('neutral', hit.workStatus ?? '');
}

// Task links to its owning plan (workShared.js's linkChip precedent for a
// task-with-a-plan); a loose todo/question falls back to its own flat
// list view instead of a dead link.
export function workHitHref(hit) {
  if (hit.workKind === 'plan') return `#/work/plans/${encodeURIComponent(hit.workId)}`;
  if (hit.workKind === 'task') return hit.planId ? `#/work/plans/${encodeURIComponent(hit.planId)}` : '#/work/tasks';
  if (hit.workKind === 'question') return hit.planId ? `#/work/plans/${encodeURIComponent(hit.planId)}` : '#/work/questions';
  // goals are the first search:"work" hit kind with no
  // plan to fall back to at all (a goal doesn't sit inside a plan, a plan
  // sits inside it), so it gets a direct link, not a conditional one.
  if (hit.workKind === 'goal') return `#/work/goals/${encodeURIComponent(hit.workId)}`;
  return '#/work/plans';
}

export function workList(hits) {
  return hits.length
    ? el('ul', { class: 'search-hit-list' }, hits.map((h) => el('li', {},
        el('a', { href: workHitHref(h) }, h.title), ' ',
        el('span', { class: 'muted small mono' }, h.workKind), ' ',
        workHitBadge(h),
        h.body ? el('div', { class: 'muted small' }, linkifyText(h.body, { fileLink: viewerFileLink })) : null)))
    : el('p', { class: 'muted' }, 'No matches.');
}

// The raw line-text hits — no symbol grammar behind these
// files (CMakeLists.txt, README, config, vault docs), so there's no
// symbol/kind to show, only the matched line itself. Not linked anywhere
// (no repo id travels with a file_line hit here) — same "not navigable
// from here" honesty linkChip's own file case falls back to.
// Ask AI on a file hit, now that real
// file-reference resolution exists. `f.repoRoot` (GET
// /api/search's own addition alongside the pre-existing, workspace-
// stripped `repo` display key) already carries the FULL canonical
// "workspace_slug/repo_key" — the workspace to spawn into is just its
// own first path segment, no separate lookup needed.
function fileAskAIButton(f) {
  const workspace = f.repoRoot ? f.repoRoot.split('/')[0] : '';
  return askAIBadge(
    (errorSlot) => askAI(
      // encodeURIComponent: the token grammar's id field is space-
      // terminated, and either half of "repoRoot:path" can contain a
      // literal space — the same encoding mentionDropdown.js's own
      // resultKey() applies before formatMentionToken (quickChat.js's
      // askAI doesn't encode for its caller, matching that file's own
      // "caller decides the id shape" contract).
      { workspace, kind: 'file', id: encodeURIComponent(`${f.repoRoot}:${f.path}`), title: f.path }, errorSlot,
      { prompt: fileHitPrompt({ path: f.path, repo: f.repoRoot, line: f.startLine, signature: f.signature, workspace }) }),
    {
      title: 'Open a chat pre-filled with this file',
      disabledReason: workspace ? null : 'No repo root on this hit — cannot resolve a workspace to open a session in.',
    });
}

export function fileLinesList(hits) {
  return hits.length
    ? el('ul', { class: 'search-hit-list' }, hits.map((f) => el('li', {},
        el('span', { class: 'mono' }, `${f.path}:${f.startLine}`),
        f.repo ? el('span', { class: 'muted small' }, ` (${f.repo})`) : null,
        el('div', {}, f.signature ?? ''),
        fileAskAIButton(f))))
    : el('p', { class: 'muted' }, 'No matches.');
}
