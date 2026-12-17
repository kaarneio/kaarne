// SPDX-License-Identifier: AGPL-3.0-or-later
// channels in the Inbox: the pure
// helpers of the ONE list (Direct threads + Channels), the channel card, and the
// channel view (posts, composer, join / leave / archive, create dialog).
//
// Grounding (READ before changing — the routes, ApiRoutes.cpp /api/channels*):
//   - GET /api/inbox?user=<slug>              `channels` (the shared feed, inboxStore.js):
//       [{channelId, name, workspaceSlug, joined, unread, mentionUnread, lastActivityAt, preview}]
//       joined ones carry counts, a channel I have not joined carries none.
//   - GET /api/channels?user=<slug>[&workspace=] full rows (topic, createdBy, archivedAt)
//   - POST /api/channels {workspace, name, topic?}   create (the creator joins)
//   - PATCH /api/channels/:ch {topic?, archived?}    archive (irreversible)
//   - GET /api/channels/:ch/posts?before&after&limit  oldest first; {posts, more, joined, lastReadPostId}
//   - POST /api/channels/:ch/posts {text, clientPostId?} -> {post, unresolvedMentions}; a repeated clientPostId answers 200 with the first post
//   - POST /api/channels/:ch/read {through?}         the read cursor (members only)
//   - POST /api/channels/:ch/members {user?}         join   /   DELETE .../members  leave
//   (There is no member-list route on this tip: the view shows who has POSTED in the
//    loaded history, and says so.)
//
// Channels are PUBLIC to their workspace: nothing here decides who may see a
// channel — the server hands out exactly the ones the caller may read. Direct threads are
// already participant-filtered by the server; nothing here adds visibility logic either.
//
// A post body is rendered by the Inbox's own message renderer (render/messageBody.js),
// the one the thread bubbles use. The thread view
// (views/inbox.js mountThreadView) is untouched by this file.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice, fmtAgo, badge } from '../dom.js';
import { inboxStore } from '../inboxStore.js';
import { renderMessageBody, viewerFileLink } from '../render/messageBody.js';
import { mentionPlainText } from '../ui/mentionChip.js';
import { modal, confirm as confirmDialog } from '../ui/dialog.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { field } from '../ui/form.js';
import { createTailFollow } from '../ui/tailFollow.js';
import { attachMentionDropdown } from './mentionDropdown.js';
import { settledPost, deliveryNodes } from './mentionDelivery.js';
import { createImageAttachments } from './imageAttachments.js';
import { attachmentsNode, droppedNote } from './attachmentsView.js';

// The per-submit-attempt idempotency key (the server's `clientPostId`:
// 1-64 chars of [A-Za-z0-9_-]). randomUUID needs a secure context, so a plain-http LAN
// dashboard falls back to getRandomValues, then Math.random.
export function newClientPostId() {
  const c = globalThis.crypto;
  if (typeof c?.randomUUID === 'function') return c.randomUUID();
  if (typeof c?.getRandomValues === 'function') {
    return Array.from(c.getRandomValues(new Uint8Array(16)), (b) => b.toString(16).padStart(2, '0')).join('');
  }
  return `${Date.now().toString(36)}-${Math.random().toString(36).slice(2)}-${Math.random().toString(36).slice(2)}`;
}

export const CHANNEL_ID_PREFIX = 'chn_';
export const POST_PAGE = 50;

// "Is this id of the #/inbox/:id address a channel?" — a thread id is never `chn_…`.
export const isChannelId = (id) => typeof id === 'string' && id.startsWith(CHANNEL_ID_PREFIX);

// --- the list: order, totals, cards ---------------------------------------------

// Unread a channel adds to the totals: only channels I have joined count (a channel I
// have not joined carries no counts, and no badge).
export const channelUnread = (ch) => (ch?.joined ? (ch.unread || 0) : 0);
export const channelMentionUnread = (ch) => (ch?.joined ? (ch.mentionUnread || 0) : 0);

export function totalChannelUnread(channels) {
  return (channels ?? []).reduce((sum, ch) => sum + channelUnread(ch), 0);
}

// The Channels group, in the order the page draws it: channels I have joined first, a
// channel with an unread @mention of me ahead of the rest, then ones with any unread,
// then the rest; newest activity first inside each tier. The not-joined ones follow, the
// newest activity first (they have no counts to rank by). A STABLE order on ties.
export function orderChannels(channels) {
  const tier = (ch) => {
    if (!ch.joined) return 3;
    if (channelMentionUnread(ch) > 0) return 0;
    if (channelUnread(ch) > 0) return 1;
    return 2;
  };
  return (channels ?? [])
    .map((ch, i) => ({ ch, i }))
    .sort((a, b) => tier(a.ch) - tier(b.ch)
      || (b.ch.lastActivityAt ?? '').localeCompare(a.ch.lastActivityAt ?? '')
      || a.i - b.i)
    .map((x) => x.ch);
}

// The kit card of one channel. Joined: state 'needs-you' for a mention, else for unread;
// words as well as the edge ("@2 mentions", "5 unread"). Not joined: 'idle', a "not
// joined" chip and a Join button — and no unread badge. `onJoin(ch)` is the Join click.
export function channelCardOptions(ch, selected = false, { onJoin = null } = {}) {
  const unread = channelUnread(ch);
  const mentions = channelMentionUnread(ch);
  const chips = [];
  if (mentions > 0) chips.push(badge('critical', `@${mentions} mention${mentions === 1 ? '' : 's'}`));
  if (unread > 0) chips.push(badge('warning', `${unread} unread`));
  if (!ch.joined) {
    chips.push(badge('neutral', 'not joined'));
    chips.push(el('button', {
      class: 'btn btn-small channel-join-btn', type: 'button',
      'aria-label': `Join #${ch.name}`,
      onclick: (e) => { e.stopPropagation(); onJoin?.(ch); },
    }, 'Join'));
  }
  return {
    state: mentions > 0 || unread > 0 ? 'needs-you' : 'idle',
    title: `#${ch.name}`,
    meta: fmtAgo(ch.lastActivityAt),
    chips,
    chipsSig: `${ch.joined ? 1 : 0}|${unread}|${mentions}`,
    line: mentionPlainText(ch.preview) || '(no posts yet)',
    foot: ch.workspaceSlug || null,
    selected,
  };
}

// --- THREADS: the Threads PAGE's pieces ------
// Shared by the thread view (views/inbox.js) and the channel view below; the right rail never
// calls them (it keeps its rows and bubbles — chrome).

// One labelled row of a list card (LAST / WITH): a short uppercase label, then the value. A row,
// no box.
export function cardRow(label, ...value) {
  return el('div', { class: 'row inbox-card-row' },
    el('span', { class: 'inbox-card-k' }, label),
    el('div', { class: 'inbox-card-v' }, value));
}

// The rows under a channel card's header line: LAST (the preview) and the workspace. TOPIC and
// VOICES are absent: the feed row carries neither (a server task of its own).
export function channelCardRows(ch) {
  return el('div', { class: 'rows inbox-card-rows' },
    cardRow('Last',
      el('span', { class: 'inbox-card-last' }, mentionPlainText(ch.preview) || '(no posts yet)'),
      ch.workspaceSlug ? el('span', { class: 'inbox-card-ws mono muted' }, ch.workspaceSlug) : null));
}

// A post card's header line: glyph (◆ agent / ● person) · author · session title · session id ·
// chips · time. `sessionHref` defaults to the desktop session page.
export function postHead({ agent = false, author = '', authorClass = '', authorTitle = '', title = null, sessionId = null, sessionHref = null, sessionClass = '', extra = [], at = null } = {}) {
  return el('div', { class: 'inbox-message-head inbox-post-head' },
    el('span', { class: 'inbox-post-glyph' + (agent ? ' inbox-post-glyph-agent' : ''), 'aria-hidden': 'true' }, agent ? '◆' : '●'),
    el('span', { class: `inbox-message-author${authorClass ? ` ${authorClass}` : ''}`, title: authorTitle }, author),
    title ? el('span', { class: 'inbox-sender-title muted small' }, `· ${title}`) : null,
    sessionId
      ? el('a', { class: `small inbox-post-session${sessionClass ? ` ${sessionClass}` : ''}`, href: sessionHref ?? `#/orchestrator/${encodeURIComponent(sessionId)}`, title: sessionId }, el('code', {}, String(sessionId).slice(0, 8)))
      : null,
    extra,
    el('span', { class: 'muted small inbox-post-time', title: at || '' }, fmtAgo(at)));
}

// A post's attachments as an inset (--well, no border, nothing framed inside it):
// the label ATTACHMENTS · N, then attachmentsView.js's own thumbnails and file links, untouched.
// null when the post carries none.
export function attachmentsInset(attachments) {
  const node = attachmentsNode(attachments);
  if (!node) return null;
  return el('div', { class: 'inset inbox-post-att' },
    el('h4', {}, 'Attachments', el('span', { class: 'n' }, String(node.childNodes.length))),
    node);
}

// The compact row of the right rail (the rail builds on rows, the page on cards): "#name",
// the mention / unread chips, a Join button when not joined, the preview, the age.
export function channelRowNode(ch, { onOpen = null, onJoin = null } = {}) {
  const unread = channelUnread(ch);
  const mentions = channelMentionUnread(ch);
  return el('li', { class: 'task-row inbox-thread-row inbox-channel-row' + (unread > 0 || mentions > 0 ? ' inbox-thread-row-unread' : '') },
    el('div', {
      class: 'task-row-head inbox-thread-row-head', role: 'button', tabindex: '0',
      onclick: () => onOpen?.(ch),
      onkeydown: (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); onOpen?.(ch); } },
    },
      el('strong', { class: 'inbox-channel-name' }, `#${ch.name}`),
      mentions > 0 ? badge('critical', `@${mentions}`) : null,
      unread > 0 ? badge('warning', `${unread} unread`) : null,
      ch.joined ? null : badge('neutral', 'not joined'),
      ch.joined ? null : el('button', {
        class: 'btn btn-small channel-join-btn', type: 'button', 'aria-label': `Join #${ch.name}`,
        onclick: (e) => { e.stopPropagation(); onJoin?.(ch); },
      }, 'Join'),
      el('span', { class: 'inbox-thread-preview' }, mentionPlainText(ch.preview) || '(no posts yet)'),
      el('span', { class: 'muted small', title: ch.lastActivityAt || '' }, fmtAgo(ch.lastActivityAt))));
}

// --- posts ----------------------------------------------------------------------------

// Who wrote a post, as the author chip says it: a human by slug ("@devuser"), an agent by
// its role (and session title) — the same words the thread bubbles use for a sender.
export function postAuthorLabel(post) {
  if (post.authorKind === 'session') return post.authorRole || 'Agent';
  return post.author ? `@${post.author}` : 'Someone';
}

export function postMentionsMe(post, meSlug) {
  return Boolean(meSlug) && (post.mentions ?? []).some((m) => m.kind === 'principal' && m.slug === meSlug);
}

// `card: true` (the Threads PAGE only): the post as a post card — the same classes plus
// inbox-post, data-kind / data-unread / data-deleted for the 3px edge, the shared header line
// (with "new" on an unread post) and the attachments in an inset. `unread` marks a post newer
// than the reader's cursor when the view opened. The rail and the phone call it without `card`.
export function channelPostNode(post, { meSlug = null, card = false, unread = false, ids = true } = {}) {
  const bySession = post.authorKind === 'session';
  const own = !bySession && Boolean(meSlug) && post.author === meSlug;
  const sid = post.authorSessionId;
  if (card) {
    const mentionsMe = postMentionsMe(post, meSlug);
    const isNew = unread && !own && !post.deleted;
    return el('div', {
      class: 'card inbox-message channel-post inbox-post'
        + (bySession ? ' channel-post-agent' : ' channel-post-human')
        + (own ? ' channel-post-own' : '')
        + (mentionsMe ? ' channel-post-mentions-me' : ''),
      'data-post-id': String(post.postId),
      'data-kind': bySession ? 'agent' : 'person',
      'data-unread': isNew || mentionsMe ? 'true' : null,
      'data-deleted': post.deleted ? 'true' : null,
    },
      postHead({
        agent: bySession,
        author: postAuthorLabel(post),
        authorClass: 'channel-post-author',
        authorTitle: bySession ? (post.authorTitle ?? '') : (post.author ?? ''),
        title: bySession ? post.authorTitle : null,
        sessionId: bySession ? sid : null,
        sessionClass: 'channel-post-session',
        extra: [
          post.viaDevice ? el('span', { class: 'muted small', title: 'Posted from a paired device' }, 'via device') : null,
          isNew ? badge('warning', 'new') : null,
          mentionsMe ? badge('critical', 'mentions you') : null,
        ],
        at: post.createdAt,
      }),
      post.deleted
        ? el('p', { class: 'muted channel-post-deleted' }, 'This post was deleted.')
        : [renderMessageBody(post.text, { fileLink: viewerFileLink, ids }), attachmentsInset(post.attachments)]);
  }
  return el('div', {
    class: 'card inbox-message channel-post'
      + (bySession ? ' channel-post-agent' : ' channel-post-human')
      + (own ? ' channel-post-own' : '')
      + (postMentionsMe(post, meSlug) ? ' channel-post-mentions-me' : ''),
    'data-post-id': String(post.postId),
  },
    el('div', { class: 'inbox-message-head channel-post-head' },
      el('span', { class: 'channel-post-author inbox-message-author', title: bySession ? (post.authorTitle ?? '') : (post.author ?? '') },
        postAuthorLabel(post)),
      bySession && post.authorTitle ? el('span', { class: 'inbox-sender-title muted small' }, `· ${post.authorTitle}`) : null,
      bySession && sid
        ? el('a', { class: 'small channel-post-session', href: `#/orchestrator/${encodeURIComponent(sid)}`, title: sid }, el('code', {}, sid.slice(0, 8)))
        : null,
      post.viaDevice ? el('span', { class: 'muted small', title: 'Posted from a paired device' }, 'via device') : null,
      postMentionsMe(post, meSlug) ? badge('critical', 'mentions you') : null,
      el('span', { class: 'muted small', title: post.createdAt || '' }, fmtAgo(post.createdAt))),
    post.deleted
      ? el('p', { class: 'muted channel-post-deleted' }, 'This post was deleted.')
      : [renderMessageBody(post.text, { fileLink: viewerFileLink, ids }), attachmentsNode(post.attachments)]);
}

// --- the channel view ----------------------------------------------------------------------
//
// mountChannelView(container, channelId, opts) -> Promise<{ refresh, destroy } | null>
//   channel     the channel's row from the inbox feed (name, workspaceSlug, …): the header
//               is drawn from it while the full row (topic, creator, archived) is read
//   meSlug      who is signed in (author highlight, "mentions you", the creator check)
//   onLoaded(info)  once the first page is drawn ({name, workspaceSlug, topic, joined})
//   onChanged()     joined / left / posted / archived — the caller's own extras; the shared
//                   feed (inboxStore.refresh()) is refreshed by this view itself
//   confirmFn       the archive confirmation (default: the kit dialog)
//   scroller        test seam: the element that scrolls the view (default: found from the DOM)
// Marks the channel read on view (members only); `refresh()` pulls posts newer than the
// newest one drawn (the page calls it when the feed says the channel has new activity).
//   page / headSlot  the Threads PAGE only: posts as post cards, the head as one
//               identity line (topic · created by · posting here), the state badges and Join /
//               Leave / Archive in `headSlot` (the panel heading), "Load older posts" a row, the
//               composer a strip. The rail never passes them and draws what it drew before.
export async function mountChannelView(container, channelId, {
  channel = null, meSlug = null, onLoaded = null, onChanged = null, compact = false, confirmFn = null, scroller = null,
  page: pageMode = false, headSlot: headActionsSlot = null,
} = {}) {
  const base = `/api/channels/${encodeURIComponent(channelId)}`;
  let page;
  try {
    page = await api.get(`${base}/posts?limit=${POST_PAGE}`, { fresh: true });
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    onLoaded?.(null);
    return null;
  }
  // The full channel row (topic, creator, archived) — best effort: the inbox row already names it.
  let meta = { name: channel?.name ?? 'channel', workspaceSlug: channel?.workspaceSlug ?? null, topic: null, createdBy: null, createdAt: null, archivedAt: null };
  try {
    const q = `user=${encodeURIComponent(meSlug ?? '')}${channel?.workspaceSlug ? `&workspace=${encodeURIComponent(channel.workspaceSlug)}` : ''}`;
    const rows = await api.get(`/api/channels?${q}`, { fresh: true });
    const full = (rows?.channels ?? []).find((c) => c.channelId === channelId);
    if (full) meta = { ...meta, ...full };
  } catch { /* keep the feed's row */ }

  let posts = [...(page.posts ?? [])];
  let more = Boolean(page.more);
  let joined = Boolean(page.joined);
  // The reader's cursor when the view opened — a post after it is drawn "new" for the life
  // of the view (the mark-read below moves the server's cursor, not this one).
  const readThrough = page.lastReadPostId ?? null;
  const isUnread = (p) => joined && readThrough != null && Number(p.postId) > Number(readThrough);
  let destroyed = false;
  let mention = null;

  const postsSlot = el('div', { class: 'inbox-message-list inbox-posts-scroll channel-posts' + (pageMode ? ' inbox-posts' : '') });
  // Same follow-the-tail rule as the thread view.
  const follow = createTailFollow({ anchor: postsSlot, scroller });
  const olderSlot = el('div', { class: pageMode ? 'channel-older row inbox-older' : 'channel-older' });
  const headSlot = el('div', { class: pageMode ? 'channel-head inbox-thread-ident' : 'channel-head' });
  const voicesSlot = el(pageMode ? 'span' : 'div', { class: 'channel-voices muted small' });
  const composerSlot = el('div', { class: pageMode ? 'channel-composer-slot inbox-strip' : 'channel-composer-slot' });
  const errSlot = el('p', { class: 'field-error' });

  const newest = () => (posts.length ? posts[posts.length - 1].postId : null);
  const archived = () => Boolean(meta.archivedAt);

  function drawPosts() {
    replace(postsSlot, posts.length
      ? posts.map((p) => channelPostNode(p, { meSlug, card: pageMode, unread: pageMode && isUnread(p) }))
      : [el('p', { class: 'muted channel-empty' }, 'No posts yet.')]);
    const voices = [...new Set(posts.filter((p) => !p.deleted).map(postAuthorLabel))];
    replace(voicesSlot, voices.length
      ? ['Posting here: ', ...voices.map((v) => el('span', { class: 'channel-voice' }, v))]
      : null);
  }

  function drawOlder() {
    replace(olderSlot, more
      ? el('button', {
          class: 'btn btn-small channel-load-older', type: 'button',
          onclick: async (e) => {
            e.currentTarget.disabled = true;
            try {
              const older = await api.get(`${base}/posts?before=${posts[0].postId}&limit=${POST_PAGE}`, { fresh: true });
              posts = [...(older.posts ?? []), ...posts];
              more = Boolean(older.more);
              drawPosts();
            } catch (err) {
              replace(errSlot, friendlyMessage(err));
            }
            drawOlder();
          },
        }, 'Load older posts')
      : null,
    more && pageMode ? el('span', { class: 'muted small' }, `${posts.length} shown`) : null);
  }

  function markRead() {
    if (!joined || destroyed || newest() == null) return;
    api.post(`${base}/read`, {}).then(() => { inboxStore.refresh(); onChanged?.(); }, () => {});
  }

  async function reload() {
    const fresh = await api.get(`${base}/posts?limit=${POST_PAGE}`, { fresh: true });
    posts = [...(fresh.posts ?? [])];
    more = Boolean(fresh.more);
    joined = Boolean(fresh.joined);
  }

  async function setMembership(join) {
    replace(errSlot);
    try {
      if (join) await api.post(`${base}/members`, {});
      else await api.del(`${base}/members`);
      await reload();
      drawAll();
      notify(join ? `Joined #${meta.name}.` : `Left #${meta.name}.`, { variant: 'success' }); // UX-NOTICES
      inboxStore.refresh();
      onChanged?.();
      if (join) markRead();
    } catch (e) {
      replace(errSlot, friendlyMessage(e));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    }
  }

  async function archive() {
    const ask = confirmFn ?? confirmDialog;
    const ok = await ask({
      title: `Archive #${meta.name}?`,
      body: 'An archived channel is read-only and leaves the list. It cannot be un-archived.',
      confirmLabel: 'Archive', danger: true,
    });
    if (!ok) return;
    replace(errSlot);
    try {
      const res = await api.patch(base, { archived: true });
      meta = { ...meta, ...(res?.channel ?? {}), archivedAt: res?.channel?.archivedAt ?? new Date().toISOString() };
      drawAll();
      notify(`#${meta.name} archived.`, { variant: 'success' }); // UX-NOTICES
      inboxStore.refresh();
      onChanged?.();
    } catch (e) {
      replace(errSlot, friendlyMessage(e));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    }
  }

  function drawHead() {
    if (pageMode) { drawPageHead(); return; }
    const actions = [];
    if (!archived()) {
      actions.push(joined
        ? el('button', { class: 'btn btn-small channel-leave-btn', type: 'button', onclick: () => setMembership(false) }, 'Leave')
        : el('button', { class: 'btn btn-small btn-primary channel-join-btn', type: 'button', onclick: () => setMembership(true) }, 'Join'));
      // Archive is the creator's, a Maintainer's or an admin's: the button is offered to every
      // member and the server answers 403 (shown below) to the rest — the role is not known here.
      if (joined) {
        actions.push(el('button', {
          class: 'btn btn-small channel-archive-btn', type: 'button', onclick: archive,
          title: 'Archive this channel (its creator, a Maintainer or an admin)',
        }, 'Archive'));
      }
    }
    replace(headSlot,
      el('div', { class: 'channel-title' + (compact ? ' channel-title-compact' : '') },
        el('h2', { class: 'channel-name' }, `#${meta.name}`),
        meta.workspaceSlug ? badge('neutral', meta.workspaceSlug) : null,
        archived() ? badge('neutral', 'archived') : (joined ? badge('info', 'joined') : badge('neutral', 'not joined'))),
      meta.topic ? el('p', { class: 'channel-topic' }, meta.topic) : null,
      el('p', { class: 'muted small channel-meta' },
        meta.createdBy ? `Created by @${meta.createdBy}` : null,
        meta.createdAt ? ` ${fmtAgo(meta.createdAt)}` : null),
      el('div', { class: 'inbox-thread-actions channel-actions' }, actions));
  }

  // The page's head — the badges and the actions in the panel heading, one identity line
  // (topic · created by · posting here) in the body.
  function drawPageHead() {
    const actions = [archived() ? badge('neutral', 'archived') : (joined ? badge('info', 'joined') : badge('neutral', 'not joined'))];
    if (!archived()) {
      actions.push(joined
        ? el('button', { class: 'btn btn-small channel-leave-btn', type: 'button', onclick: () => setMembership(false) }, 'Leave')
        : el('button', { class: 'btn btn-small btn-primary channel-join-btn', type: 'button', onclick: () => setMembership(true) }, 'Join'));
      if (joined) {
        actions.push(el('button', {
          class: 'btn btn-small channel-archive-btn', type: 'button', onclick: archive,
          title: 'Archive this channel (its creator, a Maintainer or an admin)',
        }, 'Archive'));
      }
    }
    const actionsNode = el('span', { class: 'inbox-thread-actions channel-actions' }, actions);
    if (headActionsSlot) replace(headActionsSlot, actionsNode);
    replace(headSlot,
      meta.topic ? el('span', { class: 'channel-topic' }, meta.topic) : null,
      meta.createdBy || meta.createdAt
        ? el('span', { class: 'muted small channel-meta' },
            meta.createdBy ? `Created by @${meta.createdBy}` : 'Created',
            meta.createdAt ? ` ${fmtAgo(meta.createdAt)}` : null)
        : null,
      voicesSlot,
      headActionsSlot ? null : actionsNode,
      meta.workspaceSlug ? el('span', { class: 'inbox-card-ws mono muted' }, meta.workspaceSlug) : null);
  }

  function drawComposer() {
    mention?.detach();
    mention = null;
    if (archived()) {
      replace(composerSlot, el('p', { class: 'muted' }, 'This channel is archived — it is read-only.'));
      return;
    }
    if (!joined) {
      replace(composerSlot, el('p', { class: 'muted channel-join-hint' }, 'Join this channel to post. Reading is open to the workspace.'));
      return;
    }
    const textInput = el('textarea', {
      class: 'composer-input channel-composer-input', rows: '3',
      placeholder: 'Write a post… @name for a person, @s: then pick a running agent. Markdown works.', 'aria-label': 'Post to channel',
    });
    const stripHint = pageMode ? el('span', { class: 'muted small inbox-strip-hint' }, 'Enter posts · Shift+Enter breaks the line · paste an image to attach it') : null;
    const sendBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Post');
    const formErr = el('p', { class: 'field-error' });
    const note = el('p', { class: 'muted small channel-unresolved' });
    // The hint before Post -- an `@s` / `@<unknown>` token matches nobody.
    const hint = el('p', { class: 'small mention-hint channel-mention-hint', role: 'status' });
    // The composer's paste/browse pipeline; a post carries
    // them under `attachments` (the channel route's key; a thread reply's is `images`).
    const imgs = createImageAttachments({ message: formErr });
    textInput.addEventListener('paste', imgs.onPaste);
    const form = el('form', { class: 'composer-form channel-composer' }, textInput, hint, imgs.strip,
      el('div', { class: 'composer-actions' }, stripHint, imgs.fileInput, imgs.attachBtn, sendBtn), note, formErr);
    // ONE in-flight post per composer. The flag is checked first because Enter goes
    // through form.requestSubmit(), which fires `submit` even while the Post button is disabled; the
    // textarea stays focused but read-only so a second Enter cannot edit or re-send the text.
    let sending = false;
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (sending) return;
      const text = textInput.value.trim();
      if (!text && !imgs.count()) return; // an image alone is a post
      sending = true;
      sendBtn.disabled = true;
      textInput.readOnly = true;
      replace(formErr);
      replace(note);
      try {
        // A fresh id per submit attempt: the server returns the first post for a repeat of it.
        const body = { text, clientPostId: newClientPostId() };
        if (imgs.count()) body.attachments = imgs.images();
        const res = await api.post(`${base}/posts`, body);
        textInput.value = '';
        replace(hint);
        imgs.clear();
        const dropped = droppedNote(res);
        if (dropped) { replace(formErr, dropped); notify(dropped, { variant: 'warning' }); } // UX-NOTICES
        // The POST's post is read before the wake, so a running agent can still say
        // 'no_live_session' there; the footer is written from the settled one.
        const post = await settledPost(api, base, res);
        if (post) posts = [...posts, post];
        follow.update(drawPosts, post ? 1 : 0, { force: true }); // my own post: always to the bottom
        // Nobody matches / which session it reached / why one was not notified (mentionDelivery.js).
        replace(note, ...(await deliveryNodes(res, post, { channelName: meta.name, workspace: meta.workspaceSlug })));
        inboxStore.refresh();
        onChanged?.();
      } catch (e) {
        replace(formErr, friendlyMessage(e));
      } finally {
        sending = false;
        sendBtn.disabled = false;
        textInput.readOnly = false;
        textInput.focus?.();
      }
    });
    textInput.addEventListener('keydown', (ev) => {
      // The mention popup owns Enter while it is open; otherwise Enter posts, Shift+Enter breaks the line.
      if (ev.key === 'Enter' && !ev.shiftKey && !document.querySelector?.('.mention-dropdown')) {
        ev.preventDefault();
        form.requestSubmit?.();
      }
    });
    mention = attachMentionDropdown(textInput, {
      workspace: meta.workspaceSlug, channel: true,
      onHint: (hints) => replace(hint, hints.join(' ')),
    });
    replace(composerSlot, form);
  }

  function drawAll() {
    drawHead();
    drawPosts();
    drawOlder();
    drawComposer();
  }

  drawAll();
  if (pageMode) replace(container, headSlot, errSlot, olderSlot, postsSlot, follow.pill, composerSlot);
  else replace(container, headSlot, errSlot, olderSlot, postsSlot, follow.pill, voicesSlot, composerSlot);
  follow.toBottom(); // the first open lands on the newest post
  onLoaded?.({ name: meta.name, workspaceSlug: meta.workspaceSlug, topic: meta.topic, joined });
  markRead();

  return {
    // Posts newer than the newest drawn; a failed read keeps what is drawn.
    async refresh() {
      if (destroyed) return;
      try {
        const after = newest();
        const fresh = await api.get(`${base}/posts?${after != null ? `after=${after}&` : ''}limit=${POST_PAGE}`, { fresh: true });
        if (destroyed || !(fresh.posts ?? []).length) return;
        posts = [...posts, ...fresh.posts];
        follow.update(drawPosts, fresh.posts.length);
        markRead();
      } catch { /* keep what is drawn */ }
    },
    destroy() { destroyed = true; mention?.detach(); mention = null; follow.destroy(); },
  };
}

// --- create dialog -------------------------------------------------------------------------

export const CHANNEL_NAME_RE = /^[a-z0-9][a-z0-9-]{0,63}$/;

// openCreateChannelDialog({ workspaces: [slug], workspace, onCreated(channel) }) — the "New
// channel" dialog: workspace, name (lowercase letters, digits, '-'), optional topic.
// Returns the close function.
export function openCreateChannelDialog({ workspaces = [], workspace = null, onCreated = null } = {}) {
  const wsSelect = el('select', { class: 'channel-create-workspace', 'aria-label': 'Workspace' },
    workspaces.map((slug) => el('option', { value: slug, selected: slug === workspace ? 'selected' : null }, slug)));
  if (workspace && workspaces.includes(workspace)) wsSelect.value = workspace;
  const nameInput = el('input', { type: 'text', class: 'channel-create-name', placeholder: 'general', 'aria-label': 'Channel name', autocomplete: 'off' });
  const topicInput = el('input', { type: 'text', class: 'channel-create-topic', placeholder: 'What this channel is for (optional)', 'aria-label': 'Topic' });
  const errSlot = el('p', { class: 'field-error channel-create-error' });
  const submit = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Create channel');
  const body = el('form', { class: 'channel-create-form' },
    field('Workspace', wsSelect),
    field('Name', nameInput, { help: 'Lowercase letters, digits and "-", at most 64.' }),
    field('Topic', topicInput),
    errSlot,
    el('div', { class: 'composer-actions' }, submit));
  let close = () => {};
  body.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    const name = nameInput.value.trim();
    replace(errSlot);
    if (!wsSelect.value) { replace(errSlot, 'Pick a workspace.'); return; }
    if (!CHANNEL_NAME_RE.test(name)) {
      replace(errSlot, 'The name must be lowercase letters, digits and "-", starting with a letter or digit (at most 64).');
      return;
    }
    submit.disabled = true;
    try {
      const res = await api.post('/api/channels', {
        workspace: wsSelect.value, name, ...(topicInput.value.trim() ? { topic: topicInput.value.trim() } : {}),
      });
      close();
      notify(`Channel #${res?.channel?.name ?? name} created.`, { variant: 'success' }); // UX-NOTICES
      inboxStore.refresh();
      onCreated?.(res?.channel ?? null);
    } catch (e) {
      replace(errSlot, friendlyMessage(e));
      submit.disabled = false;
    }
  });
  close = modal('New channel', body);
  return close;
}
