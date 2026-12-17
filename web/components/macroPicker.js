// SPDX-License-Identifier: AGPL-3.0-or-later
// The prompt-macro editor pieces the Roles
// card (views/settings/rolePolicies.js) uses for its "System prompt append" text:
//
//   * the PICKER: a button that opens the vocabulary grouped by scope (I install / S spawn / O origin / P prompt), each
//     entry its name + description; a click inserts `{{name}}` at the cursor. Entries the field cannot take are DISABLED with
//     the reason (a prompt-scope macro in a system field), never hidden;
//   * the INLINE LINT: the text is linted by POST /api/prompt-macros/lint (the engine's own lint_prompt_macros, debounced as you
//     type) and each problem is underlined in place (a backdrop mirrored behind the textarea) and listed below it;
//   * the REFUSAL LIST: a save the server refused (ruling Q-UNKNOWN = fail closed) comes back as one sentence
//     "<field> refused (nothing saved): line N: ...; line M: ..." -- shown as a list, the server's words verbatim;
//   * the PREVIEW parts: what the Kaarne-delivered text of a launch comes to, per part (endpoint / launchContext / role / brief /
//     prompt), raw -> expanded bytes, the macros used and the ones unavailable (GET .../launch-payload `macros.parts`).
//
// No fetch in here: the caller injects `macroApi = { list(), lint(text, {scope, channel}) }` so node --test can drive it. The
// vocabulary is the server's table (GET /api/prompt-macros); this file keeps no list of names. Server data is untrusted --
// everything goes through el().

import { el, replace } from '../dom.js';

// ---- vocabulary -----------------------------------------------------------------------------------------------------

export const SCOPE_GROUPS = [
  { letter: 'I', title: 'Install', hint: 'known anywhere: workspace, repo, roots, host' },
  { letter: 'S', title: 'Spawn', hint: 'known when a session launches' },
  { letter: 'O', title: 'Origin', hint: 'needs the task, plan or question the session was launched for' },
  { letter: 'P', title: 'Prompt', hint: 'the launch prompt only' },
];

// A macro belongs to the group of its FIRST scope letter (repo_root "IS" is an Install entry).
export function groupMacros(macros) {
  const list = Array.isArray(macros) ? macros : [];
  return SCOPE_GROUPS.map((g) => ({ ...g, items: list.filter((m) => String(m.scopeLetters ?? '')[0] === g.letter) }))
    .filter((g) => g.items.length > 0);
}

// Why the field cannot take this macro (null = it can). `field` is the channel of the text: 'system' | 'prompt'.
export function macroDisabledReason(macro, field) {
  if (field === 'system' && macro?.channels === 'prompt') return 'prompt text only -- not available in the system prompt';
  if (field === 'prompt' && macro?.channels === 'system') return 'system text only -- not available in the launch prompt';
  return null;
}

export const macroToken = (macro) => `{{${macro.name}}}`;

// Insert `text` at the caret / over the selection of a textarea; the caret lands after it. Returns the new value.
export function insertAtCursor(textarea, text) {
  const value = String(textarea.value ?? '');
  const start = Number.isInteger(textarea.selectionStart) ? textarea.selectionStart : value.length;
  const end = Number.isInteger(textarea.selectionEnd) ? textarea.selectionEnd : start;
  const next = value.slice(0, start) + text + value.slice(end);
  textarea.value = next;
  const caret = start + text.length;
  if (typeof textarea.setSelectionRange === 'function') textarea.setSelectionRange(caret, caret);
  else { textarea.selectionStart = caret; textarea.selectionEnd = caret; }
  return next;
}

// ---- lint display ---------------------------------------------------------------------------------------------------

// The server counts BYTES (a UTF-8 offset); a JS string is indexed in UTF-16 units.
export function byteOffsetToIndex(text, byteOffset) {
  let bytes = 0;
  let i = 0;
  while (i < text.length && bytes < byteOffset) {
    const cp = text.codePointAt(i);
    bytes += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    i += cp > 0xffff ? 2 : 1;
  }
  return i;
}

// The characters an issue points at: a `{{...}}` token to its closing braces (or the end of the line); anything else (the
// "never run" sentence warning) to the end of the line.
export function issueRange(text, issue) {
  const start = Math.min(byteOffsetToIndex(text, issue?.offset ?? 0), text.length);
  const eol = (() => { const n = text.indexOf('\n', start); return n < 0 ? text.length : n; })();
  let end = eol;
  if (text.startsWith('{{', start)) {
    const close = text.indexOf('}}', start + 2);
    end = close >= 0 && close + 2 <= eol ? close + 2 : eol;
  }
  if (end <= start) end = Math.min(start + 1, text.length);
  return { start, end };
}

// The text cut into plain and flagged pieces for the backdrop; overlapping issues keep the first (an error before a warning).
export function underlineSegments(text, issues) {
  const ranges = (Array.isArray(issues) ? issues : [])
    .map((issue) => ({ ...issueRange(text, issue), issue }))
    .filter((r) => r.end > r.start)
    .sort((a, b) => a.start - b.start || (a.issue.severity === 'error' ? -1 : 1));
  const out = [];
  let at = 0;
  for (const r of ranges) {
    if (r.start < at) continue;
    if (r.start > at) out.push({ text: text.slice(at, r.start), issue: null });
    out.push({ text: text.slice(r.start, r.end), issue: r.issue });
    at = r.end;
  }
  if (at < text.length) out.push({ text: text.slice(at), issue: null });
  return out;
}

// "<field> refused (nothing saved): line 1: a; line 2: b" -> { head, items }. Anything else is not a macro refusal (null).
export function refusalItems(message) {
  const m = /^([\s\S]*?refused \(nothing saved\): )([\s\S]*)$/.exec(String(message ?? ''));
  if (!m) return null;
  const items = m[2].split(/; (?=line \d+: )/).filter(Boolean);
  return items.length ? { head: m[1].trim(), items } : null;
}

export const issueLine = (issue) => `line ${issue.line ?? '?'}: ${issue.message}`;

// ---- the editor (textarea + underline backdrop + lint list + picker) -------------------------------------------------

// opts: { value, ariaLabel, rows?, field? 'system'|'prompt', scope? (lint scope, default "role"), macroApi: { list, lint },
//         loadMacros? (a memoised list(): the caller shares one fetch), onInput?(value), debounceMs? (default 250) }
// Returns { node, textarea, lintNow() -> Promise, insert(name) , issues() }.
export function macroEditor({ value = '', ariaLabel, rows = 3, field = 'system', scope = 'role', macroApi, loadMacros = null,
  onInput = null, debounceMs = 250 }) {
  const textarea = el('textarea', { rows: String(rows), 'aria-label': ariaLabel, value, class: 'macro-textarea', spellcheck: 'false' });
  const backdrop = el('div', { class: 'macro-backdrop', 'aria-hidden': 'true' });
  const wrap = el('div', { class: 'macro-editor-wrap' }, backdrop, textarea);
  const lintBox = el('div', { class: 'macro-lint', dataset: { lint: 'idle' } });
  const panelHost = el('div', { class: 'macro-picker-host' });
  let issues = [];
  let seq = 0;
  let timer = null;
  let panelOpen = false;

  function paint() {
    const text = String(textarea.value ?? '');
    const segs = underlineSegments(text, issues);
    replace(backdrop, segs.map((s) => (s.issue
      ? el('mark', { class: `macro-mark macro-${s.issue.severity === 'error' ? 'err' : 'warn'}`, title: s.issue.message, dataset: { code: s.issue.code ?? '' } }, s.text)
      : s.text)), '​');
    const errors = issues.filter((i) => i.severity === 'error');
    lintBox.dataset.lint = errors.length ? 'error' : issues.length ? 'warning' : 'ok';
    replace(lintBox, issues.length
      ? el('ul', { class: 'macro-lint-list' }, issues.map((i) => el('li', { class: `macro-lint-${i.severity === 'error' ? 'err' : 'warn'}`, dataset: { code: i.code ?? '' } },
        el('b', {}, i.severity === 'error' ? 'error' : 'warning'), ` ${issueLine(i)}`)))
      : null);
  }

  async function lintNow() {
    const mine = ++seq;
    const text = String(textarea.value ?? '');
    try {
      const result = await macroApi.lint(text, { scope, channel: field });
      if (mine !== seq) return issues; // a newer keystroke owns the answer
      issues = Array.isArray(result?.issues) ? result.issues : [];
    } catch (e) {
      if (mine !== seq) return issues;
      issues = [];
      paint();
      replace(lintBox, el('p', { class: 'muted small' }, `Macro lint unavailable: ${e?.message || e}`));
      lintBox.dataset.lint = 'unavailable';
      return issues;
    }
    paint();
    return issues;
  }

  function changed() {
    onInput?.(textarea.value);
    paint(); // the old underlines stay until the answer arrives; the text behind them is redrawn at once
    if (timer) clearTimeout(timer);
    timer = setTimeout(() => { timer = null; lintNow(); }, debounceMs);
  }

  textarea.addEventListener('input', changed);
  textarea.addEventListener('scroll', () => { backdrop.scrollTop = textarea.scrollTop; });

  function insert(name) {
    insertAtCursor(textarea, `{{${name}}}`);
    changed();
    textarea.focus?.();
  }

  // The picker: a button, a panel of the vocabulary grouped by scope.
  const vocab = loadMacros ?? (() => macroApi.list());
  const trigger = el('button', { class: 'btn btn-small macro-picker-btn', type: 'button', 'aria-expanded': 'false', 'aria-haspopup': 'true',
    'aria-label': `Insert macro: ${ariaLabel}`, title: 'Insert a {{macro}} at the cursor -- expanded when the session launches.' }, 'Insert macro ▾');
  async function drawPanel() {
    trigger.setAttribute('aria-expanded', panelOpen ? 'true' : 'false');
    if (!panelOpen) { replace(panelHost); return; }
    replace(panelHost, el('p', { class: 'muted small' }, 'Loading macros…'));
    let data;
    try {
      data = await vocab();
    } catch (e) {
      replace(panelHost, el('p', { class: 'muted small macro-picker-error' }, `Macros unavailable: ${e?.message || e}`));
      return;
    }
    if (!panelOpen) return;
    const groups = groupMacros(data?.macros);
    replace(panelHost, el('div', { class: 'macro-picker-panel', role: 'group', 'aria-label': `Macros: ${ariaLabel}` },
      groups.map((g) => el('div', { class: 'macro-group', dataset: { group: g.letter } },
        el('h5', {}, `${g.letter} · ${g.title}`, el('span', { class: 'muted small' }, ` ${g.hint}`)),
        el('ul', { class: 'macro-items' }, g.items.map((m) => {
          const why = macroDisabledReason(m, field);
          const btn = el('button', { class: 'btn btn-small macro-item', type: 'button', disabled: why != null,
            title: why ? `${m.description} -- ${why}` : m.description, 'aria-label': `Insert {{${m.name}}}`, dataset: { macro: m.name, scope: m.scopeLetters ?? '' } },
          el('code', {}, m.name), el('span', { class: 'chip macro-scope' }, m.scopeLetters ?? ''));
          if (!why) btn.addEventListener('click', () => { insert(m.name); panelOpen = false; drawPanel(); });
          return el('li', {}, btn, el('span', { class: 'muted small' }, ` ${m.description}`));
        }))))));
  }
  trigger.addEventListener('click', () => { panelOpen = !panelOpen; drawPanel(); });

  const node = el('div', { class: 'macro-editor', dataset: { field } }, el('div', { class: 'macro-editor-bar' }, trigger,
    el('span', { class: 'field-help' }, '{{name}} placeholders are filled in when a session launches; {{name?}} renders empty when unknown.')),
  panelHost, wrap, lintBox);
  paint();
  // lint what is already there (a role saved with a typo shows it the moment Edit opens)
  if (String(value).length) lintNow();
  return { node, textarea, lintNow, insert, issues: () => issues };
}

// ---- the resolved preview -------------------------------------------------------------------------------------------

export const PART_LABELS = { endpoint: 'Endpoint prompt', launchContext: 'launchContext', role: 'Role text', brief: 'Brief', prompt: 'Launch prompt' };
export const formatBytes = (n) => `${Number(n ?? 0).toLocaleString('en-US')} B`;

// One part's line: "Role text · 71 B → 38 B" (or "→ refused"), then the macro chips.
export function previewPartRow(part) {
  const name = PART_LABELS[part.part] ?? part.part;
  const expanded = part.expandedBytes == null ? 'refused' : formatBytes(part.expandedBytes);
  const empty = (part.rawBytes ?? 0) === 0;
  const chips = [
    ...(part.used ?? []).map((n) => {
      const bad = (part.unavailable ?? []).includes(n) || (part.unknown ?? []).includes(n) || (part.misplaced ?? []).includes(n);
      const fell = (part.fellBack ?? []).includes(n);
      return el('span', { class: `chip macro-used${bad ? ' is-bad' : fell ? ' is-fell' : ''}`, dataset: { macro: n, state: bad ? 'error' : fell ? 'fallback' : 'ok' },
        title: bad ? 'cannot be resolved here' : fell ? 'no value here -- its optional form rendered the fallback' : 'resolved' }, n);
    }),
    ...(part.unknown ?? []).filter((n) => !(part.used ?? []).includes(n)).map((n) => el('span', { class: 'chip macro-used is-bad', dataset: { macro: n, state: 'unknown' }, title: 'not a macro' }, n)),
  ];
  return el('li', { class: `macro-part${part.ok === false ? ' is-refused' : ''}${empty ? ' is-empty' : ''}`, dataset: { part: part.part, state: part.ok === false ? 'refused' : empty ? 'empty' : 'ok' } },
    el('span', { class: 'macro-part-name' }, name),
    el('span', { class: 'macro-bytes mono', dataset: { raw: String(part.rawBytes ?? 0), expanded: part.expandedBytes == null ? '' : String(part.expandedBytes) } },
      empty ? 'empty' : `${formatBytes(part.rawBytes)} → ${expanded}`),
    chips,
    part.error ? el('p', { class: 'field-help macro-part-error' }, part.error) : null);
}

// The whole result: the value source label, the placeholders of a dry run, the launch-level refusal, one row per part.
export function previewBody(data) {
  const macros = data?.macros ?? {};
  const parts = Array.isArray(macros.parts) ? macros.parts : [];
  const dry = macros.dryRun;
  const source = macros.context === 'session'
    ? `session ${data?.session ?? ''} · values from its ${macros.values === 'snapshot' ? 'stored snapshot' : 'live derivation (a pre-snapshot session)'}`
    : 'dry run -- not a real launch'
      + (dry?.task ? ` · origin task ${dry.task}` : '')
      + (dry?.worktree ? ' · worktree mode' : ' · no worktree');
  return el('div', { class: 'macro-preview-body', dataset: { context: macros.context ?? '' } },
    el('p', { class: 'muted small macro-source' }, source),
    dry?.placeholders?.length
      ? el('p', { class: 'field-help macro-placeholders' }, `Placeholders (real values exist only once the session does): ${dry.placeholders.map((p) => `<${p}>`).join(' ')}`)
      : null,
    macros.refusal ? el('div', { class: 'macro-refusal', role: 'alert' }, el('b', {}, 'A launch would be refused: '), macros.refusal) : null,
    el('ul', { class: 'macro-parts' }, parts.map(previewPartRow)),
    macros.systemSha256 ? el('p', { class: 'muted small mono macro-sha' }, `system sha256 ${String(macros.systemSha256).slice(0, 16)}…`
      + (macros.storedSystemSha256 ? (macros.storedSystemSha256 === macros.systemSha256 ? ' · equals the stored snapshot' : ' · differs from the stored snapshot') : '')) : null);
}

// The query of a preview request: a stored session (its frozen binding) or a dry run (the saved profile, an optional origin
// task, worktree mode). Only what is given goes on the wire.
export function previewQuery({ mode, id = '', worktree = false, profile = '', launchContext = '', prompt = '', brief = '' }) {
  const q = {};
  if (mode === 'session') { if (id) q.session = id; return q; }
  if (profile) q.profile = profile;
  if (mode === 'task' && id) { q.task = id; if (worktree) q.worktree = 'true'; }
  if (launchContext) q.launchContext = launchContext;
  if (prompt) q.prompt = prompt;
  if (brief) q.brief = brief;
  return q;
}
