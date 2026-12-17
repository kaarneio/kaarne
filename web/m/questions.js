// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/questions.js — the Questions tab.
//
// #/questions      the open questions (GET /api/work/questions, scoped by the server
//                  to the member's workspaces)
// #/questions/:id  one question: each option a full-width card, a text box, a fixed
//                  Answer button, a confirmation sheet repeating the option and the
//                  text, then ONE PATCH {answer?, chosen_option?}. Proposals have
//                  Accept → PATCH {chosen_proposal_id} (also confirmed). No withdraw.
//
// Ruling is admin-only (the server answers 403 to a member), so for a member the
// Answer and Accept controls are replaced by "Ruling needs an admin account".
// The answer text is a draft kept in localStorage until it is sent; a failed send
// keeps the text and says "Not sent — Retry"; nothing is re-sent by itself.
//
// Reuse: renderMarkdown, priorityChip / badge, confirm,
// questionStatusBadge, pref. openQuestionNode (views/workQuestionCard.js) is NOT
// used: it sends on one tap with no confirmation, carries Withdraw, offers
// Propose, and its module imports quickChat.js (the right rail's chat) for the
// Ask AI button.
//
// Ask AI about an item: an "Ask AI" button under the title opens the Ask AI tab on a fresh chat
// about the question (askAboutButton, ask.js; admin only, like the tab).
//
// Question images (read half): the images a question carries — row.attachments under the
// question text, row.answer_attachments under the ruling, p.attachments on each proposal ([{n,name,mediaType,bytes,url}],
// the shape the desktop card reads) — draw as thumbnails through attachmentsNode, the strip the phone Inbox draws; a tap
// opens the full image. Read only: no picker in the ruling box, the PATCH is unchanged. A member sees the images too.
//
// Syntax and APIs: nothing newer than web/api.js and web/dom.js already use.

import { api } from '../api.js';
import { el, replace, notice, priorityChip, fmtAgo } from '../dom.js';
import { renderMarkdown } from '../render/markdown.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js';
import { emptyState, loading, errorNotice } from '../ui/states.js';
import { confirm } from '../ui/dialog.js';
import { pref } from '../ui/prefs.js';
import { questionStatusBadge } from '../views/workShared.js';
import { attachmentsNode } from '../views/attachmentsView.js';
import { classify, keepPlace } from './net.js';
import { askAboutButton } from './ask.js';

export const DRAFT_PREFIX = 'kaarne.m.draft.answer.';
export const NOT_ADMIN_TEXT = 'Ruling needs an admin account';
export const QUESTIONS_PATH = '/api/work/questions';

const draftPref = (id) => pref(DRAFT_PREFIX + id);

// Question and proposal text is markdown written by an agent. If rendering it ever
// throws, show the text as it is rather than lose the question.
function markdownNode(source) {
  try {
    return renderMarkdown(source, { ids: false });
  } catch {
    return el('p', { class: 'm-plain' }, String(source ?? ''));
  }
}

// ---------------------------------------------------------------------------
// Pure helpers (tested)
// ---------------------------------------------------------------------------

// The ruling PATCH body: only the fields that were given. Text and an option are
// independent, so choosing an option never drops the text and the reverse.
export function rulingBody(text, chosen) {
  const body = {};
  const t = String(text ?? '').trim();
  if (t) body.answer = t;
  if (chosen != null) body.chosen_option = chosen;
  return body;
}

export const hasSubstance = (text, chosen) => Boolean(String(text ?? '').trim()) || chosen != null;

export const openQuestions = (rows) => (rows ?? []).filter((q) => q.status === 'open');

// ---------------------------------------------------------------------------
// Shared state: one fetch per tick feeds the badge and the open page
// ---------------------------------------------------------------------------

const state = { questions: [], loaded: false, listeners: new Set() };

export function resetForTests() {
  state.questions = [];
  state.loaded = false;
  state.listeners.clear();
}

async function loadQuestions(ctx) {
  const rows = await api.get(QUESTIONS_PATH, { fresh: true });
  state.questions = Array.isArray(rows) ? rows : [];
  state.loaded = true;
  ctx.setBadge('questions', openQuestions(state.questions).length);
  for (const fn of [...state.listeners]) fn();
}

// Every tick, mounted or not: keeps the Questions badge current.
export async function poll(ctx) {
  if (!ctx.me) return;
  await loadQuestions(ctx);
}

function replaceRow(row) {
  const i = state.questions.findIndex((q) => q.question_id === row.question_id);
  if (i === -1) state.questions.push(row); else state.questions[i] = row;
}

// ---------------------------------------------------------------------------
// The list
// ---------------------------------------------------------------------------

function listRow(q) {
  const proposals = (q.proposals ?? []).length;
  return el('li', { class: 'm-q-row' },
    el('a', { class: 'm-q-link', href: `#/questions/${encodeURIComponent(q.question_id)}` },
      el('span', { class: 'm-q-title' }, q.title),
      el('span', { class: 'm-q-meta' },
        priorityChip(q.priority),
        q.workspace_id ? el('span', { class: 'm-q-ws muted' }, q.workspace_id) : null,
        proposals ? el('span', { class: 'muted' }, `${proposals} proposal${proposals === 1 ? '' : 's'}`) : null,
        el('span', { class: 'muted' }, fmtAgo(q.created_at)))));
}

function renderList(container, ctx) {
  // A poll that brought a new question, or took one away (ruled on the desktop),
  // redraws the list in place; one that changed nothing leaves it alone.
  let shown = null;
  const draw = () => {
    const open = openQuestions(state.questions);
    const sig = JSON.stringify(open);
    if (sig === shown) return;
    shown = sig;
    keepPlace(ctx, () => {
      if (!open.length) {
        replace(container, emptyState({ icon: 'help', text: 'No open questions.' }));
        return;
      }
      replace(container, el('ul', { class: 'm-q-list' }, open.map(listRow)));
    });
  };
  state.listeners.add(draw);
  replace(container, loading('Loading questions…'));
  loadQuestions(ctx).catch((e) => {
    if (!state.loaded) replace(container, errorNotice(e));
    ctx.report(e);
  });
  return () => { state.listeners.delete(draw); };
}

// ---------------------------------------------------------------------------
// One question
// ---------------------------------------------------------------------------

function optionBody(opt) {
  return [
    el('span', { class: 'm-option-label' }, opt.label, opt.recommended ? el('span', { class: 'rec-tag' }, 'recommended') : null),
    opt.body ? el('span', { class: 'm-option-body' }, linkifyText(opt.body, { fileLink: viewerFileLink, ids: false })) : null,
  ];
}

// The thumbnails of one body of text; null when there are none. Wrapped so the phone stylesheet has one hook.
export function imagesNode(attachments) {
  const strip = attachmentsNode(attachments);
  return strip ? el('div', { class: 'm-q-images' }, strip) : null;
}

function confirmBody(q, text, chosen, proposal) {
  const lines = [];
  lines.push(el('span', { class: 'm-confirm-line m-confirm-q' }, q.title));
  if (proposal) {
    lines.push(el('span', { class: 'm-confirm-line' }, 'Accept this proposal as the ruling:'));
    lines.push(el('span', { class: 'm-confirm-line m-confirm-text' }, linkifyText(proposal.body, { fileLink: viewerFileLink, ids: false })));
  } else {
    if (chosen != null) {
      const opt = (q.options ?? [])[chosen];
      lines.push(el('span', { class: 'm-confirm-line' }, el('strong', {}, 'Option: '), opt ? opt.label : `#${chosen + 1}`));
    }
    const t = String(text ?? '').trim();
    if (t) lines.push(el('span', { class: 'm-confirm-line m-confirm-text' }, el('strong', {}, 'Text: '), t));
  }
  return el('span', { class: 'm-confirm' }, lines);
}

function renderQuestion(container, ctx) {
  const id = ctx.route.params.id;
  const drafts = draftPref(id);
  let q = null;
  let disposed = false;
  let chosen = null;
  let shown = '';
  let sending = false;

  container.classList.add('m-fill'); // the Answer bar sits at the bottom even when the question is short
  const box = el('textarea', { class: 'm-answer-input', rows: '4', placeholder: 'Your answer (optional if you pick an option)…', 'aria-label': 'Your answer' });
  box.value = drafts.get() ?? '';
  box.addEventListener('input', () => { drafts.set(box.value === '' ? null : box.value); });
  const hint = el('div', { class: 'm-q-hint', role: 'status' });
  const fail = el('div', { class: 'm-send-fail m-hidden', role: 'alert' });
  const done = el('div', { class: 'm-q-done' });

  const signature = (row) => `${row.status}|${(row.proposals ?? []).length}|${row.updated_at ?? ''}`;

  async function send(body, proposal) {
    if (sending) return;
    const ok = await confirm({
      title: proposal ? 'Accept this proposal?' : 'Send this ruling?',
      body: confirmBody(q, body.answer, body.chosen_option ?? null, proposal),
      confirmLabel: proposal ? 'Accept' : 'Answer',
    });
    if (!ok || disposed) return;
    sending = true;
    fail.classList.add('m-hidden');
    let row;
    try {
      row = await api.patch(`${QUESTIONS_PATH}/${encodeURIComponent(id)}`, body);
    } catch (e) {
      sending = false;
      // The text stays (box and draft). The retry is a tap, never automatic, and
      // goes through the confirmation again.
      replace(fail, 'Not sent — ', el('button', {
        class: 'm-retry', type: 'button',
        onclick: () => { (proposal ? acceptProposal(proposal) : answer()); },
      }, 'Retry'));
      fail.classList.remove('m-hidden');
      if (classify(e) === 'unauthorized') ctx.report(e);
      return;
    }
    sending = false;
    drafts.set(null);
    box.value = '';
    chosen = null;
    if (row && row.question_id) { q = row; replaceRow(row); }
    else { q = { ...q, status: 'answered' }; }
    replace(done, notice('good', 'Answered.'));
    draw();
    ctx.setBadge('questions', openQuestions(state.questions).length);
    loadQuestions(ctx).catch(() => {});
    // The Feed count and the Inbox badge follow at once, not at the next tick.
    if (typeof ctx.refresh === 'function') Promise.resolve(ctx.refresh()).catch(() => {});
  }

  function answer() {
    if (!hasSubstance(box.value, chosen)) {
      replace(hint, 'Pick an option and/or write an answer.');
      return Promise.resolve();
    }
    replace(hint);
    return send(rulingBody(box.value, chosen), null);
  }

  function acceptProposal(p) {
    return send({ chosen_proposal_id: p.proposal_id }, p);
  }

  function proposalsNode(row, canAccept) {
    const list = row.proposals ?? [];
    if (!list.length) return null;
    return el('div', { class: 'm-proposals' },
      el('h3', { class: 'm-q-sub' }, `${list.length} proposal${list.length === 1 ? '' : 's'}`),
      list.map((p) => {
        const accepted = p.proposal_id === row.accepted_proposal_id;
        return el('div', { class: 'card m-proposal' + (accepted ? ' accepted' : '') },
          el('div', { class: 'm-proposal-body' }, markdownNode(p.body)),
          imagesNode(p.attachments),
          el('div', { class: 'muted small' }, `proposed by ${p.proposed_by ?? p.authorId ?? '—'}`, accepted ? el('span', { class: 'chosen-tag' }, 'accepted') : null),
          canAccept && !accepted
            ? el('button', { class: 'btn m-wide-btn', type: 'button', onclick: () => acceptProposal(p) }, 'Accept')
            : null);
      }));
  }

  function optionsNode(row, selectable) {
    const opts = row.options ?? [];
    if (!opts.length) return null;
    return el('div', { class: 'm-options' }, opts.map((opt, i) => {
      const picked = selectable ? chosen === i : row.chosen_option === i;
      const cls = 'm-option' + (picked ? ' m-option-picked' : '') + (selectable ? '' : ' m-option-static');
      if (!selectable) {
        return el('div', { class: cls },
          optionBody(opt), picked ? el('span', { class: 'chosen-tag' }, 'chosen') : null);
      }
      return el('button', {
        class: cls, type: 'button', 'aria-pressed': picked ? 'true' : 'false',
        onclick: () => { chosen = chosen === i ? null : i; replace(hint); draw(); },
      }, optionBody(opt));
    }));
  }

  function draw() {
    if (disposed || !q) return;
    shown = signature(q);
    keepPlace(ctx, paint);
  }

  function paint() {
    const open = q.status === 'open';
    const admin = ctx.me.isAdmin === true;
    const head = el('div', { class: 'm-q-head' },
      el('h2', { class: 'm-q-h' }, q.title),
      el('div', { class: 'm-q-meta' },
        questionStatusBadge(q.status), priorityChip(q.priority),
        q.workspace_id ? el('span', { class: 'm-q-ws muted' }, q.workspace_id) : null),
      askAboutButton(ctx, { workspace: q.workspace_id, kind: 'question', id: q.question_id, title: q.title }));
    const body = q.body ? el('div', { class: 'm-q-body' }, markdownNode(q.body)) : null;
    const images = imagesNode(q.attachments);

    if (!open) {
      replace(container, head, body, images, optionsNode(q, false),
        q.answer ? el('div', { class: 'card m-ruling' }, markdownNode(q.answer)) : null,
        imagesNode(q.answer_attachments),
        el('p', { class: 'muted small' }, `${q.status === 'withdrawn' ? 'withdrawn' : 'ruled'} by ${q.answered_by ?? '—'}${q.answered_at ? ` · ${fmtAgo(q.answered_at)}` : ''}`),
        proposalsNode(q, false), done);
      return;
    }
    if (!admin) {
      replace(container, head, body, images, optionsNode(q, false), proposalsNode(q, false),
        el('p', { class: 'muted m-reply-note' }, NOT_ADMIN_TEXT));
      return;
    }
    replace(container, head, body, images, optionsNode(q, true), proposalsNode(q, true),
      el('label', { class: 'm-q-box' }, el('span', { class: 'm-q-sub' }, 'Your answer'), box),
      hint, fail,
      el('div', { class: 'm-answerbar' },
        el('button', { class: 'btn btn-primary m-answer-btn', type: 'button', onclick: () => { answer(); } }, 'Answer')));
  }

  replace(container, loading('Loading question…'));
  const unsub = () => state.listeners.delete(onChange);
  function onChange() {
    const row = state.questions.find((x) => x.question_id === id);
    if (!row || !q || signature(row) === shown) return;
    q = row;
    draw();
  }
  state.listeners.add(onChange);

  (async () => {
    try {
      await loadQuestions(ctx);
    } catch (e) {
      if (!disposed) { replace(container, errorNotice(e)); ctx.report(e); }
      return;
    }
    if (disposed) return;
    q = state.questions.find((x) => x.question_id === id) ?? null;
    if (!q) {
      replace(container, emptyState({ icon: 'help', text: 'That question was not found. It may belong to a workspace you are not in.' }));
      return;
    }
    ctx.setTitle('Question');
    draw();
  })();

  return () => { disposed = true; unsub(); };
}

// ---------------------------------------------------------------------------
// The view contract
// ---------------------------------------------------------------------------

export function render(container, ctx) {
  return ctx.route.name === 'question' ? renderQuestion(container, ctx) : renderList(container, ctx);
}
