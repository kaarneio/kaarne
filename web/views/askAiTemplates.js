// SPDX-License-Identifier: AGPL-3.0-or-later
// ASK AI CONTEXT TEMPLATES — the one place Ask AI's user messages are
// written. The release-note prompt (releaseNotePrompt.js) set the house format and this module generalises it:
//
//   <a short task line>
//
//   ## <the facts block>        (- Field: value, in a fixed order, empty fields left out)
//
//   Reply with <what comes back, in what shape>.
//
// PURE: no DOM, no fetch, no clock — a page hands over what it already holds and gets plain text back. The text is
// never HTML: every value is flattened to one line and entity-decoded; free text the user wrote (a release-note
// draft, a memory body) is quoted inside a fence that no backtick run in it can close. Nothing here sends anything:
// askAI() pre-fills the rail composer and the human presses Send.
//
// Two flavours:
//   * buildContextPreamble({workspace, route, item}) — the block the rail composer puts in front of a PLAIN-TYPED
//     message (so the user never has to say which workspace / page / item they mean). It is shown as a removable chip
//     first and is added only when the message goes to Ask AI.
//   * the per-use templates (stalePrompt, planPrompt, memoryPrompt, fileHitPrompt, questionPrompt,
//     releaseNotePrompt) — what the Ask AI badges pre-fill. Each already carries its own facts (and the badge puts
//     the item's mention token in front), so those messages never get the preamble on top: the badge path spawns via
//     openWithMention() and never goes through the idle composer that adds it.

export const DEFAULT_MAX_CHANGES = 150;

const ENTITY = { '&amp;': '&', '&lt;': '<', '&gt;': '>', '&quot;': '"', '&#39;': "'", '&#x27;': "'" };

// Text → one plain line: entities decoded, stray tags dropped (a title is text, a tag is only noise in a prompt),
// whitespace collapsed. Never returns markup.
export function oneLine(text) {
  return String(text ?? '')
    .replace(/&(?:amp|lt|gt|quot|#39|#x27);/g, (m) => ENTITY[m])
    .replace(/<[^>]*>/g, ' ')
    .replace(/\s+/g, ' ')
    .trim();
}

export const shortSha = (sha) => (sha ? String(sha).slice(0, 8) : '');
export const day = (iso) => (iso ? String(iso).slice(0, 10) : '');

// A fence longer than any backtick run inside the text.
export function fenceFor(text) {
  const longest = Math.max(2, ...[...text.matchAll(/`+/g)].map((m) => m[0].length));
  return '`'.repeat(longest + 1);
}

const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;

// "- Label: value" for every field that has a value, in the order given.
function facts(pairs) {
  return pairs
    .map(([label, value]) => [label, oneLine(value)])
    .filter(([, value]) => value !== '')
    .map(([label, value]) => `- ${label}: ${value}`);
}

// A short free-text excerpt (a memory body, a matched line), quoted so nothing in it reads as the prompt itself.
function quoted(label, raw, max) {
  const text = String(raw ?? '').replace(/<[^>]*>/g, ' ').trim();
  if (!text) return [];
  const cut = text.length > max ? `${text.slice(0, max).trimEnd()}…` : text;
  const fence = fenceFor(cut);
  return ['', `${label}:`, fence, cut, fence];
}

// --- the context preamble -----------------------------------------------------------------------------------

const KIND_LABEL = {
  goal: 'release', plan: 'plan', task: 'task', question: 'question', session: 'session', change: 'change',
};

// The pages that matter to a question, matched against the hash with the scope already stripped and the query
// dropped. `kind` names what the id in the path is (boards and overviews have no focused item).
const ROUTES = [
  { re: /^#\/work\/goals\/([a-z0-9-]+)\/stages$/, label: 'Release stages page', kind: 'goal' },
  { re: /^#\/work\/goals\/([a-z0-9-]+)$/, label: 'Release page', kind: 'goal' },
  { re: /^#\/work\/plans\/([a-z0-9-]+)$/, label: 'Plan page', kind: 'plan' },
  { re: /^#\/work\/changes\/([A-Za-z0-9_-]+)$/, label: 'Change page', kind: 'change' },
  { re: /^#\/sessions\/([a-z0-9-]+)$/, label: 'Session page', kind: 'session' },
  { re: /^#\/orchestrator\/([a-z0-9-]+)$/, label: 'Session page', kind: 'session' },
  { re: /^#\/work\/releases$/, label: 'Releases board' },
  { re: /^#\/work\/plans$/, label: 'Plans board' },
  { re: /^#\/work\/tasks$/, label: 'Tasks board' },
  { re: /^#\/work\/questions$/, label: 'Questions board' },
  { re: /^#\/work\/changes$/, label: 'Changes board' },
  { re: /^#\/work$/, label: 'Work overview' },
  { re: /^#\/sessions$/, label: 'Sessions list' },
  { re: /^#\/orchestrator$/, label: 'Orchestrator board' },
  { re: /^#\/overview$/, label: 'Overview' },
  { re: /^#\/search$/, label: 'Search' },
];

// routeInfo('#/work/goals/ab12') -> { path, label: 'Release page', item: { kind: 'goal', id: 'ab12' } }.
// An empty hash gives null (there is no page to name); an unknown page keeps its path and the label "Page".
// The query string is dropped (filters are not part of where the user is).
export function routeInfo(hash) {
  const raw = typeof hash === 'string' ? hash.trim() : '';
  if (!raw || raw === '#') return null;
  const path = raw.split('?')[0];
  for (const r of ROUTES) {
    const m = path.match(r.re);
    if (!m) continue;
    let id = m[1];
    if (id) { try { id = decodeURIComponent(id); } catch { /* keep the raw segment */ } }
    return { path, label: r.label, item: r.kind && id ? { kind: r.kind, id } : null };
  }
  return { path, label: 'Page', item: null };
}

// 'release "Going Live"' / 'plan p1' — the chip's short wording for the focused item.
export function itemLabel(item) {
  if (!item) return '';
  const kind = KIND_LABEL[item.kind] ?? oneLine(item.kind);
  const title = oneLine(item.title);
  return title ? `${kind} "${title}"` : `${kind} ${oneLine(item.id)}`.trim();
}

// buildContextPreamble({ workspace, route, item })
//   workspace  the slug the question is about
//   route      { label, path } (routeInfo()'s answer) — the page the user is on; a bare hash string also works
//   item       { kind, id, title? } — the focused item, when the page has one; null/omitted for a board
// Returns '' when there is nothing to say (no workspace and no page). Field order is fixed: Workspace, Page, Item.
export function buildContextPreamble({ workspace, route, item } = {}) {
  const r = typeof route === 'string' ? routeInfo(route) : route;
  const it = item && (item.id || item.title) ? item : null;
  const itemText = it
    ? `${KIND_LABEL[it.kind] ?? oneLine(it.kind)} ${oneLine(it.id)}${oneLine(it.title) ? ` — ${oneLine(it.title)}` : ''}`.trim()
    : '';
  const lines = facts([
    ['Workspace', workspace],
    ['Page', r ? `${oneLine(r.label) || 'Page'}${r.path ? ` (${oneLine(r.path)})` : ''}` : ''],
    ['Item', itemText],
  ]);
  if (!lines.length) return '';
  return ['## Context (where I am in kaarne)', ...lines].join('\n');
}

// The message the rail sends: the preamble, a blank line, what the user typed.
export function withPreamble(preamble, text) {
  if (!preamble) return text;
  return text ? `${preamble}\n\n${text}` : preamble;
}

// --- the per-use templates ----------------------------------------------------------------------------------

// A stale open item (ui/staleness.js row: {kind, id, title, workspace, ageDays}). Asks to PROPOSE; the human says
// "close it" — nothing here tells the AI to close anything.
export function stalePrompt(item = {}) {
  const n = Number.isFinite(item.ageDays) ? item.ageDays : null;
  return [
    'Triage this item that has gone quiet: is it still live?',
    '',
    '## The item',
    ...facts([
      ['Kind', item.kind],
      ['Title', item.title],
      ['Id', item.id],
      ['Workspace', item.workspace],
      ['Quiet for', n == null ? '' : plural(n, 'day')],
    ]),
    '',
    'Reply with a verdict — "already done", "duplicate / superseded" or "still live". If it is not live, propose closing it '
    + 'with a close note I can approve (do not close it yourself); if it is live, say what the next step is.',
  ].join('\n');
}

// A plan: {title, id, status, workspace, tasks:[{title,status}], counts?:{total,done}, openQuestions?}.
export function planPrompt(plan = {}) {
  const tasks = Array.isArray(plan.tasks) ? plan.tasks : [];
  const total = plan.counts?.total ?? tasks.length;
  const done = plan.counts?.done ?? tasks.filter((t) => t.status === 'done').length;
  const open = tasks.filter((t) => t.status !== 'done' && t.status !== 'cancelled' && t.status !== 'deferred');
  const lines = [
    'Tell me where this plan stands and what should happen next.',
    '',
    '## The plan',
    ...facts([
      ['Title', plan.title],
      ['Id', plan.id],
      ['Workspace', plan.workspace],
      ['Status', plan.status],
      ['Tasks', total ? `${done} of ${total} done` : ''],
      ['Open questions', plan.openQuestions != null ? String(plan.openQuestions) : ''],
    ]),
  ];
  if (open.length) {
    lines.push('', '## Open tasks');
    for (const t of open.slice(0, 10)) lines.push(`- ${oneLine(t.title) || '(untitled task)'} — ${oneLine(t.status) || 'unknown'}`);
    if (open.length > 10) lines.push(`(${open.length - 10} more open tasks are not listed.)`);
  }
  lines.push('', 'Reply with three short parts: where it stands, what is blocking it (if anything), and the one next step I should take. '
    + 'Use only the facts above; say so when something is missing.');
  return lines.join('\n');
}

// A memory (search.js row): {id, title, kind, workspace, body?}.
export function memoryPrompt(memory = {}) {
  return [
    'Explain this memory and check whether it still holds.',
    '',
    '## The memory',
    ...facts([
      ['Title', memory.title],
      ['Kind', memory.kind],
      ['Id', memory.id],
      ['Workspace', memory.workspace],
    ]),
    ...quoted('Its text', memory.body, 800),
    '',
    'Reply with whether it is still true, what it affects, and — if it has gone stale — how it should be corrected. '
    + 'Do not edit or delete it.',
  ].join('\n');
}

// A file line hit (searchHits.js): {path, repo, line, signature, workspace}.
export function fileHitPrompt(hit = {}) {
  return [
    'Explain what this file is for and what the matched line does.',
    '',
    '## The hit',
    ...facts([
      ['File', hit.path],
      ['Repo', hit.repo],
      ['Line', hit.line != null ? String(hit.line) : ''],
      ['Workspace', hit.workspace],
    ]),
    ...quoted('Matched line', hit.signature, 400),
    '',
    'Reply with a short explanation (what the file is, why the line matters), and name the other files I should read next.',
  ].join('\n');
}

// An open question: {title, id, status, priority, workspace, options:[{label, body?, recommended?}]}.
export function questionPrompt(q = {}) {
  const options = Array.isArray(q.options) ? q.options : [];
  const lines = [
    'Help me decide this question.',
    '',
    '## The question',
    ...facts([
      ['Title', q.title],
      ['Id', q.id],
      ['Workspace', q.workspace],
      ['Status', q.status],
      ['Priority', q.priority],
    ]),
  ];
  if (options.length) {
    lines.push('', '## Options');
    for (const o of options) {
      const body = oneLine(o.body);
      lines.push(`- ${oneLine(o.label) || '(unnamed option)'}${o.recommended ? ' (recommended)' : ''}${body ? ` — ${body}` : ''}`);
    }
  }
  lines.push('', 'Reply with your pick and the reason in two or three sentences, plus the main risk of the option you picked. '
    + 'Do not answer the question yourself; I will.');
  return lines.join('\n');
}

// --- the release note -------------------------------------------------------------------
//
//   releaseNotePrompt({ goal, stages, plans, changes, draft, maxChanges, totalChanges })
//     goal     { title, tag, lifecycle, summary|description }
//     stages   [{ title, status, plans: {done, total}, landed }]            (the stage ladder)
//     plans    [{ title, status, stage_id?, partial? }]                      (member plans; stage_id groups them)
//     changes  [{ changeId?, headSha, landedAt, task:{title}, plan:{title}, stage:{title}? }] | null
//              (landed changes of the release; null = the list could not be loaded)
//     draft    the user's own release note, when there is one (edit mode: the textarea's CURRENT text)
//     totalChanges  how many landed changes the release has in all, when the page only holds the first page of them
//     maxChanges  how many changes the prompt lists before it says it capped (default 150)

function stageLine(s) {
  const plans = s.plans && typeof s.plans === 'object' ? ` · plans ${s.plans.done ?? 0}/${s.plans.total ?? 0} done` : '';
  const landed = s.landed != null ? ` · ${s.landed} landed` : '';
  return `- ${oneLine(s.title) || '(untitled stage)'} — ${oneLine(s.status) || 'unknown'}${plans}${landed}`;
}

function planLine(p) {
  return `  - ${oneLine(p.title) || '(untitled plan)'} — ${oneLine(p.status) || 'unknown'}${p.partial ? ' (partial: only some of its tasks are in this release)' : ''}`;
}

function changeLine(c) {
  const title = oneLine(c.task?.title) || '(no task title)';
  const bits = [];
  if (c.plan?.title) bits.push(`plan: ${oneLine(c.plan.title)}`);
  if (c.stage?.title) bits.push(`stage: ${oneLine(c.stage.title)}`);
  if (c.headSha) bits.push(`sha ${shortSha(c.headSha)}`);
  if (c.landedAt) bits.push(`landed ${day(c.landedAt)}`);
  return `- ${title}${bits.length ? ` (${bits.join(' · ')})` : ''}`;
}

export function releaseNotePrompt({ goal, stages = [], plans = [], changes = null, draft = '', maxChanges = DEFAULT_MAX_CHANGES, totalChanges } = {}) {
  const g = goal ?? {};
  const lines = [];
  const text = typeof draft === 'string' ? draft.trim() : '';
  const cap = Number.isFinite(maxChanges) && maxChanges > 0 ? Math.floor(maxChanges) : DEFAULT_MAX_CHANGES;

  lines.push('Draft a PR-ready release note, in markdown, for the release below. Use only the facts given here.');
  lines.push('');
  lines.push('## The release');
  lines.push(`- Title: ${oneLine(g.title) || '(untitled)'}`);
  lines.push(`- Tag: ${oneLine(g.tag) || 'not tagged yet'}`);
  lines.push(`- Lifecycle: ${oneLine(g.lifecycle) || 'unknown'}`);
  const summary = oneLine(g.summary ?? g.description);
  if (summary) lines.push(`- Summary: ${summary}`);

  lines.push('');
  lines.push('## Stage ladder');
  if (stages.length) {
    const byStage = new Map();
    for (const p of plans) {
      const key = p.stage_id ?? '';
      if (!byStage.has(key)) byStage.set(key, []);
      byStage.get(key).push(p);
    }
    for (const s of stages) {
      lines.push(stageLine(s));
      for (const p of byStage.get(s.stage_id) ?? []) lines.push(planLine(p));
    }
    const loose = byStage.get('') ?? [];
    if (loose.length) {
      lines.push('- Release level (plans with no stage of their own)');
      for (const p of loose) lines.push(planLine(p));
    }
  } else {
    lines.push('- (this release has no stages)');
    if (plans.length) for (const p of plans) lines.push(planLine(p));
  }

  lines.push('');
  lines.push('## Landed changes');
  if (changes == null) {
    lines.push('The list of landed changes could not be loaded. Do not invent any; say in the note that the list is missing.');
  } else if (!changes.length) {
    lines.push('No change has landed in this release yet. Say so plainly; do not invent items.');
  } else {
    const shown = changes.slice(0, cap);
    for (const c of shown) lines.push(changeLine(c));
    const total = Number.isFinite(totalChanges) && totalChanges > changes.length ? totalChanges : changes.length;
    if (total > shown.length) {
      lines.push(`(Capped: ${shown.length} of ${total} landed changes are listed here, ${total - shown.length} more are not shown. Do not guess at them; note that the list is incomplete.)`);
    }
  }

  lines.push('');
  if (text) {
    const fence = fenceFor(text);
    lines.push('## My draft (the base to improve)');
    lines.push('I have already written a release note. It is the base: improve it into the PR-ready form below, keep my wording wherever it is already good, and fix or add only what the facts above support.');
    lines.push('');
    lines.push(`${fence}markdown`);
    lines.push(text);
    lines.push(fence);
  } else {
    lines.push('## My draft');
    lines.push('I have not written a release note yet, so draft one from the facts above.');
  }

  lines.push('');
  lines.push('## What I want back');
  lines.push('- A PR-ready markdown release note in the house style, with two sections: "Landed" and "Not in this release".');
  lines.push('- "Landed": one line per change, in plain words (what changed for the user), no invented items.');
  lines.push('- "Not in this release": the plans or stages that are not done, so nobody expects them.');
  lines.push(text ? '- Keep my wording where it is already good.' : '- Keep it short and factual.');
  lines.push('- Mark anything you are not sure of with "(uncertain)" instead of guessing.');
  lines.push('- Reply with the note only, so I can paste it into the release note box and save it myself.');
  return lines.join('\n');
}

// --- the release builder --------------------------------------------------------------
//
//   releaseBuilderPrompt({ goal, stages, plans, tasks, checks, question })
//     goal    { goal_id, title, tag, lifecycle, summary }
//     stages  [{ stage_id, title, ordinal|null, status }]   (default goal.stages; ordinal null = a lane)
//     plans   workspace plan rows { plan_id, title, status, goal_id, stage_id }  (only this release's are listed)
//     tasks   loose task rows { task_id, title, status, plan_id?, goal_id|resolved_goal_id, stage_id|resolved_stage_id }
//     checks  releaseBuilderModel.checks() rows [{ kind, text }]   (computed in the page, no model)
//     question  what the user typed in the rail's box, if anything
//   Asks for ONE fenced kaarne-suggestions JSON block plus prose. Suggest-only: nothing in it tells the model to write
//   anything; the rail turns the block into cards and the user applies each one (releaseSuggestions.js).

export const SUGGESTION_FENCE = 'kaarne-suggestions';

// The exact request, shared with the tests: the shape releaseSuggestions.parseSuggestions reads.
export const SUGGESTION_BLOCK_REQUEST = [
  `Reply with a short explanation in prose, then ONE fenced block of exactly this shape, and nothing after it:`,
  '',
  '```' + SUGGESTION_FENCE,
  '{',
  '  "order": [{ "stageId": "STAGE_ID", "ordinal": 1 }],',
  '  "unbound": [{ "id": "PLAN_OR_TASK_ID", "kind": "plan", "stageId": "STAGE_ID" }],',
  '  "gates": [{ "stageId": null, "title": "WHAT A MAINTAINER MUST CONFIRM" }],',
  '  "note": "MARKDOWN RELEASE NOTE, OR AN EMPTY STRING"',
  '}',
  '```',
].join('\n');

const stageKindWord = (s) => (s.ordinal == null ? 'lane (runs in parallel, no number)' : `ordered stage ${s.ordinal}`);
const taskGoalOf = (t) => t.resolved_goal_id ?? t.goal_id ?? null;
const taskStageOf = (t) => t.resolved_stage_id ?? t.stage_id ?? null;
const memberLine = (kind, id, title, status) => `  - ${kind} ${oneLine(title) || '(untitled)'} — ${oneLine(status) || 'unknown'} · id ${oneLine(id)}`;

export function releaseBuilderPrompt({ goal, stages, plans = [], tasks = [], checks = [], question = '' } = {}) {
  const g = goal ?? {};
  const rows = Array.isArray(stages) ? stages : (g.stages ?? []);
  const mine = plans.filter((p) => p.goal_id === g.goal_id && p.status !== 'superseded' && p.status !== 'abandoned');
  const loose = tasks.filter((t) => !t.plan_id && taskGoalOf(t) === g.goal_id && t.status !== 'done' && t.status !== 'cancelled' && t.status !== 'deferred');
  const ordered = rows.filter((s) => s.ordinal != null).sort((a, b) => a.ordinal - b.ordinal);
  const lanes = rows.filter((s) => s.ordinal == null);
  const lines = [];

  lines.push('Help me set this release up: propose the order of its stages, where its unbound plans and tasks belong, and the manual checks it is missing. '
    + 'Use only the facts given here. You only suggest; I apply each suggestion myself, so do not claim to have changed anything.');
  lines.push('');
  lines.push('## The release');
  lines.push(...facts([
    ['Title', g.title || '(untitled)'],
    ['Id', g.goal_id],
    ['Tag', g.tag || 'not tagged yet'],
    ['Lifecycle', g.lifecycle || 'unknown'],
    ['Summary', g.summary ?? g.description],
  ]));

  lines.push('');
  lines.push('## Stages (ordered stages by number, then lanes)');
  if (rows.length) {
    for (const s of [...ordered, ...lanes]) {
      lines.push(`- ${oneLine(s.title) || '(untitled stage)'} — ${stageKindWord(s)} · ${oneLine(s.status) || 'unknown'} · stage id ${oneLine(s.stage_id)}`);
      const inPlans = mine.filter((p) => p.stage_id === s.stage_id);
      const inTasks = loose.filter((t) => taskStageOf(t) === s.stage_id);
      for (const p of inPlans) lines.push(memberLine('plan', p.plan_id, p.title, p.status));
      for (const t of inTasks) lines.push(memberLine('task', t.task_id, t.title, t.status));
      if (!inPlans.length && !inTasks.length) lines.push('  - (empty)');
    }
  } else {
    lines.push('- (this release has no stages)');
  }

  const freePlans = mine.filter((p) => !p.stage_id && p.status !== 'done');
  const freeTasks = loose.filter((t) => !taskStageOf(t));
  lines.push('');
  lines.push('## In this release, in no stage');
  if (freePlans.length || freeTasks.length) {
    for (const p of freePlans) lines.push(memberLine('plan', p.plan_id, p.title, p.status).replace(/^ {2}/, '- '));
    for (const t of freeTasks) lines.push(memberLine('task', t.task_id, t.title, t.status).replace(/^ {2}/, '- '));
  } else {
    lines.push('- (nothing: every plan and open loose task sits in a stage)');
  }

  lines.push('');
  lines.push('## Checks the page computed (no model was used for these)');
  if (checks.length) for (const c of checks) lines.push(`- ${oneLine(c.text) || oneLine(c.kind)}`);
  else lines.push('- (none open)');

  const q = typeof question === 'string' ? question.trim() : '';
  if (q) lines.push(...quoted('My question', q, 600));

  lines.push('');
  lines.push('## What I want back');
  lines.push('- "order": the stages in the order they should run. Give each ordered stage its number (1, 2, 3 …) and a lane null. Only planned stages can change number or kind.');
  lines.push('- "unbound": for each plan or task listed under "in no stage" that clearly fits a stage, the stage it belongs in. Skip the ones you cannot place.');
  lines.push('- "gates": manual checks a Maintainer should confirm that the release does not name yet (stageId null = a check on the release itself).');
  lines.push('- "note": a short markdown release note if the facts support one, otherwise an empty string.');
  lines.push('- Use only the ids listed above. Leave a list empty when you have nothing to propose; mark anything you are unsure of in the prose, not in the block.');
  lines.push('');
  lines.push(SUGGESTION_BLOCK_REQUEST);
  return lines.join('\n');
}
