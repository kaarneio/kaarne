// SPDX-License-Identifier: AGPL-3.0-or-later
// web/lib/permissionFamilies.js — the adapters behind the ONE permission UI.
//
// A session's transcript pane shows every request that waits for a human in the
// same approve/deny block (views/toolCallBlock.js createPermissionRequestBlock),
// counted by the same header badge, polled by the pane's one existing permission
// tick (orchestratorTranscript.js pollPermissionRequests). What differs between
// the kinds of request lives HERE, in one adapter per FAMILY:
//
//   claude  GET/POST /api/agent-sessions/:id/permission-requests[/:rid/decide]
//           rows in the daemon's table; decisions 'allow' | 'deny'; body {status}
//           (+ updatedInput: the whole edited input, allow only —
//           claudeEditForm below)
//   codex   GET /api/agent-sessions/:id/codex-requests, POST .../:rid/decide
//           Pending requests live in the live
//           Codex adapter, not a table: handle 'codex-approval-<n>', per-request
//           decisions[] (accept | acceptForSession | decline | cancel), a
//           `generation` token every decide must echo, per-kind extras
//           (grant/scope, content), and a 409 for stale / duplicate / wrong
//           generation / no live process — which is NEVER retried.
//
// EXTENSION POINT — a family is {id, label, poll(sessionId), decide(sessionId,
// item, decision, extra)} registered with registerPermissionFamily(id, {label,
// applies({harness, status, isAdmin}), create({api})}). A third family (user-input
// questions from item/tool/requestUserInput) is one more
// registration plus its payload mapping — NOT a second poller, a second panel or a
// second badge: the pane polls every family its session has in the same tick.
//
// Item shape every poll() returns (all but family/requestId/status optional):
//   {family, requestId, status:'pending'|'allow'|'deny', message?,
//    toolName?, toolInput?,                      claude's tool and its input
//    title?, handle?, method?, command?, facts?:[{label,value,mono}], paths?,
//    actions?:[{decision,label,tone,accepting}], form?, readOnly?, note?}   codex
// decide() answers {ok:true, status:'allow'|'deny'} | {ok:false, message, stale?}.
// `stale` = a 409: the request is gone, the pane refreshes at once and never
// re-sends. This module is DOM-free (the block draws it); every value is text the
// agent's side supplied and the block only ever sets it as text.

export const STALE_NOTE = 'This request is no longer pending.';

const GENERIC_ERROR = 'Something went wrong — check your connection and try again.';

// ApiError messages are server-authored and safe; anything else is one generic line.
function errorMessage(e) {
  return e && typeof e.status === 'number' && e.message ? e.message : GENERIC_ERROR;
}

const sessionPath = (sessionId) => `/api/agent-sessions/${encodeURIComponent(sessionId)}`;

// --- claude --------------------------------------------------------------------------

// Claude Code runs a tool with the input the
// permission tool returns, so a human may edit it before allowing. The form model
// (the block draws it, type 'edit'): Bash edits its `command`; any other tool edits
// its whole input as JSON, which must stay an object with exactly the same keys
// (the daemon replaces the whole object and refuses a different key set). An
// unchanged value sends NO updatedInput (a plain allow); Deny never sends one.
// Claude is not told the input changed: the daemon writes a transcript note and the
// decided block shows the original next to what was approved.
export const MAX_UPDATED_INPUT_BYTES = 64 * 1024; // the daemon's kMaxPermissionUpdatedInputBytes

const isPlainObject = (v) => v !== null && typeof v === 'object' && !Array.isArray(v);
const sameJson = (a, b) => {
  if (isPlainObject(a) && isPlainObject(b)) {
    const ka = Object.keys(a);
    return ka.length === Object.keys(b).length && ka.every((k) => Object.hasOwn(b, k) && sameJson(a[k], b[k]));
  }
  if (Array.isArray(a) && Array.isArray(b)) return a.length === b.length && a.every((v, i) => sameJson(v, b[i]));
  return a === b;
};

export function claudeEditForm(toolName, toolInput) {
  if (!isPlainObject(toolInput)) return null;
  const field = toolName === 'Bash' && typeof toolInput.command === 'string' ? 'command' : null;
  const initial = field ? toolInput.command : JSON.stringify(toolInput, null, 2);
  const keys = Object.keys(toolInput);
  const model = {
    type: 'edit',
    field, // 'command' | null (null = the whole input as JSON)
    label: field ? 'Command (edit before allowing)' : 'Input as JSON (edit before allowing)',
    initial,
    value: initial,
    // -> {input: the edited whole input | null when nothing changed} | {error}
    edited() {
      if (model.value === initial) return { input: null };
      let input;
      if (field) {
        if (model.value.trim() === '') return { error: 'The command is empty — type one, Revert, or Deny.' };
        input = { ...toolInput, [field]: model.value };
      } else {
        try { input = JSON.parse(model.value); } catch { return { error: 'The edited input is not valid JSON.' }; }
        if (!isPlainObject(input)) return { error: 'The edited input must be a JSON object.' };
        const editedKeys = Object.keys(input);
        if (editedKeys.length !== keys.length || !keys.every((k) => Object.hasOwn(input, k))) {
          return { error: `Keep exactly the same keys: ${keys.join(', ')}.` };
        }
      }
      if (sameJson(input, toolInput)) return { input: null };
      if (new TextEncoder().encode(JSON.stringify(input)).length > MAX_UPDATED_INPUT_BYTES) {
        return { error: `The edited input is larger than ${MAX_UPDATED_INPUT_BYTES} bytes.` };
      }
      return { input };
    },
    canAccept: () => !model.edited().error,
    labelFor: (decision, label) => (decision === 'allow' && model.edited().input ? 'Allow edited' : label),
    collect(decision) {
      if (decision !== 'allow') return { extra: {} };
      const r = model.edited();
      if (r.error) return { error: r.error };
      return { extra: r.input ? { updatedInput: r.input } : {} };
    },
    reset() { model.value = initial; },
  };
  return model;
}

export function createClaudeFamily({ api }) {
  return {
    id: 'claude',
    async poll(sessionId) {
      // fresh:true — the cadence is shorter than api.js's TTL cache.
      const res = await api.get(`${sessionPath(sessionId)}/permission-requests`, { fresh: true });
      return (res?.permissionRequests ?? []).map((row) => ({
        ...row, family: 'claude', form: row.status === 'pending' ? claudeEditForm(row.toolName, row.toolInput) : null,
      }));
    },
    async decide(sessionId, item, decision, extra = {}) {
      try {
        const updated = await api.post(
          `${sessionPath(sessionId)}/permission-requests/${encodeURIComponent(item.requestId)}/decide`, { ...extra, status: decision });
        return { ok: true, status: updated.status, row: updated };
      } catch (e) {
        return { ok: false, message: errorMessage(e) };
      }
    },
  };
}

// --- codex ---------------------------------------------------------------------------

const ACCEPTING = new Set(['accept', 'acceptForSession']);
const DECISION_ORDER = ['accept', 'acceptForSession', 'decline', 'cancel'];
const DECISION_UI = {
  accept: { label: 'Accept', tone: 'primary', accepting: true, title: 'Let Codex do this once' },
  acceptForSession: { label: 'Accept for session', tone: 'primary', accepting: true, title: 'Let Codex do this, and the same again for the rest of the session' },
  decline: { label: 'Decline', tone: 'danger', accepting: false, title: 'Refuse — Codex is told no and carries on' },
  cancel: { label: 'Cancel', tone: 'danger', accepting: false, title: 'Refuse and interrupt the turn' },
};

// Codex has NO edit-before-approve — its approval reply carries a
// decision only (no modified command), so a Codex command cannot be run edited.
// What it gets instead is a DIFFERENT, WEAKER feature, labelled so: decline, then
// send the human's text as an ordinary follow-up message through the existing
// messages route. Dashboard-only; the decide body is the plain {decision:'decline'}.
export const DECLINE_AND_TELL = 'declineAndTell';
const DECLINE_AND_TELL_ACTION = {
  decision: DECLINE_AND_TELL, label: 'Decline and tell the agent…', tone: 'danger', accepting: false,
  title: 'Not an edit: Codex cannot run a changed command. This declines, then sends your text as a follow-up message.',
};

function declineAndTellForm() {
  const name = 'tell the agent (sent after a decline)';
  const model = {
    type: 'fields',
    names: [name],
    values: {},
    canAccept: () => true,
    collect: (decision) => {
      if (decision !== DECLINE_AND_TELL) return { extra: {} };
      const said = String(model.values[name] ?? '').trim();
      if (!said) return { error: 'Type what to tell the agent, or just Decline.' };
      return { extra: { followUp: said } };
    },
  };
  return model;
}

const text = (v) => (typeof v === 'string' && v !== '' ? v : null);
const fact = (label, value, mono = true) => (text(value) ? { label, value, mono } : null);

// The buttons: what decisions[] lists, in canonical order, restricted to the four
// the decide route knows. A payload with no list falls back to accept/decline.
export function codexActions(request) {
  const listed = Array.isArray(request?.decisions) ? request.decisions : null;
  const names = listed === null ? ['accept', 'decline'] : DECISION_ORDER.filter((d) => listed.includes(d));
  return names.map((decision) => ({ decision, ...DECISION_UI[decision] }));
}

// Form models: what an answer needs beyond the decision. The block draws the
// inputs from `type` and writes into the model; canAccept() gates the accepting
// buttons, collect(decision) -> {extra} | {error} builds the POST's extra fields.
function grantsForm(request) {
  const grants = Array.isArray(request.grants) ? request.grants : [];
  const scopes = Array.isArray(request.scopes) && request.scopes.length ? request.scopes : ['turn', 'session'];
  const model = {
    type: 'grants',
    options: grants.map((g) => ({ key: String(g.key), label: `${g.kind ?? ''} ${g.value ?? ''}`.trim() || String(g.key) })),
    scopes,
    selected: new Set(), // nothing is ticked for the user
    scope: 'turn',
    canAccept: () => model.selected.size > 0,
    collect: (decision) => {
      if (!ACCEPTING.has(decision)) return { extra: {} };
      if (model.selected.size === 0) return { error: 'Tick at least one grant to accept, or decline.' };
      return { extra: { grant: [...model.selected], scope: model.scope } };
    },
  };
  return model;
}

function fieldsForm(request) {
  const names = Array.isArray(request.fields) ? request.fields.filter((n) => typeof n === 'string' && n) : [];
  const model = {
    type: 'fields', // the payload names the fields only (no types, no choices): text inputs
    names,
    values: {},
    canAccept: () => true,
    collect: (decision) => {
      if (decision !== 'accept') return { extra: {} };
      const content = {};
      for (const [k, v] of Object.entries(model.values)) if (v !== '') content[k] = v;
      return { extra: { content } };
    },
  };
  return model;
}

// The payload mapping, one branch per request kind. A kind with none is drawn
// read-only by the block (visible, no buttons): never hide what the server holds.
// userInput (questions) is such a kind until its own mapping lands.
function mapCodexRequest(r) {
  const base = {
    family: 'codex', requestId: r.requestId, status: 'pending', kind: r.kind, handle: r.requestId,
    method: text(r.method), actions: codexActions(r),
  };
  const why = fact('why', r.reason, false);
  switch (r.kind) {
    case 'command':
      return { ...base, title: 'Codex asks to run a command', command: text(r.command),
        facts: [fact('in', r.cwd), fact('kind', r.commandKind), why].filter(Boolean),
        ...(base.actions.some((a) => a.decision === 'decline')
          ? { actions: [...base.actions, DECLINE_AND_TELL_ACTION], form: declineAndTellForm() }
          : {}) };
    case 'fileChange':
      return { ...base, title: 'Codex asks to change files',
        paths: Array.isArray(r.paths) ? r.paths.filter((p) => typeof p === 'string' && p) : [],
        facts: [fact('grant root', r.grantRoot), why].filter(Boolean) };
    case 'permissions':
      return { ...base, title: 'Codex asks for more permissions', form: grantsForm(r),
        facts: [fact('in', r.cwd), why].filter(Boolean) };
    case 'elicitation':
      return { ...base, title: 'Codex relays a question from an MCP server',
        form: r.mode === 'url' ? null : fieldsForm(r),
        facts: [fact('server', r.mcpServer), fact('tool', r.toolTitle), fact('message', r.message, false),
          r.mode === 'url' ? fact('url', r.url) : null, why].filter(Boolean),
        note: r.mode === 'url' ? 'Open this address yourself if you trust it; Accept only tells Codex you did.' : null };
    default:
      return { ...base, title: `Codex request (${r.kind ?? 'unknown kind'})`, readOnly: true, actions: [],
        facts: [why].filter(Boolean), note: 'This kind of request cannot be answered from the dashboard yet.' };
  }
}

// One adapter per pane: it remembers the adapter generation the last poll saw.
export function createCodexFamily({ api }) {
  let generation = null;
  return {
    id: 'codex',
    async poll(sessionId) {
      const res = await api.get(`${sessionPath(sessionId)}/codex-requests`, { fresh: true });
      const live = res?.live === true && typeof res.generation === 'string' && res.generation !== '';
      generation = live ? res.generation : null;
      if (!live) return [];
      return (Array.isArray(res.requests) ? res.requests : [])
        .filter((r) => r && typeof r.requestId === 'string' && r.requestId)
        .map(mapCodexRequest);
    },
    async decide(sessionId, item, decision, extra = {}) {
      // No generation held = no live process known: nothing to answer, nothing sent.
      if (!generation) return { ok: false, stale: true, message: STALE_NOTE };
      // Decline-and-tell: the wire decision is a plain decline; the
      // follow-up text goes out after it, as an ordinary message.
      const { followUp, ...rest } = extra;
      const tell = decision === DECLINE_AND_TELL;
      try {
        await api.post(`${sessionPath(sessionId)}/codex-requests/${encodeURIComponent(item.requestId)}/decide`,
          { ...rest, decision: tell ? 'decline' : decision, generation });
      } catch (e) {
        if (e && e.status === 409) return { ok: false, stale: true, message: STALE_NOTE };
        return { ok: false, message: errorMessage(e) };
      }
      if (tell && followUp) {
        try {
          await api.post(`${sessionPath(sessionId)}/messages`, { text: followUp });
        } catch (e) {
          return { ok: true, status: 'deny', row: { message: `Declined, but the follow-up was not sent: ${errorMessage(e)}` } };
        }
        return { ok: true, status: 'deny', row: { message: 'Declined; your follow-up was sent to the agent.' } };
      }
      return { ok: true, status: ACCEPTING.has(decision) ? 'allow' : 'deny' };
    },
  };
}

// --- the registry -----------------------------------------------------------------------

const REGISTRY = new Map();

export function registerPermissionFamily(id, def) {
  REGISTRY.set(id, def);
}

registerPermissionFamily('claude', { label: 'Claude', applies: () => true, create: createClaudeFamily });
// Codex: only for a Codex-harness session with a live process, and only for an
// admin (the GET is authed() but every answer is require_admin). A Claude
// session, an exited one or a non-admin makes no codex-requests call at all.
registerPermissionFamily('codex', {
  label: 'Codex',
  applies: ({ harness, status, isAdmin }) => isAdmin === true && String(harness ?? '').trim().toLowerCase() === 'codex' && status === 'running',
  create: createCodexFamily,
});

// The adapters a pane polls for this session, in registry order (claude first).
export function permissionFamiliesFor({ harness, status, isAdmin, api }) {
  return [...REGISTRY.values()].filter((def) => def.applies({ harness, status, isAdmin })).map((def) => def.create({ api }));
}

export function familyLabel(id) {
  return REGISTRY.get(id)?.label ?? String(id);
}

// {total, by:{claude:n, codex:n}} over entries shaped {family, status}.
export function splitPending(entries) {
  const by = {};
  let total = 0;
  for (const e of entries) {
    if (e?.status !== 'pending') continue;
    total += 1;
    by[e.family] = (by[e.family] ?? 0) + 1;
  }
  return { total, by };
}

// "2 Claude · 1 Codex" — the tooltip split (only the families with something pending).
export function splitText(by) {
  return Object.entries(by ?? {}).filter(([, n]) => n > 0).map(([id, n]) => `${n} ${familyLabel(id)}`).join(' · ');
}
