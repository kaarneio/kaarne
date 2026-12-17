// SPDX-License-Identifier: AGPL-3.0-or-later
// What a channel composer says about
// its @mentions: BEFORE Post (an `@s` / `@<unknown>` token matches nobody) and AFTER it (which
// session a mention reached, or why it did not). Shared by the desktop channel view
// (views/channels.js) and the phone's (m/inbox.js); the picker itself is mentionDropdown.js.
//
// The grammar is the server's ONE resolver (Storage/MentionResolver.hpp): `@<member-slug>` is a
// person, `@s:<session-id-prefix>` is an agent session. There is NO role/title form: a bare
// `@s` (or `@chief`) is an unknown person and resolves to nobody.
//
// What the POST answers (ApiRoutes.cpp, POST /api/channels/:ch/posts):
//   unresolvedMentions  tokens that matched nobody (no such person, no/ambiguous session)
//   post.mentions       [{kind:'session', ref:<lineage id>, delivery}] with delivery
//        'none'            the session is NOT a member of the channel (or is the author): it was
//                          recorded but never woken
//        'no_live_session' a member, but no running process to hand the post to
//        'queued'          a member, running: the post was queued as its next message
//   The POST response's `post` is read BEFORE the wake, so a running member can still say
//   'no_live_session' there; settledPost() re-reads the one post to get the final word.
//   joinedSessions      [{sessionId, lineageId}]: the sessions
//                       THIS post made members -- a person's @mention of an agent that was not in the
//                       channel adds it, then wakes it like any member. Their lines say
//                       "added to #x" so the footer never claims a delivery that did not happen.

import { el } from '../dom.js';
import { mentionChip } from '../ui/mentionChip.js';
import { fetchAgentRows, recipientLabel, shortSessionId } from './recipientPicker.js';

// --- after Post ---------------------------------------------------------------------------

// The post as it stands after the wake: only worth a second read when a session mention still
// says 'no_live_session' (the only value the pre-wake read can get wrong).
export async function settledPost(api, base, res) {
  const post = res?.post;
  if (!post || !(post.mentions ?? []).some((m) => m.kind === 'session' && m.delivery === 'no_live_session')) return post;
  try {
    const page = await api.get(`${base}/posts?after=${Number(post.postId) - 1}&limit=1`, { fresh: true });
    return (page?.posts ?? []).find((p) => p.postId === post.postId) ?? post;
  } catch {
    return post;
  }
}

// The session rows a session mention names: the resolver's `ref` is the LINEAGE id; the head
// (not rotated away) is the live iteration, so that is the one the chip opens.
export function sessionForRef(rows, ref) {
  const matches = (rows ?? []).filter((r) => r && (r.sessionId === ref || (r.lineageId ?? r.sessionId) === ref));
  return matches.find((r) => !r.rotatedToSessionId) ?? matches[0] ?? null;
}

export function sessionMentions(post) {
  const seen = new Set();
  return (post?.mentions ?? []).filter((m) => {
    if (m.kind !== 'session' || seen.has(m.ref)) return false;
    seen.add(m.ref);
    return true;
  });
}

function unresolvedText(unresolved) {
  const fix = unresolved.includes('@s')
    ? 'Type @s: then pick a running agent.'
    : 'Pick a person from the @ list, or type @s: then pick a running agent.';
  return `Not delivered — nobody matches: ${unresolved.join(', ')}. ${fix}`;
}

function sessionChip(row, ref) {
  const id = row?.sessionId ?? ref;
  return mentionChip({ kind: 'session', id, title: row ? recipientLabel(row) : `Agent ${shortSessionId(ref)}`, status: row?.status });
}

// One line per session mention, after the unresolved line. `kind` is the line's state, for tests
// and styling: 'reached' (queued), 'not-running' (a member, nothing to hand it to),
// 'joined-reached' / 'joined-not-running' (the same two, for a session this post just added to the
// channel -- `joined` lists their lineage ids) and 'not-member' (delivery 'none': it was NOT
// notified, whatever the picker showed).
export function deliveryLines(post, { channelName = 'this channel', rows = [], joined = [] } = {}) {
  const added = new Set(joined);
  return sessionMentions(post).map((m) => {
    const chip = sessionChip(sessionForRef(rows, m.ref), m.ref);
    if (added.has(m.ref) && m.delivery === 'queued') {
      return { kind: 'joined-reached', nodes: ['Added ', chip, ` to #${channelName} and reached it — queued as its next message.`] };
    }
    if (added.has(m.ref) && m.delivery === 'no_live_session') {
      return {
        kind: 'joined-not-running',
        nodes: ['Added ', chip, ` to #${channelName}, but it is not running — it was not notified; the mention waits in the channel.`],
      };
    }
    if (m.delivery === 'queued') {
      return { kind: 'reached', nodes: ['Reached ', chip, ' — queued as its next message.'] };
    }
    if (m.delivery === 'no_live_session') {
      return { kind: 'not-running', nodes: [chip, ` is a member of #${channelName}, but not running — it was not notified.`] };
    }
    return {
      kind: 'not-member',
      nodes: [chip, ` is not a member of #${channelName} — it was not notified. Ask it to join (session action=channel op=join).`],
    };
  });
}

// The element's children after a post: the unresolved line, then one line per session mention.
// `post` should be settledPost()'s. Fetches the workspace's session rows only when it needs the
// names. Returns an array of nodes ([] when there is nothing to say).
export async function deliveryNodes(res, post, { channelName, workspace, fetchRows = fetchAgentRows } = {}) {
  const out = [];
  const unresolved = res?.unresolvedMentions ?? [];
  if (unresolved.length) out.push(el('span', { class: 'mention-delivery-line mention-delivery-unresolved' }, unresolvedText(unresolved)));
  if (sessionMentions(post).length) {
    const rows = await fetchRows(workspace);
    const joined = (res?.joinedSessions ?? []).map((s) => s?.lineageId ?? s?.sessionId).filter(Boolean);
    for (const line of deliveryLines(post, { channelName, rows, joined })) {
      out.push(el('span', { class: `mention-delivery-line mention-delivery-${line.kind}`, 'data-delivery': line.kind }, ...line.nodes));
    }
  }
  return out;
}
