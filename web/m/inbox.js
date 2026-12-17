// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/inbox.js — the Inbox tab, "Threads" segment.
//
// #/inbox        the device member's thread list, in server order
// #/inbox/:id    one thread: messages, Resolve/Reopen in the top bar, a reply box
//
// Per member: every request names ctx.me.slug and nobody else's (an admin's
// list already spans every workspace). Reads GET /api/inbox, GET
// /api/inbox/:thread/messages, POST /api/inbox/:thread/read, PATCH
// /api/inbox/:thread {state}; a reply is POST /api/agent-sessions/<replyTarget>/messages
// {text, thread} (admin only — the server answers 403 to a member).
// Channels ride the same GET /api/inbox answer (its additive `channels` array); a channel page
// reads GET /api/channels/:ch/posts, posts POST …/posts {text}, marks read POST …/read and
// joins POST …/members — the only channel routes the DEVICE allowlist (DeviceRoutes.cpp)
// offers, so the page has no Leave / Archive / Create (a 403 device_scope reads "Not available
// on the phone."). GET /api/principals and GET /api/inbox/:thread/participants are NOT on that
// list: the @mention list offers the people the page has SEEN (post authors, the thread's
// authors), and the participants strip stays empty on a device until the allowlist grows.
//
// Reuse: threadRowNode, messageNode, senderLabel,
// replyTargetSessionId and totalUnread come from web/views/inbox.js by import; the channel
// ordering, card words, post node and totals from views/channels.js; the @ dropdown from
// views/mentionDropdown.js and the strip from views/participantsStrip.js.
// mountThreadView and senderIdentityNode do not fit and are not used (the
// reasons: Enter sends there, the links go
// to #/orchestrator/… and #/work/… hashes this page does not have, and there is
// no draft or retry hook.
//
// Syntax and APIs: nothing newer than web/api.js and web/dom.js already use.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice, badge } from '../dom.js';
import { emptyState, loading, errorNotice } from '../ui/states.js';
import { pref } from '../ui/prefs.js';
import { messageNode, senderLabel, replyTargetSessionId, totalUnread, groupThreads, threadCardOptions, threadCardRows } from '../views/inbox.js';
import { classify, keepPlace, messageFor, REVOKED_MESSAGE } from './net.js';
import {
  orderChannels, channelCardOptions, channelMentionUnread, channelUnread, channelPostNode, POST_PAGE,
} from '../views/channels.js';
import { CARDS_V2_CLASSES } from '../ui/page.js';
import { STATE_WORDS } from '../ui/sessionStateWords.js';
import { attachMentionDropdown } from '../views/mentionDropdown.js';
import { mountParticipantsStrip } from '../views/participantsStrip.js';
import { createImageAttachments } from '../views/imageAttachments.js';
import { droppedNote } from '../views/attachmentsView.js';
import { settledPost, deliveryNodes } from '../views/mentionDelivery.js';

export const DRAFT_PREFIX = 'kaarne.m.draft.reply.';
const MAX_BOX_ROWS = 6;

export const NOT_ADMIN_TEXT = 'Replying needs an admin account';

const draftPref = (threadId) => pref(DRAFT_PREFIX + threadId);

// ---------------------------------------------------------------------------
// Pure helpers (tested)
// ---------------------------------------------------------------------------

// A user_to_agent message says "You" when its `author` is this member or absent,
// otherwise that member's slug. (An agent_to_user message is the sender's role.)
export function authorLabel(msg, meSlug, sender) {
  if (msg.direction === 'agent_to_user') return senderLabel(sender);
  return !msg.author || msg.author === meSlug ? 'You' : String(msg.author);
}

// The thread's one-line sender: "Role · title".
export function senderLine(t) {
  const label = senderLabel(t);
  return t?.senderTitle ? `${label} · ${t.senderTitle}` : label;
}

// Where an origin link goes: a plan has a page on the phone; everything else is
// plain text (no task page; the sender's session links to #/sessions/:id).
export function originPlanHash(origin) {
  if (!origin) return null;
  const planId = origin.kind === 'plan' ? origin.id : origin.planId;
  return planId ? `#/plans/${encodeURIComponent(planId)}` : null;
}

// The sender's session page: the lineage head — the live iteration — else the origin.
export function senderSessionHash(data) {
  const id = data?.lineageHeadSessionId ?? data?.originSessionId;
  return id ? `#/sessions/${encodeURIComponent(id)}` : null;
}

const ORIGIN_KIND = { task: 'Task', plan: 'Plan', question: 'Question' };

// ---------------------------------------------------------------------------
// The list
// ---------------------------------------------------------------------------

const state = {
  threads: [],
  channels: [],
  loaded: false,
  listeners: new Set(),
};

// The `#` picker's threads and channels, from this page's own copy of GET /api/inbox.
const feedRows = () => ({ threads: state.threads, channels: state.channels });

export function resetForTests() {
  state.threads = [];
  state.channels = [];
  state.loaded = false;
  state.listeners.clear();
}

function inboxPath(ctx) {
  return `/api/inbox?user=${encodeURIComponent(ctx.me.slug)}`;
}

async function loadThreads(ctx) {
  const res = await api.get(inboxPath(ctx), { fresh: true });
  state.threads = res?.threads ?? [];
  state.channels = res?.channels ?? []; // additive: absent on an older server
  state.loaded = true;
  // The Inbox badge counts both shapes: unread thread messages and the unread of the channels
  // I have joined (a channel I have not joined carries no count).
  ctx.setBadge('inbox', totalUnread(state.threads, state.channels));
  for (const fn of [...state.listeners]) fn();
  return state.threads;
}

// Runs on every shell tick, mounted or not: keeps the Inbox badge current.
export async function poll(ctx) {
  if (!ctx.me) return;
  await loadThreads(ctx);
}

// Threads: the phone draws the desktop's list card -- the kit state card's
// classes (its 3px state edge, the dot), the header line, the chips and the LAST / WITH rows
// (views/inbox.js threadCardOptions / threadCardRows) -- instead of threadRowNode's row. The title is
// the link; its ::after covers the card (one tap target, the packed channel cards' pattern).
const stateDot = (st) => el('span', { class: 'card--state-dot', role: 'img', title: STATE_WORDS[st], 'aria-label': STATE_WORDS[st] });

function threadRow(t) {
  const o = threadCardOptions(t);
  return el('li', {
    class: `m-thread-row card--state card--state-${o.state} inbox-list-card inbox-thread-card`,
    'data-state': o.state, 'data-thread': t.threadId,
  },
    el('div', { class: 'card--state-top' },
      stateDot(o.state),
      el('a', { class: 'card--state-title m-thread-open', href: `#/inbox/${encodeURIComponent(t.threadId)}` }, o.title),
      el('span', { class: 'card--state-meta muted', title: t.lastActivityAt || '' }, o.meta)),
    el('div', { class: 'card--state-chips' }, o.chips.filter(Boolean)),
    el('div', { class: 'card--state-line' }, threadCardRows(t)));
}

// The words a channel action's failure reads as: the phone-specific lines for the cases the
// shell knows (net.js), the server's own sentence for the rest (a 403 on a channel is not
// "needs an admin account": net.js's `forbidden` line would be wrong here).
export function channelErrorText(err) {
  const kind = classify(err);
  if (kind === 'forbidden' || kind === 'other') return friendlyMessage(err);
  return messageFor(err);
}

function channelHash(channelId) {
  return `#/inbox/${encodeURIComponent(channelId)}`;
}

// One channel as a packed card (the words and chips come from views/channels.js's
// channelCardOptions, the desktop card's own data). The title is the link; its ::after covers
// the card, the Join button sits above that.
// The same card paint as a thread card (the kit state card's classes, its dot and edge); still
// packed two to a row where the phone is wide enough.
export function channelCard(ch, { onJoin = null } = {}) {
  const o = channelCardOptions(ch, false, { onJoin });
  return el('li', {
    class: `m-channel-card card--state card--state-${o.state} inbox-list-card inbox-channel-card` + (o.state === 'needs-you' ? ' m-channel-needs' : '') + (ch.joined ? '' : ' m-channel-away'),
    'data-state': o.state, 'data-channel': ch.channelId,
  },
    el('div', { class: 'm-channel-top card--state-top' },
      stateDot(o.state),
      el('a', { class: 'm-channel-open card--state-title', href: channelHash(ch.channelId) }, o.title)),
    o.chips.length ? el('div', { class: 'm-channel-chips' }, o.chips) : null,
    el('div', { class: 'm-channel-line' }, o.line),
    el('div', { class: 'm-channel-ws muted', title: ch.lastActivityAt || '' }, [o.foot, o.meta].filter(Boolean).join(' · ')));
}

// One group of the list as the kit's panel markup (flow, always open): the heading -- title,
// summary, count -- then the body. The card system's header rule (Appearance > Headers) draws it.
function groupNode(key, title, summary, extra, body) {
  return el('section', { class: `panel m-group m-group-${key}`, 'data-state': 'expanded' },
    el('div', { class: 'panel-header' },
      el('span', { class: 'panel-title m-group-title' }, title),
      summary ? el('span', { class: 'panel-summary' }, summary) : null,
      extra),
    el('div', { class: 'panel-body' }, body));
}

function renderList(container, ctx) {
  // Redraws on every poll that changed something (a new thread, a new reply, a
  // read flag, a channel's counts) and on nothing else, keeping the scroll position; an
  // unchanged poll leaves the rows alone so a tap in flight is not eaten.
  let shown = null;
  const joinErr = el('p', { class: 'm-join-err', role: 'alert' });
  const joining = new Set();

  async function join(ch) {
    if (joining.has(ch.channelId)) return;
    joining.add(ch.channelId);
    replace(joinErr);
    try {
      await api.post(`/api/channels/${encodeURIComponent(ch.channelId)}/members`, {});
      await loadThreads(ctx);
    } catch (e) {
      replace(joinErr, `Could not join #${ch.name} — ${channelErrorText(e)}`);
      if (classify(e) === 'unauthorized') ctx.report(e);
    } finally {
      joining.delete(ch.channelId);
    }
  }

  const draw = () => {
    const sig = JSON.stringify([state.threads, state.channels]);
    if (sig === shown) return;
    shown = sig;
    keepPlace(ctx, () => {
      if (!state.threads.length && !state.channels.length) {
        replace(container, emptyState({ icon: 'mail', text: 'No messages yet. An agent’s message to you lands here.' }));
        return;
      }
      // The threads in three groups -- Needs you (every unread one), Open, Resolved -- each in
      // the server's order (views/inbox.js groupThreads); then Channels. Open and Resolved only
      // when they hold something; Needs you says so when nothing waits.
      const groups = [];
      const g = groupThreads(state.threads);
      const list = (rows) => el('ul', { class: 'task-list m-threads inbox-card-list' }, rows.map((t) => threadRow(t)));
      const unreadThreads = g.needs.reduce((n, t) => n + (t.unreadCount || 0), 0);
      groups.push(groupNode('needs', 'Needs you', null,
        unreadThreads > 0 ? el('span', { class: 'm-group-count' }, String(unreadThreads)) : null,
        g.needs.length ? list(g.needs)
          : el('p', { class: 'muted m-group-empty' }, state.threads.length ? 'Nothing waits for you.' : 'No threads yet.')));
      if (g.open.length) groups.push(groupNode('open', 'Open', `${g.open.length} read`, null, list(g.open)));
      if (g.resolved.length) groups.push(groupNode('resolved', 'Resolved', String(g.resolved.length), null, list(g.resolved)));
      if (state.channels.length) {
        const mentions = state.channels.reduce((n, c) => n + channelMentionUnread(c), 0);
        const unread = state.channels.reduce((n, c) => n + channelUnread(c), 0);
        groups.push(groupNode('channels', 'Channels', null,
          [mentions > 0 ? el('span', { class: 'm-group-mention' }, badge('critical', `@${mentions}`)) : null,
            unread > 0 ? el('span', { class: 'm-group-count' }, String(unread)) : null],
          [joinErr, el('ul', { class: 'm-channels' }, orderChannels(state.channels).map((ch) => channelCard(ch, { onJoin: join })))]));
      }
      replace(container, el('div', { class: `m-threads-list ${CARDS_V2_CLASSES}` }, groups));
    });
  };
  state.listeners.add(draw);
  replace(container, loading('Loading threads…'));
  loadThreads(ctx).catch((e) => {
    if (!state.loaded) replace(container, errorNotice(e));
    ctx.report(e);
  });
  return () => { state.listeners.delete(draw); };
}

// ---------------------------------------------------------------------------
// One thread
// ---------------------------------------------------------------------------

// The sender, collapsed to one line; a tap shows where the thread came from.
function senderNode(data) {
  const planHash = originPlanHash(data.origin);
  const chain = (data.parentChain ?? []).map((hop) => `${hop.role || 'Agent'} ${hop.shortId ?? hop.sessionId}`);
  const sessionId = data.lineageHeadSessionId ?? data.originSessionId;
  const rows = [];
  if (data.origin) {
    const word = ORIGIN_KIND[data.origin.kind] ?? data.origin.kind;
    const text = `${word} ${data.origin.shortId ?? data.origin.id}${data.origin.title ? ` — ${data.origin.title}` : ''}`;
    rows.push(el('div', {}, planHash ? el('a', { href: planHash }, text) : text));
  }
  if (chain.length) rows.push(el('div', {}, `via ${chain.join(' ← ')}`));
  if (sessionId) {
    // The session page (read only). The chain hops above stay text.
    rows.push(el('div', {}, el('a', { class: 'm-sender-session', href: senderSessionHash(data) },
      `Session ${String(sessionId).slice(0, 8)}${data.senderStatus ? ` · ${data.senderStatus}` : ''} — open`,
      el('span', { 'aria-hidden': 'true' }, ' ›'))));
  }
  if (data.senderDeleted) rows.push(el('div', {}, 'This session was deleted.'));
  const details = el('div', { class: 'm-sender-details muted small m-hidden' }, rows);
  const toggle = el('button', {
    class: 'm-sender-toggle', type: 'button', 'aria-expanded': 'false',
    onclick: () => {
      const open = details.classList.toggle('m-hidden') === false;
      toggle.setAttribute('aria-expanded', open ? 'true' : 'false');
    },
  }, el('span', { class: 'm-sender-line' }, senderLine(data)),
    data.state ? badge(data.state === 'open' ? 'info' : 'neutral', data.state) : null, // the heading carries the state
    el('span', { class: 'm-sender-caret', 'aria-hidden': 'true' }, '▾'));
  return el('div', { class: 'm-sender' }, toggle, rows.length ? details : null);
}

function messagesNode(data, ctx) {
  const list = (data.messages ?? []).map((m) => {
    const node = messageNode(m, data, { post: true, ids: false }); // the desktop's post card
    if (m.direction !== 'agent_to_user') {
      const who = node.querySelector('.inbox-message-author');
      if (who) who.textContent = authorLabel(m, ctx.me.slug, data);
    }
    return node;
  });
  return el('div', { class: 'inbox-message-list m-messages' }, list);
}

function renderThread(container, ctx) {
  const threadId = ctx.route.params.thread;
  const enc = encodeURIComponent(threadId);
  const messagesPath = `/api/inbox/${enc}/messages`;
  let disposed = false;
  let data = null;
  let lastSig = '';

  container.classList.add('m-fill'); // the reply box sits at the bottom even when the thread is short
  const messagesSlot = el('div', { class: 'm-messages-slot' });
  const replySlot = el('div', { class: 'm-reply-slot m-strip' });
  const senderSlot = el('div', {});
  const participantsSlot = el('div', { class: 'm-participants-slot' });
  const page = el('div', { class: `m-thread-page ${CARDS_V2_CLASSES}` },
    senderSlot, participantsSlot, messagesSlot, replySlot);
  // The strip: who takes part. A device may not read the route yet (see the header): the
  // helper then leaves the slot empty and the thread is untouched.
  let strip = null;
  // The @mention dropdown on the reply box, in thread mode (an @s: agent is shown greyed).
  let mention = null;
  const workspaceSlug = () => state.threads.find((t) => t.threadId === threadId)?.workspaceSlug ?? null;
  let replyBox = null;
  let mentionWorkspace = null;
  // (Re)attaches the dropdown to the reply box; the box itself is never rebuilt, so typed text stays.
  const attachMention = () => {
    if (mention) { mention.detach(); mention = null; }
    if (!replyBox) return;
    mentionWorkspace = workspaceSlug();
    mention = attachMentionDropdown(replyBox, { workspace: mentionWorkspace, thread: true, members: seenPeople, conversations: feedRows });
  };
  // A deep link can open the thread before the list was read: the thread's workspace (where the
  // @s: agents come from) is known once it has been.
  if (!state.loaded) {
    loadThreads(ctx).then(() => { if (replyBox && mentionWorkspace == null && workspaceSlug()) attachMention(); }, () => {});
  }
  // Who the page has seen in this thread: the authors of the member messages.
  const seenPeople = () => {
    const slugs = [];
    for (const m of data?.messages ?? []) {
      if (m.direction !== 'agent_to_user' && m.author && m.author !== ctx.me.slug && slugs.indexOf(m.author) === -1) slugs.push(m.author);
    }
    return slugs.map((slug) => ({ slug, label: slug }));
  };
  replace(container, loading('Loading thread…'));

  const signature = (d) => (d.messages ?? []).map((m) => `${m.id}:${m.readAt ? 1 : 0}`).join('|') + `#${d.state}`;

  function markRead() {
    api.post(`/api/inbox/${enc}/read`, {}).then(() => loadThreads(ctx), () => {});
  }

  // --- Resolve / Reopen (top bar) ---
  const stateBtn = el('button', { class: 'btn btn-small', type: 'button' }, '');
  const stateErr = el('div', { class: 'm-state-err' });
  function paintStateBtn() {
    stateBtn.textContent = data.state === 'open' ? 'Resolve' : 'Reopen';
  }
  stateBtn.addEventListener('click', async () => {
    stateBtn.disabled = true;
    replace(stateErr);
    try {
      const next = data.state === 'open' ? 'resolved' : 'open';
      const res = await api.patch(`/api/inbox/${enc}`, { state: next });
      data = { ...data, state: res?.state ?? next };
      lastSig = signature(data);
      paintStateBtn();
      drawReply();
      loadThreads(ctx).catch(() => {});
    } catch (e) {
      replace(stateErr, notice('critical', 'Could not change the thread.'));
      if (classify(e) === 'unauthorized') ctx.report(e);
    } finally {
      stateBtn.disabled = false;
    }
  });

  // --- the reply box ---
  function drawReply() {
    if (disposed || !data) return;
    if (mention) { mention.detach(); mention = null; }
    replyBox = null;
    if (data.state !== 'open') {
      replace(replySlot, el('p', { class: 'muted m-reply-note' }, 'This thread is resolved — reopen it to reply.'));
      return;
    }
    if (!ctx.me.isAdmin) {
      replace(replySlot, el('p', { class: 'muted m-reply-note' }, NOT_ADMIN_TEXT));
      return;
    }
    const target = replyTargetSessionId(data);
    if (!target) {
      replace(replySlot, el('p', { class: 'muted m-reply-note' },
        'The agent that owned this thread was deleted — nobody can receive a reply. The history stays readable.'));
      return;
    }
    const drafts = draftPref(threadId);
    const box = el('textarea', {
      class: 'm-reply-input', rows: '2', placeholder: 'Reply…', 'aria-label': 'Reply',
    });
    box.value = drafts.get() ?? '';
    const sendBtn = el('button', { class: 'btn btn-primary m-send-btn', type: 'button' }, 'Send');
    const fail = el('div', { class: 'm-send-fail m-hidden', role: 'alert' });
    // The composer's pipeline; the file picker offers the camera roll.
    const imgs = createImageAttachments({ message: fail });
    box.addEventListener('paste', imgs.onPaste);
    const ignoredNote = el('p', { class: 'muted small m-ignored-mentions' });
    let sending = false;

    // Grow with the text up to a few lines; the page scrolls after that.
    const fit = () => {
      const lines = String(box.value).split('\n').length;
      box.setAttribute('rows', String(Math.min(MAX_BOX_ROWS, Math.max(2, lines))));
    };
    fit();
    box.addEventListener('input', () => {
      drafts.set(box.value === '' ? null : box.value);
      fit();
    });

    async function send() {
      const text = box.value.trim();
      if ((!text && !imgs.count()) || sending) return; // an image alone is a reply
      sending = true;
      sendBtn.disabled = true;
      fail.classList.add('m-hidden');
      let sent = null;
      try {
        // `thread` is the field the route reads (ApiRoutes.cpp). A reply goes to
        // the lineage head — the live iteration; the server also routes the
        // writing iteration's id there.
        const payload = { text, thread: threadId };
        if (imgs.count()) payload.images = imgs.images();
        sent = await api.post(`/api/agent-sessions/${encodeURIComponent(target)}/messages`, payload);
      } catch (e) {
        // The text stays where it is (box and draft). Nothing re-sends by itself.
        replace(fail, 'Not sent — ', el('button', { class: 'm-retry', type: 'button', onclick: send }, 'Retry'));
        fail.classList.remove('m-hidden');
        sending = false;
        sendBtn.disabled = false;
        if (classify(e) === 'unauthorized') ctx.report(e);
        return;
      }
      sending = false;
      sendBtn.disabled = false;
      box.value = '';
      imgs.clear();
      drafts.set(null);
      fit();
      const droppedMsg = droppedNote(sent);
      if (droppedMsg) { replace(fail, droppedMsg); fail.classList.remove('m-hidden'); }
      // An @s: mention in a thread reply stays text; say so rather than leave it looking delivered.
      const ignored = Array.isArray(sent?.ignoredMentions) ? sent.ignoredMentions : [];
      if (ignored.length) {
        replace(ignoredNote, `Not sent to ${ignored.join(', ')} — threads reach the agent lineage only.`);
        if (!ignoredNote.parentNode) replySlot.append(ignoredNote);
      } else if (ignoredNote.parentNode) {
        ignoredNote.remove();
      }
      if (strip) strip.refresh(); // the reply may have @mentioned someone in
      await refresh(true);
      // The badges and the thread list follow at once, not at the next tick.
      loadThreads(ctx).catch(() => {});
      if (typeof ctx.refresh === 'function') Promise.resolve(ctx.refresh()).catch(() => {});
    }
    sendBtn.addEventListener('click', send);
    replace(replySlot, imgs.strip, el('div', { class: 'm-reply' }, box, imgs.fileInput, imgs.attachBtn, sendBtn), fail);
    replyBox = box;
    attachMention();
  }

  // --- messages ---
  function drawMessages(scroll) {
    replace(messagesSlot, data.messages?.length ? messagesNode(data, ctx) : el('p', { class: 'muted' }, 'No messages in this thread.'));
    const all = messagesSlot.querySelectorAll('.inbox-message');
    const last = all[all.length - 1];
    if (scroll && last && typeof last.scrollIntoView === 'function') last.scrollIntoView(false);
  }

  async function refresh(scroll) {
    let next;
    try {
      next = await api.get(messagesPath, { fresh: true });
    } catch (e) {
      if (!data) { replace(container, errorNotice(e)); }
      ctx.report(e);
      return;
    }
    if (disposed) return;
    const first = data == null;
    const stateChanged = !first && next.state !== data.state;
    const sig = signature(next);
    const changed = sig !== lastSig;
    data = next;
    lastSig = sig;
    if (first) {
      ctx.setTitle(senderLabel(data));
      replace(container, page, stateErr);
      replace(senderSlot, senderNode(data));
      ctx.setActions(stateBtn);
      paintStateBtn();
      drawReply();
      mountParticipantsStrip(participantsSlot, threadId, { agentLabel: senderLabel(data) })
        .then((h) => { if (disposed) return; strip = h; }, () => {});
    } else if (changed && strip) {
      strip.refresh();
    }
    if (first || changed) {
      // A poll redraw (not the first paint, not the person's own send) keeps the page where it is.
      const redraw = () => {
        drawMessages(first || scroll);
        if (!first) { replace(senderSlot, senderNode(data)); paintStateBtn(); }
        if (stateChanged) drawReply();
      };
      if (first || scroll) redraw(); else keepPlace(ctx, redraw);
    }
    if ((data.messages ?? []).some((m) => m.direction === 'agent_to_user' && !m.readAt)) markRead();
  }

  refresh(true);
  const off = ctx.onPoll(() => refresh(false));
  return () => { disposed = true; off(); if (mention) { mention.detach(); mention = null; } };
}

// ---------------------------------------------------------------------------
// One channel
// ---------------------------------------------------------------------------

export const CHANNEL_DRAFT_PREFIX = 'kaarne.m.draft.channel.';

// The phone page's own links: a post's agent chip goes to the phone's session page, not the
// desktop's #/orchestrator/… hash (views/channels.js builds that one).
function phonePostNode(post, meSlug) {
  const node = channelPostNode(post, { meSlug, card: true, ids: false }); // the desktop's post card
  const link = node.querySelector('a.inbox-post-session');
  if (link && post.authorSessionId) link.setAttribute('href', `#/sessions/${encodeURIComponent(post.authorSessionId)}`);
  return node;
}

function renderChannel(container, ctx) {
  const channelId = ctx.route.params.channel;
  const base = `/api/channels/${encodeURIComponent(channelId)}`;
  const meSlug = ctx.me.slug;
  let disposed = false;
  let loaded = false;
  let posts = [];
  let more = false;
  let joined = false;
  let meta = null; // { name, workspaceSlug, topic, archivedAt }
  let mention = null;

  container.classList.add('m-fill');
  const headSlot = el('div', { class: 'm-channel-info' });
  const olderSlot = el('div', { class: 'm-channel-older' });
  const postsSlot = el('div', { class: 'm-messages-slot' });
  const replySlot = el('div', { class: 'm-reply-slot m-strip' });
  const page = el('div', { class: `m-thread-page m-channel-page ${CARDS_V2_CLASSES}` }, headSlot, olderSlot, postsSlot, replySlot);
  const errSlot = el('p', { class: 'm-channel-err', role: 'alert' });
  replace(container, loading('Loading channel…'));

  const newest = () => (posts.length ? posts[posts.length - 1].postId : null);
  const archived = () => Boolean(meta && meta.archivedAt);
  const drafts = pref(CHANNEL_DRAFT_PREFIX + channelId);

  // The people this page has seen posting here (the dropdown's member list on a device).
  const seenPeople = () => {
    const slugs = [];
    for (const p of posts) {
      if (p.authorKind !== 'session' && p.author && p.author !== meSlug && slugs.indexOf(p.author) === -1) slugs.push(p.author);
    }
    return slugs.map((slug) => ({ slug, label: slug }));
  };

  function reportIfRevoked(e) {
    if (classify(e) === 'unauthorized') ctx.report(e);
  }

  function markRead() {
    if (!joined || disposed || newest() == null) return;
    api.post(`${base}/read`, {}).then(() => loadThreads(ctx), () => {});
  }

  const joinBtn = el('button', { class: 'btn btn-small btn-primary channel-join-btn', type: 'button' }, 'Join');

  function drawHead() {
    const rows = [];
    if (meta.topic) rows.push(el('p', { class: 'm-channel-topic' }, meta.topic));
    rows.push(el('p', { class: 'muted small m-channel-meta' },
      `${meta.workspaceSlug || ''}${archived() ? ' · archived' : (joined ? ' · joined' : ' · not joined')}`));
    replace(headSlot, rows);
    ctx.setActions(!joined && !archived() ? joinBtn : null);
  }

  joinBtn.addEventListener('click', async () => {
    joinBtn.disabled = true;
    replace(errSlot);
    try {
      await api.post(`${base}/members`, {});
      joined = true;
      drawHead();
      drawReply();
      loadThreads(ctx).catch(() => {});
      markRead();
    } catch (e) {
      replace(errSlot, `Could not join — ${channelErrorText(e)}`);
      reportIfRevoked(e);
    } finally {
      joinBtn.disabled = false;
    }
  });

  function drawPosts(scroll) {
    replace(postsSlot, posts.length
      ? el('div', { class: 'inbox-message-list m-messages' }, posts.map((p) => phonePostNode(p, meSlug)))
      : el('p', { class: 'muted' }, 'No posts yet.'));
    const all = postsSlot.querySelectorAll('.channel-post');
    const last = all[all.length - 1];
    if (scroll && last && typeof last.scrollIntoView === 'function') last.scrollIntoView(false);
  }

  function drawOlder() {
    replace(olderSlot, more
      ? el('button', {
          class: 'btn btn-small m-load-older', type: 'button',
          onclick: async (ev) => {
            const btn = ev.currentTarget;
            btn.disabled = true;
            replace(errSlot);
            try {
              const older = await api.get(`${base}/posts?before=${posts[0].postId}&limit=${POST_PAGE}`, { fresh: true });
              if (disposed) return;
              posts = (older.posts || []).concat(posts);
              more = Boolean(older.more);
              keepPlace(ctx, () => drawPosts(false));
            } catch (e) {
              replace(errSlot, channelErrorText(e));
              reportIfRevoked(e);
            }
            drawOlder();
          },
        }, 'Load older posts')
      : null);
  }

  function drawReply() {
    if (disposed) return;
    if (mention) { mention.detach(); mention = null; }
    if (archived()) {
      replace(replySlot, el('p', { class: 'muted m-reply-note' }, 'This channel is archived — it is read-only.'));
      return;
    }
    if (!joined) {
      replace(replySlot, el('p', { class: 'muted m-reply-note m-channel-join-hint' }, 'Join this channel to post. Reading is open to the workspace.'));
      return;
    }
    // Any member who joined may post: there is no admin gate on a channel (a thread reply keeps it).
    const box = el('textarea', {
      class: 'm-reply-input', rows: '2', placeholder: 'Post… @name for a person, @s: then pick a running agent', 'aria-label': 'Post to channel',
    });
    box.value = drafts.get() || '';
    const sendBtn = el('button', { class: 'btn btn-primary m-send-btn', type: 'button' }, 'Post');
    const fail = el('div', { class: 'm-send-fail m-hidden', role: 'alert' });
    const imgs = createImageAttachments({ message: fail }); // posts carry them as `attachments`
    box.addEventListener('paste', imgs.onPaste);
    const note = el('p', { class: 'muted small m-unresolved-mentions' });
    // The hint before Post -- a bare `@s` matches nobody (desktop parity).
    const hint = el('p', { class: 'small mention-hint m-mention-hint', role: 'status' });
    let sending = false;
    const fit = () => {
      const lines = String(box.value).split('\n').length;
      box.setAttribute('rows', String(Math.min(MAX_BOX_ROWS, Math.max(2, lines))));
    };
    fit();
    box.addEventListener('input', () => {
      drafts.set(box.value === '' ? null : box.value);
      fit();
    });

    async function send() {
      const text = box.value.trim();
      if ((!text && !imgs.count()) || sending) return; // an image alone is a post
      sending = true;
      sendBtn.disabled = true;
      fail.classList.add('m-hidden');
      let res = null;
      try {
        const payload = { text };
        if (imgs.count()) payload.attachments = imgs.images();
        res = await api.post(`${base}/posts`, payload);
      } catch (e) {
        // The text stays where it is (box and draft). Nothing re-sends by itself; a Retry is
        // offered only where trying again can help (no connection, rate limit).
        const kind = classify(e);
        const again = kind === 'network' || kind === 'rate';
        replace(fail, `Not sent — ${channelErrorText(e)} `,
          again ? el('button', { class: 'm-retry', type: 'button', onclick: send }, 'Retry') : null);
        fail.classList.remove('m-hidden');
        sending = false;
        sendBtn.disabled = false;
        reportIfRevoked(e);
        return;
      }
      sending = false;
      sendBtn.disabled = false;
      box.value = '';
      replace(hint);
      imgs.clear();
      drafts.set(null);
      fit();
      const droppedMsg = droppedNote(res);
      if (droppedMsg) { replace(fail, droppedMsg); fail.classList.remove('m-hidden'); }
      // The POST's post is read before the wake: the footer is written from the settled one.
      const post = await settledPost(api, base, res);
      if (post && !posts.some((p) => p.postId === post.postId)) posts = posts.concat([post]);
      drawPosts(true);
      const lines = await deliveryNodes(res, post, { channelName: meta.name, workspace: meta.workspaceSlug });
      if (lines.length) {
        replace(note, ...lines);
        if (!note.parentNode) replySlot.append(note);
      } else if (note.parentNode) {
        note.remove();
      }
      loadThreads(ctx).catch(() => {});
      if (typeof ctx.refresh === 'function') Promise.resolve(ctx.refresh()).catch(() => {});
    }
    sendBtn.addEventListener('click', send);
    replace(replySlot, imgs.strip, el('div', { class: 'm-reply' }, box, imgs.fileInput, imgs.attachBtn, sendBtn), hint, fail);
    mention = attachMentionDropdown(box, {
      workspace: meta.workspaceSlug, channel: true, members: seenPeople, conversations: feedRows,
      onHint: (hints) => replace(hint, hints.join(' ')),
    });
  }

  function drawAll(scroll) {
    ctx.setTitle(`#${meta.name}`);
    drawHead();
    drawOlder();
    drawPosts(scroll);
    drawReply();
  }

  async function load() {
    const feedRow = state.channels.find((c) => c.channelId === channelId) || null;
    // The full row (topic, archived): best effort, the feed's row already names the channel.
    const fullRow = (async () => {
      try {
        const ws = feedRow && feedRow.workspaceSlug ? `&workspace=${encodeURIComponent(feedRow.workspaceSlug)}` : '';
        const rows = await api.get(`/api/channels?user=${encodeURIComponent(meSlug)}${ws}`, { fresh: true });
        return ((rows && rows.channels) || []).find((c) => c.channelId === channelId) || null;
      } catch (e) {
        return null;
      }
    })();
    let first;
    try {
      first = await api.get(`${base}/posts?limit=${POST_PAGE}`, { fresh: true });
    } catch (e) {
      if (disposed) return;
      replace(container, errorNotice(e));
      ctx.report(e);
      return;
    }
    const full = await fullRow;
    if (disposed) return;
    posts = (first.posts || []).slice();
    more = Boolean(first.more);
    joined = Boolean(first.joined);
    meta = Object.assign({ name: 'channel', workspaceSlug: null, topic: null, archivedAt: null }, feedRow || {}, full || {});
    loaded = true;
    replace(container, page, errSlot);
    drawAll(true);
    markRead();
  }

  // Posts newer than the newest drawn, on the shell's own tick (FAST_POLL on the Inbox tab);
  // a failed read keeps what is drawn.
  async function refresh() {
    if (!loaded || disposed) return;
    const after = newest();
    let fresh;
    try {
      fresh = await api.get(`${base}/posts?${after != null ? `after=${after}&` : ''}limit=${POST_PAGE}`, { fresh: true });
    } catch (e) {
      ctx.report(e);
      return;
    }
    if (disposed) return;
    const wasJoined = joined;
    joined = Boolean(fresh.joined);
    const added = (fresh.posts || []).filter((p) => !posts.some((q) => q.postId === p.postId));
    if (joined !== wasJoined) {
      // Joined or left on another device: the head and the box follow (a typed draft is kept in the pref).
      keepPlace(ctx, () => { drawHead(); drawReply(); });
    }
    if (!added.length) return;
    posts = posts.concat(added);
    keepPlace(ctx, () => drawPosts(false));
    markRead();
  }

  load();
  const off = ctx.onPoll(() => refresh());
  return () => {
    disposed = true;
    off();
    if (mention) { mention.detach(); mention = null; }
  };
}

// ---------------------------------------------------------------------------
// The view contract
// ---------------------------------------------------------------------------

export function render(container, ctx) {
  if (ctx.route.name === 'thread') return renderThread(container, ctx);
  if (ctx.route.name === 'channel') return renderChannel(container, ctx);
  return renderList(container, ctx);
}
