// SPDX-License-Identifier: AGPL-3.0-or-later
// The Ask-AI affordance: a lightweight action on
// content cards that opens a chat pre-filled with an @-mention of that
// content, so the user only types the rest.
//
// Opens into quickChatTenant.js's right-rail tenant rather than
// navigating to a full session page: a pure presentation change on
// top of the same spawn/mention logic.

import { friendlyMessage } from '../api.js';
import { notice, replace } from '../dom.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { openWithMention } from './quickChatTenant.js';

// mention: { workspace (slug), kind ('memory'|'work'|'file'), id, title,
// originKind?, originId? — the same provenance POST /api/agent-sessions
// already accepts, so the spawned session links back to what it was
// asked about the same way a plan/task-launched session always has}.
// errorSlot: an element this replaces with a notice on failure — the
// caller's own message area. Never throws past its own boundary: this
// runs from a click handler with nothing awaiting it. Resolves to the spawned
// session ({sessionId}) so a caller that wants the answer back (the release
// builder's rail: quickChatTenant.lastAssistantAnswer) can name the thread it
// opened; undefined when the open failed.
//
// opts.prompt: optional text pre-filled after the mention
// token — the stale card's triage question. Prefill only: the human still
// presses Send, nothing here ever sends or edits the item.
export async function askAI(mention, errorSlot, { prompt = null } = {}) {
  try {
    return await openWithMention(mention, { prompt });
  } catch (e) {
    if (errorSlot) replace(errorSlot, notice('critical', friendlyMessage(e)));
    else notify(`Could not start the chat: ${friendlyMessage(e)}`, { variant: 'error', id: 'ask-ai' }); // UX-NOTICES — nothing to show it in, so it must not vanish
  }
}
