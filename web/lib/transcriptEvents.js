// SPDX-License-Identifier: AGPL-3.0-or-later
// The web
// mirror of src/kaarne/Storage/TranscriptEvents: ONE reader for persisted
// transcript lines, two decoders into one event list.
//   - a line WITHOUT a top-level `kaarne_event` field is Claude stream-json
//     (claude-code's stdout plus the Kaarne-native lines, whose stored type names keep the old prefix, and the
//     Claude-shaped lines the Codex adapter wrote before the harness-neutral schema,
//     still in older transcripts) — parsed exactly as
//     views/orchestratorTranscript.js always did (moved here verbatim);
//   - a line WITH `kaarne_event` is the harness-neutral schema:
//     version 1 maps each kind onto the same event kinds the pane already renders; any
//     other version, an unknown kind or a missing required field becomes
//     { kind: 'unknown_event', reason, version, raw } — shown raw, never
//     guessed at.
// DOM-free: views/orchestratorTranscript.js re-exports parseTranscriptEvents
// and isTurnEndLine, so the pane, m/ask.js and every existing test keep
// importing them from there.

export const KAARNE_EVENT_VERSION = 1;
// A real key only: inside a JSON string value the closing quote is escaped.
const KAARNE_EVENT_MARKER = '"kaarne_event"';

function isKaarneEventObject(obj) {
  return obj !== null && typeof obj === 'object' && !Array.isArray(obj) && Object.hasOwn(obj, 'kaarne_event');
}

// Mirrors TranscriptEvents::turn_end_closes_turn for a kaarne_event line.
// EVERY turn_end
// ends (and counts) a turn like a Claude `result`, whatever its outcome
// (success / error / interrupted); the outcome is kept apart, never in the
// count. A turn_end with no recognised outcome is not a turn_end at all (it
// decodes to unknown_event), so it closes nothing.
const TURN_OUTCOMES = new Set(['success', 'error', 'interrupted']);
function kaarneTurnEndCloses(obj) {
  return obj.kaarne_event === KAARNE_EVENT_VERSION && obj.kind === 'turn_end' && TURN_OUTCOMES.has(obj.outcome);
}

function harnessLabel(obj) {
  return obj.harness === 'codex' ? 'Codex' : 'Harness';
}

function unknownEvent(obj, line, reason) {
  return [{ kind: 'unknown_event', reason, version: Number.isInteger(obj.kaarne_event) ? obj.kaarne_event : null, raw: line }];
}

// What the pane shows for an unknown_event: the raw line, bounded.
export function unknownEventMessage(ev) {
  const version = ev.version != null ? `kaarne_event ${ev.version}, ` : '';
  const raw = typeof ev.raw === 'string' && ev.raw.length > 300 ? `${ev.raw.slice(0, 300)}…` : ev.raw;
  return `Unrecognised transcript line (${version}${ev.reason}): ${raw}`;
}

// kaarne_event v1 -> the pane's event kinds (see parseTranscriptEvents).
function kaarneEvents(obj, line) {
  if (obj.kaarne_event !== KAARNE_EVENT_VERSION) return unknownEvent(obj, line, 'unknown_version');
  if (typeof obj.kind !== 'string') return unknownEvent(obj, line, 'missing_field');
  const str = (v) => (typeof v === 'string' ? v : '');
  switch (obj.kind) {
    case 'text':
      if (typeof obj.text !== 'string') return unknownEvent(obj, line, 'missing_field');
      if (obj.role === 'user') return [{ kind: 'user_message', text: obj.text, author: '', images: [], attachments: [] }];
      return obj.text ? [{ kind: 'text', text: obj.text }] : [];
    case 'tool_call':
      if (typeof obj.id !== 'string' || typeof obj.name !== 'string') return unknownEvent(obj, line, 'missing_field');
      return [{ kind: 'tool_use', id: obj.id, name: obj.name, input: obj.input }];
    case 'tool_result':
      if (typeof obj.id !== 'string') return unknownEvent(obj, line, 'missing_field');
      return [{
        kind: 'tool_result',
        id: obj.id,
        isError: obj.is_error === true,
        // The text-content shape a Claude-shaped Codex tool_result carries.
        content: typeof obj.text === 'string' ? [{ type: 'text', text: obj.text }] : undefined,
        rawResult: undefined,
      }];
    case 'usage': {
      const n = (v) => (Number.isFinite(v) ? v : 0);
      const events = [{
        kind: 'usage',
        usage: {
          input_tokens: n(obj.input_uncached),
          cache_creation_input_tokens: n(obj.cache_write),
          cache_read_input_tokens: n(obj.cache_read),
          output_tokens: n(obj.output),
        },
      }];
      if (Number.isFinite(obj.context_window)) events.push({ kind: 'context_window', contextWindow: obj.context_window });
      return events;
    }
    case 'turn_end': {
      if (!TURN_OUTCOMES.has(obj.outcome)) {
        return unknownEvent(obj, line, typeof obj.outcome === 'string' ? 'unknown_outcome' : 'missing_field');
      }
      // The answer is the turn's final text, already shown as a text event:
      // the pane appends it only when it is not (no duplicate final text).
      const end = typeof obj.answer === 'string' ? [{ kind: 'turn_end', text: obj.answer }] : [];
      if (obj.outcome !== 'error') return end;
      // An error outcome is the failure notice AND the turn's end.
      const message = typeof obj.error?.message === 'string' ? obj.error.message : 'no error text';
      return [{ kind: 'relay_gap', message: `${harnessLabel(obj)} turn failed: ${message}` }, ...end];
    }
    case 'error': {
      const message = typeof obj.message === 'string' ? obj.message : 'no error text';
      const what = obj.scope === 'turn' ? 'turn failed' : 'error';
      return [{ kind: 'relay_gap', message: `${harnessLabel(obj)} ${what}: ${message}` }];
    }
    case 'note':
      // Rendered by the pane as an info note (contextMarkerParts
      // in views/orchestratorTranscript.js). Only a kaarne_event line is a
      // harness note (no Claude-shaped note line is read).
      return [{ kind: 'harness_note', subtype: str(obj.subtype), itemType: str(obj.item_type), message: str(obj.message) }];
    default:
      return unknownEvent(obj, line, 'unknown_kind');
  }
}

const TURN_END_MARKER = '"type":"result"';

// A slash command (/compact, /clear) sent
// on stdin ends with a zero-turn "type":"result" line carrying
// "local_command" (verified against claude-code 2.1.282). It is not a
// model turn, so the turn counter skips it. Both substrings only match a
// real key: inside a JSON string value the closing quote is escaped.
const LOCAL_COMMAND_MARKER = '"local_command":';
// A kaarne_event line (the field at top level) ends a
// turn when its turn_end ends one; every other line keeps the marker test.
export function isTurnEndLine(line) {
  if (line.includes(KAARNE_EVENT_MARKER)) {
    let obj;
    try { obj = JSON.parse(line); } catch { obj = null; }
    if (isKaarneEventObject(obj)) return kaarneTurnEndCloses(obj);
  }
  return line.includes(TURN_END_MARKER) && !line.includes(LOCAL_COMMAND_MARKER);
}

function finiteOrNull(value) {
  return Number.isFinite(value) ? value : null;
}

// The harness's compaction boundary, in either casing: the
// stream-json stdout Kaarne stores (compact_metadata.pre_tokens/post_tokens)
// or the harness's own .jsonl (compactMetadata.preTokens/postTokens).
function compactBoundaryEvent(obj) {
  const snake = obj.compact_metadata && typeof obj.compact_metadata === 'object' ? obj.compact_metadata : null;
  const camel = obj.compactMetadata && typeof obj.compactMetadata === 'object' ? obj.compactMetadata : null;
  const meta = snake ?? camel;
  return {
    kind: 'compact_boundary',
    preTokens: finiteOrNull(snake ? snake.pre_tokens : camel?.preTokens),
    postTokens: finiteOrNull(snake ? snake.post_tokens : camel?.postTokens),
    trigger: typeof meta?.trigger === 'string' ? meta.trigger : '',
  };
}

const COMPACT_SUMMARY_PREFIX = 'This session is being continued from a previous conversation';

// One NDJSON line in -> an ordered array of typed events out (usually 0 or
// 1, but one "assistant" line's content array can hold several blocks, e.g.
// text followed immediately by a tool_use). Event kinds:
//   { kind: 'text', text }                                  -- prose delta
//   { kind: 'tool_use', id, name, input }                    -- a call starts
//   { kind: 'tool_result', id, isError, content, rawResult } -- a call ends
//     (rawResult: the NDJSON line's own `toolUseResult`
//     sibling, if the CLI supplied one; undefined otherwise)
//   { kind: 'turn_end', text }                                -- final summary
//   { kind: 'session_resumed', resumedAt }                    -- resume seam
//   { kind: 'compact_boundary', preTokens, postTokens, trigger } -- /compact seam
//   { kind: 'compact_summary', text }                         -- the summary the harness continues from
//   { kind: 'local_command_end', command }                    -- a slash command's zero-turn result
//   { kind: 'context_rotated', successorSessionId, contextTokens, trigger } -- "rotated here"
//   { kind: 'context_rotated_from', predecessorSessionId, contextTokens }   -- a successor's first line
//   { kind: 'context_note', phase, text, contextTokens }       -- a rotation/compaction step
// kaarne_event v1 lines map onto the kinds above (text,
// user_message, tool_use, tool_result, usage, context_window, turn_end,
// relay_gap for an error) plus:
//   { kind: 'harness_note', subtype, itemType, message }      -- a harness note (an info line)
//   { kind: 'unknown_event', reason, version, raw }           -- not interpreted: shown raw
//
// Exported so a web unit
// test can assert the resume-marker line parses correctly without having to
// mount the whole pane — every other kind above is covered
// end-to-end only, this one gets a cheap, direct regression guard too.
export function parseTranscriptEvents(rawLine) {
  const line = rawLine.trim();
  if (!line) return [];
  let obj;
  try {
    obj = JSON.parse(line);
  } catch {
    return []; // not a JSON line this parser understands -- skip, don't guess
  }
  if (isKaarneEventObject(obj)) return kaarneEvents(obj, line);
  const events = [];
  if (obj.type === 'assistant' && Array.isArray(obj.message?.content)) {
    for (const block of obj.message.content) {
      if (block.type === 'text' && typeof block.text === 'string' && block.text) {
        events.push({ kind: 'text', text: block.text });
      } else if (block.type === 'tool_use') {
        events.push({ kind: 'tool_use', id: block.id, name: block.name, input: block.input });
      }
      // Other block types (e.g. "thinking") are not recognized yet --
      // skipped, same policy this file already had for the whole line.
    }
    // Context gauge: every assistant message carries a
    // `usage` object — input_tokens + the two cache figures are the
    // prompt actually sent for THIS message, i.e. the live context size.
    // Verified against a real stream; the latest one wins.
    if (obj.message.usage && typeof obj.message.usage === 'object') {
      events.push({ kind: 'usage', usage: obj.message.usage });
    }
    return events;
  }
  if (obj.type === 'system' && obj.subtype === 'compact_boundary') {
    events.push(compactBoundaryEvent(obj));
    return events;
  }
  // The compaction summary is a user-role line with STRING content (every
  // other user line this parser reads has an array): flagged
  // isCompactSummary in the .jsonl, isSynthetic on stream-json stdout.
  if (obj.type === 'user' && typeof obj.message?.content === 'string') {
    const text = obj.message.content;
    if (obj.isCompactSummary === true || (obj.isSynthetic === true && text.startsWith(COMPACT_SUMMARY_PREFIX))) {
      events.push({ kind: 'compact_summary', text });
    }
    return events;
  }
  if (obj.type === 'user' && Array.isArray(obj.message?.content)) {
    for (const block of obj.message.content) {
      if (block.type === 'tool_result') {
        events.push({
          kind: 'tool_result',
          id: block.tool_use_id,
          isError: block.is_error === true,
          content: block.content,
          // Claude Code's own stream-json
          // "user"/tool_result line is documented to carry a sibling
          // `toolUseResult` field alongside `message` holding the tool's
          // raw, untruncated return value (this is how e.g. Read/Edit's
          // richer result data reaches the CLI's own UI) — for an MCP
          // tool like `orchestrator` that would be the full CallToolResult,
          // including structuredContent. NOT independently verified
          // against a live run (same honesty flag as the rest of this
          // file's stream-json reading) — extractWaitMessages below tries
          // this AND the plain content text, and gives up silently if
          // neither shape matches rather than guessing further.
          rawResult: obj.toolUseResult,
        });
      }
    }
    return events;
  }
  // Kaarne's own echo of what the user sent (ApiRoutes.cpp's /messages
  // route writes it — "kaarne_user_message" is a Kaarne-native name no real
  // claude stream-json line uses). This is what makes the transcript read
  // as a chat: user turns were otherwise invisible, since what's sent
  // goes to the agent's stdin and is never echoed on its stdout.
  if (obj.type === 'kaarne_user_message' && typeof obj.text === 'string') {
    events.push({
      kind: 'user_message',
      text: obj.text,
      author: typeof obj.author === 'string' ? obj.author : '',
      // Image-paste plan: the /messages route's echo carries the sent
      // images inline ({mediaType, data} base64) — filtered here so a
      // malformed row degrades to text-only, never a broken <img>.
      images: Array.isArray(obj.images)
        ? obj.images.filter((im) => im && typeof im.mediaType === 'string' && typeof im.data === 'string')
        : [],
      // The structured attachment
      // MARKER (name/bytes/kind/delivered) ApiRoutes.cpp's echo carries
      // alongside `images` above, for delivered AND dropped attachments
      // alike — the transcript's own visible record of what the Chief
      // actually saw (or didn't), without decoding base64 to find out.
      attachments: Array.isArray(obj.attachments)
        ? obj.attachments.filter((a) => a && typeof a.name === 'string')
        : [],
    });
    return events;
  }
  // Transcript relay: a runner's own gap marker,
  // written by ApiRoutes.cpp's POST .../relay when a relayed chunk
  // arrives after a buffered gap (the RULED relay-strictness answer:
  // buffer-and-catch-up with a VISIBLE marker, never a silent one).
  // Same "Kaarne-native type no real claude stream-json line uses" idiom
  // as kaarne_user_message above.
  if (obj.type === 'kaarne_relay_gap') {
    events.push({ kind: 'relay_gap', message: typeof obj.message === 'string' ? obj.message : 'Relay reconnected after a gap.' });
    return events;
  }
  // ApiRoutes.cpp's
  // POST .../resume writes exactly one of these, at the seam between the
  // old (reconciled-exited) process's last output and the new one's first,
  // through the SAME append_transcript_event path kaarne_user_message/
  // kaarne_relay_gap already use — same "Kaarne-native type, older pane skips
  // it" idiom.
  if (obj.type === 'kaarne_session_resumed') {
    events.push({ kind: 'session_resumed', resumedAt: typeof obj.resumedAt === 'string' ? obj.resumedAt : null });
    return events;
  }
  // The daemon's own rotation markers
  // (ContextRotation.cpp writes them through append_transcript_event).
  if (obj.type === 'kaarne_context_rotated') {
    events.push({
      kind: 'context_rotated',
      successorSessionId: typeof obj.successorSessionId === 'string' ? obj.successorSessionId : '',
      contextTokens: finiteOrNull(obj.contextTokens),
      trigger: typeof obj.trigger === 'string' ? obj.trigger : '',
    });
    return events;
  }
  if (obj.type === 'kaarne_context_rotated_from') {
    events.push({
      kind: 'context_rotated_from',
      predecessorSessionId: typeof obj.predecessorSessionId === 'string' ? obj.predecessorSessionId : '',
      contextTokens: finiteOrNull(obj.contextTokens),
    });
    return events;
  }
  if (obj.type === 'kaarne_context_note') {
    events.push({
      kind: 'context_note',
      phase: typeof obj.phase === 'string' ? obj.phase : '',
      text: typeof obj.text === 'string' ? obj.text : '',
      contextTokens: finiteOrNull(obj.contextTokens),
    });
    return events;
  }
  if (obj.type === 'result') {
    // The result line's modelUsage carries the model's contextWindow —
    // the denominator the context gauge needs. Emitted
    // before turn_end so a gauge update never trails the turn boundary.
    if (obj.modelUsage && typeof obj.modelUsage === 'object') {
      const entry = Object.values(obj.modelUsage).find((v) => Number.isFinite(v?.contextWindow));
      if (entry) events.push({ kind: 'context_window', contextWindow: entry.contextWindow });
    }
    if (typeof obj.local_command === 'string') {
      events.push({ kind: 'local_command_end', command: obj.local_command });
      return events;
    }
    if (typeof obj.result === 'string') events.push({ kind: 'turn_end', text: obj.result });
    return events;
  }
  return events;
}
