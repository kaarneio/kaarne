// SPDX-License-Identifier: AGPL-3.0-or-later
// The tool-call block: one `tool_use` / `tool_result`
// pair rendered inline in the transcript (Kepler screenshot decomposition:
// "tool name header, status chip, collapsible pretty-printed INPUT and
// OUTPUT... needs the streaming mode (a block opens pending, resolves on
// result)").
//
// Lifecycle state (name/input/status/output) lives in the CALLER's own map
// (orchestratorTranscript.js's `toolCalls`, keyed by the tool_use id), not
// here — this module only owns turning one snapshot of that state into DOM.
// That split matters because createStreamingMarkdown() destroys and rebuilds
// its own container every flush (its own documented tradeoff, markdown.js);
// a tool-call block is never inside that container, it's a sibling node
// appended once by the caller and then patched in place via update(), so
// this block's own <details> open/closed state survives every re-flush of
// the surrounding markdown untouched — nobody ever replaceChildren()s this
// node itself.

import { el, badge, replace, icon, parseServerTime } from '../dom.js';
import { renderDiff } from '../render/diff.js';
import { highlightText } from '../render/highlight.js';

// Edit/MultiEdit's own tool_use input already
// carries old_string/new_string (no fetch, no git backend), so this maps a
// file_path extension to one of render/highlight.js's own registered
// languages for per-line coloring; an unmapped/missing extension leaves
// renderDiff's own language-omitted fallback (plain text lines) alone.
const LANGUAGE_BY_EXTENSION = {
  py: 'python',
  cpp: 'cpp', cc: 'cpp', cxx: 'cpp', h: 'cpp', hpp: 'cpp', hh: 'cpp',
  js: 'javascript', mjs: 'javascript', jsx: 'javascript',
  sql: 'sql',
};

function inferLanguage(filePath) {
  if (typeof filePath !== 'string') return undefined;
  const dot = filePath.lastIndexOf('.');
  if (dot < 0) return undefined;
  return LANGUAGE_BY_EXTENSION[filePath.slice(dot + 1).toLowerCase()];
}

function prettyPrint(value) {
  if (value == null) return '';
  if (typeof value === 'string') return value;
  try {
    return JSON.stringify(value, null, 2);
  } catch {
    return String(value);
  }
}

// tool_result content is documented (Messages API content-block shape) as
// either a plain string OR an array of content blocks (`{type:"text",
// text}` at minimum; other block types are possible but unconfirmed here —
// see this file's own header + the plan's report on what was verified vs.
// inferred). Falls back to raw JSON for anything else so nothing is ever
// silently dropped.
//
// Exported so orchestratorTranscript.js can
// reuse the SAME string-or-blocks unwrapping when it goes looking for a
// wait tool_result's own JSON payload (reason=="message") — one place
// that knows this shape, not two independent guesses at it.
export function formatResultContent(content) {
  if (typeof content === 'string') return content;
  if (Array.isArray(content)) {
    const text = content
      .map((block) => (block && block.type === 'text' && typeof block.text === 'string') ? block.text : null)
      .filter((t) => t != null)
      .join('\n');
    if (text) return text;
  }
  return prettyPrint(content);
}

// The Claude Code CLI relay only ever surfaces a sub-agent
// spawn as an opaque tool_use/tool_result pair named "Task" (its own name
// for the tool) or "Agent" (an alternate name some future harness might
// use) -- no nested intermediate events flow through today.
// Exported so both this block's own distinct rendering and orchestratorTranscript.js's composer roster read
// the identical vocabulary instead of each guessing their own.
export const AGENT_TOOL_NAMES = new Set(['Task', 'Agent']);

export function agentLabel(input) {
  if (input && typeof input === 'object') {
    if (typeof input.description === 'string' && input.description) return input.description;
    if (typeof input.subagent_type === 'string' && input.subagent_type) return input.subagent_type;
    if (typeof input.prompt === 'string' && input.prompt) return input.prompt.slice(0, 60);
  }
  return 'Agent';
}

// Exported so the composer's sub-agent roster can show
// the identical pending/completed/error/no-result vocabulary this block
// uses, rather than inventing a second status-to-badge mapping.
export function statusBadge(status) {
  if (status === 'completed') return badge('good', 'completed');
  if (status === 'error') return badge('critical', 'error');
  // Turn (or session) ended before a matching tool_result ever arrived --
  // an honest third outcome, not a stuck spinner and not silently folded
  // into "completed".
  if (status === 'no_result') return badge('neutral', 'no result');
  return badge('info', 'pending');
}

// Collapsed by default (`open` left unset) -- a transcript with several
// tool calls reads as noise if every INPUT/OUTPUT starts expanded; a human
// who wants to inspect one opens it deliberately.
function collapsible(labelText, bodyText) {
  return el('details', { class: 'tool-call-section' },
    el('summary', {}, labelText),
    el('pre', { class: 'tool-call-body mono' }, bodyText));
}

// The inline
// annotation: this block's own tool_call row (joined by tool_use_id, exact
// match, not a guess -- see Schema.cpp's own v70 migration comment), shown
// as started-at clock time plus duration once the call completes. The
// transcript stream itself carries no per-block timestamp at all, so this is the ONLY place that time/duration
// data can come from -- `ann` is `null` until orchestratorTranscript.js's
// own per-session tool-calls poll (the existing fetch, no new one) resolves
// and finds a row whose toolUseId matches this block's own id; a block
// rendered before that first tick simply shows nothing yet, same "honest
// absence" posture the rest of this module already uses for e.g. no_result.
//
// LONG_WAIT_THRESHOLD_MS: the exact number is an implementation detail.
// 30s is used here: the tool calls this dashboard
// actually renders (Read/Grep/Edit/orchestrator/Bash, per this file's own
// LANGUAGE_BY_EXTENSION/AGENT_TOOL_NAMES neighbors) normally resolve in
// well under a second to a few seconds, so a full half-minute comfortably
// separates "a slow but ordinary call" from "something is plausibly stuck
// or waiting on a human/network," without real timing data to tune it
// against instead.
const LONG_WAIT_THRESHOLD_MS = 30000;

function fmtAnnotationDuration(ms) {
  if (ms < 1000) return `${ms}ms`;
  return `${(ms / 1000).toFixed(ms < 10000 ? 1 : 0)}s`;
}

// Wall-clock time only (not a date) -- this annotation sits inline next to
// a tool call that already lives at a fixed position in today's transcript;
// a full date would be redundant noise for the overwhelmingly common case
// of reading a session the same day it ran, and dom.js's own fmtDateTime/
// fmtAgo are both tuned for a summary CARD (the tool-calls table), not an inline,
// space-constrained annotation repeated once per tool call.
function fmtAnnotationClock(iso) {
  if (!iso) return null;
  // Same bare-timestamp bug class as fmtAgo
  // (dom.js): a raw `new Date(iso)` on a bare SQLite "YYYY-MM-DD HH:MM:SS"
  // string gets reinterpreted as LOCAL time, not UTC. parseServerTime
  // enforces the Z-suffixed/offset-bearing contract the server now always
  // emits, warning (never throwing -- see its own dom.js comment on why)
  // and returning null on a bad value — this renders nothing (same "never
  // a broken/blank timestamp string" contract this function's own caller
  // comment already documents) rather than a silently-wrong clock.
  const ms = parseServerTime(iso);
  if (ms == null) return null;
  return new Date(ms).toLocaleTimeString('en-US', { hour: 'numeric', minute: '2-digit', second: '2-digit' });
}

// `ann`: { startedAt, durationMs } | null -- durationMs is null/undefined
// while the row is still in flight (ToolCallStore's own NULL-means-pending
// convention, carried through ApiRoutes.cpp's JSON as `durationMs: null`).
// Returns null (renders nothing) when there's no annotation yet, or its own
// startedAt fails to parse -- never a broken/blank timestamp string.
function renderAnnotation(ann) {
  if (!ann) return null;
  const clock = fmtAnnotationClock(ann.startedAt);
  if (!clock) return null;
  const longWait = ann.durationMs != null && ann.durationMs > LONG_WAIT_THRESHOLD_MS;
  const text = ann.durationMs != null ? `${clock} · ${fmtAnnotationDuration(ann.durationMs)}` : clock;
  return el('span', { class: 'tool-call-annotation' }, text, longWait ? badge('warning', 'long wait') : null);
}

function filePathLine(filePath) {
  return typeof filePath === 'string' ? el('div', { class: 'tool-call-file-path mono' }, filePath) : null;
}

// Edit calls get a real diff instead of raw
// prettyPrint()'d JSON; MultiEdit gets one diff block per edit entry (same
// file, same inferred language, applied top to bottom); Write has no old
// side in the tool_use itself (no git backend, no fetch — the plan's own
// grounding note) so v1 renders its content as highlighted code, NOT a
// diff. Every other tool name falls through to the original prettyPrint
// behavior, byte-for-byte.
function inputSectionFor(state) {
  const input = state.input;
  if (state.name === 'Edit' && input && typeof input.old_string === 'string' && typeof input.new_string === 'string') {
    return el('details', { class: 'tool-call-section' },
      el('summary', {}, 'Input'),
      filePathLine(input.file_path),
      renderDiff(input.old_string, input.new_string, { language: inferLanguage(input.file_path) }));
  }
  if (state.name === 'MultiEdit' && input && Array.isArray(input.edits) && input.edits.length &&
      input.edits.every((e) => e && typeof e.old_string === 'string' && typeof e.new_string === 'string')) {
    const language = inferLanguage(input.file_path);
    return el('details', { class: 'tool-call-section' },
      el('summary', {}, 'Input'),
      filePathLine(input.file_path),
      input.edits.map((e) => renderDiff(e.old_string, e.new_string, { language })));
  }
  if (state.name === 'Write' && input && typeof input.content === 'string') {
    const language = inferLanguage(input.file_path);
    const highlighted = language ? highlightText(input.content, language) : null;
    return el('details', { class: 'tool-call-section' },
      el('summary', {}, 'Input'),
      filePathLine(input.file_path),
      el('pre', { class: 'tool-call-body mono' }, el('code', {}, highlighted || input.content)));
  }
  return collapsible('Input', prettyPrint(input));
}

// state: { name, input, status, output, annotation? } -- status one of
// 'pending' | 'completed' | 'error' | 'no_result'. `annotation`
// is `{ startedAt, durationMs } | null | undefined` -- see
// renderAnnotation's own comment above for what it means and where it
// comes from; omitted/undefined is identical to null (no annotation yet).
// Returns { element, update(nextState), setAnnotation(ann) }. update()
// patches the existing header badge and swaps only the output section's
// content, so an operator who has OUTPUT open when the result lands
// doesn't get slammed shut mid-read (input is static from the start, so
// it's built once). setAnnotation() is separate from update() because the
// two arrive on independent schedules -- status/output come from the live
// transcript stream the instant they happen, the annotation from the
// periodic per-session tool-calls poll (no new fetch, no new cadence) --
// a block already resolved by the transcript can still be waiting on its
// first annotation tick, and a still-pending block can already have one
// (its started_at, at least) well before its tool_result ever arrives.
export function createToolCallBlock(state) {
  // Distinct chrome for a sub-agent spawn: an agent icon
  // and a "Sub-agent: <description>" label instead of the generic tool-name
  // header, so a Task call reads as "something else is working" rather
  // than just another tool in the list -- pending-only in scope, i.e. this
  // is a different LOOK for the same pending/resolved lifecycle every other
  // tool-call block already has, not a live feed of the sub-agent's own
  // intermediate steps (that data doesn't reach the frontend at all today).
  const isAgent = AGENT_TOOL_NAMES.has(state.name);
  const statusSlot = el('span', { class: 'tool-call-status' });
  const annotationSlot = el('span', { class: 'tool-call-annotation-slot' });
  const header = el('div', { class: 'tool-call-header' + (isAgent ? ' tool-call-header-agent' : '') },
    icon(isAgent ? 'group' : 'code'),
    el('span', { class: 'tool-call-name mono' }, isAgent ? `Sub-agent: ${agentLabel(state.input)}` : (state.name || '(unnamed tool)')),
    statusSlot,
    annotationSlot);
  const inputSection = inputSectionFor(state);
  const outputSlot = el('div', { class: 'tool-call-output-slot' });
  const element = el('div', { class: 'tool-call-block' }, header, inputSection, outputSlot);

  function update(next) {
    replace(statusSlot, statusBadge(next.status));
    if (next.status === 'pending') {
      replace(outputSlot);
      return;
    }
    const label = next.status === 'no_result' ? 'Output' : next.status === 'error' ? 'Output (error)' : 'Output';
    const text = next.status === 'no_result'
      ? '(turn ended before this tool call returned a result)'
      : formatResultContent(next.output);
    replace(outputSlot, collapsible(label, text));
  }

  function setAnnotation(ann) {
    replace(annotationSlot, renderAnnotation(ann));
  }

  update(state);
  if (state.annotation) setAnnotation(state.annotation);
  return { element, update, setAnnotation };
}

// The permission_prompt MCP tool
// writes a 'pending' row when a spawned session's own CLI
// wants to run something its permission mode won't silently allow; the
// dashboard-facing route (GET/POST .../permission-requests[/:id/decide],
// ApiRoutes.cpp) is how this block discovers and answers one. Unlike
// createToolCallBlock above, this ISN'T part of the stream-json NDJSON
// feed at all — the caller (orchestratorTranscript.js) polls the GET
// route on its own cadence and renders/updates this block from that,
// not from dispatchEvents. `state`: { requestId, toolName, toolInput,
// status: 'pending'|'allow'|'deny', message }. `onDecide(status)` fires
// on a button click with 'allow'|'deny' — the caller owns the actual
// POST (and any auth-failure handling); this module only renders
// whatever state it's given, same "state lives in the caller" split
// createToolCallBlock's own header comment describes.
export function permissionStatusBadge(status) {
  if (status === 'allow') return badge('good', 'allowed');
  if (status === 'deny') return badge('critical', 'denied');
  if (status === 'gone') return badge('neutral', 'no longer pending');
  return badge('info', 'awaiting your decision');
}

// One block for EVERY family of request that waits for a human (Claude's
// permission_prompt rows and Codex's app-server approvals, web/lib/permissionFamilies.js).
// Without anything else in `state` it is exactly the Claude block: the tool name, its
// input, Allow / Deny. A family adds, all optional and all DISPLAY DATA (text only):
//   title                 header text (default "Permission requested: <toolName>")
//   handle, method        small mono labels next to the title (Codex: codex-approval-7)
//   command               the thing to run, shown as is (the daemon already redacted it)
//   facts [{label,value,mono}], paths [string]     read-only lines under it
//   note                  one muted line
//   actions [{decision,label,tone,accepting,title}] the buttons (default allow/deny)
//   form                  {type:'grants'|'fields', ...model} inputs the answer needs; the
//                         block draws them, writes into the model and gates the
//                         `accepting` buttons on form.canAccept()
//   readOnly              no buttons at all (a kind the dashboard cannot answer yet)
//   form type 'edit'      (Claude) the input edited before allowing;
//                         the Allow button reads "Allow edited" while it differs
//   updatedInput          (decided Claude rows) the edited input that was approved,
//                         shown under the original Input once decided
// `onDecide(decision)` gets the clicked action's decision. update(next) merges over
// the first state, so a caller may pass just {status, message}.
export function createPermissionRequestBlock(state, { onDecide }) {
  let cur = { ...state };
  const statusSlot = el('span', { class: 'tool-call-status' });
  const header = el('div', { class: 'tool-call-header' },
    icon('warning'),
    el('span', { class: 'tool-call-name mono' }, state.title ?? `Permission requested: ${state.toolName || '(unnamed tool)'}`),
    state.handle ? el('span', { class: 'muted mono permission-handle' }, state.handle) : null,
    state.method ? el('span', { class: 'muted mono permission-method' }, state.method) : null,
    statusSlot);
  const inputSection = state.toolInput !== undefined || !state.title ? collapsible('Input', prettyPrint(state.toolInput)) : null;
  const detail = detailNodes(state);
  // The form lives in its own slot: once the request is decided it is replaced by
  // what was approved, so no stale input stays editable.
  const formSlot = el('div', { class: 'permission-form' }, ...(state.form ? formControls(state.form, () => paintActions()) : []));
  const actionSlot = el('div', { class: 'tool-call-output-slot' });
  const element = el('div', { class: 'tool-call-block' }, header, inputSection, detail, formSlot, actionSlot);

  function paintActions() {
    const allowed = cur.form?.canAccept ? cur.form.canAccept() : true;
    const buttons = (cur.actions ?? DEFAULT_ACTIONS).map((a) => {
      const btn = el('button', {
        class: `btn btn-small ${a.tone === 'primary' ? 'btn-primary' : a.tone === 'danger' ? 'btn-danger' : ''}`.trim(),
        type: 'button', 'data-decision': a.decision, title: a.title ?? null,
        disabled: a.accepting === true && !allowed,
      }, cur.form?.labelFor ? cur.form.labelFor(a.decision, a.label) : a.label);
      btn.addEventListener('click', () => {
        for (const b of buttons) b.disabled = true;
        onDecide?.(a.decision);
      });
      return btn;
    });
    replace(actionSlot, cur.message ? el('div', { class: 'tool-call-body mono' }, cur.message) : null,
      buttons.length ? el('div', { class: 'actions' }, ...buttons) : null);
  }

  function update(next) {
    cur = { ...cur, ...next };
    replace(statusSlot, permissionStatusBadge(cur.status));
    if (cur.status !== 'pending') {
      replace(formSlot, approvedNodes(cur));
      replace(actionSlot, cur.message ? el('div', { class: 'tool-call-body mono' }, cur.message) : null);
      return;
    }
    paintActions();
  }

  update(state);
  return { element, update };
}

const DEFAULT_ACTIONS = [
  { decision: 'allow', label: 'Allow', tone: 'primary', accepting: false },
  { decision: 'deny', label: 'Deny', tone: 'danger', accepting: false },
];

// The read-only part of a family's block (nothing here is ever HTML).
function detailNodes(state) {
  const parts = [];
  if (state.command) parts.push(el('pre', { class: 'tool-call-body mono permission-command' }, state.command));
  for (const f of state.facts ?? []) {
    parts.push(el('p', { class: 'permission-fact' },
      el('span', { class: 'muted' }, `${f.label} `),
      el('span', { class: f.mono === false ? '' : 'mono' }, f.value)));
  }
  if (Array.isArray(state.paths) && state.paths.length) {
    parts.push(el('ul', { class: 'permission-paths mono' }, ...state.paths.map((p) => el('li', {}, p))));
  }
  if (state.note) parts.push(el('p', { class: 'muted permission-note' }, state.note));
  return parts.length ? el('div', { class: 'permission-detail' }, ...parts) : null;
}

// A request allowed with an EDITED input says
// so once decided — the "Input" section above stays the original, this is what was
// actually approved (and run). The agent is not told, so the block must.
function approvedNodes(state) {
  if (state.status !== 'allow' || state.updatedInput == null) return null;
  const approved = el('details', { class: 'tool-call-section permission-approved', open: true },
    el('summary', {}, 'Approved input (edited before allowing — the agent was not told)'),
    el('pre', { class: 'tool-call-body mono' }, prettyPrint(state.updatedInput)));
  return [badge('warning', 'edited'), approved];
}

// The edit control of a Claude request (lib/permissionFamilies.js claudeEditForm):
// one textarea (Bash: the command; otherwise the whole input as JSON), a live error
// line and Revert. Writes into the model; `changed` repaints the buttons, whose
// Allow becomes "Allow edited" while the value differs from the original.
function editControls(form, changed) {
  const error = el('p', { class: 'permission-edit-error', role: 'status' });
  const paintError = () => replace(error, form.edited().error ?? null);
  const area = el('textarea', {
    class: 'mono permission-edit', 'data-edit-field': form.field ?? 'input', rows: form.field ? 3 : 8, spellcheck: 'false',
    value: form.value,
    oninput: (ev) => { form.value = ev?.target?.value ?? ''; paintError(); changed(); },
  });
  const revert = el('button', {
    class: 'btn btn-small', type: 'button', 'data-edit-revert': 'true',
    onclick: () => { form.reset(); area.value = form.value; paintError(); changed(); },
  }, 'Revert');
  return [el('label', { class: 'permission-field permission-edit-field' }, el('span', { class: 'muted' }, form.label), area),
    el('div', { class: 'actions' }, revert), error];
}

// The inputs of a family's form model; `changed` re-evaluates the buttons.
function formControls(form, changed) {
  if (form.type === 'edit') return editControls(form, changed);
  if (form.type === 'grants') {
    const items = form.options.map((o) => el('li', {},
      el('label', {},
        el('input', {
          type: 'checkbox', 'data-grant': o.key, checked: form.selected.has(o.key),
          onchange: (ev) => {
            if (ev?.target?.checked) form.selected.add(o.key); else form.selected.delete(o.key);
            changed();
          },
        }),
        ' ', el('span', { class: 'mono' }, o.label))));
    return [
      el('ul', { class: 'permission-grants' }, ...items),
      el('label', { class: 'permission-scope' }, 'For ',
        el('select', {
          'data-scope': 'true',
          onchange: (ev) => { form.scope = ev?.target?.value ?? 'turn'; changed(); },
        }, ...form.scopes.map((s) => el('option', { value: s, selected: form.scope === s }, s === 'session' ? 'the session' : 'this turn')))),
    ];
  }
  if (form.type === 'fields') {
    return form.names.map((name) => el('label', { class: 'permission-field' },
      el('span', { class: 'muted' }, `${name} `),
      el('input', {
        type: 'text', class: 'mono', 'data-field': name, value: form.values[name] ?? '',
        oninput: (ev) => { form.values[name] = ev?.target?.value ?? ''; changed(); },
      })));
  }
  return [];
}
